// proj_refresh.cpp —— `projdb p refresh`：事件驱动的卡片机器字段刷新
//
// 数据流：
//   vol changed <snap> --hours N --json   →  卷内相对路径（不带盘符）
//        → 与 project.path 去盘符后的相对路径做前缀匹配（最长前缀优先，嵌套项目归内层）
//        → 只对命中的项目重扫一次（scanner.cpp 的 scan_project，口径与 `p add` 一致）
//        → 只 UPDATE 机器字段：file_count / loc / lang / last_touch / top_dirs /
//          build_files / entry_candidates。判断字段（purpose/key_logic/gotchas/
//          how_to_run/keywords/tags/aliases/origin/verified）一个都不碰。
//
// 幂等：自身写库会在同名目录里产生 mtime 抖动（build/_p.db、-wal、-shm 等），
// 所以
//   1) delta 里只涉及本工具数据库产物的条目直接忽略；
//   2) 只有"结构性字段"变了才写库；仅 last_touch 变化（纯 mtime 抖动）不写，
//      last_touch 跟随结构性变化一起更新。
// 这样没有真实变更时第二次刷新一定是 0 张卡。
#include "app.hpp"
#include "common.hpp"
#include "json.hpp"
#include "scanner.hpp"
#include "volindex.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace projdb {
namespace {

namespace fs = std::filesystem;

struct Card {
    int64_t id = 0;
    std::string name, path;
    std::string file_count, loc, lang, last_touch, top_dirs, build_files, entry_candidates;
};

struct Item {
    int64_t ts = 0;
    std::string kind, path;
    bool is_dir = false;
};

// delta 头部（只读 68 字节，不解析记录体）。格式见 vol_store.cpp 的 Delta::load。
struct DeltaHead {
    bool exists = false;
    bool v5 = false;          // 有事件日志（能报纯内容修改）
    bool legacy_v4 = false;   // PVDLT004：无事件日志
    bool legacy_old = false;  // PVDLT003/002 或垃圾
    uint32_t nr = 0, nev = 0;
    int64_t win_start = 0, win_end = 0;
};


std::string ascii_lower(std::string s) {
    for (char& ch : s)
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return s;
}

// "<root>/projdb" -> "Project/projdb"：卷内相对路径，与 vol changed 同口径
std::string strip_volume(const std::string& p) {
    std::string s = p;
    for (char& ch : s)
        if (ch == '\\') ch = '/';
    if (s.size() >= 2 && s[1] == ':') s = s.substr(2);
    while (!s.empty() && s.front() == '/') s.erase(s.begin());
    while (!s.empty() && s.back() == '/') s.pop_back();
    return s;
}

// 变更路径是否全部落在 scan 会排除的目录里（node_modules/Library/build...）
bool only_excluded_changes(const std::string& card_path, const std::vector<std::string>& paths) {
    static const char* kEx[] = {"node_modules", "library", "obj", "bin", "build", "builds",
                                "temp", "logs", ".venv", "venv", "__pycache__", ".next",
                                "dist", "target", ".idea", ".vs", "packages", ".cache",
                                ".gradle", "intermediate", "deriveddatacache", ".git"};
    if (paths.empty()) return false;
    const std::string base = ascii_lower(strip_volume(card_path));
    for (const auto& raw : paths) {
        std::string rel = ascii_lower(strip_volume(raw));
        if (rel.size() <= base.size() || rel.compare(0, base.size(), base) != 0) return false;
        std::string rest = rel.substr(base.size());
        if (!rest.empty() && rest[0] == '/') rest.erase(0, 1);
        bool hit = false;
        size_t pos = 0;
        while (pos <= rest.size()) {
            size_t sl = rest.find('/', pos);
            if (sl == std::string::npos) sl = rest.size();
            const std::string seg = rest.substr(pos, sl - pos);
            for (auto ex : kEx) if (seg == ex) { hit = true; break; }
            if (hit) break;
            pos = sl + 1;
        }
        if (!hit) return false;      // 有一条不在排除目录 → 需要真正重扫
    }
    return true;
}


DeltaHead read_delta_head(const std::string& snap) {
    DeltaHead h;
    FILE* f = std::fopen((snap + ".delta").c_str(), "rb");
    if (!f) return h;
    h.exists = true;
    char magic[8]{};
    if (std::fread(magic, 1, 8, f) != 8) { std::fclose(f); h.legacy_old = true; return h; }
    const bool v5 = std::memcmp(magic, "PVDLT005", 8) == 0;
    if (!v5 && std::memcmp(magic, "PVDLT004", 8) != 0) {
        std::fclose(f);
        h.legacy_old = true;
        return h;
    }
    uint64_t journal = 0;
    int64_t from_usn = 0, to_usn = 0;
    uint32_t nlen = 0;
    bool ok = std::fread(&journal, 8, 1, f) == 1
              && std::fread(&from_usn, 8, 1, f) == 1
              && std::fread(&to_usn, 8, 1, f) == 1
              && std::fread(&h.win_start, 8, 1, f) == 1
              && std::fread(&h.win_end, 8, 1, f) == 1
              && std::fread(&h.nr, 4, 1, f) == 1
              && std::fread(&h.nev, 4, 1, f) == 1;
    (void)journal; (void)from_usn; (void)to_usn;
    if (ok && v5) ok = std::fread(&nlen, 4, 1, f) == 1;
    if (v5) { h.v5 = true; } else { h.legacy_v4 = true; h.nev = 0; }
    std::fclose(f);
    (void)nlen;
    return h;
}

// delta 的"签名"：mtime + size。sync 每次都会重写 delta，所以签名不变 = 没有新事件。
struct FileSig {
    int64_t mtime = 0;
    long long size = -1;
};

FileSig file_sig(const std::string& p) {
    FileSig s;
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return s;
    s.mtime = (int64_t)fs::file_time_type::clock::to_sys(t).time_since_epoch().count() / 10000000LL;
    auto sz = fs::file_size(p, ec);
    if (!ec) s.size = (long long)sz;
    return s;
}

// 刷新水位：<snap>.refresh —— "上次真跑时 delta 长什么样"，用来跳过重复扫描。
std::string stamp_path_of(const std::string& snap) { return snap + ".refresh"; }

struct Stamp {
    int64_t mtime = 0;
    long long size = -1;
    int64_t max_ts = 0;
    int64_t at = 0;
};

bool load_stamp(const std::string& p, Stamp* out) {
    FILE* f = std::fopen(p.c_str(), "rb");
    if (!f) return false;
    char tag[8]{};
    long long mtime = 0, size = -1, max_ts = 0, at = 0;
    const bool ok = std::fscanf(f, "%7s %lld %lld %lld %lld", tag, &mtime, &size, &max_ts, &at) == 5;
    std::fclose(f);
    if (!ok || std::strcmp(tag, "PVRF001") != 0) return false;
    out->mtime = (int64_t)mtime;
    out->size = size;
    out->max_ts = max_ts;
    out->at = at;
    return true;
}

bool save_stamp(const std::string& p, const Stamp& s) {
    FILE* f = std::fopen(p.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f, "PVRF001 %lld %lld %lld %lld\n", (long long)s.mtime, s.size,
                 (long long)s.max_ts, (long long)s.at);
    std::fclose(f);
    return true;
}

// 把 vol_changed 的 JSON 输出抓回来：临时重定向 stdout（vol_changed 只往 stdout 打 JSON）
std::string capture_changed_json(const std::string& snap, int64_t since, int64_t now, unsigned mask) {
    const std::string tf = temp_file(".changed.json");
    FILE* f = std::fopen(tf.c_str(), "w+b");
    if (!f) return "";
    std::fflush(stdout);
#ifdef _WIN32
    const int saved = _dup(1);
    if (saved < 0 || _dup2(_fileno(f), 1) != 0) {
        std::fclose(f);
        std::remove(tf.c_str());
        return "";
    }
#else
    const int saved = dup(1);
    if (saved < 0 || dup2(fileno(f), 1) != 0) {
        std::fclose(f);
        std::remove(tf.c_str());
        return "";
    }
#endif
    vol_changed(snap, since, now, mask, /*json=*/true, /*limit=*/0);
    std::fflush(stdout);
#ifdef _WIN32
    _dup2(saved, 1);
    _close(saved);
#else
    dup2(saved, 1);
    close(saved);
#endif
    std::string out;
    std::fseek(f, 0, SEEK_SET);
    char buf[8192];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    std::fclose(f);
    std::remove(tf.c_str());
    return out;
}

void print_usage() {
    std::printf(
        "usage: projdb p refresh [--hours N] [--dry] [--json] [--snap <path>] [--loc] [--verbose]\n"
        "  读卷索引增量（vol changed），只重扫受影响的项目，更新机器字段\n"
        "  （file_count/loc/lang/last_touch/top_dirs/build_files/entry_candidates）。\n"
        "  判断字段（purpose/key_logic/gotchas/how_to_run/keywords/tags/aliases/origin/verified）永不改动。\n"
        "  默认 --hours 1，--snap data/volindex/<盘符>.snap\n"
        "  默认不读文件内容（loc 沿用旧值，快）；--loc 重算代码行数（慢，逐文件读）\n");
}

} // namespace

