// vol_store.cpp —— 快照载入（mmap，不预读）与查询
#include "volindex.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <cstdlib>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <string_view>
#include <cctype>
#include <chrono>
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
#include <io.h>
#include <psapi.h>
#endif

namespace prodb {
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

    // children 索引（flags bit4 0x10）：offset 存在 header.reserved 里
    bool     children_ok = false;
    uint64_t off_children_v = 0;      // 记录下标数组（按 parent, fold(name) 排序）
    uint64_t off_dirchild_v = 0;      // 每目录 (u32 first, u32 count)，与 dir_stat 同块同序
    std::vector<uint32_t> blk_prefix; // 每块之前的目录数（查块内序号 j → dirchild 下标）

    // 名池分块前缀压缩（flags bit5 0x20）：off_names..off_names+len_names 是
    // 每 64 名一块的 front-coding 流，紧跟其后是 u32[⌈n/64⌉+1] 块索引。
    bool     names_fc = false;
    uint64_t off_nameidx = 0;         // 块索引起点（= off_names + len_names）
    uint32_t fc_nblocks = 0;          // 块数 ⌈n_records/64⌉

    // 块内检查点（flags bit6 0x40）：块索引之后 ⌈n/8⌉ 个组首偏移（u16；bit7 0x80 = u32），
    // 每组首偏移相对块首。定位：ordinal → 块 → 组 → 沿锚点链 ≤7 步 + 组内 ≤7 步。
    bool     names_ckpt = false;
    bool     ckpt_u32 = false;
    uint64_t off_nameckpt = 0;        // = off_nameidx + (fb_nblocks+1)*4（推导，不单独存）
    uint32_t ckpt_ngroups = 0;        // ⌈n_records/8⌉

    // 名字访问：旧快照 = 裸 UTF-8(off/len)；新快照 off 是名字序号，走前缀解码。
    // 读侧所有取名字的地方都必须走这里（不要再直接 base + off_names + off）。
    std::string name_of(uint32_t off, uint16_t len) const {
        if (!names_fc)
            return std::string((const char*)m.base + hd->off_names + off, len);
        return name_fc(off);
    }
    // size 段（flags bit8 0x100）：u64 × n，紧跟在 27B/条的 records 之后，位置**推导**而不是
    // 存 header（reserved[16] 已被 children 占满）。旧 0x75 快照没有这一段，size_of 不会用到。
    // 子树区间（flags bit9 0x200）：目录 d 的整棵子树 = dfs[tin[d]..tout[d]) 连续一段，
    // dfs 里存的是目录位置（dir_idx 顺序）。offsets 在文件最后 40 字节的 trailer 里。
    bool     intervals_ok = false;
    uint64_t off_dfs_v = 0, off_interval_v = 0;
    uint32_t n_dirs_v = 0;
    uint32_t dfs_at(uint32_t k) const { return rd32(m.base + off_dfs_v + (size_t)k * 4); }
    void  interval_of(uint32_t di, uint32_t* tin, uint32_t* tout) const {
        const uint8_t* q = m.base + off_interval_v + (size_t)di * 8;
        *tin = rd32(q); *tout = rd32(q + 4);
    }
    bool     has_sizes = false;
    uint64_t off_sizes_v = 0;
    uint64_t size_of(uint32_t idx) const {
        if (!has_sizes) return 0;
        return rd64(m.base + off_sizes_v + (size_t)idx * 8);
    }
    // 块索引定位块 → 解到目标。两条路径：
    //  · 无检查点（旧 0x35）：从块首顺序解 ≤63 步（保留旧行为）
    //  · 有检查点（0x40）：块首 → 组首（沿锚点链 ≤7 步）→ 组内 ≤7 步
    // 加"同块内续解"缓存：列举目录时子项序号递增，命中缓存后只解增量。单进程单线程，缓存无锁。
    mutable uint32_t    fc_cache_blk = 0xFFFFFFFFu;
    mutable uint32_t    fc_cache_idx = 0;
    mutable uint32_t    fc_cache_pos = 0;      // 解码到 fc_cache_idx 后的流内字节位置（相对名池）
    mutable std::string fc_cache_str;
    uint32_t ck_rel(uint32_t gi) const {       // 第 gi 个组首相对块首的偏移
        const uint8_t* q = m.base + off_nameckpt + (size_t)gi * (ckpt_u32 ? 4u : 2u);
        return ckpt_u32 ? rd32(q) : (uint32_t)rd16(q);
    }
    std::string name_fc(uint32_t idx) const {
        const uint32_t blk = idx / 64u;
        if (blk >= fc_nblocks) return {};
        const uint8_t* base = m.base + hd->off_names;
        const uint32_t bstart = rd32(m.base + off_nameidx + (size_t)blk * 4);
        if (!names_ckpt) {                          // ── 旧路径（0x35 无检查点）──
            const uint32_t bend = rd32(m.base + off_nameidx + (size_t)(blk + 1) * 4);
            const uint8_t* pe = base + bend;
            char buf[512];
            uint32_t clen = 0;
            uint32_t cur_i;
            const uint8_t* p;
            bool need_decode;
            if (fc_cache_blk == blk && fc_cache_idx >= blk * 64u && fc_cache_idx <= idx) {
                cur_i = fc_cache_idx; p = base + fc_cache_pos; need_decode = false;
                clen = (uint32_t)fc_cache_str.size();
                std::memcpy(buf, fc_cache_str.data(), clen);
            } else {
                cur_i = blk * 64u; p = base + bstart;
                need_decode = true;
            }
            for (;;) {
                if (need_decode) {
                    if (p >= pe) return {};
                    const uint8_t shared = *p++;
                    const uint64_t suf = read_varint(p);
                    clen = shared;                       // buf 已含上一条名的前缀
                    std::memcpy(buf + clen, p, (size_t)suf);
                    clen += (uint32_t)suf;
                    p += suf;
                }
                if (cur_i == idx) break;
                ++cur_i;
                need_decode = true;
            }
            fc_cache_blk = blk; fc_cache_idx = cur_i; fc_cache_pos = (uint32_t)(p - base);
            fc_cache_str.assign(buf, clen);
            return std::string(buf, clen);
        }
        // ── 检查点路径（0x40）：组首绝对编码，直接跳到组首再线性解 ≤7 步 ──
        const uint32_t within = idx - blk * 64u;
        const uint32_t g = within / 8u;             // 组号 0..7
        const uint32_t gidx = blk * 8u;             // 本块首组的全局组号
        char buf[1024];
        uint32_t clen = 0;
        const uint8_t* p = base + bstart + ck_rel(gidx + g);
        for (uint32_t cur = blk * 64u + g * 8u; cur <= idx; ++cur) {
            const uint8_t shared = *p++;
            const uint64_t suf = read_varint(p);
            clen = shared;                          // 组首 shared=0；组内复制已解前缀
            std::memcpy(buf + clen, p, (size_t)suf);
            clen += (uint32_t)suf;
            p += suf;
        }
        return std::string(buf, clen);
    }
    double prefetch_ms = 0;
    bool open(const std::string& path, bool do_prefetch = false) {
        if (!m.open(path)) return false;
        if (m.size < sizeof(VolHeader)) return false;
        hd = (const VolHeader*)m.base;
        if (std::memcmp(hd->magic, "PVIDX001", 8) != 0) return false;
        if (hd->version != 1) return false;
        // 尾部 trailer（40 字节）：子树区间的 offsets 塞不进 header 的 reserved，放文件尾
        if (m.size >= sizeof(VolHeader) + 40) {
            const uint8_t* tr = m.base + m.size - 40;
            if (std::memcmp(tr, "PVIDXTRL", 8) == 0) {
                uint32_t tv = 0, tflags = 0, tnd = 0;
                uint64_t od = 0, oi = 0;
                std::memcpy(&tv, tr + 8, 4);
                std::memcpy(&tflags, tr + 12, 4);
                std::memcpy(&od, tr + 16, 8);
                std::memcpy(&oi, tr + 24, 8);
                std::memcpy(&tnd, tr + 32, 4);
                if (tv == 2 && (tflags & 1) && tnd == hd->n_dirs &&
                    od + (uint64_t)tnd * 4 <= m.size &&
                    oi + (uint64_t)tnd * 8 <= m.size) {
                    intervals_ok = true;
                    off_dfs_v = od;
                    off_interval_v = oi;
                    n_dirs_v = tnd;
                }
            }
        }
        if (hd->flags & 0x100) {                      // size 段：位置推导，且必须与 off_names 咬合
            const uint64_t n = (uint64_t)hd->n_records;
            const uint64_t off = hd->off_records + n * 27;
            if (off + n * 8 <= m.size && hd->off_names == off + n * 8) {
                has_sizes = true;
                off_sizes_v = off;
            }
        }
        if (hd->flags & 0x10) {
            std::memcpy(&off_children_v, hd->reserved, 8);
            std::memcpy(&off_dirchild_v, hd->reserved + 8, 8);
            const uint64_t cn = (uint64_t)hd->n_records * 4;
            const uint64_t dn = (uint64_t)hd->n_dirs * 8;
            if (off_children_v >= sizeof(VolHeader) &&
                off_children_v + cn <= m.size &&
                off_dirchild_v == off_children_v + cn &&     // len_children 是定长，校验而不是存
                off_dirchild_v + dn <= m.size) {
                children_ok = true;
                const uint32_t nb = hd->n_blocks;
                blk_prefix.assign((size_t)nb + 1, 0);
                for (uint32_t k = 0; k < nb; ++k)
                    blk_prefix[k + 1] = blk_prefix[k] +
                        rd32(m.base + hd->off_blockidx + (size_t)k * 16 + 12);
            }
        }
        if (hd->flags & 0x20) {                       // 名池分块前缀压缩
            const uint32_t nb = (uint32_t)(((uint64_t)hd->n_records + 63) / 64);
            const uint64_t idx_bytes = (uint64_t)(nb + 1) * 4;
            if (hd->off_names + hd->len_names + idx_bytes <= m.size) {
                names_fc    = true;
                off_nameidx = hd->off_names + hd->len_names;
                fc_nblocks  = nb;
                // 块内检查点（0x40）：紧跟块索引，⌈n/8⌉ 个 u16（或 bit7 → u32）
                if (hd->flags & 0x40) {
                    const uint64_t ng = ((uint64_t)hd->n_records + 7) / 8;
                    const bool u32 = (hd->flags & 0x80) != 0;
                    const uint64_t ck_bytes = ng * (u32 ? 4u : 2u);
                    const uint64_t ckoff = off_nameidx + idx_bytes;
                    if (ckoff + ck_bytes <= m.size) {
                        names_ckpt  = true;
                        ckpt_u32    = u32;
                        off_nameckpt = ckoff;
                        ckpt_ngroups = (uint32_t)ng;
                    }
                }
            }
        }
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
        *nm = fold(name_of(off, len));
    }
    // 找父目录 parent 下名叫 name_folded 的子目录，返回 frn（0 = 没有）
    uint64_t child_dir(uint64_t parent, const std::string& name_folded) const {
        const uint8_t* dt = dtree();
        size_t lo = 0, hi = (size_t)hd->n_dirs;
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            const uint8_t* e = dt + mid * 24;
            const uint64_t p = rd64(e);
            // 绝大多数探测 parent 就对不上：跳过（昂贵的）名字解码，只比 parent
            bool less;
            if (p != parent) less = (p < parent);
            else less = fold(name_of(rd32(e + 8), rd16(e + 12))) < name_folded;
            if (less) lo = mid + 1; else hi = mid;
        }
        if (lo >= (size_t)hd->n_dirs) return 0;
        const uint8_t* e = dt + lo * 24;
        if (rd64(e) != parent) return 0;
        if (fold(name_of(rd32(e + 8), rd16(e + 12))) != name_folded) return 0;
        return rd64(e + 16);
    }
    // 在 dir_stat 块里查 frn
    bool dir_counts(uint64_t frn, uint64_t* files, uint64_t* dirs, uint64_t* bytes = nullptr) const {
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
            uint64_t b = has_sizes ? read_varint(p) : 0;   // bit8 起：第 4 个 varint = 子树字节
            if (cur == frn) {
                *files = f; *dirs = d;
                if (bytes) *bytes = b;
                return true;
            }
            if (cur > frn) break;
        }
        return false;
    }

    // 目录 frn 的 children 区间 [first, count)：走的就是 dir_counts 那条路径（二分 blockidx →
    // 块内顺序解 varint 定位 frn 与块内序号 j），再按 8*(块前缀目录数+j) 读 dirchild。
    const uint32_t* child_ord() const { return (const uint32_t*)(m.base + off_children_v); }
    // 每块解码缓存：一个 dir_stat 块覆盖上千目录，遍历一个快照会反复查同样的块。
    // 每个块**只线性解一次**（frn + dirchild），之后块内二分。把 5370 次 child_range 的
    // 块扫描从 O(块内目录数) 降到每块一次 + 每次 O(log 块内目录数)。
    mutable std::vector<uint8_t> crc_done;                  // 每块是否已解
    mutable std::vector<std::vector<uint64_t>> crc_frn;     // 每块内有序 frn
    mutable std::vector<std::vector<uint32_t>> crc_first, crc_cnt;
    void crc_init() const {
        if (crc_done.size() == (size_t)hd->n_blocks) return;
        crc_done.assign((size_t)hd->n_blocks, 0);
        crc_frn.assign((size_t)hd->n_blocks, {});
        crc_first.assign((size_t)hd->n_blocks, {});
        crc_cnt.assign((size_t)hd->n_blocks, {});
    }
    bool child_range(uint64_t frn, uint32_t* first, uint32_t* count) const {
        if (!children_ok) return false;
        const size_t n = hd->n_blocks;
        if (!n) return false;
        size_t lo = 0, hi = n - 1;
        while (lo < hi) {
            size_t mid = (lo + hi + 1) / 2;
            if (rd64(m.base + hd->off_blockidx + mid * 16) <= frn) lo = mid; else hi = mid - 1;
        }
        const uint8_t* e = m.base + hd->off_blockidx + lo * 16;
        const uint64_t first_frn = rd64(e);
        if (first_frn > frn) return false;
        crc_init();
        if (!crc_done[lo]) {                             // 本块首次访问：线性解一次
            const uint32_t off = rd32(e + 8), cnt = rd32(e + 12);
            const uint32_t cbase = blk_prefix[lo];
            auto& F = crc_frn[lo]; auto& A = crc_first[lo]; auto& C = crc_cnt[lo];
            F.clear(); A.clear(); C.clear();
            F.reserve(cnt); A.reserve(cnt); C.reserve(cnt);
            const uint8_t* p = m.base + hd->off_dirstat + off;
            uint64_t cur = first_frn;
            for (uint32_t k = 0; k < cnt; ++k) {
                const uint64_t delta = read_varint(p);
                if (k > 0) cur += delta;
                read_varint(p); read_varint(p);          // 跳过 sub_files / sub_dirs
                if (has_sizes) read_varint(p);           // bit8 起还有 sub_bytes
                F.push_back(cur);
                const uint8_t* de = m.base + off_dirchild_v + (size_t)(cbase + k) * 8;
                A.push_back(rd32(de));
                C.push_back(rd32(de + 4));
            }
            crc_done[lo] = 1;
        }
        const auto& F = crc_frn[lo];
        auto it = std::lower_bound(F.begin(), F.end(), frn);
        if (it == F.end() || *it != frn) return false;
        const size_t k = (size_t)(it - F.begin());
        *first = crc_first[lo][k]; *count = crc_cnt[lo][k];
        return true;
    }
};

