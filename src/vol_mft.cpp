// vol_mft.cpp —— 直接读卷的 $MFT 并解析 FILE 记录（拿 size / mtime / 名字 / 父目录）
//
// 为什么不用 ENUM_USN_DATA：USN_RECORD 里没有 size，时间戳实测也全 0（见 docs/design §2）。
// $MFT 的每个 FILE 记录里有：
//   0x10 $STANDARD_INFORMATION → 修改时间
//   0x30 $FILE_NAME            → 父目录 FRN + 名字 + 命名空间
//   0x80 $DATA                 → 文件大小（非常驻属性头里的 RealSize）
//
// 两条入口：
//   mft_scan        全量（含名字，UTF-16→UTF-8），给探针/校验用；
//   mft_scan_sizes  只要 frn/size/mtime/attr，不碰名字池（构建期主用：省 5.5M 次转码 + 名字内存）。
#include "vol_mft.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

namespace projdb {
namespace {

#ifdef _WIN32

double now_s() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }
uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }

std::string u16_to_u8(const uint8_t* p, size_t chars) {
    if (!chars) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), (int)chars,
                                nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), (int)chars,
                        s.data(), n, nullptr, nullptr);
    return s;
}

// 应用 update sequence array 修复（每个扇区的末两字节被替换过）。
// 扇区大小必须用卷实际的 BytesPerSector：4Kn 卷（4096B 扇区）上仍按 512 假设，会把记录
// 中间的数据当成校验位改写，整条记录报废。USN 不匹配说明记录不完整 → 返回 false 丢弃。
bool apply_fixups(uint8_t* rec, size_t rec_size, uint32_t sector) {
    const uint16_t usa_off = rd16(rec + 4);
    const uint16_t usa_cnt = rd16(rec + 6);
    if (!usa_cnt || !sector || usa_cnt > 256) return false;
    if ((size_t)usa_off + (size_t)usa_cnt * 2 > rec_size) return false;
    if ((uint64_t)(usa_cnt - 1) * sector > rec_size) return false;   // 与记录长度不自洽
    const uint16_t usn = rd16(rec + usa_off);
    for (uint16_t i = 1; i < usa_cnt; ++i) {
        // 扇区末尾**两字节**（pos = i*sector - 2）被换成 USN。旧实现按 i*sector 取/写，
        // 整整偏了 2 字节：校验永远不匹配 → 修复从没生效过；而且就算匹配会上写坏跨界的数据。
        const size_t pos = (size_t)i * sector;
        if (pos < 2 || pos > rec_size) break;
        if (rd16(rec + pos - 2) != usn) return false;
        std::memcpy(rec + pos - 2, rec + usa_off + i * 2, 2);
    }
    return true;
}


struct Run { uint64_t lcn = 0, clusters = 0; };

// 解析 $MFT 自己的 $DATA runlist（碎片化 MFT 必须按 run 读，不能假定连续）
bool parse_runs(const uint8_t* v, size_t len, std::vector<Run>* runs) {
    runs->clear();
    size_t i = 0;
    int64_t lcn = 0;
    while (i < len) {
        const uint8_t h = v[i++];
        if (h == 0) break;
        const int len_bytes = h & 0x0F;
        const int off_bytes = h >> 4;
        if (len_bytes == 0 || i + len_bytes + off_bytes > len) break;
        uint64_t clusters = 0;
        for (int b = 0; b < len_bytes; ++b) clusters |= (uint64_t)v[i++] << (8 * b);
        int64_t delta = 0;
        for (int b = 0; b < off_bytes; ++b) delta |= (int64_t)v[i++] << (8 * b);
        if (off_bytes && (v[i - 1] & 0x80)) delta |= -((int64_t)1 << (8 * off_bytes));   // 符号扩展
        lcn += delta;
        if (lcn >= 0 && clusters) runs->push_back({(uint64_t)lcn, clusters});
    }
    return !runs->empty();
}