int cmd_refresh(Ctx& c, const Args& a) {
    const auto t0 = std::chrono::steady_clock::now();
    auto elapsed_ms = [&]() {
        return (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now() - t0).count();
    };

    if (a.has("help")) { print_usage(); return 0; }

    const bool dry = a.has("dry");
    const bool json = c.json_out;
    const bool want_loc = a.has("loc");            // --loc：重算代码行数（要读文件，慢）

    long long hours = 1;
    if (a.has("hours")) {
        const std::string hv = a.get("hours");
        char* end = nullptr;
        const long long v = std::strtoll(hv.c_str(), &end, 10);
        if (hv.empty() || !end || *end != '\0' || v < 0) {
            std::fprintf(stderr, "[refresh] --hours 非法：%s\n", hv.c_str());
            return 2;
        }
        hours = v;
    }

    // ── 1) 项目清单 ──
    auto q = c.db.query(
        "SELECT id,name,path,file_count,loc,lang,last_touch,top_dirs,build_files,entry_candidates "
        "FROM project WHERE coalesce(status,'')!='deleted' ORDER BY id");
    if (!q.ok) {
        std::fprintf(stderr, "[refresh] 读库失败：%s\n", q.error.c_str());
        return 1;
    }
    std::vector<Card> cards;
    cards.reserve(q.size());
    for (size_t i = 0; i < q.size(); ++i) {
        Card cd;
        cd.id = q.get_int(i, "id");
        cd.name = q.get(i, "name");
        cd.path = q.get(i, "path");
        cd.file_count = q.get(i, "file_count");
        cd.loc = q.get(i, "loc");
        cd.lang = q.get(i, "lang");
        cd.last_touch = q.get(i, "last_touch");
        cd.top_dirs = q.get(i, "top_dirs");
        cd.build_files = q.get(i, "build_files");
        cd.entry_candidates = q.get(i, "entry_candidates");
        cards.push_back(std::move(cd));
    }

    // ── 2) 快照路径（默认：项目最多的盘符）──
    std::string snap = a.get("snap");
    if (snap.empty()) {
        std::map<char, int> per_drive;
        for (const auto& cd : cards) {
            if (cd.path.size() >= 2 && cd.path[1] == ':')
                ++per_drive[(char)std::toupper((unsigned char)cd.path[0])];
            else
                ++per_drive['?'];
        }
        char best = 'F';
        int bestn = -1;
        for (const auto& kv : per_drive)
            if (kv.first != '?' && kv.second > bestn) { best = kv.first; bestn = kv.second; }
        snap = std::string("data/volindex/") + best + ".snap";
    }

    auto degrade = [&](const std::string& code, const std::string& why) -> int {
        if (json) {
            Json j = Json::object();
            j["ok"] = true;
            j["dry"] = dry;
            j["scanned"] = Json::array();
            Json sk = Json::array();
            Json e = Json::object();
            e["path"] = snap;
            e["reason"] = code;
            sk.push(e);
            j["skipped"] = sk;
            j["skipped_count"] = 1;
            Json br = Json::object();
            br[code] = 1;
            j["skipped_by_reason"] = br;
            j["note"] = why;
            j["elapsed_ms"] = (int64_t)elapsed_ms();
            std::printf("%s\n", j.dump(-1).c_str());
        } else {
            std::printf("[refresh] %s\n[refresh] 跳过（不做全量扫描）；先 `projdb vol sync %s <盘符>:` 生成增量\n",
                        why.c_str(), snap.c_str());
        }
        return 0;
    };

    if (!is_file(snap)) return degrade("snap-missing", "快照不存在：" + snap);
    const DeltaHead dh = read_delta_head(snap);
    if (!dh.exists) return degrade("no-delta", "没有 delta（还没 sync 过）：" + snap);
    if (dh.legacy_old)
        return degrade("delta-legacy", "delta 是旧版（PVDLT003/002），无法读增量事件");
    if (dh.legacy_v4)
        return degrade("delta-v4", "旧 delta 无事件日志（PVDLT004）：跑 `projdb vol sync` 升级到 v5 后再试");

    const int64_t now = (int64_t)std::time(nullptr);
    const int64_t since = now - (int64_t)hours * 3600;

    // delta 自上次真跑以来没变过 → 不可能有新事件，直接 0 张卡退出（不扫任何项目）
    const FileSig dsig = file_sig(snap + ".delta");
    Stamp stamp;
    const bool have_stamp = load_stamp(stamp_path_of(snap), &stamp);
    const bool delta_fresh = have_stamp && stamp.mtime == dsig.mtime && stamp.size == dsig.size;

    const auto t_phase = [&](const char* what) {
        if (a.has("verbose")) std::fprintf(stderr, "[phase] %-12s %lld ms\n", what, elapsed_ms());
    };
    // ── 3) 取增量（先看 delta 头，窗口内没有事件就完全不起 vol_changed）──
    std::vector<Item> items;
    size_t n_raw = 0;
    if (!delta_fresh && dh.win_end >= since && (dh.nr || dh.nev)) {
        const std::string raw = capture_changed_json(snap, since, now, /*new|mod|del|rename=*/15);
        std::string perr;
        auto pj = Json::parse(raw, &perr);
        if (!pj || !pj->is_obj()) {
            std::fprintf(stderr, "[refresh] 解析 vol changed 输出失败：%s\n", perr.c_str());
            return 1;
        }
        const Json& arr = (*pj)["items"];
        for (const Json& it : arr.elems()) {
            Item x;
            x.ts = it["ts"].as_int();
            x.kind = it["kind"].as_str();
            x.path = it["path"].as_str();
            x.is_dir = it["is_dir"].as_bool();
            if (x.path.empty()) continue;
            items.push_back(std::move(x));
        }
        n_raw = items.size();
    }

    t_phase("changed");
    // ── 4) 过滤自身产物：库文件与卷索引文件（含 -wal/-shm/delta/prev/refresh）不算项目变化 ──
    std::set<std::string> self_paths;
    {
        const std::string dbrel = ascii_lower(strip_volume(norm_path(c.db_path)));
        if (!dbrel.empty()) {
            for (const char* sfx : {"", "-wal", "-shm", "-journal", ".delta", ".new"})
                self_paths.insert(dbrel + sfx);
        }
        const std::string snaprel = ascii_lower(strip_volume(norm_path(snap)));
        if (!snaprel.empty()) {
            for (const char* sfx : {"", ".delta", ".delta.new", ".prev", ".prev2", ".refresh",
                                    ".bak", ".tmp", ".lock"})
                self_paths.insert(snaprel + sfx);
        }
    }
    std::vector<Item> kept;
    kept.reserve(items.size());
    size_t n_self = 0;
    for (auto& it : items) {
        if (self_paths.count(ascii_lower(it.path))) { ++n_self; continue; }
        kept.push_back(it);
    }

    // ── 5) 前缀映射（最长前缀优先：嵌套项目归内层）──
    struct Cand { std::string rel; size_t idx; };
    std::vector<Cand> cands;
    cands.reserve(cards.size());
    for (size_t i = 0; i < cards.size(); ++i) {
        std::string rel = ascii_lower(strip_volume(cards[i].path));
        if (rel.empty()) continue;
        cands.push_back({std::move(rel), i});
    }
    std::sort(cands.begin(), cands.end(),
              [](const Cand& x, const Cand& y) { return x.rel.size() > y.rel.size(); });

    std::map<size_t, std::vector<const Item*>> hits;   // card idx -> items
    std::vector<std::string> no_card;
    for (const auto& it : kept) {
        const std::string p = ascii_lower(it.path);
        bool matched = false;
        for (const auto& cd : cands) {
            if (p.size() == cd.rel.size() ? p == cd.rel
                                          : (p.size() > cd.rel.size() &&
                                             p.compare(0, cd.rel.size(), cd.rel) == 0 &&
                                             p[cd.rel.size()] == '/')) {
                hits[cd.idx].push_back(&it);
                matched = true;
                break;
            }
        }
        if (!matched) no_card.push_back(it.path);
    }

    // ── 6) 重扫命中的项目，只写机器字段 ──
    Json scanned = Json::array();
    struct Skip { std::string path, reason; };
    std::vector<Skip> skips;          // 全量收集，输出时再封顶（skipped_count 要真数）
    std::string text_body;
    int n_struct = 0;

    auto add_skip = [&](const std::string& path, const std::string& reason) {
        skips.push_back({path, reason});
    };

    std::vector<size_t> order;
    for (const auto& kv : hits) order.push_back(kv.first);

    std::optional<Db::Txn> txn;
    if (!dry) {
        txn.emplace(c.db);
        if (!txn->ok()) {
            std::fprintf(stderr, "[refresh] 开事务失败\n");
            return 1;
        }
    }

    t_phase("match");
    // ── 预扫（并行）：命中的卡里可能要扫好几棵大树，串行会线性叠加 ──
    std::map<size_t, ScanResult> pre;
    {
        std::vector<std::future<std::pair<size_t, ScanResult>>> futs;
        futs.reserve(order.size());
        for (size_t idx : order) {
            const Card& cd = cards[idx];
            if (!is_dir(cd.path)) continue;
            const std::string path = cd.path;
            futs.push_back(std::async(std::launch::async, [idx, path, want_loc]() {
                ScanOpts so;
                so.skip_loc = !want_loc;
                return std::make_pair(idx, scan_project(norm_path(path), so));
            }));
        }
        for (auto& f : futs) {
            auto r = f.get();
            pre.emplace(r.first, std::move(r.second));
        }
    }

    t_phase("prescan");
    for (size_t idx : order) {
        Card& cd = cards[idx];
        if (!is_dir(cd.path)) {
            add_skip(cd.path, "not-a-dir");
            continue;
        }
        auto pit = pre.find(idx);
        if (pit == pre.end()) { add_skip(cd.path, "prescan-miss"); continue; }
        const ScanResult& sr = pit->second;
        const std::string n_files = std::to_string(sr.file_count);
        // sr.loc < 0 表示本轮没算 loc（skip_loc），保留卡片上的旧值
        const std::string n_loc = (sr.loc < 0) ? cd.loc : std::to_string(sr.loc);
        const std::string n_lang = sr.lang;
        const std::string n_touch = sr.last_touch;
        const std::string n_top = sr.top_dirs;
        const std::string n_build = join(sr.build_files, ",");
        const std::string n_entry = join(sr.entry_candidates, ",");

        // 变更如果全落在扫描时会被排除的目录（node_modules/Library/build…），
        // 这个项目的机器字段本来就不会变 —— 不值得重扫整棵树。
        std::vector<std::string> changed_paths;
        {
            auto hit_it = hits.find(idx);
            if (hit_it != hits.end())
                for (const Item* ip : hit_it->second) changed_paths.push_back(ip->path);
        }
        if (!want_loc && only_excluded_changes(cd.path, changed_paths)) {
            add_skip(cd.path, "excluded-only");
            continue;
        }

        const bool struct_diff = n_files != cd.file_count || n_loc != cd.loc || n_lang != cd.lang ||
                                 n_top != cd.top_dirs || n_build != cd.build_files ||
                                 n_entry != cd.entry_candidates;
        const bool touch_diff = n_touch != cd.last_touch;

        if (!struct_diff) {
            add_skip(cd.path, touch_diff ? "mtime-only" : "unchanged");
            continue;
        }

        ++n_struct;
        Json e = Json::object();
        e["id"] = cd.id;
        e["name"] = cd.name;
        e["path"] = cd.path;
        e["files_before"] = (int64_t)std::strtoll(cd.file_count.c_str(), nullptr, 10);
        e["files_after"] = sr.file_count;
        e["loc_before"] = (int64_t)std::strtoll(cd.loc.c_str(), nullptr, 10);
        e["loc_after"] = (int64_t)std::strtoll(n_loc.c_str(), nullptr, 10);
        scanned.push(e);

        if (!json) {
            text_body += "  ~ " + cd.name + "  (" + cd.path + ")\n";
            // 命中的变化路径（最多 3 条）——解释"为什么扫它"
            {
                std::string ev;
                size_t shown = 0;
                for (const Item* ip : hits[idx]) {
                    if (shown++ >= 3) break;
                    if (!ev.empty()) ev += "  ";
                    ev += ip->path;
                }
                if (shown > 3) ev += "  …";
                if (!ev.empty()) text_body += "      触发: " + ev + "\n";
            }
            text_body += "      files " + cd.file_count + " -> " + n_files +
                         "   loc " + cd.loc + " -> " + n_loc + "\n";
            if (cd.lang != n_lang)
                text_body += "      lang  " + cd.lang + " -> " + n_lang + "\n";
            if (cd.last_touch != n_touch)
                text_body += "      last_touch " + cd.last_touch + " -> " + n_touch + "\n";
            if (cd.top_dirs != n_top)
                text_body += "      top_dirs " + cd.top_dirs + " -> " + n_top + "\n";
        }

        if (dry) {
            cd.file_count = n_files; cd.loc = n_loc; cd.lang = n_lang;
            cd.last_touch = n_touch; cd.top_dirs = n_top;
            cd.build_files = n_build; cd.entry_candidates = n_entry;
            continue;
        }
        std::string err;
        if (!c.db.run_params(
                "UPDATE project SET loc=?, file_count=?, lang=?, last_touch=?, top_dirs=?, "
                "build_files=?, entry_candidates=?, "
                "updated_at=strftime('%Y-%m-%dT%H:%M:%S','now','localtime') WHERE id=?",
                {n_loc, n_files, n_lang, n_touch, n_top, n_build, n_entry,
                 std::to_string(cd.id)}, &err)) {
            std::fprintf(stderr, "[refresh] 更新 %s 失败：%s\n", cd.name.c_str(), err.c_str());
            return 1;   // txn 析构自动回滚
        }
        cd.file_count = n_files; cd.loc = n_loc; cd.lang = n_lang;
        cd.last_touch = n_touch; cd.top_dirs = n_top;
        cd.build_files = n_build; cd.entry_candidates = n_entry;
    }

    if (!dry && txn && !txn->commit()) {
        std::fprintf(stderr, "[refresh] 提交失败\n");
        return 1;
    }

    // 真跑成功：记下 delta 签名（同样的签名再来，就直接跳过扫描）
    {
        int64_t max_ts = 0;
        for (const auto& it : items)
            if (it.ts > max_ts) max_ts = it.ts;
        if (!dry) {
            Stamp ns;
            ns.mtime = dsig.mtime;
            ns.size = dsig.size;
            ns.max_ts = max_ts;
            ns.at = now;
            save_stamp(stamp_path_of(snap), ns);
        }
    }

    // 没命中任何项目的变化路径：按路径去重（只计数，不再整表塞进 skipped）
    {
        std::set<std::string> uniq(no_card.begin(), no_card.end());
        for (const auto& p : uniq) add_skip(p, "no-card");
    }

    // ── 汇总 ──
    // skipped_count 是真实总数；skipped 数组只留最多 20 条（非 no-card 优先），
    // 否则盘根上几百条 no-card 会把 JSON 刷成垃圾。
    std::map<std::string, int> by_reason;
    for (const auto& s : skips) ++by_reason[s.reason];
    std::vector<std::pair<std::string, int>> reasons(by_reason.begin(), by_reason.end());
    std::sort(reasons.begin(), reasons.end(), [](const std::pair<std::string, int>& x,
                                                 const std::pair<std::string, int>& y) {
        if (x.second != y.second) return x.second > y.second;
        return x.first < y.first;
    });
    const size_t kSkipCap = 20;
    Json skipped = Json::array();
    {
        size_t n_out = 0;
        auto emit = [&](const Skip& s) {
            Json e = Json::object();
            e["path"] = s.path;
            e["reason"] = s.reason;
            skipped.push(e);
            ++n_out;
        };
        for (const auto& s : skips) {
            if (n_out >= kSkipCap) break;
            if (s.reason != "no-card") emit(s);
        }
        for (const auto& s : skips) {
            if (n_out >= kSkipCap) break;
            if (s.reason == "no-card") emit(s);
        }
    }
    auto reason_line = [&]() {
        std::string out;
        for (const auto& kv : reasons) {
            if (!out.empty()) out += " / ";
            out += kv.first + " " + std::to_string(kv.second);
        }
        return out;
    };

    const long long ms = elapsed_ms();
    if (json) {
        Json j = Json::object();
        j["ok"] = true;
        j["dry"] = dry;
        j["scanned"] = scanned;
        j["skipped"] = skipped;
        j["skipped_count"] = (int64_t)skips.size();
        Json br = Json::object();
        for (const auto& kv : by_reason) br[kv.first] = kv.second;
        j["skipped_by_reason"] = br;
        j["elapsed_ms"] = (int64_t)ms;
        std::printf("%s\n", j.dump(-1).c_str());
        return 0;
    }

    if (delta_fresh)
        std::printf("[refresh] snap=%s  delta 自上次刷新未变（无新事件），不扫任何项目\n", snap.c_str());
    else
        std::printf("[refresh] snap=%s  窗口=最近 %lld 小时  变更 %zu 条（忽略自身产物 %zu 条）→ 命中项目 %zu 个\n",
                    snap.c_str(), hours, n_raw, n_self, hits.size());
    if (!text_body.empty()) std::printf("%s", text_body.c_str());
    // 跳过项只打一行汇总；--verbose 才逐条
    if (!skips.empty()) {
        std::printf("[refresh] 跳过 %zu 条（%s）\n", skips.size(), reason_line().c_str());
        if (c.verbose)
            for (const auto& s : skips)
                std::printf("    - %s  (%s)\n", s.path.c_str(), s.reason.c_str());
    }
    std::printf("[refresh] %s %d 张卡  耗时 %lld ms\n",
                dry ? "将更新（dry-run，不写库）" : "已更新", n_struct, ms);
    return 0;
}

} // namespace projdb