inline std::wstring u16_to_u8_roundtrip(const std::string& s) {   // UTF-8 -> UTF-16
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

// ── 记录定位（ENUM 顺序不保证按 frn 升序，必须自己排序）──
struct FrnIndex {
    std::vector<uint32_t> order;
    void build(const Snapshot& s) {
        const size_t n = (size_t)s.hd->n_records;
        order.resize(n);
        for (size_t i = 0; i < n; ++i) order[i] = (uint32_t)i;
        const uint8_t* frn = s.m.base + s.hd->off_records;
        // 新快照在写入前已按 frn 排序：线性确认一次即可，省掉 5M 条排序（~250ms）
        bool sorted = true;
        for (size_t i = 1; i < n; ++i)
            if (rd64(frn + i * 8) < rd64(frn + (i - 1) * 8)) { sorted = false; break; }
        if (sorted) return;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return rd64(frn + (size_t)a * 8) < rd64(frn + (size_t)b * 8);
        });
    }
    bool find(const Snapshot& s, uint64_t target, uint32_t* idx) const {
        const uint8_t* frn = s.m.base + s.hd->off_records;
        size_t lo = 0, hi = order.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (rd64(frn + (size_t)order[mid] * 8) < target) lo = mid + 1; else hi = mid;
        }
        if (lo >= order.size() || rd64(frn + (size_t)order[lo] * 8) != target) return false;
        *idx = order[lo];
        return true;
    }
};

// 由 frn 拼出完整路径（不带盘符）
inline std::string path_of(const Snapshot& s, const FrnIndex& ix, uint64_t frn) {
    const uint8_t* rec = s.m.base + s.hd->off_records;
    const uint8_t* noff = rec + (size_t)s.hd->n_records * 21;    // frn+parent+attr+mtime
    const uint8_t* nlen = noff + (size_t)s.hd->n_records * 4;
    std::vector<std::string> parts;
    uint64_t cur = frn;
    for (int depth = 0; depth < 64; ++depth) {
        uint32_t i = 0;
        if (!ix.find(s, cur, &i)) return {};
        uint32_t off = rd32(noff + (size_t)i * 4);
        uint16_t len = rd16(nlen + (size_t)i * 2);
        parts.emplace_back(s.name_of(off, len));
        uint64_t parent = rd64(rec + (size_t)i * 8 + (size_t)s.hd->n_records * 8);
        if (parent == s.hd->root_frn || parent == cur) break;
        cur = parent;
    }
    std::string out;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) { out += *it; out += '/'; }
    if (!out.empty()) out.pop_back();
    return out;
}

// UTF-16LE 字节 -> UTF-8
inline std::string u16_to_u8(const char* p, size_t bytes) {
    if (bytes == 0) return {};
    const int wn = (int)(bytes / 2);
    int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), wn, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), wn, out.data(), n, nullptr, nullptr);
    return out;
}

#endif // _WIN32

} // namespace

#ifdef _WIN32

// ───────────── USN 增量：sidecar delta v3（记录型 overlay + 祖先计数）─────────────
// v2 → v3：op.parent 从"归因锚点"改成**真实父目录 frn**。窗口内新建的目录本身也是一条
// kind=1 记录（parent 指向它自己的真实父），读端先建 frn -> 记录 的映射，再按真实层级
// 递归，于是新目录树不再被摊平到锚点那一层。
// 计数（cnts）不再跨 sync 累加，而是每次 sync 都从记录 overlay 全量重算 —— 这样
//   · 建完又删（净额 0）不会留下幽灵 +1；
//   · 新目录树里的删除也能按 overlay 里的父链找到锚点，不会被当"索引外"丢掉。
// 旧版 PVDLT002 直接拒绝加载（当作没有 delta，下次 sync 从 base_usn 重放，结果仍正确）。
//
// 格式（全小端），v5：
//   magic "PVDLT005"(8) | journal_id(u64) | from_usn(i64) | to_usn(i64)
//   | win_start_unix(i64) | win_end_unix(i64)
//   | n_recs(u32) | n_cnts(u32) | names_len(u32) | n_evs(u32)
//   | recs[n_recs] | cnts[n_cnts] | names[names_len] | evs[n_evs]
// rec 28B = { frn(u64), parent(u64) 真实父, name_off(u32), name_len(u16), kind(u8), pad(u8), ts(i32) }
//   ts  = 事件时间相对 win_start_unix 的整秒偏移（>=0；i32 容纳 68 年跨度，足够）
//   kind: 0=存在(文件) 1=存在(目录) 2=不存在（快照里有、当前窗口结束后没了）
// ev 14B = { frn(u64), ts(i32 相对 win_start), kind(u8), pad(u8) }
//   kind: 0=内容修改 1=新建 2=删除 3=改名/移动；**每 frn 只留最后一条**（同窗口多次写入不膨胀）。
//   只给 `vol changed` 用：overlay 与计数一概不读它，ls/query 的不变式因此不受影响。
// v4 → v5：多出 n_evs + evs 段。读端遇到 PVDLT004 仍能加载（legacy_v4=true, has_events=false），
//   `changed` 只报 new/del/改名并提示"旧 delta 无事件日志"，query/ls 正常。
// win_start_unix / win_end_unix = delta 覆盖记录 + 事件时间的 min / max（累计，不是仅本 sync 窗口）。
//   时间来源：READ_USN_JOURNAL 的 USN_RECORD.TimeStamp（ENUM 才为 0，READ 有效），
//   FILETIME 100ns -> unix 秒： ts/10^7 - 11644473600。
// cnt 24B = { frn(u64), df(i64), dd(i64) }   只针对快照里的目录
// 旧 PVDLT003/PVDLT002 读到即忽略（legacy_ignored=true），不崩。
// 事件日志容量保护：超过即按 ts 保留最近 N 条（14B/条 → 500 万条 ≈ 70 MB）
static constexpr size_t kMaxEv = 5000000;

struct Delta {
    struct Rec { uint64_t frn = 0, parent = 0; uint32_t name_off = 0; uint16_t name_len = 0; uint8_t kind = 0; int64_t ts = 0; };
    struct Cnt { uint64_t frn = 0; int64_t df = 0, dd = 0; };
    // 事件日志（v5）：每 frn 只留最后一条合并事件。**只给 changed 用**，
    // overlay/计数/路径一致性一概不读它 —— 这样 ls/query 的不变式不受影响。
    // kind: 0=内容修改 1=新建 2=删除 3=改名/移动
    struct Ev { uint64_t frn = 0; int64_t ts = 0; uint8_t kind = 0; };
    std::vector<Rec> recs;
    std::vector<Cnt> cnts;
    std::vector<Ev>  evs;
    std::string names;
    uint64_t journal_id = 0;
    int64_t from_usn = 0, to_usn = 0;
    int64_t win_start = 0, win_end = 0;      // unix 秒，绝对（recs ∪ evs 的 min/max）
    bool has_events   = false;               // v5：事件日志可用
    bool legacy_v4    = false;               // PVDLT004：加载成功但没有事件日志
    bool legacy_ignored = false;             // 文件在但 magic 是老版（v3/v2）

    static std::string file_path(const std::string& snap) { return snap + ".delta"; }

