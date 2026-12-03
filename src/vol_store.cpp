// vol_store.cpp —— 快照载入（mmap，不预读）与查询
#include "volindex.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string_view>
#include <cctype>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <psapi.h>
#endif

namespace projdb {
namespace fs = std::filesystem;
namespace {

#ifdef _WIN32

struct Mapped {
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE map  = nullptr;
    const uint8_t* base = nullptr;
    size_t size = 0;
    bool open(const std::string& path) {
        file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz{}; GetFileSizeEx(file, &sz);
        size = (size_t)sz.QuadPart;
        map = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map) return false;
        base = (const uint8_t*)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
        return base != nullptr;
    }
    ~Mapped() {
        if (base) UnmapViewOfFile(base);
        if (map) CloseHandle(map);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
};

std::string fold(const std::string& s) {
    std::string o = s;
    for (auto& c : o) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return o;
}

uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

uint64_t read_varint(const uint8_t*& p) {
    uint64_t v = 0; int shift = 0;
    while (true) {
        uint8_t b = *p++;
        v |= (uint64_t)(b & 0x7F) << shift;
        if (!(b & 0x80)) break;
        shift += 7;
        if (shift > 63) break;
    }
    return v;
}

// 预读指定区间：Win8+ 的 PrefetchVirtualMemory（MinGW 头文件常缺，动态解析）
void prefetch_range(const void* addr, size_t len, double* ms) {
#ifdef _WIN32
    struct Entry { void* p; size_t len; };
    static auto fn = (BOOL (WINAPI*)(HANDLE, ULONG_PTR, Entry*, ULONG))
        GetProcAddress(GetModuleHandleA("kernel32.dll"), "PrefetchVirtualMemory");
    if (!fn) { if (ms) *ms = -1; return; }
    Entry e{const_cast<void*>(addr), len};
    LARGE_INTEGER f{}, a{}, b{};
    QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    fn(GetCurrentProcess(), 1, &e, 0);
    QueryPerformanceCounter(&b);
    if (ms) *ms = 1000.0 * (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
#else
    (void)addr; (void)len; if (ms) *ms = -1;
#endif
}

struct Snapshot {
    Mapped m;
    const VolHeader* hd = nullptr;

    double prefetch_ms = 0;
    bool open(const std::string& path, bool do_prefetch = false) {
        if (!m.open(path)) return false;
        if (m.size < sizeof(VolHeader)) return false;
        hd = (const VolHeader*)m.base;
        if (std::memcmp(hd->magic, "PVIDX001", 8) != 0) return false;
        if (hd->version != 1) return false;
        if (do_prefetch) {
            // 只预热 T0：header 一页 + dir_stat 与块索引整段（约 1.7 MB）
            prefetch_range(m.base, 4096, nullptr);
            const size_t t0_off = (size_t)hd->off_dirstat;
            if (t0_off < m.size)
                prefetch_range(m.base + t0_off, m.size - t0_off, &prefetch_ms);
        }
        return true;
    }
    // dir tree 条目
    const uint8_t* dtree() const { return m.base + hd->off_dirtree; }
    // dir tree 条目排序键 = (parent, fold(name))，可以直接按复合键二分
    void ent_key(size_t i, uint64_t* par, std::string* nm) const {
        const uint8_t* e = dtree() + i * 24;
        *par = rd64(e);
        uint32_t off = rd32(e + 8);
        uint16_t len = rd16(e + 12);
        *nm = fold(std::string((const char*)m.base + hd->off_names + off, len));
    }
    // 找父目录 parent 下名叫 name_folded 的子目录，返回 frn（0 = 没有）
    uint64_t child_dir(uint64_t parent, const std::string& name_folded) const {
        size_t lo = 0, hi = (size_t)hd->n_dirs;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            uint64_t p; std::string nm;
            ent_key(mid, &p, &nm);
            bool less = (p < parent) || (p == parent && nm < name_folded);
            if (less) lo = mid + 1; else hi = mid;
        }
        if (lo >= (size_t)hd->n_dirs) return 0;
        uint64_t p; std::string nm;
        ent_key(lo, &p, &nm);
        if (p != parent || nm != name_folded) return 0;
        return rd64(dtree() + lo * 24 + 16);
    }
    // 在 dir_stat 块里查 frn
    bool dir_counts(uint64_t frn, uint64_t* files, uint64_t* dirs) const {
        const size_t n = hd->n_blocks;
        if (!n) return false;
        size_t lo = 0, hi = n - 1;               // 找最后一个 first_frn <= frn 的块
        while (lo < hi) {
            size_t mid = (lo + hi + 1) / 2;
            if (rd64(m.base + hd->off_blockidx + mid * 16) <= frn) lo = mid; else hi = mid - 1;
        }
        const uint8_t* e = m.base + hd->off_blockidx + lo * 16;
        uint64_t first = rd64(e);
        uint32_t off = rd32(e + 8), cnt = rd32(e + 12);
        if (first > frn) return false;
        const uint8_t* p = m.base + hd->off_dirstat + off;
        uint64_t cur = first;
        for (uint32_t k = 0; k < cnt; ++k) {
            uint64_t delta = read_varint(p);
            if (k > 0) cur += delta;
            uint64_t f = read_varint(p);
            uint64_t d = read_varint(p);
            if (cur == frn) { *files = f; *dirs = d; return true; }
            if (cur > frn) break;
        }
        return false;
    }
};

#endif // _WIN32

} // namespace

#ifdef _WIN32

int vol_query(const std::string& snap_path, const std::string& path, VolCounts* out,
              bool do_prefetch, double* prefetch_ms) {
    Snapshot s;
    if (!s.open(snap_path, do_prefetch)) { std::printf("[vol] 快照无效：%s\n", snap_path.c_str()); return 1; }
    if (prefetch_ms) *prefetch_ms = s.prefetch_ms;
    std::string p = path;
    for (auto& c : p) if (c == '\\') c = '/';
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        if (j > i) parts.push_back(p.substr(i, j - i));
        i = j + 1;
    }
    if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') parts.erase(parts.begin());

