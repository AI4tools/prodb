// projdb/mcp_vol.cpp —— `projdb mcp`：stdio JSON-RPC 2.0 服务
// 暴露 5 个工具：vol_dir_stats / vol_find_files / vol_recent_changes / proj_search / proj_get
// 协议：每行一条 JSON 消息，stdout 只放协议帧，日志一律走 stderr，每个响应后 flush。
// 只读复用现有 vol_* / 项目库能力，不改动其它命令；快照名字解码按 volindex 格式就地实现。
#include "app.hpp"
#include "common.hpp"
#include "json.hpp"
#include "textproc.hpp"
#include "volindex.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <iostream>
#include <string>
#include <vector>

// 平台无关的 JSON 错误载荷（非 Windows 的桩也要用）
projdb::Json err_payload(const std::string& msg) {
    projdb::Json j = projdb::Json::object();
    j["ok"] = false;
    j["error"] = msg;
    return j;
}

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#endif

namespace projdb {
namespace {

// ───────────────────────── 协议输出 ─────────────────────────
void write_msg(const Json& j) {
    std::string s = j.dump(-1);
    std::fwrite(s.data(), 1, s.size(), stdout);
    std::fputc('\n', stdout);
    std::fflush(stdout);
}

void write_result(const Json& id, Json result) {
    Json j = Json::object();
    j["jsonrpc"] = "2.0";
    j["id"] = id;
    j["result"] = std::move(result);
    write_msg(j);
}

void write_error(const Json& id, int code, const std::string& msg) {
    Json err = Json::object();
    err["code"] = (int64_t)code;
    err["message"] = msg;
    Json j = Json::object();
    j["jsonrpc"] = "2.0";
    j["id"] = id;
    j["error"] = err;
    write_msg(j);
}

// tools/call 正常返回：payload 以 text(JSON) 塞进 content
Json tool_content(const Json& payload) {
    Json c = Json::object();
    c["type"] = "text";
    c["text"] = payload.dump(-1);
    Json arr = Json::array();
    arr.push(c);
    Json res = Json::object();
    res["content"] = arr;
    return res;
}

// tools/call 参数/执行错误：isError=true 的 content（进程不退出）
Json tool_error(const std::string& msg) {
    Json c = Json::object();
    c["type"] = "text";
    c["text"] = "错误：" + msg;
    Json arr = Json::array();
    arr.push(c);
    Json res = Json::object();
    res["content"] = arr;
    res["isError"] = true;
    return res;
}

// ───────────────────────── 快照路径选择 ─────────────────────────
std::string resolve_snap_path() {
    if (const char* e = std::getenv("PROJDB_SNAP")) if (*e) return e;
    std::string vol = "F:";
    if (const char* v = std::getenv("PROJDB_VOLUME")) if (*v) vol = v;
    char d = vol.empty() ? 'F' : (char)std::toupper((unsigned char)vol[0]);
    return std::string("data/volindex/") + d + ".snap";
}

// ───────────────────────── 快照读（mmap + 名字解码） ─────────────────────────
inline uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
inline uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
inline uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

inline uint64_t read_varint(const uint8_t*& p) {
    uint64_t v = 0; int shift = 0;
    for (;;) {
        uint8_t b = *p++;
        v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
        if (shift > 63) break;
    }
    return v;
}

#ifdef _WIN32
struct MapFile {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE map  = nullptr;
    const uint8_t* base = nullptr;
    size_t size = 0;
    bool open(const std::string& path) {
        file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz{}; GetFileSizeEx(file, &sz);
        size = (size_t)sz.QuadPart;
        if (size < sizeof(VolHeader)) return false;
        map = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map) return false;
        base = (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        return base != nullptr;
    }
    ~MapFile() {
        if (base) UnmapViewOfFile(base);
        if (map) CloseHandle(map);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

// 快照名字/记录读取器：按 volindex v1 格式就地解码，不依赖 vol_store.cpp 内部结构。
struct SnapReader {
    MapFile m;
    const VolHeader* hd = nullptr;
    size_t N = 0;

    // 名池
    bool names_fc = false;
    uint64_t off_nameidx = 0;
    uint32_t fc_nblocks = 0;
    bool names_ckpt = false;
    bool ckpt_u32 = false;
    uint64_t off_nameckpt = 0;

    // 记录段各列表偏移（27 字节/记录：frn8 parent8 attr1 mtime4 name_off4 name_len2）
    const uint8_t* rec = nullptr;

    bool open(const std::string& path) {
        if (!m.open(path)) return false;
        hd = (const VolHeader*)m.base;
        if (std::memcmp(hd->magic, "PVIDX001", 8) != 0) return false;
        if (hd->version != 1) return false;
        N = (size_t)hd->n_records;
        rec = m.base + hd->off_records;
        if (hd->flags & 0x20) {                       // 名池分块前缀压缩
            const uint32_t nb = (uint32_t)(((uint64_t)hd->n_records + 63) / 64);
            const uint64_t idx_bytes = (uint64_t)(nb + 1) * 4;
            if (hd->off_names + hd->len_names + idx_bytes <= m.size) {
                names_fc    = true;
                off_nameidx = hd->off_names + hd->len_names;
                fc_nblocks  = nb;
                if (hd->flags & 0x40) {
                    const uint64_t ng = ((uint64_t)hd->n_records + 7) / 8;
                    const bool u32 = (hd->flags & 0x80) != 0;
                    const uint64_t ck_bytes = ng * (u32 ? 4u : 2u);
                    const uint64_t ckoff = off_nameidx + idx_bytes;
                    if (ckoff + ck_bytes <= m.size) {
                        names_ckpt   = true;
                        ckpt_u32     = u32;
                        off_nameckpt = ckoff;
                    }
                }
            }
        }
        return true;
    }

    // 记录段各列基址
    const uint8_t* frn_at(size_t i) const     { return rec + i * 8; }
    const uint8_t* parent_at(size_t i) const  { return rec + N * 8 + i * 8; }
    uint8_t        attr_at(size_t i) const    { return rec[N * 16 + i]; }
    uint32_t       noff_at(size_t i) const    { return rd32(rec + N * 21 + i * 4); }
    uint16_t       nlen_at(size_t i) const    { return rd16(rec + N * 25 + i * 2); }
    uint64_t       frn_of(size_t i) const     { return rd64(frn_at(i)); }
    uint64_t       parent_of(size_t i) const  { return rd64(parent_at(i)); }
    bool           is_dir(size_t i) const     { return (attr_at(i) & 0x10) != 0; }

    uint32_t ck_rel(uint32_t gi) const {
        const uint8_t* q = m.base + off_nameckpt + (size_t)gi * (ckpt_u32 ? 4u : 2u);
        return ckpt_u32 ? rd32(q) : (uint32_t)rd16(q);
    }

    // 随机取第 idx 个名字（检查点路径 / 块首线性兜底）
    std::string name_fc(uint32_t idx) const {
        const uint32_t blk = idx / 64u;
        if (blk >= fc_nblocks) return {};
        const uint8_t* base = m.base + hd->off_names;
        const uint32_t bstart = rd32(m.base + off_nameidx + (size_t)blk * 4);
        if (!names_ckpt) {
            const uint32_t bend = rd32(m.base + off_nameidx + (size_t)(blk + 1) * 4);
            const uint8_t* pe = base + bend;
            const uint8_t* p = base + bstart;
            char buf[1024]; uint32_t clen = 0;
            for (uint32_t cur = blk * 64u; cur <= idx; ++cur) {
                if (p >= pe) return {};
                const uint8_t shared = *p++;
                const uint64_t suf = read_varint(p);
                clen = shared;
                std::memcpy(buf + clen, p, (size_t)suf);
                clen += (uint32_t)suf;
                p += suf;
            }
            return std::string(buf, clen);
        }
        const uint32_t within = idx - blk * 64u;
        const uint32_t g = within / 8u;
        const uint32_t gidx = blk * 8u;
        char buf[1024]; uint32_t clen = 0;
        const uint8_t* p = base + bstart + ck_rel(gidx + g);
        for (uint32_t cur = blk * 64u + g * 8u; cur <= idx; ++cur) {
            const uint8_t shared = *p++;
            const uint64_t suf = read_varint(p);
            clen = shared;
            std::memcpy(buf + clen, p, (size_t)suf);
            clen += (uint32_t)suf;
            p += suf;
        }
        return std::string(buf, clen);
    }

    std::string name_of(uint32_t off, uint16_t len) const {
        if (!names_fc) return std::string((const char*)m.base + hd->off_names + off, len);
        return name_fc(off);
    }

    // 顺序解码第 blk 块的 ≤64 个名字（第一名为绝对编码）
    void decode_block(uint32_t blk, std::vector<std::string>& out) const {
        out.clear();
        const uint8_t* base = m.base + hd->off_names;
        const uint32_t bstart = rd32(m.base + off_nameidx + (size_t)blk * 4);
        const uint32_t bend   = rd32(m.base + off_nameidx + (size_t)(blk + 1) * 4);
        const uint8_t* p = base + bstart;
        const uint8_t* pe = base + bend;
        std::string prev;
        for (uint32_t j = 0; j < 64; ++j) {
            if (p >= pe) break;
            const uint8_t shared = *p++;
            const uint64_t suf = read_varint(p);
            std::string name = prev.substr(0, shared);
            name.append((const char*)p, (size_t)suf);
            p += suf;
            prev = name;
            out.push_back(std::move(name));
        }
    }
};

// 名字/记录的一次性访问器（find_files 用）：inv[ordinal]=record，frn 排序表按需建。
struct SnapScan {
    SnapReader r;
    bool ok = false;
    std::vector<uint32_t> inv;        // ordinal -> record index
    std::vector<uint32_t> order;      // 按 frn 升序的 record index
    bool order_built = false;

    bool open(const std::string& path) {
        ok = r.open(path);
        return ok;
    }
    void build_inv() {
        if (!inv.empty() || !ok) return;
        inv.assign(r.N, 0);
        for (size_t i = 0; i < r.N; ++i) inv[r.noff_at(i)] = (uint32_t)i;
    }
    void build_order() {
        if (order_built || !ok) return;
        order.resize(r.N);
        for (size_t i = 0; i < r.N; ++i) order[i] = (uint32_t)i;
        const uint8_t* frn = r.frn_at(0);
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return rd64(frn + (size_t)a * 8) < rd64(frn + (size_t)b * 8);
        });
        order_built = true;
    }
    // frn -> record index；找不到返回 SIZE_MAX
    size_t find_rec(uint64_t target) {
        build_order();
        const uint8_t* frn = r.frn_at(0);
        size_t lo = 0, hi = order.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (rd64(frn + (size_t)order[mid] * 8) < target) lo = mid + 1; else hi = mid;
        }
        if (lo >= order.size() || rd64(frn + (size_t)order[lo] * 8) != target) return (size_t)-1;
        return order[lo];
    }
    // frn 拼卷内相对路径（不带盘符）
    std::string path_of(uint64_t frn) {
        std::vector<std::string> parts;
        uint64_t cur = frn;
        for (int depth = 0; depth < 128; ++depth) {
            size_t i = find_rec(cur);
            if (i == (size_t)-1) return {};
            parts.push_back(r.name_of(r.noff_at(i), r.nlen_at(i)));
            uint64_t p = r.parent_of(i);
            if (p == r.hd->root_frn || p == cur) break;
            cur = p;
        }
        std::string out;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) { out += *it; out += '/'; }
        if (!out.empty()) out.pop_back();
        return out;
    }
    // ordinal -> 卷内相对路径
    std::string path_of_ordinal(uint32_t ord) {
        build_inv();
        if (ord >= inv.size()) return {};
        return path_of(r.frn_of(inv[ord]));
    }
};