    bool load(const std::string& snap) {
        legacy_ignored = false; legacy_v4 = false; has_events = false;
        recs.clear(); cnts.clear(); names.clear(); evs.clear();
        FILE* f = std::fopen(file_path(snap).c_str(), "rb");
        if (!f) return false;
        char magic[8]{};
        if (std::fread(magic, 1, 8, f) != 8) { std::fclose(f); return false; }
        const bool v5 = std::memcmp(magic, "PVDLT005", 8) == 0;
        if (!v5 && std::memcmp(magic, "PVDLT004", 8) != 0) {
            // 老版（PVDLT003/002）或垃圾：不崩，标记后当作没有 delta
            if (std::memcmp(magic, "PVDLT", 5) == 0) legacy_ignored = true;
            std::fclose(f);
            return false;
        }
        uint32_t nr = 0, nc = 0, nlen = 0, nev = 0;
        bool ok = std::fread(&journal_id, 8, 1, f) == 1
                  && std::fread(&from_usn, 8, 1, f) == 1
                  && std::fread(&to_usn, 8, 1, f) == 1
                  && std::fread(&win_start, 8, 1, f) == 1
                  && std::fread(&win_end, 8, 1, f) == 1
                  && std::fread(&nr, 4, 1, f) == 1
                  && std::fread(&nc, 4, 1, f) == 1
                  && std::fread(&nlen, 4, 1, f) == 1;
        if (ok && v5) ok = std::fread(&nev, 4, 1, f) == 1;
        if (!ok || nev > kMaxEv) { std::fclose(f); recs.clear(); cnts.clear(); names.clear(); return false; }
        recs.resize(nr);
        for (uint32_t i = 0; i < nr; ++i) {
            Rec& r = recs[i];
            int32_t tsoff = 0;
            if (std::fread(&r.frn, 8, 1, f) != 1 || std::fread(&r.parent, 8, 1, f) != 1 ||
                std::fread(&r.name_off, 4, 1, f) != 1 || std::fread(&r.name_len, 2, 1, f) != 1 ||
                std::fread(&r.kind, 1, 1, f) != 1) { std::fclose(f); return false; }
            unsigned char pad = 0;
            std::fread(&pad, 1, 1, f);
            if (std::fread(&tsoff, 4, 1, f) != 1) { std::fclose(f); return false; }
            r.ts = win_start + (int64_t)tsoff;
        }
        cnts.resize(nc);
        for (uint32_t i = 0; i < nc; ++i) {
            Cnt& c = cnts[i];
            if (std::fread(&c.frn, 8, 1, f) != 1 || std::fread(&c.df, 8, 1, f) != 1 ||
                std::fread(&c.dd, 8, 1, f) != 1) { std::fclose(f); return false; }
        }
        names.resize(nlen);
        if (nlen && std::fread(&names[0], 1, nlen, f) != nlen) { std::fclose(f); return false; }
        if (v5 && nev) {
            evs.resize(nev);
            for (uint32_t i = 0; i < nev; ++i) {
                Ev& e = evs[i];
                int32_t tsoff = 0;
                unsigned char pad = 0;
                if (std::fread(&e.frn, 8, 1, f) != 1 ||
                    std::fread(&tsoff, 4, 1, f) != 1 ||
                    std::fread(&e.kind, 1, 1, f) != 1 ||
                    std::fread(&pad, 1, 1, f) != 1) { std::fclose(f); evs.clear(); return false; }
                e.ts = win_start + (int64_t)tsoff;
            }
        }
        has_events = v5;
        legacy_v4  = !v5;
        std::fclose(f);
        return true;
    }
    bool save(const std::string& snap) {
        const std::string tmp = file_path(snap) + ".new";
        FILE* f = std::fopen(tmp.c_str(), "wb");
        if (!f) return false;
        char magic[8] = {'P','V','D','L','T','0','0','5'};
        // 窗口 = 全体记录 + 全体事件的时间 min/max（无记录无事件则 0）
        int64_t ws = 0, we = 0;
        bool any = false;
        for (const auto& r : recs) {
            if (!any) { ws = we = r.ts; any = true; }
            if (r.ts < ws) ws = r.ts;
            if (r.ts > we) we = r.ts;
        }
        for (const auto& e : evs) {
            if (!any) { ws = we = e.ts; any = true; }
            if (e.ts < ws) ws = e.ts;
            if (e.ts > we) we = e.ts;
        }
        const uint32_t nr = (uint32_t)recs.size(), nc = (uint32_t)cnts.size(),
                       nlen = (uint32_t)names.size(), nev = (uint32_t)evs.size();
        std::fwrite(magic, 1, 8, f);
        std::fwrite(&journal_id, 8, 1, f);
        std::fwrite(&from_usn, 8, 1, f);
        std::fwrite(&to_usn, 8, 1, f);
        std::fwrite(&ws, 8, 1, f);
        std::fwrite(&we, 8, 1, f);
        std::fwrite(&nr, 4, 1, f);
        std::fwrite(&nc, 4, 1, f);
        std::fwrite(&nlen, 4, 1, f);
        std::fwrite(&nev, 4, 1, f);
        for (const auto& r : recs) {
            int64_t off = r.ts - ws;
            if (off < 0) off = 0;
            if (off > 0x7FFFFFFF) off = 0x7FFFFFFF;
            int32_t tsoff = (int32_t)off;
            if (std::fwrite(&r.frn, 8, 1, f) != 1 || std::fwrite(&r.parent, 8, 1, f) != 1 ||
                std::fwrite(&r.name_off, 4, 1, f) != 1 || std::fwrite(&r.name_len, 2, 1, f) != 1 ||
                std::fwrite(&r.kind, 1, 1, f) != 1) { std::fclose(f); return false; }
            unsigned char pad = 0;
            std::fwrite(&pad, 1, 1, f);
            if (std::fwrite(&tsoff, 4, 1, f) != 1) { std::fclose(f); return false; }
        }
        for (const auto& c : cnts) {
            if (std::fwrite(&c.frn, 8, 1, f) != 1 || std::fwrite(&c.df, 8, 1, f) != 1 ||
                std::fwrite(&c.dd, 8, 1, f) != 1) { std::fclose(f); return false; }
        }
        if (nlen) std::fwrite(names.data(), 1, nlen, f);
        // 事件日志：{frn u64, ts i32(相对 win_start), kind u8, pad u8} = 14B
        for (const auto& e : evs) {
            int64_t off = e.ts - ws;
            if (off < 0) off = 0;
            if (off > 0x7FFFFFFF) off = 0x7FFFFFFF;
            const int32_t tsoff = (int32_t)off;
            unsigned char pad = 0;
            if (std::fwrite(&e.frn, 8, 1, f) != 1 ||
                std::fwrite(&tsoff, 4, 1, f) != 1 ||
                std::fwrite(&e.kind, 1, 1, f) != 1 ||
                std::fwrite(&pad, 1, 1, f) != 1) { std::fclose(f); return false; }
        }
        std::fflush(f);
#ifdef _WIN32
        _commit(_fileno(f));
#endif
        std::fclose(f);
#ifdef _WIN32
        // 目标已存在时 std::filesystem::rename 会失败（Windows 不做覆盖替换），
        // 而"第二次 sync"必然要覆盖上一次的 delta，所以必须用 MOVEFILE_REPLACE_EXISTING。
        if (!MoveFileExA(tmp.c_str(), file_path(snap).c_str(), MOVEFILE_REPLACE_EXISTING)) {
            std::error_code ec;
            std::filesystem::remove(file_path(snap), ec);
            std::filesystem::rename(tmp, file_path(snap), ec);
            return !ec;
        }
        return true;
#else
        std::error_code ec;
        std::filesystem::rename(tmp, file_path(snap), ec);
        return !ec;
#endif
    }
    // 计数：祖先 frn -> (df, dd)。cnts 按 frn 升序，同一 frn 可能多段（全量重算后通常只有一段）
    bool counts(uint64_t frn, int64_t* df, int64_t* dd) const {
        auto lo = std::lower_bound(cnts.begin(), cnts.end(), frn,
                                   [](const Cnt& c, uint64_t v) { return c.frn < v; });
        bool any = false;
        for (auto it = lo; it != cnts.end() && it->frn == frn; ++it) { *df += it->df; *dd += it->dd; any = true; }
        return any;
    }
    std::string name_of(const Rec& r) const {
        if (!r.name_len) return {};
        return names.substr(r.name_off, r.name_len);
    }
};


// 从 parent 往上把 delta 累加到每个祖先（计数口径：子树文件/目录数）
// 返回 false = 起点不在快照里（走不到 root），调用方据此记"未归因"
static bool bump_ancestors(const Snapshot& s, const FrnIndex& ix,
                           std::unordered_map<uint64_t, std::pair<int64_t,int64_t>>& acc,
                           uint64_t start, int64_t df, int64_t dd) {
    if (!start) return false;
    uint64_t cur = start;
    for (int depth = 0; depth < 64; ++depth) {
        uint32_t idx = 0;
        if (!ix.find(s, cur, &idx)) return false;
        auto& slot = acc[cur];
        slot.first += df;
        slot.second += dd;
        const uint8_t* rec = s.m.base + s.hd->off_records;
        uint64_t parent = rd64(rec + (size_t)idx * 8 + (size_t)s.hd->n_records * 8);
        if (parent == s.hd->root_frn || parent == cur) return true;
        cur = parent;
    }
    return true;
}

// 本窗口内新建/改名目录的 frn -> 当前父 frn（旧 delta 里的目录也并进来，跨窗口链条才不断）
struct WinDirs {
    std::unordered_map<uint64_t, uint64_t> par;
    uint64_t get(uint64_t frn) const {
        auto it = par.find(frn);
        return it == par.end() ? 0 : it->second;
    }
};

// 沿"窗口内新目录"链上爬到快照已知 frn；0 = 真归不了。memo 缓存整条链
static uint64_t resolve_anchor(const Snapshot& s, const FrnIndex& ix, const WinDirs& wd,
                               std::unordered_map<uint64_t, uint64_t>& memo, uint64_t frn) {
    std::vector<uint64_t> chain;
    uint64_t cur = frn, out = 0;
    for (int depth = 0; depth < 512 && cur; ++depth) {
        auto it = memo.find(cur);
        if (it != memo.end()) { out = it->second; break; }
        uint32_t idx = 0;
        if (ix.find(s, cur, &idx)) { out = cur; memo[cur] = cur; break; }
        uint64_t up = wd.get(cur);
        if (!up || up == cur) { out = 0; break; }
        chain.push_back(cur);
        cur = up;
    }
    for (uint64_t c : chain) memo[c] = out;
    return out;
}