    uint64_t cur = s.hd->root_frn;
    for (auto& seg : parts) {
        uint64_t nxt = s.child_dir(cur, fold(seg));
        if (!nxt) { out->found = false; return 0; }
        cur = nxt;
    }
    uint64_t f = 0, d = 0;
    if (s.dir_counts(cur, &f, &d)) { out->files = f; out->dirs = d; out->found = true; }
    return 0;
}

// 记录按 frn 的排序索引（ENUM 的返回顺序**不保证**按 frn 升序，实测确实不是）
struct FrnIndex {
    std::vector<uint32_t> order;                     // 按 frn 升序的记录下标
    void build(const Snapshot& s) {
        const size_t n = (size_t)s.hd->n_records;
        order.resize(n);
        for (size_t i = 0; i < n; ++i) order[i] = (uint32_t)i;
        const uint8_t* frn = s.m.base + s.hd->off_records;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return rd64(frn + (size_t)a * 8) < rd64(frn + (size_t)b * 8);
        });
    }
    bool find(const Snapshot& s, uint64_t target, uint32_t* idx) const {
        const uint8_t* frn = s.m.base + s.hd->off_records;
        size_t lo = 0, hi = order.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            uint64_t v = rd64(frn + (size_t)order[mid] * 8);
            if (v < target) lo = mid + 1; else hi = mid;
        }
        if (lo >= order.size()) return false;
        if (rd64(frn + (size_t)order[lo] * 8) != target) return false;
        *idx = order[lo];
        return true;
    }
};

// 由 frn 拼出完整路径（"<卷>:/dir/file"），失败返回空
std::string path_of(const Snapshot& s, const FrnIndex& ix, uint64_t frn) {
    const uint8_t* rec = s.m.base + s.hd->off_records;
    const uint8_t* attr = rec + s.hd->n_records * 16;
    const uint8_t* noff = attr + s.hd->n_records * 1 + s.hd->n_records * 4;   // 跳过 mtime
    const uint8_t* nlen = noff + s.hd->n_records * 4;
    std::vector<std::string> parts;
    uint64_t cur = frn;
    for (int depth = 0; depth < 64; ++depth) {
        uint32_t i = 0;
        if (!ix.find(s, cur, &i)) return {};
        uint32_t off = rd32(noff + (size_t)i * 4);
        uint16_t len = rd16(nlen + (size_t)i * 2);
        parts.emplace_back((const char*)s.m.base + s.hd->off_names + off, len);
        uint64_t parent = rd64(rec + (size_t)i * 8 + s.hd->n_records * 8);
        if (parent == s.hd->root_frn || parent == cur) break;
        cur = parent;
    }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) { out += *it; out += '/'; }
    if (!out.empty()) out.pop_back();
    return out;
}

