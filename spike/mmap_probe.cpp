// mmap_probe.cpp —— 验证「mmap + 让操作系统回收页面」能不能让常驻内存接近 0
//   1) 把一个 700MB 文件整体映射，随机读 2000 页 -> 工作集涨上去
//   2) OfferVirtualMemory（Win8+）/ EmptyWorkingSet 让页面回到 standby（可回收）
//   3) 再读同一批页 -> 从 standby 回来，计每次读取耗时
// 编译：g++ -std=c++20 -O2 mmap_probe.cpp -o mmap_probe.exe -lpsapi
// 用法：mmap_probe.exe <big-file>
#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <cstdint>
#include <random>
#include <vector>
#include <chrono>

typedef BOOL (WINAPI *PFN_Offer)(PVOID, SIZE_T, int);
typedef BOOL (WINAPI *PFN_Reclaim)(PVOID, SIZE_T);

static double now_ms() {
    static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return 1000.0 * (double)t.QuadPart / (double)f.QuadPart;
}
static void rss(const char* tag) {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    std::printf("%-22s WorkingSet=%6.1f MB  PrivateCommit=%6.1f MB\n", tag,
                (double)pmc.WorkingSetSize / 1048576.0, (double)pmc.PrivateUsage / 1048576.0);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { std::printf("usage: mmap_probe.exe <file>\n"); return 2; }
    HANDLE h = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("open err=%lu\n", GetLastError()); return 1; }
    LARGE_INTEGER sz{}; GetFileSizeEx(h, &sz);
    HANDLE map = CreateFileMappingA(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!map) { std::printf("map err=%lu\n", GetLastError()); return 1; }
    const size_t len = (size_t)sz.QuadPart;
    BYTE* view = (BYTE*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (!view) { std::printf("view err=%lu\n", GetLastError()); return 1; }
    std::printf("[file] %s  %.0f MB\n", argv[1], (double)len / 1048576.0);

    const size_t PAGE = 4096;
    const size_t pages = len / PAGE;
    std::mt19937 rng(20261202);
    std::vector<size_t> pick;
    for (int i = 0; i < 2000; ++i) pick.push_back((size_t)(rng() % pages));

    rss("启动后");
    volatile unsigned long long sink = 0;
    double t0 = now_ms();
    for (size_t p : pick) sink += view[p * PAGE];
    double dt1 = now_ms() - t0;
    std::printf("[read] 冷读 2000 页: %.1f ms (%.3f ms/页)\n", dt1, dt1 / 2000.0);
    rss("随机读后");

    // 让内核把这些页面挪回 standby：进程 RSS 立刻掉下去，数据还在系统缓存里
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    auto offer = (PFN_Offer)GetProcAddress(k32, "OfferVirtualMemory");
    auto reclaim = (PFN_Reclaim)GetProcAddress(k32, "ReclaimVirtualMemory");
    double tTrim = now_ms();
    int offer_ok = 0, offer_fail = 0;
    if (offer) {
        // 只给"最近读过的那些页"发 offer；整段 offer 更简单，粒度按 region 也行
        for (size_t i = 0; i < pick.size(); i += 64) {
            size_t startp = pick[i];
            size_t endp = (i + 64 < pick.size()) ? pick[i + 63] : startp;
            if (endp <= startp) endp = startp + 1;
            if (offer(view + startp * PAGE, (endp - startp + 1) * PAGE, /*VmOfferPriorityBelowNormal*/ 1))
                ++offer_ok; else ++offer_fail;
        }
    }
    std::printf("[offer] ok=%d fail=%d (最后一错=%lu)\n", offer_ok, offer_fail, GetLastError());
    // EmptyWorkingSet 是"硬"的：直接把本进程工作集清空（页回到 standby/后备存储）
    BOOL ew = EmptyWorkingSet(GetCurrentProcess());
    std::printf("[empty] EmptyWorkingSet=%d\n", (int)ew);
    std::printf("[trim] OfferVirtualMemory=%s EmptyWorkingSet 兜底  %.2f ms\n",
                offer ? "ok" : "缺失->", now_ms() - tTrim);
    rss("trim 之后");

    t0 = now_ms();
    for (size_t p : pick) sink += view[p * PAGE];
    double dt2 = now_ms() - t0;
    std::printf("[read] trim 后再读同一批: %.1f ms (%.3f ms/页)  (sink=%llu)\n",
                dt2, dt2 / 2000.0, (unsigned long long)sink);
    rss("再读之后");

    if (reclaim) {
        // 演示：把 offer 过的区间收回（不回收数据，只是取消"建议丢弃"标记）
        for (size_t i = 0; i < pick.size(); i += 64) {
            size_t startp = pick[i];
            size_t endp = (i + 64 < pick.size()) ? pick[i + 63] : startp;
            if (endp <= startp) endp = startp + 1;
            ReclaimVirtualMemory(view + startp * PAGE, (endp - startp + 1) * PAGE);
        }
    }
    rss("结束");

    UnmapViewOfFile(view); CloseHandle(map); CloseHandle(h);
    return 0;
}
