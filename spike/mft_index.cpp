// mft_index.cpp —— 原型：一次 MFT 枚举 → 内存索引 → 任意子树聚合查询（Everything 的核心闭环）
//   验证目标：查询「某目录下有多少文件/总大小/最新修改」不再遍历磁盘，只查内存索引。
// 编译：g++ -std=c++20 -O2 mft_index.cpp -o mft_index.exe -lpsapi
// 用法：mft_index.exe F "<root>/game/FPSGame" "<root>" ...
#include <windows.h>
#include <winioctl.h>
#include <psapi.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <unordered_map>

struct Rec {
    unsigned long long frn, parent;
    unsigned long long size;
    long long mtime;          // FILETIME raw
    unsigned offset;          // into arena
    unsigned short namelen;   // bytes (UTF-16), already lowercased for ASCII
    unsigned char  attr;
};

static double now_s() {
    static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

static void lower_ascii_utf16(std::string& s) {   // 原地小写（仅 ASCII 字节）
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);   // 崩溃也别丢输出
    if (argc < 2) { std::printf("usage: mft_index.exe <X> [query-path ...]\n"); return 2; }
    std::wstring vol = L"\\\\.\\"; vol.push_back((wchar_t)argv[1][0]); vol.push_back(L':');
    HANDLE h = CreateFileW(vol.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("open err=%lu\n", GetLastError()); return 1; }

    USN_JOURNAL_DATA jd{};
    DWORD ret = 0;
    DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr);

    // ---- 1) 一次枚举 ----
    double t0 = now_s();
    std::vector<Rec> recs; recs.reserve(6000000);
    std::string arena; arena.reserve(320u << 20);
    const size_t BUF = 8u << 20;
    std::vector<BYTE> buf(BUF);
    MFT_ENUM_DATA med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = jd.NextUsn;
    for (;;) {
        DWORD got = 0;
        if (!DeviceIoControl(h, FSCTL_ENUM_USN_DATA, &med, sizeof(med), buf.data(), (DWORD)BUF, &got, nullptr))
            break;
        if (got < sizeof(USN)) break;
        const BYTE* p = buf.data() + sizeof(USN);
        const BYTE* end = buf.data() + got;
        while (p + sizeof(USN_RECORD) <= end) {
            const auto* r = reinterpret_cast<const USN_RECORD*>(p);
            if (!r->RecordLength) break;
            if (r->MajorVersion == 2) {
                Rec x{};
                x.frn = r->FileReferenceNumber;
                x.parent = r->ParentFileReferenceNumber;
                x.mtime = (long long)r->TimeStamp.QuadPart;
                x.attr = (unsigned char)(r->FileAttributes & 0xFF);
                x.size = 0;
                x.offset = (unsigned)arena.size();
                x.namelen = (unsigned short)r->FileNameLength;
                // 名字入池时就做 ASCII 小写：查询侧只折一次，排序/二分才便宜
                const size_t at = arena.size();
                arena.append((const char*)(p + r->FileNameOffset), r->FileNameLength);
                for (size_t k = at; k < arena.size(); ++k)
                    if (arena[k] >= 'A' && arena[k] <= 'Z') arena[k] = (char)(arena[k] + 32);
                recs.push_back(x);
            }
            p += r->RecordLength;
        }
        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
        if (recs.size() / 1000000 != (size_t)(recs.size() - 0) / 1000000) {}
        static size_t last_mark = 0;
        if (recs.size() - last_mark >= 1000000) {
            last_mark = recs.size();
            std::printf("[enum] %zu records, %.0fMB arena, %.0fs\n", recs.size(), arena.size()/1048576.0, now_s()-t0);
        }
    }
    double t_enum = now_s() - t0;

    // ---- 2) 建索引：按 parent 排序 + 每个 parent 内按文件名二分 ----
    double t1 = now_s();
    std::vector<unsigned> order(recs.size());
    for (unsigned i = 0; i < order.size(); ++i) order[i] = i;
    auto name_of = [&](unsigned i) { return std::string(arena.data() + recs[i].offset, recs[i].namelen); };
    std::sort(order.begin(), order.end(), [&](unsigned a, unsigned b) {
        if (recs[a].parent != recs[b].parent) return recs[a].parent < recs[b].parent;
        return name_of(a) < name_of(b);
    });
    // parent -> [lo,hi)
    std::vector<std::pair<unsigned long long, unsigned>> pidx;   // (parent, start), 末尾补哨兵
    for (unsigned k = 0; k < order.size(); ++k) {
        if (k == 0 || recs[order[k]].parent != recs[order[k - 1]].parent)
            pidx.emplace_back(recs[order[k]].parent, k);
    }
    pidx.emplace_back(~0ull, (unsigned)order.size());
    auto range_of = [&](unsigned long long parent) -> std::pair<unsigned, unsigned> {
        auto it = std::lower_bound(pidx.begin(), pidx.end(), std::make_pair(parent, 0u));
        if (it == pidx.end() || it->first != parent) return {0, 0};
        unsigned lo = it->second;
        unsigned hi = (it + 1)->second;
        return {lo, hi};
    };
    // 名字在池里是 UTF-16LE 字节；查询键是 UTF-8，必须转成 UTF-16 再比（否则每个名字都会比键"小"）
    auto u8_to_utf16 = [](const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
        std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
        if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
        for (auto& c : w) if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        return std::string(reinterpret_cast<const char*>(w.data()), w.size() * 2);
    };
    auto find_child = [&](unsigned long long parent, std::string key_u8) -> unsigned long long {
        std::string key = u8_to_utf16(key_u8);
        auto [lo, hi] = range_of(parent);
        auto it = std::lower_bound(order.begin() + lo, order.begin() + hi, key,
                                   [&](unsigned idx, const std::string& k) { return name_of(idx) < k; });
        if (it == order.begin() + hi) return 0;
        if (name_of(*it) != key) return 0;
        return recs[*it].frn;
    };
    // ENUM 是否真的带时间戳？实测统计一下（Everything 的 mtime 是从 raw $MFT 拿的）
    size_t mtime_nonzero = 0;
    for (const auto& r : recs) if (r.mtime != 0) ++mtime_nonzero;
    std::printf("[stat] records=%zu 其中 TimeStamp!=0 的有 %zu 条（%.1f%%）\n",
                recs.size(), mtime_nonzero, 100.0 * (double)mtime_nonzero / (double)recs.size());

    std::vector<unsigned long long> sorted_frn;
    sorted_frn.reserve(recs.size());
    for (const auto& r : recs) sorted_frn.push_back(r.frn);
    std::sort(sorted_frn.begin(), sorted_frn.end());
    double t_build = now_s() - t1;

    PROCESS_MEMORY_COUNTERS pmc{};
    GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
    std::printf("[index] records=%zu arena=%.0fMB enum=%.1fs build=%.1fs mem=%.0fMB\n",
                recs.size(), arena.size() / 1048576.0, t_enum, t_build,
                (double)pmc.WorkingSetSize / 1048576.0);

    // ---- 3) 查询：路径 → FRN（逐级二分）→ BFS 子树聚合 ----
    for (int qi = 2; qi < argc; ++qi) {
        std::string path = argv[qi];
        for (auto& c : path) if (c == '\\') c = '/';
        // NTFS 根目录的**文件号**是 5，但 FRN 高 16 位是序列号（本机 0x0005...0005），
        // 所以要从索引里找"低 48 位 == 5"的那条拿真实 FRN
        // 根目录的 FRN 不好猜（序列号在高 16 位）：取"父目录不在索引里"的那个 parent，
        // 它必然是没有记录可枚举的卷根。
        unsigned long long cur = 0;
        {
            std::unordered_map<unsigned long long, unsigned> missing;
            for (const auto& r : recs)
                if (!std::binary_search(sorted_frn.begin(), sorted_frn.end(), r.parent))
                    ++missing[r.parent];
            unsigned best = 0;
            for (auto& [k, v] : missing) if (v > best) { best = v; cur = k; }
        }
        if (!cur) { std::printf("[query] 找不到根目录 FRN\n"); continue; }
        if (qi == 2) {   // 只在第一个查询上打诊断
            auto [dlo, dhi] = range_of(cur);
            std::printf("[diag] root_frn=0x%llx children=%u  前 8 个:", cur, dhi - dlo);
            for (unsigned k = dlo; k < dhi && k < dlo + 8; ++k) {
                const Rec& r = recs[order[k]];
                std::string nm((const char*)(arena.data() + r.offset), r.namelen);
                std::string u8; for (size_t i = 0; i + 1 < nm.size(); i += 2) u8.push_back(nm[i]);
                std::printf(" [%s]", u8.c_str());
            }
            std::printf("\n");
            int low48 = 0;
            for (const auto& r : recs) if ((r.frn & 0xFFFFFFFFull) == 5ull) { ++low48; if (low48 <= 2) std::printf("[diag] FRN 低32位=5 的候选: 0x%llx\n", r.frn); }
            std::printf("[diag] 低32位=5 的记录数=%d\n", low48);
        }
        std::vector<std::string> parts;
        size_t p = 0;
        while (p < path.size()) {
            size_t q = path.find('/', p);
            if (q == std::string::npos) q = path.size();
            if (q > p) parts.push_back(path.substr(p, q - p));
            p = q + 1;
        }
        if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') parts.erase(parts.begin());

        double q0 = now_s();
        bool ok = true;
        for (auto& seg : parts) {
            unsigned long long nxt = find_child(cur, seg);
            if (qi == 2) std::printf("[diag]   seg '%s' -> 0x%llx\n", seg.c_str(), nxt);
            if (!nxt) { ok = false; break; }
            cur = nxt;
        }
        unsigned long long files = 0, dirs = 0, bytes = 0;
        long long newest = 0;
        if (ok) {
            std::vector<unsigned long long> stack{cur};
            while (!stack.empty()) {
                unsigned long long d = stack.back(); stack.pop_back();
                auto [lo, hi] = range_of(d);
                for (unsigned k = lo; k < hi; ++k) {
                    const Rec& r = recs[order[k]];
                    if (r.attr & 0x10) { ++dirs; stack.push_back(r.frn); }
                    else { ++files; bytes += r.size; if (r.mtime > newest) newest = r.mtime; }
                }
            }
        }
        double q1 = now_s();
        // 注意：USN_RECORD 不含文件大小（要 raw $MFT 解析 $DATA 才有），这里只给计数与最新时间
        char ts[32] = "-";
        if (newest) {
            FILETIME ft{(DWORD)newest, (DWORD)(newest >> 32)};
            SYSTEMTIME st{}; FileTimeToSystemTime(&ft, &st);
            std::snprintf(ts, sizeof ts, "%04d-%02d-%02dT%02d:%02d:%02d",
                          st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        }
        std::printf("[query] %-42s ok=%d files=%llu dirs=%llu newest=%s  %5.1f ms\n",
                    path.c_str(), (int)ok, files, dirs, ts, (q1 - q0) * 1000.0);
    }
    CloseHandle(h);
    return 0;
}