double vol_rss_mb() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    return (double)pmc.WorkingSetSize / 1048576.0;
#else
    return 0.0;
#endif
}

int vol_info(const std::string& snap_path) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[vol] 快照无效：%s\n", snap_path.c_str()); return 1; }
    std::printf("snapshot   %s  (%.0f MB)\n", snap_path.c_str(), (double)s.m.size / 1048576.0);
    std::printf("records    %llu\n", (unsigned long long)s.hd->n_records);
    std::printf("dirs       %llu\n", (unsigned long long)s.hd->n_dirs);
    std::printf("root_frn   0x%llx\n", (unsigned long long)s.hd->root_frn);
    std::printf("journal    0x%llx  base_usn=%lld\n", (unsigned long long)s.hd->journal_id, (long long)s.hd->base_usn);
    int aligned = 0;
    for (uint32_t i = 0; i < s.hd->n_blocks; ++i) {
        uint32_t off = rd32(s.m.base + s.hd->off_blockidx + i * 16 + 8);
        if (off % 4096 == 0) ++aligned;
    }
    std::printf("dirstat    blocks=%u, 4KB 对齐 %d/%u, flags=0x%x\n",
                s.hd->n_blocks, aligned, s.hd->n_blocks, s.hd->flags);
    std::printf("blocks     off=%llu  dirstat_off=%llu\n",
                (unsigned long long)s.hd->off_blockidx, (unsigned long long)s.hd->off_dirstat);
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    std::printf("rss        %.1f MB (mmap 未预读)\n", (double)pmc.WorkingSetSize / 1048576.0);
#endif
    return 0;
}

// 影子抽检：随机抽若干目录，用文件系统实际遍历核对 dir_stat
std::wstring to_wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