struct Parsed {
    bool ok = false;
    uint64_t parent = 0, size = 0, mtime = 0;
    uint64_t base = 0;            // 扩展记录：基记录的 FRN（0 = 自己就是基记录）
    std::string name;
    uint16_t flags = 0;
    uint32_t attributes = 0;      // $STANDARD_INFORMATION 里的 FILE_ATTRIBUTE_*
    std::vector<Run> data_runs;   // 无名 $DATA 的 runlist（只有 $MFT 自己用得上）
    bool has_size = false;
};

Parsed parse_record(const uint8_t* raw, size_t rec_size, uint32_t sector, bool want_name) {
    Parsed r;
    if (rec_size < 48) return r;
    if (std::memcmp(raw, "FILE", 4) != 0) return r;     // 空洞/未用
    uint8_t buf[4096];
    if (rec_size > sizeof(buf)) rec_size = sizeof(buf);
    std::memcpy(buf, raw, rec_size);
    if (!apply_fixups(buf, rec_size, sector)) return r;

    const uint16_t flags = rd16(buf + 0x16);
    if (!(flags & 0x0001)) return r;                    // 未被使用的记录
    const uint64_t base_ref_full = rd64(buf + 0x20);
    const uint64_t base_ref = base_ref_full & 0x0000FFFFFFFFFFFFull;
    if (base_ref != 0) {
        // 扩展记录：名字/父目录一律在基记录里，只有属性可能溢出到这里。
        // 取名字的模式直接跳过；取 size 的模式继续解析，记到基记录头上（实测有 3GB 的
        // .pack 就整条 $DATA 落在扩展记录里，跳过会让子树字节数少 2.8GB）。
        // 注意 base 必须保留**完整 64 位**（seq<<48|recno），否则和 ENUM 的 frn 对不上。
        if (want_name) return r;
        r.base = base_ref_full;
    }

    uint16_t off = rd16(buf + 0x14);
    int guard = 0;
    while ((size_t)off + 8 <= rec_size && guard++ < 64) {
        const uint32_t type = rd32(buf + off);
        if (type == 0xFFFFFFFFu) break;
        const uint32_t len = rd32(buf + off + 4);
        if (len < 16 || off + len > rec_size) break;
        const uint8_t non_resident = buf[off + 8];
        const uint16_t name_len = buf[off + 9];

        if (type == 0x10 && !non_resident) {             // 标准信息：修改时间 + 属性位
            const uint16_t voff = rd16(buf + off + 0x14);
            if ((size_t)off + voff + 16 <= rec_size) r.mtime = rd64(buf + off + voff + 8);
            if ((size_t)off + voff + 0x24 <= rec_size) r.attributes = rd32(buf + off + voff + 0x20);
        } else if (type == 0x30 && !non_resident && want_name) {   // 文件名
            const uint16_t voff = rd16(buf + off + 0x14);
            const uint8_t* v = buf + off + voff;
            if ((size_t)off + voff + 0x42 <= rec_size) {
                const uint8_t nlen = v[0x40];
                const uint8_t ns = v[0x41];
                // 0=POSIX 1=Win32 2=DOS 3=Win32&DOS：优先 1，其次 3
                const bool prefer = (r.name.empty() || ns == 1);
                if (prefer && nlen && off + voff + 0x42 + (size_t)nlen * 2 <= rec_size) {
                    r.parent = rd64(v);      // 父引用保留完整 64 位（seq<<48|recno），与 ENUM/USN 同编码
                    r.name = u16_to_u8(v + 0x42, nlen);
                }
            }
        } else if (type == 0x80 && name_len == 0) {      // 无名数据流 = 文件大小
            if (non_resident) {
                if ((size_t)off + 0x38 <= rec_size) {
                    r.size = rd64(buf + off + 0x30);     // RealSize
                    r.has_size = true;
                }
                const uint16_t roff = rd16(buf + off + 0x20);
                if (roff && off + roff < rec_size)
                    parse_runs(buf + off + roff, rec_size - (off + roff), &r.data_runs);
            } else {
                const uint32_t vlen = rd32(buf + off + 0x10);
                r.size = vlen;
                r.has_size = true;
            }
        }
        off = (uint16_t)(off + len);
    }
    r.flags = flags;
    r.ok = want_name ? !r.name.empty() : true;
    return r;
}

