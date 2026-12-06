// vol_cmd.cpp —— `projdb vol <build|info|query>` 子命令
#include "volindex.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <ctime>
#include <chrono>
#include <filesystem>
#include <string>

namespace projdb {

// `vol ls --files` 的入口。volindex.hpp 不允许改（本轮只允许动 3 个 .cpp），
// 所以在这里就地声明；实现见 vol_store.cpp（非 Windows 平台是"不支持"的桩）。
int vol_ls_files(const std::string& snap_path, const std::string& path,
                 int limit, bool json, int repeat, bool with_size = false);

// `vol query --json` 的 bytes 扩展入口（VolCounts 在 volindex.hpp 里不能加字段）
int vol_query_bytes(const std::string& snap_path, const std::string& path,
                    VolCounts* out, uint64_t* bytes, bool* bytes_ok);

// `vol changed` 的声明已移入 volindex.hpp（`p refresh` 要在别的 TU 里调用它）。

static void usage() {
    std::printf(
        "usage:\n"
        "  projdb vol build <X:> [--out <snap>]      枚举整卷 MFT，写快照（约 30s~5min）\n"
        "  projdb vol info <snap> [X:]               快照摘要 + RSS（给卷则报告 USN 落后量）\n"
        "  projdb vol verify <snap> [--sample 0.1] [--max 200]  影子抽检：随机目录用实际遍历核对\n"
        "  projdb vol sync <snap> [X:] [--dry]     读 USN 增量，写 <snap>.delta（查询自动叠加）\n"
        "  projdb vol ls <snap> <path> [-n N] [--size]  列直接子项（快照 + delta 合并；--size 用快照里的 size）\n"
        "  projdb vol ls <snap> <path> --files [--limit N] [--json] [--repeat N] [--size]\n"
        "                                          递归列出子树下**全部文件**：frn<TAB>相对路径（--size 换成 size<TAB>path）\n"
        "  projdb vol query <snap> <path> [--json] [--rss] [--repeat N] [--prefetch]\n"
        "  projdb vol changed <snap> [--hours N|--since-min N|--since U] [--kinds new,mod,del,rename] [--json] [--limit N]\n"
        "                                          时间旅行：列出窗口内变化过的路径（v5 事件日志可报纯内容修改）\n");
}

// 返回值：0 成功；1 运行失败；2 用法错误
int cmd_vol(int argc, char** argv) {
    if (argc < 2) { usage(); return 2; }
    const std::string sub = argv[1];

    auto arg = [&](int i, const char* name, std::string* out) -> bool {
        for (int k = 2; k + 1 < argc; ++k)
            if (std::strcmp(argv[k], name) == 0) { *out = argv[k + 1]; return true; }
        (void)i;
        return false;
    };

    if (sub == "build") {
        if (argc < 3) { usage(); return 2; }
        std::string volume = argv[2];
        std::string out;
        if (!arg(3, "--out", &out)) {
            std::filesystem::create_directories("data/volindex");
            out = "data/volindex/" + volume.substr(0, 1) + ".snap";
        } else {
            auto parent = std::filesystem::path(out).parent_path();
            if (!parent.empty()) std::filesystem::create_directories(parent);
        }
        bool verbose = false, fast = false;
        for (int k = 2; k < argc; ++k) {
            if (std::strcmp(argv[k], "--verbose") == 0) verbose = true;
            if (std::strcmp(argv[k], "--fast") == 0) fast = true;
        }
        return vol_build(volume, out, verbose, fast);
    }
    if (sub == "info") {
        if (argc < 3) { usage(); return 2; }
        int rc = vol_info(argv[2]);
        for (int k = 3; k < argc; ++k) {
            std::string a = argv[k];
            if (a.size() >= 2 && a[1] == ':') vol_lag(argv[2], a);   // vol info <snap> F:
        }
        return rc;
    }
    if (sub == "ls") {
        if (argc < 4) { usage(); return 2; }
        int lim = 0, repeat = 1;
        bool files = false, json = false, with_size = false;
        for (int k = 4; k < argc; ++k) {
            if ((!std::strcmp(argv[k], "-n") || !std::strcmp(argv[k], "--limit")) && k + 1 < argc)
                lim = std::atoi(argv[++k]);
            else if (!std::strcmp(argv[k], "--repeat") && k + 1 < argc) repeat = std::atoi(argv[++k]);
            else if (!std::strcmp(argv[k], "--files")) files = true;
            else if (!std::strcmp(argv[k], "--json")) json = true;
            else if (!std::strcmp(argv[k], "--size")) with_size = true;
        }
        if (files) return vol_ls_files(argv[2], argv[3], lim, json, repeat, with_size);
        return vol_ls(argv[2], argv[3], lim, with_size);
    }
    if (sub == "subtree") {
        if (argc < 4) { usage(); return 2; }
        bool check = false;
        for (int k = 4; k < argc; ++k)
            if (!std::strcmp(argv[k], "--check")) check = true;
        return vol_subtree(argv[2], argv[3], check);
    }
    if (sub == "sync") {
        if (argc < 3) { usage(); return 2; }
        std::string vol; bool dry = false;
        for (int k = 3; k < argc; ++k) {
            if (!std::strcmp(argv[k], "--dry")) dry = true;
            else if (!std::strcmp(argv[k], "--volume") && k + 1 < argc) vol = argv[++k];
            else if (argv[k][0] != '-' && std::strlen(argv[k]) >= 2 && argv[k][1] == ':') vol = argv[k];
        }
        return vol_sync(argv[2], vol, dry);
    }
    if (sub == "verify") {
        if (argc < 3) { usage(); return 2; }
        double pct = 0.1;
        int maxn = 200;
        std::string vol;
        for (int k = 3; k < argc; ++k) {
            if (!std::strcmp(argv[k], "--sample") && k + 1 < argc) pct = std::atof(argv[++k]);
            if (!std::strcmp(argv[k], "--max") && k + 1 < argc) maxn = std::atoi(argv[++k]);
            if (!std::strcmp(argv[k], "--volume") && k + 1 < argc) vol = argv[++k];
        }
        return vol_verify(argv[2], vol, pct, maxn);
    }
    if (sub == "lag") {
        if (argc < 4) { usage(); return 2; }
        return vol_lag(argv[2], argv[3]);
    }
    if (sub == "query") {
        if (argc < 4) { usage(); return 2; }
        bool json = false, want_rss = false, do_prefetch = false;
        int repeat = 1;
        for (int k = 4; k < argc; ++k) {
            if (std::strcmp(argv[k], "--json") == 0) json = true;
            if (std::strcmp(argv[k], "--rss") == 0) want_rss = true;
            if (std::strcmp(argv[k], "--prefetch") == 0) do_prefetch = true;
            if (std::strcmp(argv[k], "--repeat") == 0 && k + 1 < argc) repeat = std::atoi(argv[++k]);
        }
        VolCounts c;
        double pf = 0;
        uint64_t bytes = 0;
        bool bytes_ok = false;
        const double rss0 = vol_rss_mb();
        int rc;
        if (json) rc = vol_query_bytes(argv[2], argv[3], &c, &bytes, &bytes_ok);
        else      rc = vol_query(argv[2], argv[3], &c, do_prefetch, &pf);
        if (rc) return rc;
        const double rss1 = vol_rss_mb();
        if (do_prefetch) std::printf("prefetch=%.1f ms（T0 顺序预热）\n", pf);
        if (repeat > 1) {
            auto t0 = std::chrono::steady_clock::now();
            VolCounts tmp;
            for (int i = 1; i < repeat; ++i) vol_query(argv[2], argv[3], &tmp);
            auto t1 = std::chrono::steady_clock::now();
            double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
            std::printf("repeat=%d  平均 %.3f ms/次（同进程，热）\n", repeat, ms / (repeat - 1));
        }
        if (want_rss) std::printf("rss=%.1f MB  (查询触页 +%.0f KB)\n", rss1, (rss1 - rss0) * 1024.0);
        if (json)
            std::printf("{\"ok\":true,\"found\":%s,\"files\":%llu,\"dirs\":%llu,\"bytes\":%llu,"
                        "\"bytes_ok\":%s,\"path\":\"%s\"}\n",
                        c.found ? "true" : "false",
                        (unsigned long long)c.files, (unsigned long long)c.dirs,
                        (unsigned long long)bytes, bytes_ok ? "true" : "false", argv[3]);
        else if (!c.found)
            std::printf("%s  <not found in snapshot>\n", argv[3]);
        else
            std::printf("%-50s files=%-10llu dirs=%llu\n", argv[3],
                        (unsigned long long)c.files, (unsigned long long)c.dirs);
        return 0;
    }
    if (sub == "changed") {
        if (argc < 3) { usage(); return 2; }
        long long hours = -1, mins = -1, since = -1;
        unsigned mask = 15;                                  // new|mod|del|rename 全开
        bool json = false, bad = false, have_win = false;
        int limit = 0;
        auto parse_ll = [](const char* s, long long* v) -> bool {
            if (!s || !*s) return false;
            char* end = nullptr;
            long long x = std::strtoll(s, &end, 10);
            if (end == s || *end != '\0') return false;
            *v = x; return true;
        };
        for (int k = 3; k < argc; ++k) {
            std::string a = argv[k];
            if (a == "--hours" && k + 1 < argc) {
                if (!parse_ll(argv[++k], &hours) || hours < 0) bad = true; else have_win = true;
            } else if (a == "--since-min" && k + 1 < argc) {
                if (!parse_ll(argv[++k], &mins) || mins < 0) bad = true; else have_win = true;
            } else if (a == "--since" && k + 1 < argc) {
                if (!parse_ll(argv[++k], &since) || since < 0) bad = true; else have_win = true;
            } else if (a == "--kinds" && k + 1 < argc) {
                std::string v = argv[++k]; unsigned m = 0; bool okk = true;
                size_t p0 = 0;
                while (p0 <= v.size()) {
                    size_t p1 = v.find(',', p0);
                    if (p1 == std::string::npos) p1 = v.size();
                    std::string tok = v.substr(p0, p1 - p0);
                    if (tok == "new") m |= 1;
                    else if (tok == "mod") m |= 2;
                    else if (tok == "del") m |= 4;
                    else if (tok == "rename" || tok == "move") m |= 8;
                    else if (!tok.empty()) okk = false;
                    if (p1 == v.size()) break;
                    p0 = p1 + 1;
                }
                if (!okk || !m) bad = true; else mask = m;
            } else if (a == "--json") {
                json = true;
            } else if (a == "--limit" && k + 1 < argc) {
                limit = std::atoi(argv[++k]);
            } else {
                bad = true;
            }
        }
        if (bad) {
            std::printf("[changed] 参数非法：vol changed <snap> "
                        "[--hours N | --since-min N | --since <unix>] "
                        "[--kinds new,mod,del,rename] [--json] [--limit N]\n");
            return 2;
        }
        const int64_t now = (int64_t)std::time(nullptr);
        int64_t start;
        if (since >= 0)      start = (int64_t)since;
        else if (hours >= 0) start = now - (int64_t)hours * 3600;
        else if (mins >= 0)  start = now - (int64_t)mins * 60;
        else {
            start = now - 86400;
            if (!json) std::printf("[changed] 未指定窗口，默认最近 24 小时"
                                   "（可加 --hours/--since-min/--since）\n");
        }
        if (start > now) start = now;
        if (have_win && start == now)
            std::fprintf(stderr, "[changed] 窗口长度为 0，结果为空\n");
        return vol_changed(argv[2], start, now, mask, json, limit);
    }
    usage();
    return 2;
}

} // namespace projdb