int vol_verify(const std::string& snap_path, const std::string& volume, double sample_pct, int max_samples) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[vol] 快照无效\n"); return 1; }
    const size_t n_dirs = (size_t)s.hd->n_dirs;
    size_t want = (size_t)((double)n_dirs * sample_pct / 100.0);
    if (want < 1) want = 1;
    if (max_samples > 0 && want > (size_t)max_samples) want = (size_t)max_samples;

    std::string prefix;
    {
        std::string vol = volume;
        if (vol.empty()) {                       // 从 <X>.snap 推盘符
            std::string base = snap_path;
            size_t slash = base.find_last_of("/\\");
            if (slash != std::string::npos) base = base.substr(slash + 1);
            if (!base.empty() && std::isalpha((unsigned char)base[0])) vol = base.substr(0, 1);
        }
        if (!vol.empty()) {
            prefix = vol.substr(0, 1);
            prefix += ":/";
        }
    }
    FrnIndex ix;
    ix.build(s);                       // 5.87M 条 → u32 索引 23 MB，仅 verify 用
    std::mt19937 rng(20261203);
    std::uniform_int_distribution<size_t> pick(0, n_dirs ? n_dirs - 1 : 0);
    int checked = 0, mismatch = 0, skipped_reparse = 0, unreachable = 0;
    uint64_t sum_index = 0, sum_walk = 0;
    for (size_t k = 0; k < want; ++k) {
        size_t ent = pick(rng);
        uint64_t frn = rd64(s.dtree() + ent * 24 + 16);
        std::string p = prefix + path_of(s, ix, frn);
        if (p == prefix || p.empty()) continue;
        // 抽样时跳过"重解析点"目录：索引按设计不展开 symlink/junction，而遍历会进去。
        // 注意：快照里的 attr 只存了低 8 位（0x10/0x20），REPARSE_POINT(0x400) 被截断了，
        // 所以这里必须现场问文件系统。
        {
            int wn = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), (int)p.size(), nullptr, 0);
            std::wstring wp((size_t)(wn > 0 ? wn : 0), L'\0');
            if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, p.c_str(), (int)p.size(), wp.data(), wn);
            DWORD fa = wn > 0 ? GetFileAttributesW(wp.c_str()) : INVALID_FILE_ATTRIBUTES;
            if (fa != INVALID_FILE_ATTRIBUTES && (fa & FILE_ATTRIBUTE_REPARSE_POINT)) { ++skipped_reparse; continue; }
        }
        uint64_t idx_files = 0, idx_dirs = 0;
        if (!s.dir_counts(frn, &idx_files, &idx_dirs)) continue;

        // 实际遍历：不跟随重解析点、超长路径加 \\?\ 前缀、上限 50 万条防止卡死
        uint64_t walk_files = 0;
        size_t seen = 0;
        std::error_code ec;
        std::wstring wpath = to_wide(p);
        if (wpath.size() > 240) {                       // 长路径：\\?\ + 反斜杠
            std::wstring native = wpath;
            for (auto& c : native) if (c == L'/') c = L'\\';
            wpath = L"\\\\?\\" + native;
        }
        for (auto it = std::filesystem::recursive_directory_iterator(
                 std::filesystem::path(wpath), std::filesystem::directory_options::skip_permission_denied, ec);
             it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (++seen > 500000) break;
            DWORD fa = GetFileAttributesW(it->path().c_str());
            if (fa != INVALID_FILE_ATTRIBUTES && (fa & FILE_ATTRIBUTE_REPARSE_POINT)) {
                it.disable_recursion_pending();               // 不进入 junction/symlink
                continue;
            }
            if (it->is_regular_file(ec)) ++walk_files;
        }
        if (walk_files == 0 && idx_files > 0) {
            DWORD probe = GetFileAttributesW(wpath.c_str());
            if (probe == INVALID_FILE_ATTRIBUTES) { ++unreachable; continue; }   // 打不开，不算差异
        }
        ++checked;
        sum_index += idx_files;
        sum_walk += walk_files;
        if (idx_files != walk_files) {
            ++mismatch;
            std::printf("[diff] %-60s index=%-8llu walk=%-8llu (%+lld)\n", p.c_str(),
                        (unsigned long long)idx_files, (unsigned long long)walk_files,
                        (long long)walk_files - (long long)idx_files);
        }
    }
    std::printf("[verify] 抽样 %d/%zu（%.3f%%)  差异 %d，跳过重解析点 %d，不可达 %d；合计 index=%llu walk=%llu（%+.2f%%）\n",
                checked, n_dirs, sample_pct, mismatch, skipped_reparse, unreachable,
                (unsigned long long)sum_index, (unsigned long long)sum_walk,
                sum_index ? 100.0 * ((double)sum_walk - (double)sum_index) / (double)sum_index : 0.0);
    return mismatch == 0 ? 0 : 1;
}

// USN 落后量：快照 base_usn 与当前 volume 的 NextUsn 差多少
int vol_lag(const std::string& snap_path, const std::string& volume) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[vol] 快照无效\n"); return 1; }
    std::wstring dev = L"\\\\.\\";
    dev.push_back((wchar_t)volume[0]);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("[vol] 打不开卷 %s\n", volume.c_str()); return 1; }
    USN_JOURNAL_DATA jd{}; DWORD ret = 0;
    if (!DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
        std::printf("[vol] 查询 USN 失败 err=%lu\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    CloseHandle(h);
    const bool same_journal = (jd.UsnJournalID == s.hd->journal_id);
    const long long lag = (long long)jd.NextUsn - (long long)s.hd->base_usn;
    std::printf("journal    dist=%s  same_journal=%d  lag=%lld USN  (FirstUsn=0x%llx)\n",
                volume.c_str(), (int)same_journal, lag, (unsigned long long)jd.FirstUsn);
    if (!same_journal) std::printf("           ⚠ 日志已重建，必须全量重建快照\n");
    else if ((int64_t)jd.FirstUsn > s.hd->base_usn)
        std::printf("           ⚠ 快照早于日志起点（journal wrap），必须全量重建\n");
    return 0;
}

#else

int vol_verify(const std::string&, const std::string&, double, int) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_lag(const std::string&, const std::string&) { std::printf("[vol] 本平台不支持\n"); return 2; }

int vol_query(const std::string&, const std::string&, VolCounts*) {
    std::printf("[vol] 本平台不支持\n");
    return 2;
}
int vol_info(const std::string&) {
    std::printf("[vol] 本平台不支持\n");
    return 2;
}

#endif

} // namespace projdb