// ───────────────────────── 工具实现 ─────────────────────────
// vol_dir_stats {path}
Json tool_vol_dir_stats(const Json& a) {
    std::string path = a["path"].as_str();
    std::string snap = resolve_snap_path();
    if (!is_file(snap)) return err_payload("snapshot not found: " + snap);

    VolCounts c;
    auto t0 = std::chrono::steady_clock::now();
    int rc = vol_query(snap, path, &c);
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    if (rc != 0) return err_payload("vol_query failed (rc=" + std::to_string(rc) + ")");

    Json j = Json::object();
    j["ok"] = true;
    j["found"] = c.found;
    j["files"] = (int64_t)c.files;
    j["dirs"] = (int64_t)c.dirs;
    j["path"] = path;
    j["ms"] = ms;
    return j;
}


// vol_find_files {pattern, limit?}
Json tool_vol_find_files(const Json& a) {
    std::string pattern = a["pattern"].as_str();
    int64_t limit = a.has("limit") && a["limit"].is_num() ? a["limit"].as_int(200) : 200;
    if (limit <= 0) limit = 200;
    std::string snap = resolve_snap_path();
    if (!is_file(snap)) return err_payload("snapshot not found: " + snap);

    auto t0 = std::chrono::steady_clock::now();
    SnapScan sc;
    if (!sc.open(snap)) return err_payload("snapshot open failed: " + snap);

    std::string needle = to_lower_ascii(pattern);
    std::string drive = "F:/";
    {
        std::string vol = "F:";
        if (const char* v = std::getenv("PROJDB_VOLUME")) if (*v) vol = v;
        char d = vol.empty() ? 'F' : (char)std::toupper((unsigned char)vol[0]);
        drive = std::string(1, d) + ":/";
    }

    Json items = Json::array();
    int64_t count = 0;
    bool truncated = false;
    if (!sc.r.names_fc) return err_payload("unsupported snapshot: names not front-coded");
    const uint32_t nb = sc.r.fc_nblocks;
    std::vector<std::string> names;
    for (uint32_t blk = 0; blk < nb; ++blk) {
        sc.r.decode_block(blk, names);
        for (uint32_t j = 0; j < names.size(); ++j) {
            std::string low = to_lower_ascii(names[j]);
            if (low.find(needle) == std::string::npos) continue;
            const uint32_t ord = blk * 64u + j;
            std::string rel = sc.path_of_ordinal(ord);
            std::string full = rel.empty() ? (drive + names[j]) : (drive + rel);
            Json it = Json::object();
            it["path"] = full;
            it["frn"] = (int64_t)sc.r.frn_of(sc.inv.empty() ? ord : sc.inv[ord]);
            it["is_dir"] = false;  // 下面按 attr 覆盖
            {
                size_t ri = sc.inv.empty() ? (size_t)-1 : sc.inv[ord];
                if (ri != (size_t)-1) it["is_dir"] = sc.r.is_dir(ri);
            }
            items.push(it);
            if (++count >= limit) { truncated = true; break; }
        }
        if (truncated) break;
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    Json j = Json::object();
    j["ok"] = true;
    j["count"] = count;
    j["truncated"] = truncated;
    j["items"] = items;
    j["ms"] = ms;
    return j;
}

// 捕获 vol_changed 写到 stdout 的 JSON（把 fd 1 临时重定向到临时文件）
bool capture_changed(const std::string& snap, int64_t since, int64_t now,
                     unsigned mask, int limit, std::string* out) {
#ifdef _WIN32
    std::fflush(stdout);
    int saved = _dup(1);
    if (saved < 0) return false;
    std::string tmp = temp_file(".mcpcap");
    FILE* tf = std::fopen(tmp.c_str(), "wb+");
    if (!tf) { _close(saved); return false; }
    int tfd = _fileno(tf);
    _dup2(tfd, 1);
    int rc = vol_changed(snap, since, now, mask, true, limit);
    std::fflush(stdout);
    _dup2(saved, 1);
    _close(saved);
    std::fseek(tf, 0, SEEK_SET);
    out->clear();
    char buf[65536];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, tf)) > 0) out->append(buf, n);
    std::fclose(tf);
    std::remove(tmp.c_str());
    return rc == 0;