int vol_sync(const std::string& snap_path, const std::string& volume, bool dry) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[sync] 快照无效\n"); return 1; }

    Delta d;
    const bool has_delta = d.load(snap_path);
    if (has_delta && d.journal_id != s.hd->journal_id) {
        std::printf("[sync] delta 与快照 journal 不一致，需全量重建\n");
        return 1;
    }
    if (!has_delta) {
        FILE* probe = std::fopen(Delta::file_path(snap_path).c_str(), "rb");
        if (probe) { std::fclose(probe); std::printf("[sync] 旧版/损坏 delta 已忽略，从 base_usn 重放\n"); }
    }
    int64_t from_usn = has_delta ? d.to_usn : s.hd->base_usn;   // 日志回卷时会被抬到窗口起点
    const uint64_t base_journal = s.hd->journal_id;

    std::string vol = volume;
    if (vol.empty()) {
        std::string base = snap_path;
        size_t slash = base.find_last_of("/\\");
        if (slash != std::string::npos) base = base.substr(slash + 1);
        if (!base.empty() && std::isalpha((unsigned char)base[0])) vol = base.substr(0, 1);
    }
    if (vol.empty()) { std::printf("[sync] 需要卷名，如 F:\n"); return 1; }

    std::wstring dev = L"\\\\.\\";
    dev.push_back((wchar_t)vol[0]);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("[sync] 打不开卷 %s\n", vol.c_str()); return 1; }

    USN_JOURNAL_DATA jd{}; DWORD ret = 0;
    if (!DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
        std::printf("[sync] 查询 USN 失败 err=%lu\n", GetLastError());
        CloseHandle(h);
        return 1;
    }
    if (jd.UsnJournalID != base_journal) {
        std::printf("[sync] 日志已重建（journal 0x%llx != 0x%llx），需全量重建\n",
                    (unsigned long long)jd.UsnJournalID, (unsigned long long)base_journal);
        CloseHandle(h);
        return 1;
    }
    if (from_usn < (int64_t)jd.FirstUsn) {
        // 日志已被裁剪：这段窗口内的变化无从得知，但没必要因此让整个索引不可增量。
        // 把起点抬到日志窗口开头（承认这一段 gap，报出量级），后续增量照常工作。
        std::printf("[sync] ⚠ 起点早于日志窗口（0x%llx < FirstUsn=0x%llx），"
                    "跳过 %lld 字节 USN 无法重放的变化，从日志起点继续\n",
                    (unsigned long long)from_usn, (unsigned long long)jd.FirstUsn,
                    (long long)((int64_t)jd.FirstUsn - from_usn));
        from_usn = (int64_t)jd.FirstUsn;
    }

    FrnIndex ix;
    ix.build(s);

    std::string new_names;                                          // 本窗口的名字池
    // 每个 frn 的"存在状态"：-1 = 本窗口内没有 create/delete（只是改动），
    // 0 = 已删除，1 = 已创建。**不能**用"create 次数 - delete 次数"：
    // 一个文件被写一次会连出 4 条 CREATE 记录，而 DELETE 只有 1 条 —— 净计数会虚增。
    // 存在与否只由"最后一条带 create/delete 位的记录"决定。
    struct St {
        uint64_t parent = 0;
        uint32_t name_off = 0;
        uint16_t name_len = 0;
        uint32_t nev = 0;
        int8_t   state = -1;
        uint8_t  is_dir = 0;
        uint8_t  ev_kind = 0xFF;                                    // 事件日志用：0xFF=无（窗口内只有 CLOSE/属性之类）
        int64_t  ts = 0;                                            // 本 frn 最近一条事件时间（unix 秒）
    };
    std::unordered_map<uint64_t, St> st;
    st.reserve(1u << 18);
    WinDirs win;                                                    // 窗口内新建/改名目录：frn -> 父
    win.par.reserve(8192);
    std::unordered_set<uint64_t> renamed_new;                        // 本窗口有 RENAME_NEW_NAME 的 frn

    // READ_USN_JOURNAL 批量拉事件
    const size_t BUF = 4u << 20;
    std::vector<BYTE> buf(BUF);
    READ_USN_JOURNAL_DATA rd{};
    rd.StartUsn = (USN)from_usn;
    rd.ReasonMask = 0xFFFFFFFF;
    rd.ReturnOnlyOnClose = 0;
    rd.Timeout = 0;
    rd.BytesToWaitFor = 0;
    rd.UsnJournalID = base_journal;      // 必须带上，0 会被拒

    int64_t last_usn = from_usn;
    size_t events = 0;
    int64_t n_rename = 0;
    for (;;) {
        DWORD got = 0;
        if (!DeviceIoControl(h, FSCTL_READ_USN_JOURNAL, &rd, sizeof(rd), buf.data(), (DWORD)BUF, &got, nullptr)) {
            DWORD e = GetLastError();
            if (e != ERROR_HANDLE_EOF)
                std::printf("[sync] READ_USN_JOURNAL 失败 err=%lu（已读 %zu 事件）\n", e, events);
            break;
        }
        if (got < sizeof(USN)) break;
        const BYTE* p = buf.data() + sizeof(USN);
        const BYTE* end = buf.data() + got;
        while (p + sizeof(USN_RECORD) <= end) {
            const auto* r = reinterpret_cast<const USN_RECORD*>(p);
            if (!r->RecordLength) break;
            // v3/v4（ReFS）记录里 FileReferenceNumber 是 128 位 FILE_ID，不能按 V2 结构解读；
            // 只跳过不吞长度。（本卷实测 mv2 全量，mv3/mv4 = 0。）
            if (r->MajorVersion == 2) {
                const uint32_t reason = r->Reason;
                const bool is_dir = (r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                const uint64_t frn = r->FileReferenceNumber;
                const uint64_t parent = r->ParentFileReferenceNumber;
                ++events;
                St& e = st[frn];
                e.parent = parent;
                e.is_dir = is_dir ? 1 : 0;
                ++e.nev;
                // READ_USN_JOURNAL 的 TimeStamp 有效（ENUM 才是 0）：FILETIME 100ns -> unix 秒。
                // 事件按 USN 顺序到达，最后一条即最新，直接覆盖即可。
                if (r->TimeStamp.QuadPart > 0)
                    e.ts = (int64_t)(r->TimeStamp.QuadPart / 10000000LL) - 11644473600LL;
                if (reason & USN_REASON_FILE_CREATE) {
                    e.state = 1;
                    if (is_dir) win.par[frn] = parent;        // 新目录：记下来给后面的子事件用
                }
                if (reason & USN_REASON_FILE_DELETE) e.state = 0;
                if (reason & USN_REASON_RENAME_NEW_NAME) {
                    if (is_dir) win.par[frn] = parent;
                    renamed_new.insert(frn);
                }
                if (reason & USN_REASON_RENAME_OLD_NAME) ++n_rename;
                // ── 事件日志：本记录归到哪一类（一条记录可能带多个位，取优先级最高的一个）──
                // 优先级：删除(2) > 新建(1) > 改名(3) > 内容修改(0)。纯内容写入（追加/覆盖/截断）
                // 不改变树形状，overlay 会被 4b 裁掉，只有这里会把它记下来。
                {
                    uint8_t k = 0xFF;
                    if (reason & USN_REASON_FILE_DELETE) k = 2;
                    else if (reason & USN_REASON_FILE_CREATE) k = 1;
                    else if (reason & (USN_REASON_RENAME_NEW_NAME | USN_REASON_RENAME_OLD_NAME)) k = 3;
                    else if (reason & (USN_REASON_DATA_OVERWRITE | USN_REASON_DATA_EXTEND |
                                       USN_REASON_DATA_TRUNCATION)) k = 0;
                    if (k != 0xFF) {
                        static const uint8_t rk[4] = {1, 3, 4, 2};   // mod < rename < new < del
                        if (e.ev_kind == 0xFF || rk[k] >= rk[e.ev_kind]) e.ev_kind = k;
                    }
                }
                // 只有新增/改名带新名字；删除事件没有新名字，沿用最后一次见过的
                if ((reason & (USN_REASON_FILE_CREATE | USN_REASON_RENAME_NEW_NAME)) && r->FileNameLength) {
                    std::string nm = u16_to_u8((const char*)r + r->FileNameOffset, r->FileNameLength);
                    e.name_off = (uint32_t)new_names.size();
                    e.name_len = (uint16_t)nm.size();
                    new_names += nm;
                }
                last_usn = (int64_t)r->Usn;
            }
            p += r->RecordLength;
        }
        if (got <= sizeof(USN)) break;
        // 下一批的起点由内核给出（USN 不是记录长度累加，必须用它，别自己算）
        rd.StartUsn = *(const USN*)buf.data();
        if (rd.StartUsn > (USN)last_usn) last_usn = (int64_t)rd.StartUsn;
        if (rd.StartUsn >= jd.NextUsn) break;
    }
    CloseHandle(h);

    // ── 2) 把旧 delta 恢复成 overlay（frn -> 记录）──
    // 记录里 parent 是真实父目录，所以旧窗口新建的目录天然就是"parent 链"的一环。
    struct ORec { uint64_t parent = 0; std::string name; bool dir = false; bool present = true; int64_t ts = 0; };
    std::unordered_map<uint64_t, ORec> ov;
    ov.reserve(d.recs.size() * 2 + st.size() * 2 + 16);
    WinDirs up;                                     // 合并后的 parent 链（旧 delta ∪ 本窗口）
    for (const auto& r : d.recs) {
        ORec o;
        o.parent = r.parent;
        o.name = d.name_of(r);
        o.dir = (r.kind == 1);
        o.present = (r.kind != 2);
        o.ts = r.ts;                                        // 老记录的时间戳跨 sync 保留
        if (o.dir) up.par[r.frn] = r.parent;
        ov[r.frn] = std::move(o);
    }
    for (const auto& kv : win.par) up.par[kv.first] = kv.second;

    // ── 3) 把本窗口的事件折进 overlay ──
    for (const auto& kv : st) {
        const uint64_t frn = kv.first;
        const St& e = kv.second;
        const bool renamed_here = renamed_new.count(frn) > 0;
        if (e.state < 0 && !renamed_here) continue;          // 纯内容修改：overlay 不变
        ORec r;
        r.parent = e.parent;
        r.dir = e.is_dir != 0;
        r.present = (e.state != 0);
        r.ts = e.ts;
        if (e.name_len) r.name.assign(new_names, e.name_off, e.name_len);
        else { auto o = ov.find(frn); if (o != ov.end()) { r.name = o->second.name; if (!r.ts) r.ts = o->second.ts; } }
        ov[frn] = std::move(r);
    }

    const size_t NR = (size_t)s.hd->n_records;
    const uint8_t* prec = s.m.base + s.hd->off_records;
    auto snap_parent = [&](uint32_t i) { return rd64(prec + (size_t)i * 8 + NR * 8); };
    auto snap_isdir = [&](uint32_t i) { return (prec[NR * 16 + i] & 0x10) != 0; };
    auto snap_name = [&](uint32_t i) {
        const uint8_t* noff = prec + NR * 21;
        const uint8_t* nlen = noff + NR * 4;
        uint32_t off = rd32(noff + (size_t)i * 4);
        uint16_t len = rd16(nlen + (size_t)i * 2);
        return s.name_of(off, len);
    };

    // ── 4) 裁剪：和快照等价的不留，父链断了的也不留（否则 ls 列不出、计数还加）──
    // 4a. "不存在"且快照里也没有 → 本窗口内建完又删，净额 0，整条丢弃（B 场景）
    for (auto it = ov.begin(); it != ov.end(); ) {
        if (!it->second.present) {
            uint32_t idx = 0;
            if (!ix.find(s, it->first, &idx)) it = ov.erase(it); else ++it;
        } else ++it;
    }
    // 4b. "存在"但和快照同父同名同类型 → 不是变化，丢弃（别让改名/触碰污染 delta）
    for (auto it = ov.begin(); it != ov.end(); ) {
        ORec& r = it->second;
        uint32_t idx = 0;
        if (r.present && ix.find(s, it->first, &idx) && r.parent == snap_parent(idx)
            && r.dir == snap_isdir(idx) && fold(r.name) == fold(snap_name(idx))) {
            it = ov.erase(it);
        } else ++it;
    }
    // 4c. "存在"但父链落到已删除节点 / 索引外 → 丢弃
    std::unordered_map<uint64_t, uint64_t> memo;
    memo.reserve(ov.size() * 2 + 64);
    {
        std::vector<uint64_t> orphan;
        for (const auto& kv : ov) {
            if (!kv.second.present) continue;
            uint64_t c = kv.second.parent;
            bool ok = false;
            for (int depth = 0; depth < 256 && c; ++depth) {
                auto o = ov.find(c);
                if (o != ov.end() && !o->second.present) break;              // 父已删
                uint32_t idx = 0;
                if (ix.find(s, c, &idx)) { ok = true; break; }               // 落进快照
                if (o == ov.end()) break;                                    // 既不在快照也不在窗口：索引外
                c = o->second.parent;
            }
            if (!ok) orphan.push_back(kv.first);
        }
        for (uint64_t f : orphan) ov.erase(f);
    }

    // ── 5) 计数：从 overlay 全量重算（不累加旧 delta 的计数）──
    std::unordered_map<uint64_t, std::pair<int64_t,int64_t>> acc;
    acc.reserve(ov.size() * 4 + 64);
    size_t unresolved = 0, out_of_tree = 0;
    int64_t n_add_file = 0, n_del_file = 0, n_add_dir = 0, n_del_dir = 0, n_move = 0;
    auto bump = [&](uint64_t start, int64_t df, int64_t dd) {
        if (!start || (!df && !dd)) return;
        if (!bump_ancestors(s, ix, acc, start, df, dd)) ++unresolved;
    };
    std::vector<uint64_t> drop;
    for (auto& kv : ov) {
        const uint64_t frn = kv.first;
        ORec& r = kv.second;
        uint32_t idx = 0;
        const bool existed = ix.find(s, frn, &idx);
        if (!r.present) {
            if (!existed) continue;                            // 4a 已清
            const uint64_t sp = snap_parent(idx);
            int64_t df = 1, dd = 0;
            if (r.dir) {
                uint64_t f = 0, d = 0;
                if (s.dir_counts(frn, &f, &d)) { df = (int64_t)f; dd = 1 + (int64_t)d; }
                else { df = 0; dd = 1; }
            }
            r.dir = snap_isdir(idx);
            uint32_t tmp = 0;
            if (sp && !ix.find(s, sp, &tmp)) {                  // 快照父链断了：回退成"存在"，两侧仍一致
                r.present = true;
                continue;
            }
            bump(sp, -df, -dd);
            if (r.dir) n_del_dir += dd; else n_del_file += df;
            continue;
        }
        const uint64_t anchor = resolve_anchor(s, ix, up, memo, r.parent);
        if (!existed) {
            if (!anchor) { out_of_tree += 1; drop.push_back(frn); continue; }  // 索引外：两侧都不出现
            if (r.dir) { bump(anchor, 0, 1); ++n_add_dir; }
            else       { bump(anchor, 1, 0); ++n_add_file; }
            continue;
        }
        // 快照里已有：只有"父变了"（跨目录移动）才动计数；同父改名只是换名字
        const uint64_t sp = snap_parent(idx);
        if (r.parent == sp) continue;
        ++n_move;
        if (r.dir) {
            uint64_t f = 0, d = 0;
            s.dir_counts(frn, &f, &d);
            const int64_t df = (int64_t)f, dd = 1 + (int64_t)d;
            bump(sp, -df, -dd);
            if (anchor) bump(anchor, df, dd);
        } else {
            bump(sp, -1, 0);
            if (anchor) bump(anchor, 1, 0);
        }
    }
    for (uint64_t f : drop) ov.erase(f);

    const size_t attributed = events > unresolved ? events - unresolved : 0;

    // ── 5b) 事件日志（v5）：每 frn 一条、只留最后一条，跨 sync 累计 ──
    // 与 overlay 完全分离：overlay 决定"树形状"（ls/query 的唯一事实来源），事件日志只回答
    // "这个 frn 在窗口内被改过什么"。所以纯内容写入不会污染 overlay，也不会破坏不变式。
    struct EvIn { int64_t ts; uint8_t kind; };
    std::unordered_map<uint64_t, EvIn> evm;
    evm.reserve(d.evs.size() * 2 + st.size() * 2 + 16);
    for (const auto& e : d.evs) evm[e.frn] = {e.ts, e.kind};      // 旧事件跨 sync 保留
    size_t ev_new = 0;
    auto trim_ev = [&](size_t keep, bool warn) {
        const size_t before = evm.size();
        std::vector<Delta::Ev> all;
        all.reserve(evm.size());
        for (const auto& kv : evm) all.push_back({kv.first, kv.second.ts, kv.second.kind});
        std::sort(all.begin(), all.end(),
                  [](const Delta::Ev& a, const Delta::Ev& b) { return a.ts > b.ts; });
        if (all.size() > keep) all.resize(keep);                  // 保留最近 N 条
        evm.clear();
        evm.reserve(all.size() * 2 + 16);
        for (const auto& e : all) evm[e.frn] = {e.ts, e.kind};
        if (warn)
            std::printf("[sync] ⚠ 事件日志超过上限（%zu 条 > %zu），已按时间保留最近 %zu 条\n",
                        before, kMaxEv, evm.size());
    };
    for (const auto& kv : st) {
        const St& e = kv.second;
        if (e.ev_kind == 0xFF) continue;                          // 窗口内只有 CLOSE/属性变更之类
        evm[kv.first] = {e.ts, e.ev_kind};                        // 同一 frn 最后一条覆盖
        ++ev_new;
        if (evm.size() > kMaxEv * 2) trim_ev(kMaxEv, true);       // 防 OOM 的硬闸
    }
    if (evm.size() > kMaxEv) trim_ev(kMaxEv, true);
    // 净零修剪：快照没有、overlay 也不存在的 frn（建完又删）不报，否则全是 unresolved 噪音
    {
        std::vector<uint64_t> gone;
        for (const auto& kv : evm) {
            uint32_t idx = 0;
            if (ix.find(s, kv.first, &idx)) continue;
            auto o = ov.find(kv.first);
            if (o != ov.end() && o->second.present) continue;
            gone.push_back(kv.first);
        }
        for (uint64_t f : gone) evm.erase(f);
    }

    std::printf("[sync] events=%zu 新增=%lld 文件/%lld 目录  删除=%lld/%lld  移动=%lld  改名=%lld\n",
                events, (long long)n_add_file, (long long)n_add_dir,
                (long long)n_del_file, (long long)n_del_dir, (long long)n_move, (long long)n_rename);
    std::printf("[sync] 归因=%zu 未归因=%zu（%.2f%%）  索引外(不进索引)=%zu\n",
                attributed, unresolved,
                events ? 100.0 * (double)unresolved / (double)events : 0.0, out_of_tree);
    std::printf("[sync] 窗口内新目录=%zu  overlay 记录=%zu 条（触及目录 %zu 个） usn 0x%llx -> 0x%llx\n",
                win.par.size(), ov.size(), acc.size(),
                (unsigned long long)from_usn, (unsigned long long)last_usn);

    if (dry) { std::printf("[sync] --dry：不写 delta\n"); return 0; }

    // ── 6) 写 delta：记录（真实父子）+ 计数（全量重算），名池每次重建，避免偏移漂移 ──
    Delta out;
    out.journal_id = base_journal;
    out.from_usn = from_usn;
    out.to_usn = last_usn;
    out.recs.reserve(ov.size());
    out.names.reserve(new_names.size() + 64);
    for (const auto& kv : ov) {
        Delta::Rec r;
        r.frn = kv.first;
        r.parent = kv.second.parent;
        r.kind = kv.second.present ? (kv.second.dir ? 1 : 0) : 2;
        r.ts = kv.second.ts;
        r.name_off = (uint32_t)out.names.size();
        r.name_len = (uint16_t)kv.second.name.size();
        out.names += kv.second.name;
        out.recs.push_back(r);
    }
    for (const auto& kv : acc) {
        if (!kv.second.first && !kv.second.second) continue;
        Delta::Cnt c;
        c.frn = kv.first;
        c.df = kv.second.first;
        c.dd = kv.second.second;
        out.cnts.push_back(c);
    }
    std::sort(out.recs.begin(), out.recs.end(),
              [](const Delta::Rec& a, const Delta::Rec& b) { return a.frn < b.frn; });
    std::sort(out.cnts.begin(), out.cnts.end(),
              [](const Delta::Cnt& a, const Delta::Cnt& b) { return a.frn < b.frn; });
    out.evs.reserve(evm.size());
    for (const auto& kv : evm) {
        Delta::Ev e;
        e.frn = kv.first;
        e.ts = kv.second.ts;
        e.kind = kv.second.kind;
        out.evs.push_back(e);
    }
    std::sort(out.evs.begin(), out.evs.end(),
              [](const Delta::Ev& a, const Delta::Ev& b) { return a.frn < b.frn; });

    if (!out.save(snap_path)) { std::printf("[sync] 写 delta 失败\n"); return 1; }
    std::printf("[sync] 事件日志 %zu 条（本窗口命中 %zu 个 frn）\n", out.evs.size(), ev_new);
    std::printf("[sync] 已写 %s（记录 %zu 条，计数 %zu 条，名池 %.0f KB，from=0x%llx to=0x%llx）\n",
                Delta::file_path(snap_path).c_str(), out.recs.size(), out.cnts.size(),
                out.names.size() / 1024.0,
                (unsigned long long)out.from_usn, (unsigned long long)out.to_usn);
    return 0;
}


