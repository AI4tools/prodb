// vol_cmd.cpp —— `projdb vol <build|info|query>` 子命令
#include "volindex.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <string>

namespace projdb {

static void usage() {
    std::printf(
        "usage:\n"
        "  projdb vol build <X:> [--out <snap>]      枚举整卷 MFT，写快照（约 30s~5min）\n"
        "  projdb vol info <snap> [X:]               快照摘要 + RSS（给卷则报告 USN 落后量）\n"
        "  projdb vol verify <snap> [--sample 0.1] [--max 200]  影子抽检：随机目录用实际遍历核对\n"
        "  projdb vol query <snap> <path> [--json] [--rss] [--repeat N] [--prefetch]\n");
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
        bool verbose = false;
        for (int k = 2; k < argc; ++k) if (std::strcmp(argv[k], "--verbose") == 0) verbose = true;
        return vol_build(volume, out, verbose);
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
        const double rss0 = vol_rss_mb();
        if (int rc = vol_query(argv[2], argv[3], &c, do_prefetch, &pf)) return rc;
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
            std::printf("{\"ok\":true,\"found\":%s,\"files\":%llu,\"dirs\":%llu,\"path\":\"%s\"}\n",
                        c.found ? "true" : "false",
                        (unsigned long long)c.files, (unsigned long long)c.dirs, argv[3]);
        else if (!c.found)
            std::printf("%s  <not found in snapshot>\n", argv[3]);
        else
            std::printf("%-50s files=%-10llu dirs=%llu\n", argv[3],
                        (unsigned long long)c.files, (unsigned long long)c.dirs);
        return 0;
    }
    usage();
    return 2;
}

} // namespace projdb