#else
    (void)snap; (void)since; (void)now; (void)mask; (void)limit; (void)out;
    return false;
#endif
}

// vol_recent_changes {hours, kinds?}
Json tool_vol_recent_changes(const Json& a) {
    int64_t hours = a["hours"].as_int();
    if (hours < 0) hours = 0;
    unsigned mask = 15;
    if (a.has("kinds")) {
        std::vector<std::string> toks;
        const Json& k = a["kinds"];
        if (k.is_arr()) { for (auto& e : k.elems()) toks.push_back(to_lower_ascii(trim(e.as_str()))); }
        else if (k.is_str()) { for (auto& t : split(k.as_str(), ',')) toks.push_back(to_lower_ascii(trim(t))); }
        if (!toks.empty()) {
            unsigned m = 0;
            for (auto& t : toks) {
                if (t == "new") m |= 1; else if (t == "mod") m |= 2;
                else if (t == "del") m |= 4; else if (t == "rename" || t == "move") m |= 8;
            }
            if (m) mask = m;
        }
    }
    std::string snap = resolve_snap_path();
    if (!is_file(snap)) return err_payload("snapshot not found: " + snap);

    const int64_t now = (int64_t)std::time(nullptr);
    const int64_t since = now - hours * 3600;
    std::string captured;
    auto t0 = std::chrono::steady_clock::now();
    if (!capture_changed(snap, since, now, mask, 0, &captured))
        return err_payload("vol_changed failed");
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // captured 里可能混有诊断行，取最后一条以 '{' 开头的行（vol_changed 必吐一行 JSON）
    std::string json_line;
    size_t pos = 0;
    while (pos <= captured.size()) {
        size_t nl = captured.find('\n', pos);
        if (nl == std::string::npos) nl = captured.size();
        std::string line = trim(captured.substr(pos, nl - pos));
        if (!line.empty() && line[0] == '{') json_line = line;
        if (nl == captured.size()) break;
        pos = nl + 1;
    }
    std::string perr;
    auto pj = Json::parse(json_line, &perr);
    if (!pj) return err_payload("bad changed json: " + perr);
    Json j = *pj;
    j["ms"] = ms;
    return j;
}