// 列目录：快照 + delta 合并（新增/删除/改名/换父都能看到）
int vol_ls(const std::string& snap_path, const std::string& path, int limit, bool with_size) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[vol] 快照无效\n"); return 1; }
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

    // delta 先加载：路径解析也要能用"窗口内新建目录"
    Delta d;
    const bool have = d.load(snap_path) && d.journal_id == s.hd->journal_id;
    std::unordered_map<uint64_t, const Delta::Rec*> rec_of;
    std::unordered_map<uint64_t, std::vector<const Delta::Rec*>> kids;
    if (have) {
        rec_of.reserve(d.recs.size() * 2 + 16);
        for (const auto& r : d.recs) rec_of[r.frn] = &r;
        for (const auto& r : d.recs) if (r.kind != 2 && r.name_len) kids[r.parent].push_back(&r);
    }

    uint64_t cur = s.hd->root_frn;
    for (auto& seg : parts) {
        uint64_t nxt = s.child_dir(cur, fold(seg));
        if (!nxt && have) {
            const std::string f = fold(seg);
            auto kit = kids.find(cur);
            if (kit != kids.end())
                for (const Delta::Rec* r : kit->second)
                    if (r->kind == 1 && fold(d.name_of(*r)) == f) { nxt = r->frn; break; }
        }
        if (!nxt) { std::printf("%s  <not found>\n", path.c_str()); return 0; }
        cur = nxt;
    }

    struct Ent { std::string name; uint64_t frn; bool dir; uint32_t idx = 0; bool has_idx = false; };
    std::vector<Ent> ents;
    // 1) 快照里的直接子项：有 children 索引就直接取连续区间；旧快照退回"dir tree 区间 +
    //    records 全表扫文件"的老路径（O(n)，仅兼容用）
    if (s.children_ok) {
        uint32_t first = 0, cnt = 0;
        if (s.child_range(cur, &first, &cnt)) {
            const uint32_t* ord = s.child_ord();
            const size_t N = (size_t)s.hd->n_records;
            const uint8_t* rec = s.m.base + s.hd->off_records;
            const uint8_t* attr = rec + N * 16;
            const uint8_t* noff = rec + N * 21;
            const uint8_t* nlen = noff + N * 4;
            for (uint32_t k = 0; k < cnt; ++k) {
                const uint32_t ii = ord[first + k];
                const uint32_t o = rd32(noff + (size_t)ii * 4);
                const uint16_t l = rd16(nlen + (size_t)ii * 2);
                ents.push_back({s.name_of(o, l),
                                rd64(rec + (size_t)ii * 8), (attr[ii] & 0x10) != 0, ii, true});
            }
        }
    } else {
        size_t lo = 0, hi = (size_t)s.hd->n_dirs;
        const uint8_t* dt = s.dtree();
        auto ent_key = [&](size_t k, uint64_t* par, std::string* nm) {
            const uint8_t* e = dt + k * 24;
            *par = rd64(e);
            uint32_t off = rd32(e + 8);
            uint16_t len = rd16(e + 12);
            *nm = s.name_of(off, len);
        };
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            uint64_t par; std::string nm;
            ent_key(mid, &par, &nm);
            if (par < cur) lo = mid + 1; else hi = mid;
        }
        for (size_t k = lo; k < (size_t)s.hd->n_dirs; ++k) {
            uint64_t par; std::string nm;
            ent_key(k, &par, &nm);
            if (par != cur) break;
            ents.push_back({nm, rd64(dt + k * 24 + 16), true, 0, false});
        }
        const uint8_t* rec = s.m.base + s.hd->off_records;
        const uint8_t* attr = rec + (size_t)s.hd->n_records * 16;
        const uint8_t* noff = attr + (size_t)s.hd->n_records * 5;
        const uint8_t* nlen = noff + (size_t)s.hd->n_records * 4;
        for (size_t k = 0; k < (size_t)s.hd->n_records; ++k) {
            if (rd64(rec + k * 8 + (size_t)s.hd->n_records * 8) != cur) continue;
            if (attr[k] & 0x10) continue;                       // 目录已经由 dir tree 覆盖
            uint32_t off = rd32(noff + k * 4);
            uint16_t len = rd16(nlen + k * 2);
            ents.push_back({s.name_of(off, len),
                            rd64(rec + k * 8), false, (uint32_t)k, true});
        }
    }
    // 2) 叠加 delta：删掉/挪走的摘除，新名字与新建目录补进来
    if (have) {
        ents.erase(std::remove_if(ents.begin(), ents.end(), [&](const Ent& e) {
            auto it = rec_of.find(e.frn);
            if (it == rec_of.end()) return false;
            const Delta::Rec* r = it->second;
            return r->kind == 2 || r->parent != cur;            // 已删除 或 已挪到别处
        }), ents.end());
        for (auto& e : ents) {                                   // 同父改名：用 delta 里的新名字
            auto it = rec_of.find(e.frn);
            if (it == rec_of.end()) continue;
            const Delta::Rec* r = it->second;
            if (r->name_len) e.name = d.name_of(*r);
            e.dir = (r->kind == 1);
        }
        auto kit = kids.find(cur);
        if (kit != kids.end())
            for (const Delta::Rec* r : kit->second)
                ents.push_back({d.name_of(*r), r->frn, r->kind == 1, 0, false});
    }
    std::sort(ents.begin(), ents.end(), [](const Ent& a, const Ent& b) { return a.name < b.name; });
    const int n = limit > 0 ? std::min<int>(limit, (int)ents.size()) : (int)ents.size();
    if (with_size && !s.has_sizes)
        std::printf("[vol] 该快照没有 size 段（flags=0x%x，缺 bit8=0x100）—— 旧格式；"
                    "size 显示为 '-'。重建：vol build <X:> --out %s\n",
                    (unsigned)s.hd->flags, snap_path.c_str());
    for (int k = 0; k < n; ++k) {
        if (!with_size) {
            std::printf("%s  %s\n", ents[k].dir ? "[D]" : "   ", ents[k].name.c_str());
            continue;
        }
        if (ents[k].dir) { std::printf("[D]            -  %s\n", ents[k].name.c_str()); continue; }
        if (!s.has_sizes || !ents[k].has_idx) std::printf("              -  %s\n", ents[k].name.c_str());
        else std::printf("%16llu  %s\n", (unsigned long long)s.size_of(ents[k].idx),
                         ents[k].name.c_str());
    }
    std::printf("-- %zu entries%s\n", ents.size(), n < (int)ents.size() ? " (truncated)" : "");
    return 0;
}


// ───────────── `vol ls --files`：递归列子树下的全部**文件** ─────────────
// 顺序：DFS 前序，同层按 fold(name) 字节序（= children 索引里的顺序），所以同一份快照
// 每次输出完全一致。只输出文件（attr 不带 0x10），目录只用于下潜。
// 一行 = frn<TAB>相对路径；计数/告警全部走 stderr，保证 `| wc -l` 就是文件数。
static void json_esc(std::string& out, const char* p, size_t n) {
    static const char* hex = "0123456789abcdef";
    for (size_t i = 0; i < n; ++i) {
        const unsigned char c = (unsigned char)p[i];
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) { out += "\\u00"; out.push_back(hex[c >> 4]); out.push_back(hex[c & 15]); }
                else out.push_back((char)c);
        }
    }
}

// frn → 目录位置（dir_idx 顺序；dir_stat 块内顺序与之一致）
static bool dir_index_of(const struct Snapshot& s, uint64_t frn, uint32_t* di) {
    const size_t n = s.hd->n_blocks;
    if (!n) return false;
    size_t lo = 0, hi = n - 1;
    while (lo < hi) {
        const size_t mid = (lo + hi + 1) / 2;
        if (rd64(s.m.base + s.hd->off_blockidx + mid * 16) <= frn) lo = mid; else hi = mid - 1;
    }
    const uint8_t* e = s.m.base + s.hd->off_blockidx + lo * 16;
    const uint64_t first = rd64(e);
    const uint32_t off = rd32(e + 8), cnt = rd32(e + 12);
    if (first > frn) return false;
    const uint8_t* p = s.m.base + s.hd->off_dirstat + off;
    uint64_t cur = first;
    for (uint32_t k = 0; k < cnt; ++k) {
        const uint64_t delta = read_varint(p);
        if (k > 0) cur += delta;
        (void)read_varint(p); (void)read_varint(p);
        if (s.has_sizes) (void)read_varint(p);
        if (cur == frn) {
            *di = (uint32_t)(s.blk_prefix[lo] + k);
            return true;
        }
        if (cur > frn) break;
    }
    return false;
}

int vol_subtree(const std::string& snap_path, const std::string& path, bool check) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[vol] 快照无效\n"); return 1; }
    if (!s.intervals_ok) {
        std::printf("[vol] 该快照没有子树区间（重新 vol build 才有）\n");
        return 2;
    }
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
        const uint64_t nxt = s.child_dir(cur, fold(seg));
        if (!nxt) { std::printf("[vol] 路径不存在：%s\n", path.c_str()); return 1; }
        cur = nxt;
    }
    uint32_t di = 0;
    if (!dir_index_of(s, cur, &di)) { std::printf("[vol] 目录不在索引里\n"); return 1; }
    uint32_t tin = 0, tout = 0;
    s.interval_of(di, &tin, &tout);
    const uint32_t len = tout - tin;

    uint64_t f = 0, d = 0, b = 0;
    const bool got = s.dir_counts(cur, &f, &d, &b);
    std::printf("subtree  %-46s 区间 [%u,%u) 长 %u\n", path.c_str(), tin, tout, len);
    std::printf("         dir_stat: files=%llu dirs=%llu bytes=%llu\n",
                (unsigned long long)f, (unsigned long long)d, (unsigned long long)b);
    int rc = 0;
    if (check) {
        // dir_stat.dirs 是子树的子目录数（不含自身），区间含自身 → 期望 len == d + 1
        if (!got || (uint64_t)len != d + 1) {
            std::printf("[check] 失败：区间内目录数 %u ≠ dir_stat dirs(%llu)+1\n",
                        len, (unsigned long long)d);
            rc = 1;
        } else {
            std::printf("[check] 通过：区间 %u 个目录 == dir_stat dirs(%llu) + 自身\n",
                        len, (unsigned long long)d);
        }
    }
    return rc;
}