// 记录里的 64 位 FRN = (序列号 << 48) | 记录号。ENUM_USN_DATA / USN_RECORD 用的就是这一编码，
// 两边才能按 frn 直接对齐；只取 0x2C 处的记录号（旧实现）在 join 时 100% 对不上。
inline uint64_t rec_frn(const uint8_t* rec) {
    const uint64_t seq = rd16(rec + 0x10);
    const uint64_t recno = rd32(rec + 0x2C);
    return (seq << 48) | (recno & 0x0000FFFFFFFFFFFFull);
}

// 读卷并逐条回调。on_rec(frn, Parsed&) 由调用方决定怎么落。
template <class Sink>
bool scan_impl(const std::string& volume, MftStats* st, uint64_t limit_bytes, bool verbose,
               bool want_name, Sink&& on_rec) {
    if (!st) return false;
    *st = MftStats{};

    std::wstring dev = L"\\\\.\\";
    dev.push_back((wchar_t)volume[0]);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        std::printf("[mft] 打不开卷 %s（err=%lu）\n", volume.c_str(), GetLastError());
        return false;
    }

    NTFS_VOLUME_DATA_BUFFER nv{};
    DWORD ret = 0;
    if (!DeviceIoControl(h, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &nv, sizeof(nv), &ret, nullptr)) {
        std::printf("[mft] FSCTL_GET_NTFS_VOLUME_DATA 失败 err=%lu\n", GetLastError());
        CloseHandle(h);
        return false;
    }
    const uint64_t rec_size = nv.BytesPerFileRecordSegment ? nv.BytesPerFileRecordSegment : 1024;
    const uint32_t sector   = nv.BytesPerSector ? nv.BytesPerSector : 512;
    const uint64_t mft_off  = (uint64_t)nv.MftStartLcn.QuadPart * nv.BytesPerCluster;
    uint64_t       mft_len  = (uint64_t)nv.MftValidDataLength.QuadPart;
    if (limit_bytes && mft_len > limit_bytes) mft_len = limit_bytes;
    std::printf("[mft] rec=%lluB sector=%uB offset=%.0fMB len=%.0fMB\n",
                (unsigned long long)rec_size, sector, mft_off / 1048576.0, mft_len / 1048576.0);

    // ── 先读记录 0，拿 $MFT 自己的 $DATA runlist（MFT 会碎片化，不能假定连续）──
    std::vector<Run> runs;
    {
        std::vector<uint8_t> first((size_t)rec_size);
        LARGE_INTEGER p0; p0.QuadPart = (LONGLONG)mft_off;
        SetFilePointerEx(h, p0, nullptr, FILE_BEGIN);
        DWORD got0 = 0;
        if (ReadFile(h, first.data(), (DWORD)rec_size, &got0, nullptr) && got0 == rec_size) {
            Parsed r0 = parse_record(first.data(), (size_t)rec_size, sector, false);
            runs = r0.data_runs;
        }
    }
    if (runs.empty()) {
        runs.push_back({(uint64_t)nv.MftStartLcn.QuadPart, mft_len / nv.BytesPerCluster});
        std::printf("[mft] 记录0 没解析出 runlist，退回连续读（若碎片化会大量跳过）\n");
    }
    {
        uint64_t clusters = 0;
        for (auto& r : runs) clusters += r.clusters;
        std::printf("[mft] MFT 分片 %zu 段，共 %.0f MB\n", runs.size(),
                    (double)clusters * nv.BytesPerCluster / 1048576.0);
        if (verbose && runs.size() > 1) {
            for (size_t k = 0; k < runs.size() && k < 8; ++k)
                std::printf("[mft]   run%zu lcn=%llu clusters=%llu\n", k,
                            (unsigned long long)runs[k].lcn, (unsigned long long)runs[k].clusters);
        }
    }

    const size_t CHUNK = 16u << 20;
    std::vector<uint8_t> buf(CHUNK + (size_t)rec_size);
    uint64_t done = 0;
    const double t0 = now_s();
    uint64_t mark = 0;
    for (const auto& run : runs) {
        if (limit_bytes && done >= limit_bytes) break;
        LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)(run.lcn * nv.BytesPerCluster);
        if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) break;
        uint64_t remain = run.clusters * nv.BytesPerCluster;
        size_t carry = 0;
        while (remain > 0) {
            if (limit_bytes && done >= limit_bytes) break;
            DWORD got = 0;
            DWORD want = (DWORD)std::min<uint64_t>(CHUNK, remain);
            if (!ReadFile(h, buf.data() + carry, want, &got, nullptr) || got == 0) break;
            remain -= got;
            done += got;
            const size_t total = carry + got;
            size_t off = 0;
            for (; off + rec_size <= total; off += rec_size) {
                const uint8_t* rec = buf.data() + off;
                ++st->records;
                Parsed p = parse_record(rec, (size_t)rec_size, sector, want_name);
                if (!p.ok) { ++st->skipped; continue; }
                if (p.base) {                     // 扩展记录：属性归到基记录，不算独立文件
                    ++st->ext;
                    on_rec(p.base, p);
                    continue;
                }
                if (p.flags & 0x0002) ++st->dirs;
                else { ++st->files; st->bytes += p.size; if (!p.has_size) ++st->empty_size; }
                on_rec(rec_frn(rec), p);
            }
            carry = total - off;
            if (carry) std::memmove(buf.data(), buf.data() + off, carry);
            if (verbose && st->records - mark >= 2000000) {
                mark = st->records;
                std::printf("[mft] %llu 槽位 (%.0fs)\n", (unsigned long long)st->records, now_s() - t0);
            }
        }
    }
    CloseHandle(h);
    if (verbose)
        std::printf("[mft] 槽位=%llu 有效=%llu dirs=%llu files=%llu bytes=%.1fGB 跳过=%llu 无size=%llu  %.1fs\n",
                    (unsigned long long)st->records, (unsigned long long)(st->records - st->skipped),
                    (unsigned long long)st->dirs, (unsigned long long)st->files,
                    (double)st->bytes / 1073741824.0,
                    (unsigned long long)st->skipped, (unsigned long long)st->empty_size, now_s() - t0);
    return true;
}