#endif // _WIN32

#ifndef _WIN32
// 非 Windows：$MFT / USN 不可用，三个 vol 工具返回统一错误载荷（协议不缺工具）
Json tool_vol_dir_stats(const Json&) { return err_payload("vol 工具只支持 Windows（读 NTFS $MFT）"); }
Json tool_vol_find_files(const Json&) { return err_payload("vol 工具只支持 Windows（读 NTFS $MFT）"); }
Json tool_vol_recent_changes(const Json&) { return err_payload("vol 工具只支持 Windows（读 NTFS $MFT）"); }
#endif // !_WIN32

// proj_search {query, limit?} —— 复用 find --json 的结构（FTS + LIKE 兜底）
Json tool_proj_search(Db& db, const Json& a) {
    std::string qtext = a["query"].as_str();
    int64_t limit = a.has("limit") && a["limit"].is_num() ? a["limit"].as_int(10) : 10;
    if (limit <= 0) limit = 10;

    struct Hit { int64_t id; std::string name, path, kind, purpose, via; };
    std::vector<Hit> hits;
    std::set<int64_t> seen;

    std::string mq = build_fts_query(qtext);
    if (!mq.empty()) {
        auto run_fts = [&](const std::string& expr) {
            return db.query_params(
                "SELECT p.id,p.name,p.path,p.kind,p.purpose,bm25(project_fts) AS s "
                "FROM project_fts JOIN project p ON p.id=project_fts.rowid "
                "WHERE project_fts MATCH ? AND p.status!='deleted' ORDER BY s LIMIT ?",
                {expr, std::to_string(limit)});
        };
        auto q = run_fts(mq);
        if (q.size() == 0 && mq.find(" AND ") != std::string::npos)
            q = run_fts(replace_all(mq, " AND ", " OR "));
        for (size_t i = 0; i < q.size(); ++i) {
            int64_t id = q.get_int(i, "id");
            if (seen.insert(id).second)
                hits.push_back({id, q.get(i, "name"), q.get(i, "path"),
                                q.get(i, "kind"), q.get(i, "purpose"), "fts"});
        }
    }
    if (hits.size() < (size_t)limit) {
        std::string like = "%" + sql_like_escape(qtext) + "%";
        auto q = db.query_params(
            "SELECT id,name,path,kind,purpose FROM project "
            "WHERE status!='deleted' AND (name LIKE ? ESCAPE '\\' OR path LIKE ? ESCAPE '\\' "
            "OR purpose LIKE ? ESCAPE '\\' OR gotchas LIKE ? ESCAPE '\\' "
            "OR id IN (SELECT project_id FROM project_alias WHERE alias LIKE ? ESCAPE '\\') "
            "OR id IN (SELECT project_id FROM keyword WHERE term LIKE ? ESCAPE '\\')) LIMIT ?",
            {like, like, like, like, like, like, std::to_string(limit)});
        for (size_t i = 0; i < q.size() && hits.size() < (size_t)limit; ++i) {
            int64_t id = q.get_int(i, "id");
            if (seen.insert(id).second)
                hits.push_back({id, q.get(i, "name"), q.get(i, "path"),
                                q.get(i, "kind"), q.get(i, "purpose"), "like"});
        }
    }
    Json j = Json::object();
    j["ok"] = true;
    j["query"] = qtext;
    Json arr = Json::array();
    for (auto& h : hits) {
        Json e = Json::object();
        e["id"] = h.id; e["name"] = h.name; e["path"] = h.path;
        e["kind"] = h.kind; e["purpose"] = h.purpose; e["via"] = h.via;
        arr.push(e);
    }
    j["count"] = (int64_t)hits.size();
    j["hits"] = arr;
    return j;
}