int vol_ls_files(const std::string& snap_path, const std::string& path, int limit, bool json, int repeat,
                 bool with_size) {
    Snapshot s;
    if (!s.open(snap_path)) { std::fprintf(stderr, "[vol] 快照无效：%s\n", snap_path.c_str()); return 1; }
    if (with_size && !s.has_sizes) {
        std::fprintf(stderr,
            "[vol] 该快照没有 size 段（flags=0x%x，缺 bit8=0x100）—— 旧格式，--size 不可用。\n"
            "      请用 `prodb vol build <X:> --out <snap>` 重建（旧快照其余功能不受影响）。\n",
            (unsigned)s.hd->flags);
        return 3;
    }
    if (!s.children_ok) {
        std::fprintf(stderr,
            "[vol] 该快照没有 children 索引（flags=0x%x，缺 bit4=0x10）：%s\n"
            "      这是旧格式快照，--files 需要记录级的父子区间；请用 `prodb vol build` 重建。\n"
            "      （query/info 等旧功能不受影响，仍可正常使用。）\n",
            (unsigned)s.hd->flags, snap_path.c_str());
        return 3;
    }

    // ── delta 叠加（v3：parent 是真实父目录，窗口新建目录也是记录）──
    // 三件事在这里同时被解决：
    //   A) 新目录树按真实层级展开（kids 按 parent 分组，递归时自然带上前缀）；
    //   B) 建后删的 frn 不会出现在 overlay 里（sync 已按净额清零），计数与明细同源；
    //   C) 新目录树里的删除是 kind=2 记录，父链在 overlay 里，不会被摊平或漏掉。
    Delta d;
    const bool have_delta = d.load(snap_path) && d.journal_id == s.hd->journal_id;
    std::unordered_map<uint64_t, const Delta::Rec*> rec_of;
    std::unordered_map<uint64_t, std::vector<const Delta::Rec*>> kids;
    size_t ov_present = 0, ov_absent = 0;
    if (have_delta) {
        rec_of.reserve(d.recs.size() * 2 + 16);
        for (const auto& r : d.recs) rec_of[r.frn] = &r;
        for (const auto& r : d.recs) {
            if (r.kind == 2) { ++ov_absent; continue; }
            ++ov_present;
            if (r.name_len) kids[r.parent].push_back(&r);
        }
    }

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
        if (!nxt && have_delta) {
            const std::string f = fold(seg);
            auto kit = kids.find(cur);
            if (kit != kids.end())
                for (const Delta::Rec* r : kit->second)
                    if (r->kind == 1 && fold(d.name_of(*r)) == f) { nxt = r->frn; break; }
        }
        if (!nxt) { std::fprintf(stderr, "[ls] %s  <not found in snapshot>\n", path.c_str()); return 0; }
        cur = nxt;
    }

    const size_t N = (size_t)s.hd->n_records;
    const uint8_t* rec = s.m.base + s.hd->off_records;
    const uint8_t* attr_b = rec + N * 16;
    const uint8_t* noff_b = rec + N * 21;
    const uint8_t* nlen_b = noff_b + N * 4;
    const uint32_t* ord = s.child_ord();

    struct Frame { uint64_t frn; uint32_t pos, end, own_len; size_t hstart, kpos; };
    std::vector<Frame> stk;
    std::vector<uint64_t> handled;                 // 本帧里"快照子项命中 overlay"的 frn，避免重复补列
    std::string prefix, buf;
    buf.reserve(1u << 16);
    size_t emitted = 0, dirs_walked = 0, ov_newdir = 0;
    bool truncated = false, first_json = true, quiet = false;

    auto flush = [&]() {
        if (quiet) { buf.clear(); return; }
        if (buf.size() >= (1u << 20)) { std::fwrite(buf.data(), 1, buf.size(), stdout); buf.clear(); }
    };
    // --size 兜底：只有 delta 窗口内新增/改名的文件在快照里没有 size（快照还没收录），
    // 这些走一次 live stat（量很小）；快照记录一律用快照里的 size，保证与 bytes 一致。
    auto live_size = [&](const char* nm, size_t nl) -> uint64_t {
        if (!with_size) return 0;
        std::string full = path;
        if (!full.empty() && full.back() != '/' && full.back() != '\\') full += '/';
        full += prefix;
        full.append(nm, nl);
        std::wstring wf = u16_to_u8_roundtrip(full);        // utf8 -> utf16
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (GetFileAttributesExW(wf.c_str(), GetFileExInfoStandard, &fad))
            return ((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        return 0;
    };
    auto emit = [&](uint64_t frn, const char* nm, size_t nl, uint64_t size) -> bool {
        ++emitted;
        if (limit > 0 && emitted >= (size_t)limit) { truncated = true; }
        if (!quiet) {
            char num[24];
            const int nn = std::snprintf(num, sizeof num, "%llu", (unsigned long long)frn);
            if (json) {
                if (!first_json) buf.push_back(',');
                first_json = false;
                buf += "{\"frn\":";
                buf.append(num, (size_t)nn);
                buf += ",\"size\":";
                buf += std::to_string(size);
                buf += ",\"path\":\"";
                json_esc(buf, prefix.data(), prefix.size());
                json_esc(buf, nm, nl);
                buf += "\"}";
            } else {
                if (with_size) {                       // --size：<size>\t<path>
                    buf += std::to_string(size);
                    buf.push_back('\t');
                } else {                               // 默认：<frn>\t<path>
                    buf.append(num, (size_t)nn);
                    buf.push_back('\t');
                }
                buf.append(prefix);
                buf.append(nm, nl);
                buf.push_back('\n');
            }
        }
        return !truncated;
    };

    auto one_pass = [&]() -> size_t {
        emitted = 0; dirs_walked = 0; ov_newdir = 0; truncated = false; first_json = true;
        stk.clear(); handled.clear(); prefix.clear(); buf.clear();
        if (json && !quiet) buf += "{\"ok\":true,\"files\":[";
        uint32_t a0 = 0, c0 = 0;
        const bool root_snap = s.child_range(cur, &a0, &c0);
        stk.push_back({cur, a0, a0 + c0, 0, handled.size(), 0});
        if (!root_snap) stk.back().end = 0;
        while (!stk.empty()) {
            Frame& fr = stk.back();
            if (fr.pos < fr.end) {                                  // 快照子项
                const uint32_t ri = ord[fr.pos++];
                const uint64_t cfrn = rd64(rec + (size_t)ri * 8);
                const uint64_t ffrn = fr.frn;
                auto rit = rec_of.find(cfrn);
                if (rit != rec_of.end()) {
                    handled.push_back(cfrn);
                    const Delta::Rec* r = rit->second;
                    if (r->kind == 2) continue;                     // 已删除（目录连带子树）
                    if (r->parent != ffrn) continue;                // 挪到别的目录了，那边会列
                    const std::string nm = d.name_of(*r);
                    if (r->kind == 1) {                             // 目录（可能是改名/换父）
                        if (stk.size() < 256) {
                            ++dirs_walked;
                            prefix += nm;
                            prefix.push_back('/');
                            uint32_t a = 0, c = 0;
                            const bool ins = s.child_range(cfrn, &a, &c);
                            stk.push_back({cfrn, a, a + c, (uint32_t)(nm.size() + 1), handled.size(), 0});
                            if (!ins) stk.back().end = 0;
                        }
                    } else if (!emit(cfrn, nm.data(), nm.size(), live_size(nm.data(), nm.size()))) break;
                    flush();
                    continue;
                }
                const uint8_t at = attr_b[ri];
                const std::string nm = s.name_of(rd32(noff_b + (size_t)ri * 4),
                                                 rd16(nlen_b + (size_t)ri * 2));
                const size_t nl = nm.size();
                if ((at & 0x10) && stk.size() < 256) {              // 目录：下潜
                    ++dirs_walked;
                    prefix.append(nm);
                    prefix.push_back('/');
                    uint32_t a = 0, c = 0;
                    const bool ins = s.child_range(cfrn, &a, &c);
                    stk.push_back({cfrn, a, a + c, (uint32_t)(nl + 1), handled.size(), 0});
                    if (!ins) stk.back().end = 0;
                    continue;
                }
                if (!emit(cfrn, nm.data(), nl, s.size_of(ri))) break;
                flush();
                continue;
            }
            // 快照子项走完 → 补窗口新建/换父项（一次处理一个，目录要下潜）
            auto kit = kids.find(fr.frn);
            if (kit != kids.end() && fr.kpos < kit->second.size()) {
                const Delta::Rec* r = kit->second[fr.kpos++];
                bool seen = false;
                for (size_t k = fr.hstart; k < handled.size(); ++k)
                    if (handled[k] == r->frn) { seen = true; break; }
                if (seen) continue;                                  // 已在快照子项里处理过
                const std::string nm = d.name_of(*r);
                if (r->kind == 1) {
                    if (stk.size() >= 256) continue;
                    ++ov_newdir;
                    ++dirs_walked;
                    prefix += nm;
                    prefix.push_back('/');
                    uint32_t a = 0, c = 0;
                    const bool ins = s.child_range(r->frn, &a, &c);
                    stk.push_back({r->frn, a, a + c, (uint32_t)(nm.size() + 1), handled.size(), 0});
                    if (!ins) stk.back().end = 0;
                    continue;
                }
                if (!emit(r->frn, nm.data(), nm.size(), live_size(nm.data(), nm.size()))) break;
                flush();
                continue;
            }
            const uint32_t own = fr.own_len;
            stk.pop_back();
            prefix.resize(prefix.size() - own);
        }
        if (!quiet) {
            if (!buf.empty()) { std::fwrite(buf.data(), 1, buf.size(), stdout); buf.clear(); }
            if (json)
                std::printf("],\"count\":%zu,\"truncated\":%s}\n", emitted, truncated ? "true" : "false");
        }
        return emitted;
    };

    const int passes = repeat > 0 ? repeat : 1;
    double first_ms = 0, best_ms = 0;
    size_t n_files = 0;
    for (int k = 0; k < passes; ++k) {
        quiet = (k > 0);                       // 后续轮只计时不输出
        auto t0 = std::chrono::steady_clock::now();
        n_files = one_pass();
        auto t1 = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (k == 0) { first_ms = best_ms = ms; } else if (ms < best_ms) best_ms = ms;
        if (passes > 1) std::fprintf(stderr, "[ls] pass %d/%d: %.1f ms\n", k + 1, passes, ms);
    }

    if (truncated) std::fprintf(stderr, "[ls] --files 输出被 --limit %d 截断（truncated:true）\n", limit);
    std::fprintf(stderr, "[ls] --files: %zu 个文件（遍历目录 %zu）%s", n_files, dirs_walked,
                 truncated ? "  [截断]" : "");
    if (passes > 1) std::fprintf(stderr, "  耗时 pass1=%.1f ms 最好=%.1f ms", first_ms, best_ms);
    std::fprintf(stderr, "\n");
    if (have_delta)
        std::fprintf(stderr, "[ls] delta 叠加：overlay %zu 条（存在 %zu / 不存在 %zu），窗口新建目录 %zu 个（按真实层级展开）\n",
                     d.recs.size(), ov_present, ov_absent, ov_newdir);
    return 0;
}


// ───────────── `vol changed`：时间旅行——列出窗口内变化过的路径 ─────────────
// kinds_mask 位：1=new（快照无+overlay 有） 2=mod（快照有+overlay 存在） 4=del（overlay kind=2）
// 路径用 delta 的 parent 链 + 快照 dir tree 拼；窗口内新建目录按 overlay 递归（深度上限 256）。
// 拼不出的计入 unresolved（不静默丢）。
int vol_changed(const std::string& snap_path, int64_t since_unix, int64_t now_unix,
                unsigned kinds_mask, bool json, int limit) {
    Snapshot s;
    if (!s.open(snap_path)) { std::printf("[changed] 快照无效：%s\n", snap_path.c_str()); return 1; }
    Delta d;
    if (!d.load(snap_path)) {
        if (d.legacy_ignored)
            std::printf("[changed] 检测到旧版 delta（PVDLT003/002），已忽略；请 `vol sync` 重新生成 v4\n");
        else
            std::printf("[changed] 无 delta（还没 sync 过）\n");
        if (json)
            std::printf("{\"ok\":true,\"count\":0,\"window\":[%lld,%lld],\"items\":[],\"truncated\":false,\"unresolved\":0}\n",
                        (long long)since_unix, (long long)now_unix);
        return 0;
    }
    if (d.journal_id != s.hd->journal_id) {
        std::printf("[changed] delta 与快照 journal 不一致，忽略 delta（需重建/重 sync）\n");
        if (json)
            std::printf("{\"ok\":true,\"count\":0,\"window\":[%lld,%lld],\"items\":[],\"truncated\":false,\"unresolved\":0}\n",
                        (long long)since_unix, (long long)now_unix);
        return 0;
    }
    if (!d.has_events)
        std::fprintf(stderr,
            "[changed] 旧 delta 无事件日志（PVDLT00%d）：只能报 new/del/改名/移动，"
            "纯内容修改不可见；跑一次 `vol sync` 即升级到 v5 事件日志\n",
            d.legacy_v4 ? 4 : 3);

    FrnIndex ix;
    ix.build(s);                                     // 5.87M 条排序 ~0.25s，一次性
    const size_t N = (size_t)s.hd->n_records;
    const uint8_t* rec = s.m.base + s.hd->off_records;
    const uint8_t* attr_b = rec + N * 16;
    const uint8_t* noff_b = rec + N * 21;
    const uint8_t* nlen_b = noff_b + N * 4;
    auto snap_name = [&](uint32_t i) {
        return s.name_of(rd32(noff_b + (size_t)i * 4), rd16(nlen_b + (size_t)i * 2));
    };
    auto snap_parent = [&](uint32_t i) { return rd64(rec + (size_t)i * 8 + N * 8); };
    auto snap_isdir = [&](uint32_t i) { return (attr_b[i] & 0x10) != 0; };

    std::unordered_map<uint64_t, const Delta::Rec*> ov;   // overlay: frn->rec（窗口内新建目录的链）
    ov.reserve(d.recs.size() * 2 + 16);
    for (const auto& r : d.recs) ov[r.frn] = &r;

    struct Item { int64_t ts; int kind; std::string path; uint64_t frn; bool is_dir; };
    std::vector<Item> items;
    size_t unresolved = 0;

    // 由 frn 拼出卷内相对路径（不带盘符；与 path_of 同口径）。
    // 先看 overlay（窗口内新建/改名目录的真实父子链），再看快照记录；两处都拼不出 → false。
    auto resolve_frn = [&](uint64_t frn, std::string* out) -> bool {
        const Delta::Rec* rr = nullptr;
        auto oit = ov.find(frn);
        if (oit != ov.end()) rr = oit->second;       // kind=2 的 overlay 记录也保留着名字与父
        std::string nm;
        uint64_t cur = 0;
        if (rr) { nm = d.name_of(*rr); cur = rr->parent; }
        if (nm.empty()) {                            // overlay 没有 / 删除记录没有名字：从快照补
            uint32_t ii = 0;
            if (!ix.find(s, frn, &ii)) return false;
            nm = snap_name(ii);
            cur = snap_parent(ii);
        }
        std::vector<std::string> parts;
        parts.push_back(std::move(nm));
        for (int depth = 0; depth < 256; ++depth) {
            if (!cur) return false;
            if (cur == s.hd->root_frn) break;
            auto o2 = ov.find(cur);
            if (o2 != ov.end() && o2->second->kind != 2) {   // 窗口内新建/改名目录
                const Delta::Rec* pr = o2->second;
                std::string pn = d.name_of(*pr);
                if (pn.empty()) { uint32_t j = 0; if (ix.find(s, pr->frn, &j)) pn = snap_name(j); }
                if (pn.empty()) return false;
                parts.push_back(std::move(pn));
                cur = pr->parent;
                continue;
            }
            uint32_t j = 0;
            if (ix.find(s, cur, &j)) {                // 落进快照目录
                parts.push_back(snap_name(j));
                uint64_t p = snap_parent(j);
                if (p == cur) break;
                cur = p;
                continue;
            }
            return false;                             // 既不在快照也不在 overlay：无法定位
        }
        std::string path;
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            if (!path.empty()) path += '/';
            path += *it;
        }
        *out = std::move(path);
        return true;
    };

    // ── 每个 frn 只取一条：事件日志优先（能区分 rename / mod），overlay 兜底 ──
    // 事件日志是 v5 才有的：老 PVDLT004 没有 evs，这里自然退回 overlay 口径（无 mod 识别）。
    struct Hit { int64_t ts; int kind; };
    std::unordered_map<uint64_t, Hit> want;
    want.reserve(d.evs.size() + d.recs.size() + 16);
    for (const auto& e : d.evs) {
        if (e.ts < since_unix || e.ts > now_unix) continue;          // 窗口外
        const int kind = e.kind == 0 ? 2 : e.kind == 1 ? 1 : e.kind == 2 ? 4 : 8;
        want[e.frn] = {e.ts, kind};                                  // 0=mod 1=new 2=del 3=rename
    }
    for (const auto& rr : d.recs) {                                  // overlay 兜底（老 delta / 无事件）
        if (want.count(rr.frn)) continue;
        if (rr.ts < since_unix || rr.ts > now_unix) continue;
        int kind;
        if (rr.kind == 2) {
            kind = 4;                                                // del
        } else {
            uint32_t ii = 0;
            // overlay 只收"改变树形状"的记录，且与快照同父同名同类型的已被 sync 裁掉，
            // 所以剩下的"快照里有"必然是改名/移动 —— 不要谎报成 mod（mod 需要事件日志才可信）。
            kind = ix.find(s, rr.frn, &ii) ? 8 : 1;                   // 快照有=rename, 无=new
        }
        want[rr.frn] = {rr.ts, kind};
    }

    items.reserve(want.size());
    for (const auto& kv : want) {
        if (!(kinds_mask & (unsigned)kv.second.kind)) continue;
        std::string path;
        if (!resolve_frn(kv.first, &path)) { ++unresolved; continue; }
        bool is_dir = false;
        auto oit = ov.find(kv.first);
        if (oit != ov.end()) is_dir = (oit->second->kind == 1);
        else { uint32_t ii = 0; if (ix.find(s, kv.first, &ii)) is_dir = snap_isdir(ii); }
        items.push_back({kv.second.ts, kv.second.kind, std::move(path), kv.first, is_dir});
    }

    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {   // 最新在前
        if (a.ts != b.ts) return a.ts > b.ts;
        return a.path < b.path;
    });
    const size_t total = items.size();
    bool truncated = false;
    if (limit > 0 && (size_t)limit < items.size()) { items.resize((size_t)limit); truncated = true; }

    auto kind_name = [](int k) -> const char* {
        switch (k) { case 1: return "new"; case 2: return "mod"; case 4: return "del"; case 8: return "rename"; }
        return "?";
    };
    if (json) {
        std::string o;
        o.reserve(256 + items.size() * 128);
        char hdr[192];
        std::snprintf(hdr, sizeof hdr,
                      "{\"ok\":true,\"count\":%zu,\"window\":[%lld,%lld],\"items\":[",
                      items.size(), (long long)since_unix, (long long)now_unix);
        o += hdr;
        for (size_t i = 0; i < items.size(); ++i) {
            const Item& it = items[i];
            if (i) o.push_back(',');
            char b[80];
            std::snprintf(b, sizeof b, "{\"ts\":%lld,\"kind\":\"%s\",\"path\":\"",
                          (long long)it.ts, kind_name(it.kind));
            o += b;
            json_esc(o, it.path.data(), it.path.size());
            char frnhex[24];
            std::snprintf(frnhex, sizeof frnhex, "%llx", (unsigned long long)it.frn);
            o += "\",\"frn\":\"0x";
            o += frnhex;
            o += "\",\"is_dir\":";
            o += it.is_dir ? "true" : "false";
            o += "}";
        }
        char tail[128];
        std::snprintf(tail, sizeof tail, "],\"truncated\":%s,\"unresolved\":%zu}\n",
                      truncated ? "true" : "false", unresolved);
        o += tail;
        std::fwrite(o.data(), 1, o.size(), stdout);
    } else {
        for (const Item& it : items)
            std::printf("%lld %s %s%s\n", (long long)it.ts, kind_name(it.kind),
                        it.path.c_str(), it.is_dir ? "/" : "");
        std::printf("-- %zu 条%s%s\n", total, total ? "" : "（窗口内无变更）",
                    truncated ? " [truncated]" : "");
    }
    if (unresolved)
        std::fprintf(stderr, "[changed] 无法定位 %zu 条（父链既不在快照也不在 overlay，已计入 unresolved）\n",
                     unresolved);
    return 0;
}