#endif // _WIN32

} // namespace

#ifdef _WIN32

bool mft_scan(const std::string& volume, std::vector<MftRec>* out, MftStats* st,
              uint64_t limit_bytes, bool verbose) {
    if (!out) return false;
    out->clear();
    out->reserve(6000000);
    return scan_impl(volume, st, limit_bytes, verbose, true,
                     [out](uint64_t frn, const Parsed& p) {
                         MftRec r;
                         r.frn = frn;
                         r.parent = p.parent;
                         r.size = p.size;
                         r.mtime = p.mtime;
                         r.name = p.name;
                         r.attr = (uint16_t)(p.attributes & 0xFFFF);
                         r.recflags = p.flags;
                         out->push_back(std::move(r));
                     });
}

bool mft_scan_sizes(const std::string& volume, std::vector<MftSize>* out, MftStats* st,
                    uint64_t limit_bytes, bool verbose) {
    if (!out) return false;
    out->clear();
    out->reserve(6000000);
    return scan_impl(volume, st, limit_bytes, verbose, false,
                     [out](uint64_t frn, const Parsed& p) {
                         out->push_back(MftSize{frn, p.size, p.mtime, (uint16_t)(p.attributes & 0xFFFF)});
                     });
}

#else

bool mft_scan(const std::string&, std::vector<MftRec>*, MftStats* st, uint64_t, bool) {
    if (st) *st = MftStats{};
    std::printf("[mft] 只有 Windows/NTFS 支持\n");
    return false;
}

bool mft_scan_sizes(const std::string&, std::vector<MftSize>*, MftStats* st, uint64_t, bool) {
    if (st) *st = MftStats{};
    std::printf("[mft] 只有 Windows/NTFS 支持\n");
    return false;
}

#endif

} // namespace projdb