// proj_get {ref} —— 复用 get --json 的卡片结构
Json tool_proj_get(Db& db, const Json& a) {
    std::string ref = a["ref"].as_str();
    int64_t id = resolve_ref(db, ref);
    if (!id) {
        Json j = Json::object();
        j["ok"] = false;
        j["error"] = "project not found: " + ref;
        return j;
    }
    auto q = db.query_params("SELECT * FROM project WHERE id=?", {std::to_string(id)});
    if (!q.size()) {
        Json j = Json::object();
        j["ok"] = false;
        j["error"] = "not found";
        return j;
    }
    Json j = Json::object();
    j["ok"] = true;
    const auto& row = q.rows[0];
    for (size_t i = 0; i < q.cols.size() && i < row.size(); ++i) {
        if (row[i].is_null()) continue;
        std::string k = q.cols[i];
        if (k == "id" || k == "loc" || k == "file_count" || k == "has_git" || k == "verified" || k == "is_backup_of")
            j[k] = row[i].as_int();
        else if (k == "size_mb" || k == "confidence")
            j[k] = (double)std::atof(row[i].text().c_str());
        else
            j[k] = row[i].text();
    }
    auto tags = db.query_params(
        "SELECT t.name FROM project_tag pt JOIN tag t ON t.id=pt.tag_id WHERE pt.project_id=? ORDER BY t.name",
        {std::to_string(id)});
    Json ta = Json::array();
    for (auto& r : tags.rows) ta.push(r[0].text());
    j["tags"] = ta;

    auto aliases = db.query_params("SELECT alias FROM project_alias WHERE project_id=? ORDER BY alias",
                                   {std::to_string(id)});
    Json aa = Json::array();
    for (auto& r : aliases.rows) aa.push(r[0].text());
    j["aliases"] = aa;

    auto kws = db.query_params("SELECT term FROM keyword WHERE project_id=? ORDER BY weight DESC, term",
                               {std::to_string(id)});
    Json ka = Json::array();
    for (auto& r : kws.rows) ka.push(r[0].text());
    j["keywords"] = ka;

    auto ent = db.query_params("SELECT kind,label,command,target,evidence,source FROM entry_point "
                               "WHERE project_id=? ORDER BY kind,id", {std::to_string(id)});
    Json ea = Json::array();
    for (auto& r : ent.rows) {
        Json e = Json::object();
        e["kind"] = r[0].text(); e["label"] = r[1].text();
        e["command"] = r[2].text(); e["target"] = r[3].text();
        e["evidence"] = r[4].text(); e["source"] = r[5].text();
        ea.push(e);
    }
    j["entries"] = ea;

    auto mod = db.query_params(
        "SELECT rel_path, role, summary, coalesce(design_note,'') AS dn, loc "
        "FROM module WHERE project_id=? ORDER BY loc DESC", {std::to_string(id)});
    Json ma = Json::array();
    for (auto& r : mod.rows) {
        Json e = Json::object();
        e["rel_path"] = r[0].text(); e["role"] = r[1].text();
        e["summary"] = r[2].text(); e["design_note"] = r[3].text();
        e["loc"] = r[4].as_int();
        ma.push(e);
    }
    j["modules"] = ma;

    auto rel = db.query_params(
        "SELECT r.kind, p.name FROM project_relation r JOIN project p ON p.id=r.dst_id WHERE r.src_id=?"
        " UNION ALL SELECT r.kind, p.name FROM project_relation r JOIN project p ON p.id=r.src_id WHERE r.dst_id=?",
        {std::to_string(id), std::to_string(id)});
    Json ra = Json::array();
    for (auto& r : rel.rows) { Json e = Json::object(); e["kind"] = r[0].text(); e["project"] = r[1].text(); ra.push(e); }
    j["relations"] = ra;
    return j;
}