// 影子抽检：随机抽若干目录，用文件系统实际遍历核对 dir_stat
std::wstring to_wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

#ifdef _WIN32
namespace {
// FILE_ID_BOTH_DIR_INFORMATION（FileInformationClass = 37）：一次调用带回整目录的
// 属性 + 文件 ID + 名字，省掉"每个文件开一次句柄"（这是 verify 的主要开销）。
struct FidBothDirInfo {
    ULONG    NextEntryOffset;
    ULONG    FileIndex;
    LONGLONG CreationTime, LastAccessTime, LastWriteTime, ChangeTime;
    LONGLONG EndOfFile, AllocationSize;
    ULONG    FileAttributes;
    ULONG    FileNameLength;
    ULONG    EaSize;
    CHAR     ShortNameLength;
    WCHAR    ShortName[12];
    LONGLONG FileId;
    WCHAR    FileName[1];
};
struct IoStatusBlockLocal { void* Status; void* Information; };   // mingw 的 windows.h 不导出 IO_STATUS_BLOCK
using NtQueryDirFn = LONG (NTAPI*)(HANDLE, HANDLE, void*, void*, IoStatusBlockLocal*, void*, ULONG, ULONG, BOOLEAN, void*, BOOLEAN);

inline NtQueryDirFn nt_query_dir() {
    static NtQueryDirFn fn = []() -> NtQueryDirFn {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        return nt ? (NtQueryDirFn)GetProcAddress(nt, "NtQueryDirectoryFile") : nullptr;
    }();
    return fn;
}

struct DirEnt { DWORD attr; uint64_t id; std::wstring name; };

// 兜底枚举：批量接口返回 0 条但目录其实非空时用（FindFirstFile + 逐条取 id）。
// 只在极少数目录上触发，不影响整体速度。
bool list_dir_fallback(const std::wstring& dir, std::vector<DirEnt>* out) {
    out->clear();
    std::wstring native = dir;
    for (auto& c : native) if (c == L'/') c = L'\\';
    std::wstring pat = (native.size() > 240 ? L"\\\\?\\" + native : native) + L"\\*";
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW(pat.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        uint64_t id = 0;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            std::wstring full = native;
            if (!full.empty() && full.back() != L'\\') full += L'\\';
            full += name;
            HANDLE hf = CreateFileW(full.c_str(), 0,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION bi{};
                if (GetFileInformationByHandle(hf, &bi))
                    id = (((uint64_t)bi.nFileIndexHigh << 32) | bi.nFileIndexLow) & 0xFFFFFFFFFFFFull;
                CloseHandle(hf);
            }
        }
        out->push_back({fd.dwFileAttributes, id, name});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return true;
}

// 整目录一次读回；id 是 FRN 低 48 位（不含序列号），与索引侧掩码后比较
bool list_dir_bulk(const std::wstring& dir, std::vector<DirEnt>* out) {
    out->clear();
    std::wstring native = dir;
    for (auto& c : native) if (c == L'/') c = L'\\';
    const std::wstring path = (native.size() > 240) ? (L"\\\\?\\" + native) : native;
    HANDLE h = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    NtQueryDirFn fn = nt_query_dir();
    if (!fn) { CloseHandle(h); return false; }
    static thread_local std::vector<uint8_t> buf(256 * 1024);
    bool restart = true;
    int calls = 0;
    for (;;) {
        IoStatusBlockLocal iosb{};
        const LONG st = fn(h, nullptr, nullptr, nullptr, &iosb, buf.data(), (ULONG)buf.size(),
                           37 /* FileIdBothDirectoryInformation */, FALSE, nullptr, restart ? TRUE : FALSE);
        restart = false;
        // NTSTATUS：0x80000006 = STATUS_NO_MORE_FILES（正常结束）；
        // 0x80000005 = STATUS_BUFFER_OVERFLOW（还有数据，继续读）；其余负值才是错误
        if ((ULONG)st == 0x80000006u) break;
        if ((ULONG)st != 0x80000005u && st < 0) { CloseHandle(h); return false; }
        const size_t got = (size_t)(uintptr_t)iosb.Information;
        size_t off = 0;
        // 边界用"固定头长度 + 名字长度"，不能用 sizeof(结构)：
        // sizeof 含 FileName[1] 的尾部对齐填充（112B），会把名字短的条目（104B 级）判成越界而漏掉。
        while (off + 104 <= got) {
            const auto* e = (const FidBothDirInfo*)(buf.data() + off);
            if (off + 104 + (size_t)e->FileNameLength > got) break;
            const std::wstring name(e->FileName, e->FileNameLength / sizeof(WCHAR));
            if (name != L"." && name != L"..")
                out->push_back({e->FileAttributes, (uint64_t)e->FileId & 0xFFFFFFFFFFFFull, name});
            if (!e->NextEntryOffset) break;
            off += e->NextEntryOffset;
        }
    }
    CloseHandle(h);
    return true;
}
}  // namespace
#endif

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
    FrnIndex ix;                      // path_of 要用（快照已按 frn 排序，构建≈线性扫描）
    ix.build(s);
    // 别名归属核对用：记录号低 48 位（升序，懒建）。批量枚举给的是不含序列号的 FileId，
    // 而快照 frn 是 (seq<<48|recno)，所以统一掩码到 48 位再二分。
    std::vector<uint64_t> recnos;
    auto recno_exists = [&](uint64_t id) -> bool {
        if (recnos.empty()) {
            const size_t n = (size_t)s.hd->n_records;
            recnos.resize(n);
            const uint8_t* fr = s.m.base + s.hd->off_records;
            for (size_t i = 0; i < n; ++i) recnos[i] = rd64(fr + i * 8) & 0xFFFFFFFFFFFFull;
            std::sort(recnos.begin(), recnos.end());
        }
        return std::binary_search(recnos.begin(), recnos.end(), id);
    };
    std::mt19937 rng(20261203);
    std::uniform_int_distribution<size_t> pick(0, n_dirs ? n_dirs - 1 : 0);
    int checked = 0, mismatch = 0, n_drift = 0, n_attributed = 0, skipped_reparse = 0, unreachable = 0, link_explained = 0;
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
        uint64_t walk_files = 0;          // 目录条目数（含硬链接）
        uint64_t uniq_files = 0;          // 唯一 file id 数（= 索引口径）
        std::unordered_set<uint64_t> fids;
        std::vector<uint64_t> fids_vec;   // 供"这些文件是否在索引里"核对
        size_t seen = 0;
        std::error_code ec;
        std::wstring wpath = to_wide(p);
        std::vector<std::wstring> dir_stack;
        dir_stack.push_back(wpath);
        std::vector<DirEnt> ents;
        while (!dir_stack.empty()) {
            const std::wstring cur = dir_stack.back();
            dir_stack.pop_back();
            if (!list_dir_bulk(cur, &ents)) { ++unreachable; continue; }
            if (ents.empty()) list_dir_fallback(cur, &ents);   // 批量接口异常时兜底
            for (const auto& e : ents) {
                if (e.attr & FILE_ATTRIBUTE_REPARSE_POINT) {              // 不进 junction/symlink
                    if (e.attr & FILE_ATTRIBUTE_DIRECTORY) ++skipped_reparse;
                    continue;
                }
                if (e.attr & FILE_ATTRIBUTE_DIRECTORY) {
                    dir_stack.push_back(cur + L"\\" + e.name);
                    continue;
                }
                if (++seen > 500000) { dir_stack.clear(); break; }
                ++walk_files;
                if (fids.insert(e.id).second) { ++uniq_files; fids_vec.push_back(e.id); }
            }
        }
        if (walk_files == 0 && idx_files > 0) {
            DWORD probe = GetFileAttributesW(wpath.c_str());
            if (probe == INVALID_FILE_ATTRIBUTES) { ++unreachable; continue; }   // 打不开，不算差异
        }
        ++checked;
        if (walk_files != uniq_files) ++link_explained;      // 有硬链接，已按唯一 id 收敛
        const long long residual = (long long)uniq_files - (long long)idx_files;
        long long left = residual;                       // 扣掉硬链接别名后的残差
        if (residual != 0) {
            // ① 这些文件是否其实在索引里、只是挂在别的父目录（硬链接别名/pnpm store）？
            uint64_t in_index = 0;
            for (uint64_t f : fids_vec) if (recno_exists(f)) ++in_index;
            const long long attributed = (long long)in_index - (long long)idx_files;
            left = residual - (attributed > 0 ? attributed : 0);
            // ② 剩下的若很小 = 快照之后增删（时间漂移），阈值 max(2, 0.5%)
            const uint64_t thr = std::max<uint64_t>(2, idx_files / 200);
            const bool drift = (uint64_t)std::llabs(left) <= thr;
            const char* kind = (attributed > 0 && left == 0) ? "hardlink"
                             : (drift ? "drift" : "DIFF ");
            if (attributed > 0 && left == 0) ++n_attributed;
            else if (drift) ++n_drift;
            else ++mismatch;
            std::printf("[%-8s] %-52s index=%-7llu 条目=%-6llu 唯一=%-6llu 在索引=%-6llu 残差=%+lld\n",
                        kind, p.c_str(),
                        (unsigned long long)idx_files, (unsigned long long)walk_files,
                        (unsigned long long)uniq_files, (unsigned long long)in_index, left);
        }
        // 合计用"扣掉别名后的口径"：否则像 Arknights/tmp/i15a（39,635 个别名）这种目录
        // 会把抽样合计拉成几百倍，看不到真实残差
        sum_index += idx_files;
        sum_walk  += (uint64_t)((long long)idx_files + (left > 0 ? left : 0));
    }
    std::printf("[verify] 抽样 %d/%zu（%.3f%%)  真差异 %d，硬链接别名 %d，时间漂移 %d，含硬链接 %d，跳过重解析点 %d，不可达 %d\n",
                checked, n_dirs, sample_pct, mismatch, n_attributed, n_drift, link_explained,
                skipped_reparse, unreachable);
    std::printf("[verify] 合计 index=%llu  唯一 file id=%llu（残差 %+.2f%%）\n",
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

double vol_rss_mb() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc));
    return (double)pmc.WorkingSetSize / 1048576.0;
}