// ───────────────────────── 参数校验 ─────────────────────────
bool need_str(const Json& a, const char* key, std::string* out, std::string* err) {
    if (!a.has(key) || !a[key].is_str()) { *err = std::string("缺少或类型错误：") + key + "（应为 string）"; return false; }
    *out = a[key].as_str();
    if (trim(*out).empty()) { *err = std::string(key) + " 不能为空"; return false; }
    return true;
}
bool opt_int(const Json& a, const char* key, int64_t def, int64_t* out, std::string* err) {
    if (!a.has(key)) { *out = def; return true; }
    if (!a[key].is_num()) { *err = std::string("类型错误：") + key + "（应为 integer）"; return false; }
    *out = a[key].as_int(def);
    return true;
}

} // namespace

// ───────────────────────── 主循环 ─────────────────────────
int cmd_mcp(Ctx& c, const Args& a) {
    (void)a;
    log_info("mcp server on stdio (db=%s)", c.db_path.c_str());

    std::string line;
    while (std::getline(std::cin, line)) {
        if (trim(line).empty()) continue;
        std::string perr;
        auto pj = Json::parse(line, &perr);
        if (!pj) { log_err("bad json: %s", perr.c_str()); continue; }
        const Json& req = *pj;
        std::string method = req.has("method") ? req["method"].as_str() : "";
        Json id = req.has("id") ? req["id"] : Json();

        if (method == "initialize") {
            Json result = Json::object();
            result["protocolVersion"] = "2024-11-05";
            Json caps = Json::object();
            caps["tools"] = Json::object();
            result["capabilities"] = caps;
            Json info = Json::object();
            info["name"] = "projdb";
            info["version"] = "1.0.0";
            result["serverInfo"] = info;
            write_result(id, result);
        } else if (method == "notifications/initialized" || method == "initialized") {
            // 通知，无响应
        } else if (method == "ping") {
            write_result(id, Json::object());
        } else if (method == "tools/list") {
            Json tools = Json::array();
            auto mk = [&](const char* name, const char* desc, const char* schema_json) {
                Json t = Json::object();
                t["name"] = name;
                t["description"] = desc;
                auto sp = Json::parse(schema_json);
                t["inputSchema"] = sp ? *sp : Json::object();
                tools.push(t);
            };
            mk("vol_dir_stats",
               "统计卷快照中某目录子树的文件数与目录数。",
               R"({"type":"object","properties":{"path":{"type":"string","description":"绝对路径，如 <root>/game/FPSGame"}},"required":["path"],"additionalProperties":false})");
            mk("vol_find_files",
               "在卷快照的名字池里做子串检索（大小写不敏感），返回路径/frn/是否目录；扫到 limit 即停。",
               R"({"type":"object","properties":{"pattern":{"type":"string","description":"文件名子串，如 AGENTS.md"},"limit":{"type":"integer","default":200,"minimum":1,"maximum":10000,"description":"最多返回条数，默认 200"}},"required":["pattern"],"additionalProperties":false})");
            mk("vol_recent_changes",
               "时间旅行：列出最近 N 小时内卷内发生变化的路径（依赖快速 <snap>.delta 事件日志）。",
               R"({"type":"object","properties":{"hours":{"type":"integer","minimum":0,"description":"回看小时数"},"kinds":{"type":"array","items":{"type":"string","enum":["new","mod","del","rename"]},"description":"可选，变更类型过滤；缺省全部"}},"required":["hours"],"additionalProperties":false})");
            mk("proj_search",
               "按自然语言/关键词检索项目卡片（中文走 FTS + LIKE 兜底），返回 id/名字/类别/一句话定位/路径。",
               R"({"type":"object","properties":{"query":{"type":"string","description":"检索词，如「寻路」"},"limit":{"type":"integer","default":10,"minimum":1,"description":"最多返回条数，默认 10"}},"required":["query"],"additionalProperties":false})");
            mk("proj_get",
               "取一个项目的完整卡片：路径、用途、怎么跑、核心逻辑、坑、标签、关键词、入口、模块、关系。",
               R"({"type":"object","properties":{"ref":{"type":"string","description":"id / 名字 / 路径 / 别名"}},"required":["ref"],"additionalProperties":false})");

            Json result = Json::object();
            result["tools"] = tools;
            write_result(id, result);
        } else if (method == "tools/call") {
            std::string name = (req.has("params") && req["params"].has("name"))
                                   ? req["params"]["name"].as_str() : "";
            Json args = (req.has("params") && req["params"].has("arguments") && req["params"]["arguments"].is_obj())
                            ? req["params"]["arguments"] : Json::object();

            Json res;
            std::string err;
            if (name == "vol_dir_stats") {
                std::string path;
                if (!need_str(args, "path", &path, &err)) res = tool_error(err);
                else res = tool_content(tool_vol_dir_stats(args));
            } else if (name == "vol_find_files") {
                std::string pattern;
                if (!need_str(args, "pattern", &pattern, &err)) { res = tool_error(err); }
                else {
                    int64_t limit;
                    if (!opt_int(args, "limit", 200, &limit, &err)) res = tool_error(err);
                    else res = tool_content(tool_vol_find_files(args));
                }
            } else if (name == "vol_recent_changes") {
                if (!args.has("hours") || !args["hours"].is_num()) res = tool_error("缺少或类型错误：hours（应为 integer）");
                else res = tool_content(tool_vol_recent_changes(args));
            } else if (name == "proj_search") {
                std::string query;
                if (!need_str(args, "query", &query, &err)) { res = tool_error(err); }
                else {
                    int64_t limit;
                    if (!opt_int(args, "limit", 10, &limit, &err)) res = tool_error(err);
                    else res = tool_content(tool_proj_search(c.db, args));
                }
            } else if (name == "proj_get") {
                std::string ref;
                if (!need_str(args, "ref", &ref, &err)) res = tool_error(err);
                else res = tool_content(tool_proj_get(c.db, args));
            } else {
                write_error(id, -32602, "unknown tool: " + name);
                continue;
            }
            write_result(id, res);
        } else {
            write_error(id, -32601, "method not found: " + method);
        }
    }
    return 0;
}

} // namespace projdb