// 查询实现。bytes/bytes_ok 非空时顺带给出子树总字节（dir_stat 第 4 列，快照构建时累加）。
// 注意：bytes 来自快照本身，**不含 delta 窗口内的新增/修改**（delta 不存 size）；窗口内新建的
// 目录在快照里没有记录，此时 bytes_ok=false。
static int vol_query_impl(const std::string& snap_path, const std::string& path, VolCounts* out,
                          bool do_prefetch, double* prefetch_ms,
                          uint64_t* bytes, bool* bytes_ok) {
    Snapshot s;
    if (!s.open(snap_path, do_prefetch)) { std::printf("[vol] 快照无效：%s\n", snap_path.c_str()); return 1; }
    if (prefetch_ms) *prefetch_ms = s.prefetch_ms;

    // delta（同进程按路径缓存；journal 必须与快照一致）
    static std::string cached_for;
    static Delta cached;
    static bool have = false;
    if (cached_for != snap_path) { have = cached.load(snap_path); cached_for = snap_path; }
    const bool use = have && cached.journal_id == s.hd->journal_id;
    std::unordered_map<uint64_t, std::vector<const Delta::Rec*>> kids;
    if (use)
        for (const auto& r : cached.recs)
            if (r.kind != 2 && r.name_len) kids[r.parent].push_back(&r);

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
        if (!nxt && use) {                          // 窗口内新建目录也能解析（与 --files 同源）
            const std::string f = fold(seg);
            auto kit = kids.find(cur);
            if (kit != kids.end())
                for (const Delta::Rec* r : kit->second)
                    if (r->kind == 1 && fold(cached.name_of(*r)) == f) { nxt = r->frn; break; }
        }
        if (!nxt) { out->found = false; return 0; }
        cur = nxt;
    }
    uint64_t f = 0, d = 0, b = 0;
    if (s.dir_counts(cur, &f, &d, &b)) {            // 快照目录：基线 + 全量重算的计数
        if (bytes) *bytes = b;
        if (bytes_ok) *bytes_ok = s.has_sizes;
        if (use) {
            int64_t df = 0, dd = 0;
            if (cached.counts(cur, &df, &dd)) {
                int64_t nf = (int64_t)f + df, nd = (int64_t)d + dd;
                f = (uint64_t)(nf < 0 ? 0 : nf);
                d = (uint64_t)(nd < 0 ? 0 : nd);
            }
        }
        out->files = f; out->dirs = d; out->found = true;
        return 0;
    }
    if (!use) return 0;                             // 快照没有、也没 delta → not found

    // 窗口内新建目录：基线 0，子树计数直接走 overlay（和 --files 同一份数据）
    std::vector<uint64_t> dir_frns;                 // 懒建：快照里的目录 frn（仅此分支，~60ms）
    auto is_snap_dir = [&](uint64_t x) {
        if (dir_frns.empty()) {
            dir_frns.resize((size_t)s.hd->n_dirs);
            for (size_t k = 0; k < (size_t)s.hd->n_dirs; ++k) dir_frns[k] = rd64(s.dtree() + k * 24 + 16);
            std::sort(dir_frns.begin(), dir_frns.end());
        }
        return std::binary_search(dir_frns.begin(), dir_frns.end(), x);
    };
    uint64_t nf = 0, nd = 0;
    struct Item { uint64_t frn; int depth; };
    std::vector<Item> walk;
    walk.push_back({cur, 0});
    size_t seen = 0;
    while (!walk.empty() && seen++ < 1000000) {
        const uint64_t fn = walk.back().frn;
        const int depth = walk.back().depth;
        walk.pop_back();
        auto kit = kids.find(fn);
        if (kit == kids.end()) continue;
        for (const Delta::Rec* r : kit->second) {
            if (r->kind == 1) {
                if (is_snap_dir(r->frn)) {          // 快照目录被挪进来：整棵子树按快照计数
                    uint64_t sf = 0, sd = 0;
                    if (s.dir_counts(r->frn, &sf, &sd)) { nf += sf; nd += 1 + sd; continue; }
                }
                ++nd;
                if (depth < 128) walk.push_back({r->frn, depth + 1});
            } else {
                ++nf;
            }
        }
    }
    out->files = nf; out->dirs = nd; out->found = true;
    if (bytes) *bytes = 0;                          // overlay 目录：delta 没有 size 信息
    if (bytes_ok) *bytes_ok = false;
    return 0;
}

int vol_query(const std::string& snap_path, const std::string& path, VolCounts* out,
              bool do_prefetch, double* prefetch_ms) {
    return vol_query_impl(snap_path, path, out, do_prefetch, prefetch_ms, nullptr, nullptr);
}

// 给 `vol query --json` 用的扩展入口（VolCounts 在 volindex.hpp 里不能改字段，所以另开一个）
int vol_query_bytes(const std::string& snap_path, const std::string& path, VolCounts* out,
                    uint64_t* bytes, bool* bytes_ok) {
    return vol_query_impl(snap_path, path, out, false, nullptr, bytes, bytes_ok);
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
    for (uint32_t k = 0; k < s.hd->n_blocks; ++k)
        if (rd32(s.m.base + s.hd->off_blockidx + k * 16 + 8) % 4096 == 0) ++aligned;
    std::printf("dirstat    blocks=%u, 4KB 对齐 %d/%u, flags=0x%x\n",
                s.hd->n_blocks, aligned, s.hd->n_blocks, s.hd->flags);
    if (s.has_sizes)
        std::printf("sizes      有  %.2f MB（%llu 条 u64 @0x%llx）  dir_stat 第4列=子树字节\n",
                    (double)s.hd->n_records * 8.0 / 1048576.0,
                    (unsigned long long)s.hd->n_records, (unsigned long long)s.off_sizes_v);
    else
        std::printf("sizes      无（flags=0x%x 是旧格式：`ls --size` 不可用，`query --json` 无 bytes）\n",
                    (unsigned)s.hd->flags);
    std::printf("children   %s", s.children_ok ? "有" : "无（旧快照，--files 不可用）");
    if (s.children_ok)
        std::printf("  索引=%.2f MB（%llu 条 u32） dirchild=%.2f MB（%llu 目录 × 8B） @0x%llx/0x%llx",
                    (double)s.hd->n_records * 4.0 / 1048576.0,
                    (unsigned long long)s.hd->n_records,
                    (double)s.hd->n_dirs * 8.0 / 1048576.0,
                    (unsigned long long)s.hd->n_dirs,
                    (unsigned long long)s.off_children_v, (unsigned long long)s.off_dirchild_v);
    std::printf("\n");
    if (s.names_fc) {
        std::printf("names      frontcoded  %.2f MB  检查点=%s", (double)s.hd->len_names / 1048576.0,
                    s.names_ckpt ? "有" : "无（旧 0x35，解码 ≤63 步）");
        if (s.names_ckpt)
            std::printf("  %.2f MB（%u 组 × %uB） @0x%llx",
                        (double)s.ckpt_ngroups * (s.ckpt_u32 ? 4.0 : 2.0) / 1048576.0,
                        s.ckpt_ngroups, s.ckpt_u32 ? 4u : 2u, (unsigned long long)s.off_nameckpt);
        std::printf("\n");
    }
    Delta d;
    if (d.load(snap_path))
        std::printf("delta      v5  记录 %zu 条 / 计数 %zu 条 / 事件 %zu 条, to_usn=%lld (+%lld), 窗口 [%lld,%lld] unix\n",
                    d.recs.size(), d.cnts.size(), d.evs.size(), (long long)d.to_usn,
                    (long long)(d.to_usn - s.hd->base_usn),
                    (long long)d.win_start, (long long)d.win_end);
    else if (d.legacy_ignored)
        std::printf("delta      旧版（PVDLT003/002），已忽略；跑 `vol sync` 升级到 v5\n");
    else
        std::printf("delta      (无，计数完全来自快照)\n");
    std::printf("rss        %.1f MB (mmap 未预读)\n", vol_rss_mb());
    return 0;
}


#else

int vol_verify(const std::string&, const std::string&, double, int) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_sync(const std::string&, const std::string&, bool) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_ls(const std::string&, const std::string&, int, bool) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_ls_files(const std::string&, const std::string&, int, bool, int, bool) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_subtree(const std::string&, const std::string&, bool) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_lag(const std::string&, const std::string&) { std::printf("[vol] 本平台不支持\n"); return 2; }
int vol_changed(const std::string&, int64_t, int64_t, unsigned, bool, int) {
    std::printf("[vol] 本平台不支持\n"); return 2;
}

int vol_query(const std::string&, const std::string&, VolCounts*, bool, double*) {
    std::printf("[vol] 本平台不支持\n");
    return 2;
}
double vol_rss_mb() { return 0.0; }
int vol_query_bytes(const std::string&, const std::string&, VolCounts*, uint64_t*, bool*) {
    std::printf("[vol] 本平台不支持\n");
    return 2;
}
int vol_info(const std::string&) {
    std::printf("[vol] 本平台不支持\n");
    return 2;
}

#endif

} // namespace prodb
