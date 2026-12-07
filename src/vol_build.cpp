// vol_build.cpp —— 枚举 NTFS MFT 并写出 volindex 快照（格式见 docs/design/volindex-format.md）
//
// 只在 Windows 上实现；其它平台编译成"不支持"，保证 Linux/macOS 也能构建整个项目。
#include "volindex.hpp"
#include "vol_mft.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <map>
#include <string>
#include <unordered_map>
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
#endif

namespace prodb {
namespace {

#ifdef _WIN32

double now_s() {
    static LARGE_INTEGER f{};
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}

// UTF-16LE 字节 -> UTF-8
std::string u16_to_u8(const char* p, size_t bytes) {
    if (bytes == 0) return {};
    const int wn = (int)(bytes / 2);
    int n = WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), wn, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, reinterpret_cast<const wchar_t*>(p), wn, out.data(), n, nullptr, nullptr);
    return out;
}

uint32_t crc32_ieee(const void* data, size_t len) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        init = true;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void put_varint(std::vector<uint8_t>& out, uint64_t v) {
    while (v >= 0x80) { out.push_back((uint8_t)(v | 0x80)); v >>= 7; }
    out.push_back((uint8_t)v);
}

struct Raw {
    uint64_t frn = 0, parent = 0;
    uint32_t name_off = 0;
    uint16_t name_len = 0;
    uint8_t  attr = 0;
    uint32_t mtime = 0;      // unix 秒；0 = 未知（旧快照/ENUM 无此信息）
    uint64_t size = 0;       // $DATA 逻辑大小；0 = 未知或真 0 字节
};

std::string fold(const std::string& s) {              // 只折 ASCII，查询/排序共用
    std::string o = s;
    for (auto& c : o) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return o;
}

// ───────────── 枚举窗口追平（catch-up）─────────────
// ENUM_USN_DATA 只返回 Usn < med.HighUsn 的记录，而 HighUsn 必须在枚举**开始前**确定；
// 枚举要跑数分钟，这期间被创建/删除/改名的记录要么根本不返回（Usn > HighUsn 被过滤），
// 要么返回的是改名前的旧名字。若把 base_usn 直接写成枚举结束后的 NextUsn，这段窗口里的
// 变化就永久丢失（后续 sync 从 NextUsn 开始，永远补不回来）。
// 做法：枚举前记 T0 = NextUsn；枚举结束后把 [T0, 当前 NextUsn) 的事件重放到构建结果上，
// 再把 base_usn 写成追平后的 usn。
//
// 每个 frn 的存在状态：-1 = 窗口内没有 create/delete（只是改动），0 = 已删除，1 = 已创建。
// 不能用"create 次数 - delete 次数"（一次写入会连出多条 CREATE 位记录）。与 vol_store.cpp
// 里 vol_sync 的状态机同构，区别只是这里作用在内存里的 recs 上而不是 mmap 快照 + delta。
struct WinEv {
    uint64_t parent = 0;
    uint32_t name_off = 0;
    uint16_t name_len = 0;
    uint32_t nev = 0;
    int8_t   state = -1;
    uint8_t  is_dir = 0;
};

struct Catchup {
    std::unordered_map<uint64_t, WinEv> ev;      // frn -> 窗口内最后状态
    std::unordered_map<uint64_t, uint64_t> win_par;   // 窗口内新建/改名目录 frn -> 父
    std::string names;                            // 窗口内出现的名字池
    size_t   events = 0;
    int64_t  n_create = 0, n_delete = 0, n_rename = 0;
    int64_t  from_usn = 0, to_usn = 0;
    bool     wrapped = false;                     // 日志在窗口内被重建/回卷
    size_t   add = 0, del = 0, upd = 0, orphan = 0;
};

// 读 [from_usn, 当前 NextUsn) 的 USN 事件，合并进 c->ev/c->names；返回是否读完
static bool drain_usn(HANDLE h, uint64_t journal_id, int64_t from_usn, Catchup* c) {
    const size_t BUF = 4u << 20;
    std::vector<BYTE> buf(BUF);
    c->from_usn = from_usn;
    c->to_usn = from_usn;
    c->ev.reserve(1u << 16);
    c->win_par.reserve(1u << 14);

    // 枚举期间一直在写盘，一次读不完：每轮重新问 NextUsn，读到追平为止
    for (int round = 0; round < 16; ++round) {
        USN_JOURNAL_DATA jd{}; DWORD ret = 0;
        if (!DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr))
            return false;
        if (jd.UsnJournalID != journal_id) { c->wrapped = true; return false; }
        const int64_t next = (int64_t)jd.NextUsn;
        if ((int64_t)jd.FirstUsn > c->to_usn) { c->wrapped = true; return false; }
        if (c->to_usn >= next) return true;              // 已追平

        READ_USN_JOURNAL_DATA rd{};
        rd.StartUsn = (USN)c->to_usn;
        rd.ReasonMask = 0xFFFFFFFF;
        rd.ReturnOnlyOnClose = 0;
        rd.Timeout = 0;
        rd.BytesToWaitFor = 0;
        rd.UsnJournalID = journal_id;
        for (;;) {
            DWORD got = 0;
            if (!DeviceIoControl(h, FSCTL_READ_USN_JOURNAL, &rd, sizeof(rd), buf.data(), (DWORD)BUF, &got, nullptr)) {
                if (GetLastError() != ERROR_HANDLE_EOF) return false;
                break;
            }
            if (got < sizeof(USN)) break;
            const BYTE* p = buf.data() + sizeof(USN);
            const BYTE* end = buf.data() + got;
            while (p + sizeof(USN_RECORD) <= end) {
                const auto* r = reinterpret_cast<const USN_RECORD*>(p);
                if (!r->RecordLength) break;
                if (r->MajorVersion == 2) {              // v3/v4 是 ReFS 的 128 位 FILE_ID，跳过
                    const uint32_t reason = r->Reason;
                    const bool is_dir = (r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const uint64_t frn = r->FileReferenceNumber;
                    const uint64_t parent = r->ParentFileReferenceNumber;
                    ++c->events;
                    WinEv& e = c->ev[frn];
                    e.parent = parent;
                    e.is_dir = is_dir ? 1 : 0;
                    ++e.nev;
                    if (reason & USN_REASON_FILE_CREATE) {
                        e.state = 1;
                        ++c->n_create;
                        if (is_dir) c->win_par[frn] = parent;
                    }
                    if (reason & USN_REASON_FILE_DELETE) { e.state = 0; ++c->n_delete; }
                    if (reason & USN_REASON_RENAME_NEW_NAME) {
                        ++c->n_rename;
                        if (is_dir) c->win_par[frn] = parent;
                    }
                    if ((reason & (USN_REASON_FILE_CREATE | USN_REASON_RENAME_NEW_NAME)) && r->FileNameLength) {
                        std::string nm = u16_to_u8((const char*)r + r->FileNameOffset, r->FileNameLength);
                        e.name_off = (uint32_t)c->names.size();
                        e.name_len = (uint16_t)nm.size();
                        c->names += nm;
                    }
                }
                p += r->RecordLength;
            }
            if (got <= sizeof(USN)) break;
            rd.StartUsn = *(const USN*)buf.data();       // 下一批起点由内核给，别自己算
            if ((int64_t)rd.StartUsn > c->to_usn) c->to_usn = (int64_t)rd.StartUsn;
            if (rd.StartUsn >= (USN)next) break;
        }
    }
    return true;
}

// 把窗口事件重放到 recs/names 上：create 补记录、delete 标记删除、rename 改 name/parent。
// 归因（延迟）：窗口内新建的目录自己在 recs 里没有 frn，父链要先沿 win_par 上爬到"最终存在"的目录。
static void apply_catchup(Catchup& c, std::vector<Raw>& recs, std::string& names) {
    const size_t old_n = recs.size();
    if (c.ev.empty()) return;

    // frn -> recs 下标（按 frn 排序二分；ENUM 顺序不保证有序）
    std::vector<uint32_t> by_frn(old_n);
    for (uint32_t i = 0; i < old_n; ++i) by_frn[i] = i;
    std::sort(by_frn.begin(), by_frn.end(),
              [&](uint32_t a, uint32_t b) { return recs[a].frn < recs[b].frn; });
    auto find_idx = [&](uint64_t frn) -> int64_t {
        size_t lo = 0, hi = by_frn.size();
        while (lo < hi) {
            size_t mid = (lo + hi) / 2;
            if (recs[by_frn[mid]].frn < frn) lo = mid + 1; else hi = mid;
        }
        if (lo >= by_frn.size() || recs[by_frn[lo]].frn != frn) return -1;
        return (int64_t)by_frn[lo];
    };

    // 第一趟：定生死
    std::vector<uint8_t> dead(old_n, 0);
    std::unordered_map<uint64_t, int8_t> fate;      // 1=要补记录 0=要删 -1=保持不变
    fate.reserve(c.ev.size() * 2);
    for (const auto& kv : c.ev) {
        const int64_t idx = find_idx(kv.first);
        const bool existed = idx >= 0;
        const bool final_alive = kv.second.state >= 0 ? (kv.second.state == 1) : existed;
        if (final_alive && !existed) fate[kv.first] = 1;
        else if (!final_alive && existed) { dead[(size_t)idx] = 1; fate[kv.first] = 0; }
        else fate[kv.first] = -1;
    }

    // 第二趟：解析父目录并落盘到内存结构
    auto will_exist = [&](uint64_t f) {
        const int64_t idx = find_idx(f);
        if (idx >= 0 && !dead[(size_t)idx]) return true;
        auto it = fate.find(f);
        return it != fate.end() && it->second > 0;
    };
    auto resolve = [&](uint64_t p) {
        for (int d = 0; d < 64 && p; ++d) {
            if (will_exist(p)) return p;
            auto it = c.win_par.find(p);
            if (it == c.win_par.end() || it->second == p) break;
            p = it->second;
        }
        return p;
    };

    Catchup& mc = c;
    for (const auto& kv : c.ev) {
        const uint64_t frn = kv.first;
        const WinEv& e = kv.second;
        const int8_t f = fate[frn];
        if (f == 0) { ++mc.del; continue; }
        const uint64_t par = resolve(e.parent);
        if (f > 0) {
            if (!e.name_len) continue;               // 没有名字（只有 delete 位）→ 补不了
            Raw x{};
            x.frn = frn;
            x.parent = par;
            x.attr = e.is_dir ? 0x10 : 0x20;         // DIRECTORY / ARCHIVE
            x.name_off = (uint32_t)names.size();
            x.name_len = e.name_len;
            names.append(c.names, e.name_off, e.name_len);
            recs.push_back(x);
            if (!par || !will_exist(par)) ++mc.orphan;
            ++mc.add;
        } else {
            const int64_t idx = find_idx(frn);
            if (idx < 0) continue;
            bool changed = false;
            Raw& r = recs[(size_t)idx];
            if (e.name_len &&
                !(r.name_len == e.name_len &&
                  std::memcmp(names.data() + r.name_off, c.names.data() + e.name_off, e.name_len) == 0)) {
                r.name_off = (uint32_t)names.size();
                r.name_len = e.name_len;
                names.append(c.names, e.name_off, e.name_len);
                changed = true;
            }
            if (par && r.parent != par) { r.parent = par; changed = true; }
            if (changed) ++mc.upd;
        }
    }

    // 压实：被删的记录摘掉（名字池不动，被摘掉的名字只是变成死角，不影响偏移）
    if (mc.del) {
        size_t w = 0;
        for (size_t i = 0; i < recs.size(); ++i) {
            if (i < old_n && dead[i]) continue;
            if (w != i) recs[w] = recs[i];
            ++w;
        }
        recs.resize(w);
    }
}

#endif // _WIN32

} // namespace

bool vol_supported() {
#ifdef _WIN32
    return true;
#else
    return false;
#endif
}

#ifdef _WIN32

int vol_build(const std::string& volume, const std::string& out_path, bool verbose, bool fast) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);   // 进度要实时看到
    const double t_start = now_s();

    // ── 打开卷 ─────────────────────────────────────────────
    std::wstring dev = L"\\\\.\\";
    dev.push_back((wchar_t)volume[0]);
    dev.push_back(L':');
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        std::printf("[vol] 打不开卷 %s（err=%lu）—— 需要 GENERIC_READ 权限\n", volume.c_str(), GetLastError());
        return 1;
    }

    NTFS_VOLUME_DATA_BUFFER nv{};
    DWORD ret = 0;
    uint32_t serial = 0;
    if (DeviceIoControl(h, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &nv, sizeof(nv), &ret, nullptr))
        serial = (uint32_t)nv.VolumeSerialNumber.LowPart;

    USN_JOURNAL_DATA jd{};
    uint64_t journal_id = 0;
    int64_t  base_usn = 0;
    int64_t  t0_usn = 0;
    if (DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
        journal_id = jd.UsnJournalID;
        // T0：枚举的起点。ENUM_USN_DATA 只返回 Usn < HighUsn 的记录，所以 HighUsn 必须
        // 在枚举开始前定下来，这段时间里发生的增删改名都不在枚举结果里 → 枚举结束后追平。
        t0_usn = (int64_t)jd.NextUsn;
        base_usn = t0_usn;
    }

    // ── 枚举 ───────────────────────────────────────────────
    std::vector<Raw> recs;
    recs.reserve(6000000);
    std::string names;
    names.reserve(200u << 20);

    const size_t BUF = 8u << 20;
    std::vector<BYTE> buf(BUF);
    MFT_ENUM_DATA med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = jd.NextUsn;
    // ── 骨架来源：ENUM（默认，完整性最好）或单遍 $MFT（--fast，快 2.5×，少 ~0.085% 记录）──
    Catchup cu;
    bool cu_ok = false;
    double t_catchup = 0, t_enum = 0;
    if (fast) {
        std::vector<MftRec> mr;
        MftStats ms;
        const double tf0 = now_s();
        if (!mft_scan(volume, &mr, &ms, 0, verbose)) { std::printf("[vol] $MFT 解析失败\n"); return 1; }
        recs.clear();
        recs.reserve(mr.size());
        names.clear();
        names.reserve(200u << 20);
        for (const auto& r : mr) {
            Raw x{};
            x.frn = r.frn;
            x.parent = r.parent;
            // 目录位在 MFT 记录头 flags 的 0x0002（$STANDARD_INFORMATION 里没有）
            x.attr = (uint8_t)((r.attr & 0xFF) | ((r.recflags & 0x0002) ? 0x10 : 0));
            x.size = r.size;
            if (r.mtime > 116444736000000000ull)                 // FILETIME -> unix 秒
                x.mtime = (uint32_t)(r.mtime / 10000000ull - 11644473600ull);
            x.name_off = (uint32_t)names.size();
            x.name_len = (uint16_t)r.name.size();
            names += r.name;
            recs.push_back(x);
        }
        std::printf("[vol] 快路径（单遍 $MFT）：%zu 条 dirs=%llu files=%llu bytes=%.1fGB  %.1fs\n",
                    recs.size(), (unsigned long long)ms.dirs, (unsigned long long)ms.files,
                    (double)ms.bytes / 1073741824.0, now_s() - tf0);
        std::vector<MftRec>().swap(mr);
        if (recs.empty()) { std::printf("[vol] $MFT 结果为空\n"); return 1; }
        t_enum = now_s() - t_start;
    } else {
        size_t last_mark = 0;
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
                    Raw x{};
                    x.frn = r->FileReferenceNumber;
                    x.parent = r->ParentFileReferenceNumber;
                    x.attr = (uint8_t)(r->FileAttributes & 0xFF);
                    x.name_off = (uint32_t)names.size();
                    std::string nm = u16_to_u8((const char*)p + r->FileNameOffset, r->FileNameLength);
                    x.name_len = (uint16_t)nm.size();
                    names += nm;
                    recs.push_back(x);
                }
                p += r->RecordLength;
            }
            med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
            if (verbose && recs.size() - last_mark >= 1000000) {
                last_mark = recs.size();
                std::printf("[vol] 枚举 %zu 条 (%.0fs)\n", recs.size(), now_s() - t_start);
            }
        }
        // 关键：枚举耗时数分钟，期间的增删**不在**枚举结果里（Usn > HighUsn 被过滤），
        // 所以必须从 T0 追平到当前 NextUsn，并把 base_usn 写成追平后的值，
        // 否则后续 sync 从 NextUsn 起读，这段窗口的变化永远补不回来。
        const double t_cu0 = now_s();
        cu_ok = false;
        if (t0_usn > 0) {
            cu_ok = drain_usn(h, journal_id, t0_usn, &cu);
            if (cu_ok && !cu.wrapped) base_usn = cu.to_usn;
            else if ((int64_t)jd.FirstUsn > base_usn) {
                // 追平失败（日志回卷/被重建）：T0 已经落到被裁剪的区间里，
                // 继续保留它会让后续 sync 永远不可用。抬到当前日志窗口起点，承认这段 gap。
                base_usn = (int64_t)jd.FirstUsn;
            }
        }
        t_catchup = now_s() - t_cu0;
        CloseHandle(h);
        if (recs.empty()) { std::printf("[vol] 枚举结果为空\n"); return 1; }
        t_enum = t_cu0 - t_start;      // 纯枚举耗时
    }

    // 追平的事件要落到构建结果上；dir_stat 在下面统一重算，所以增删记录不会让计数失真
    if (!fast && cu_ok && !cu.ev.empty()) apply_catchup(cu, recs, names);

    // ── size / mtime：补读 raw $MFT ────────────────────────────────────────
    // 数据源选择：**记录骨架仍来自 ENUM，MFT 只按 frn 补 size+mtime**。
    // 理由：① 数量（5,569,906 / 534,679）和 children 索引都是按 ENUM 记录集验证过的，
    // 换骨架会让 85,671 这种口径漂移（MFT 侧实测少 436k 条：无名字/属性溢出的记录不上表）；
    // ② USN_RECORD 本来就没有 size，增量（sync）也只能以 ENUM 的 frn 为锚；
    // ③ MFT 的 64 位 FRN = seq<<48|recno，与 ENUM/USN 同编码，可以直接 join。
    // 一致性保证：join 不增删记录，只填 size/mtime；对不上的记录 size 记 0 并计数（下面报）。
    if (!fast) {
        const double t_mft0 = now_s();
        uint64_t size_hit = 0, size_miss = 0;
        {
            std::vector<MftSize> msz;
            MftStats mst;
            if (mft_scan_sizes(volume, &msz, &mst, 0, verbose)) {
                std::sort(msz.begin(), msz.end(),
                          [](const MftSize& a, const MftSize& b) { return a.frn < b.frn; });
                for (auto& r : recs) {
                    auto it = std::lower_bound(msz.begin(), msz.end(), r.frn,
                                               [](const MftSize& a, uint64_t f) { return a.frn < f; });
                    if (it == msz.end() || it->frn != r.frn) { ++size_miss; continue; }
                    uint64_t best = 0, ft = 0;
                    for (; it != msz.end() && it->frn == r.frn; ++it) {
                        if (it->size > best) best = it->size;      // 基记录 + 扩展记录取最大
                        if (it->mtime > ft) ft = it->mtime;        // 取最新修改时间
                    }
                    r.size = best;
                    if (ft > 116444736000000000ull)                // FILETIME -> unix 秒
                        r.mtime = (uint32_t)(ft / 10000000ull - 11644473600ull);
                    ++size_hit;
                }
            }
            std::printf("[vol] MFT join: size 命中 %llu / 未命中 %llu（未命中 size=0）  MFT 槽位=%llu 有效=%llu "
                        "ext=%llu  %.1fs\n",
                        (unsigned long long)size_hit, (unsigned long long)size_miss,
                        (unsigned long long)mst.records, (unsigned long long)(mst.records - mst.skipped),
                        (unsigned long long)mst.ext, now_s() - t_mft0);
            std::vector<MftSize>().swap(msz);                      // 5.5M × 24B，用完立刻还
        }
    }

    // ── 记录按 frn 升序（读侧 path_of / changed / verify 都要按 frn 二分）──
    // ENUM 的返回顺序不保证有序；在这里排一次，快照里就是有序的，读侧可跳过排序。
    std::sort(recs.begin(), recs.end(), [](const Raw& a, const Raw& b) { return a.frn < b.frn; });

    // ── 根目录：父不在记录里的那个 parent（取出现最多的）─────────
    std::vector<uint64_t> frn_sorted;
    frn_sorted.reserve(recs.size());
    for (const auto& r : recs) frn_sorted.push_back(r.frn);
    std::sort(frn_sorted.begin(), frn_sorted.end());
    auto has_frn = [&](uint64_t f) { return std::binary_search(frn_sorted.begin(), frn_sorted.end(), f); };
    std::unordered_map<uint64_t, uint32_t> miss;
    for (const auto& r : recs) if (!has_frn(r.parent)) ++miss[r.parent];
    uint64_t root_frn = 0;
    uint32_t best = 0;
    for (auto& [k, v] : miss) if (v > best) { best = v; root_frn = k; }
    // MFT 快路径：根的 $FILE_NAME.parent 指向自己（自父），不会出现在 miss 里 → 单独兜一层
    if (root_frn == 0)
        for (const auto& r : recs) if (r.parent == r.frn) { root_frn = r.frn; break; }

    // ── 目录索引：dir_idx 按 parent 排序（给后序累计用）──────────
    std::vector<uint32_t> dir_idx;
    dir_idx.reserve(recs.size() / 8);
    for (uint32_t i = 0; i < recs.size(); ++i)
        if (recs[i].attr & 0x10) dir_idx.push_back(i);
    const size_t n_dirs = dir_idx.size();
    std::sort(dir_idx.begin(), dir_idx.end(), [&](uint32_t a, uint32_t b) {
        if (recs[a].parent != recs[b].parent) return recs[a].parent < recs[b].parent;
        return fold(std::string(names.data() + recs[a].name_off, recs[a].name_len)) <
               fold(std::string(names.data() + recs[b].name_off, recs[b].name_len));
    });

    // frn -> dir_idx 里的位置（用于把记录挂到父目录上）
    std::unordered_map<uint64_t, uint32_t> dir_pos;
    dir_pos.reserve(n_dirs * 2);
    for (uint32_t k = 0; k < n_dirs; ++k) dir_pos[recs[dir_idx[k]].frn] = k;

    // ── 直接计数：每个目录下直属文件/子目录数 + 直属字节数 ─────────────────
    std::vector<uint32_t> own_files(n_dirs, 0), own_dirs(n_dirs, 0);
    std::vector<uint64_t> own_bytes(n_dirs, 0);
    for (const auto& r : recs) {
        auto it = dir_pos.find(r.parent);
        if (it == dir_pos.end()) continue;
        if (r.attr & 0x10) own_dirs[it->second]++;
        else { own_files[it->second]++; own_bytes[it->second] += r.size; }
    }

    // ── 子树累计：按深度自底向上 ─────────────────────────────
    // 注意：ENUM 不一定给卷根发记录，所以不能从 root_frn 往下 DFS；
    // 用"深度倒序 + 子加父"更稳，且不依赖根记录存在。
    std::vector<uint64_t> sub_files(own_files.begin(), own_files.end());
    std::vector<uint64_t> sub_dirs(own_dirs.begin(), own_dirs.end());
    std::vector<uint64_t> sub_bytes(own_bytes.begin(), own_bytes.end());
    {
        std::vector<int32_t> dep(n_dirs, -1);
        std::vector<uint32_t> need;
        need.reserve(n_dirs);
        for (uint32_t k = 0; k < n_dirs; ++k) {
            if (dep[k] >= 0) continue;
            // 沿父链上溯，遇到已知深度或链头就回填
            std::vector<uint32_t> chain;
            uint32_t cur = k;
            int32_t base = 0;
            for (;;) {
                if (dep[cur] >= 0) { base = dep[cur]; break; }
                auto it = dir_pos.find(recs[dir_idx[cur]].parent);
                chain.push_back(cur);
                if (it == dir_pos.end() || it->second == cur) { base = -1; break; }  // 父不是目录 = 顶层
                cur = it->second;
                if (chain.size() > 64) { base = -1; break; }   // 防御：环
            }
            for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
                dep[*it] = base + 1;
                base = dep[*it];
            }
            need.push_back(k);
        }
        // 按深度倒序：先处理最深的，再往父加
        std::vector<uint32_t> order(n_dirs);
        for (uint32_t k = 0; k < n_dirs; ++k) order[k] = k;
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return dep[a] > dep[b]; });
        for (uint32_t k : order) {
            auto it = dir_pos.find(recs[dir_idx[k]].parent);
            if (it == dir_pos.end() || it->second == k) continue;
            const uint32_t par = it->second;
            sub_files[par] += sub_files[k];
            sub_dirs[par]  += sub_dirs[k];
            sub_bytes[par] += sub_bytes[k];
        }
    }

    // ── 写文件 ─────────────────────────────────────────────
    VolHeader hd{};
    std::memcpy(hd.magic, "PVIDX001", 8);
    hd.version = 1;
    hd.flags = 0x5;                       // bit0=has_dirstat, bit2=blocks_page_aligned
    hd.volume_serial = serial;
    hd.journal_id = journal_id;
    hd.base_usn = base_usn;
    hd.root_frn = root_frn;
    hd.n_records = recs.size();
    hd.n_dirs = n_dirs;

    // 记录 SoA：写之前把 dir_stat 条目按 frn 排好（块编码要有序）
    std::vector<uint32_t> dir_by_frn = dir_idx;   // dir_idx 现在按 parent 排，重新按 frn 排
    std::sort(dir_by_frn.begin(), dir_by_frn.end(), [&](uint32_t a, uint32_t b) { return recs[a].frn < recs[b].frn; });

    // dir_stat 块
    std::vector<uint8_t> dirstat;
    dirstat.reserve(n_dirs * 4);
    struct BlockRef { uint64_t first; uint32_t off; uint32_t cnt; };
    std::vector<BlockRef> block_index;
    const size_t PAGE = 4096;          // 每个 dir_stat 块页对齐：查询只缺一页
    const size_t TARGET = 3800;        // 一块尽量装满一页（留余量），而不是固定 256 条
    size_t align_pads = 0;
    size_t i = 0;
    while (i < dir_by_frn.size()) {
        // 先量这一块能装多少条（按 varint 实际长度）
        size_t cnt = 0, bytes = 0;
        uint64_t prev = recs[dir_by_frn[i]].frn;
        while (i + cnt < dir_by_frn.size()) {
            const auto& r = recs[dir_by_frn[i + cnt]];
            uint32_t di = dir_pos[r.frn];
            size_t need = 0;
            uint64_t v1 = (cnt == 0 ? 0 : r.frn - prev);
            for (uint64_t v : {v1, (uint64_t)sub_files[di], (uint64_t)sub_dirs[di], sub_bytes[di]}) {
                size_t n = 1;
                while (v >= 0x80) { v >>= 7; ++n; }
                need += n;
            }
            if (cnt && bytes + need > TARGET) break;
            bytes += need;
            prev = r.frn;
            ++cnt;
        }
        const size_t pad = (PAGE - (dirstat.size() % PAGE)) % PAGE;
        if (pad) { dirstat.insert(dirstat.end(), pad, 0); ++align_pads; }
        block_index.push_back({recs[dir_by_frn[i]].frn, (uint32_t)dirstat.size(), (uint32_t)cnt});
        uint64_t pv = recs[dir_by_frn[i]].frn;
        for (size_t k = 0; k < cnt; ++k) {
            uint32_t di = dir_pos[recs[dir_by_frn[i + k]].frn];
            uint64_t frn = recs[dir_by_frn[i + k]].frn;
            put_varint(dirstat, k == 0 ? 0 : frn - pv);
            put_varint(dirstat, sub_files[di]);
            put_varint(dirstat, sub_dirs[di]);
            put_varint(dirstat, sub_bytes[di]);      // flags 0x100 起：第 4 个 varint = 子树字节
            pv = frn;
        }
        i += cnt;
    }

    // ── children 索引（flags bit4 = 0x10）──────────────────────────
    // 为什么需要：vol ls --files 要沿父链递归，而 records 是按 MFT 枚举顺序存的，
    // 每层都全表扫 5.87M 条会在深树上退化成 N×5.87M 次比较。这里把**全部记录下标**
    // 按 (parent, fold(name)) 排一次序，存成 u32 数组（5.87M×4B ≈ 23.5MB）；
    // 每个目录用 dirchild 里的 (u32 first, u32 count) 直接切出自己的区间。
    //
    // dirchild 的布局选择：**与 dir_stat 同块同序**（每目录 8 字节定长，按 frn 升序、
    // 块边界完全复用 blockidx 的 cnt）。这样查一个目录的区间仍然是"二分 blockidx →
    // 块内顺序解 varint 找到 frn"这一条路径（和 dir_counts 完全一样），不需要第二份块
    // 索引；块内第 j 条对应 dirchild 的第 j 条，字节偏移 = 8*(块前缀目录数 + j)。
    // 比"每目录 16B 自带 frn"省 4.5MB，也不需要 varint 定长化。
    const bool want_children = recs.size() <= 0xFFFFFFFFu;
    std::vector<uint32_t> child_order;
    std::vector<uint32_t> cfirst(n_dirs, 0), ccnt(n_dirs, 0);
    uint64_t child_sum = 0;
    if (want_children) {
        child_order.resize(recs.size());
        for (uint32_t k = 0; k < (uint32_t)recs.size(); ++k) child_order[k] = k;
        // 折叠名池：ASCII 折叠不改变字节长度，所以 name_off/name_len 可以原样复用，
        // 排序比较只做 memcmp，避免每比较一次 new 一个 std::string。
        std::string fnames = names;
        for (auto& c : fnames) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
        auto nm_cmp = [&](const Raw& a, const Raw& b) -> int {
            const size_t la = a.name_len, lb = b.name_len;
            const int c = std::memcmp(fnames.data() + a.name_off, fnames.data() + b.name_off,
                                      la < lb ? la : lb);
            if (c) return c;
            return la < lb ? -1 : (la > lb ? 1 : 0);
        };
        std::sort(child_order.begin(), child_order.end(), [&](uint32_t x, uint32_t y) {
            const Raw& a = recs[x]; const Raw& b = recs[y];
            if (a.parent != b.parent) return a.parent < b.parent;
            const int c = nm_cmp(a, b);
            if (c) return c < 0;
            return a.frn < b.frn;                    // 同名（大小写变体）兜底，保证确定性
        });
        std::string().swap(fnames);                  // 名字池 ~200MB，排完立刻还回去
        for (size_t k = 0; k < child_order.size(); ++k) {
            auto it = dir_pos.find(recs[child_order[k]].parent);
            if (it == dir_pos.end()) continue;       // 父不在目录索引里（与 dir_stat 口径一致）
            const uint32_t p = it->second;
            if (!ccnt[p]) cfirst[p] = (uint32_t)k;   // 同一 parent 的记录连续 → 首次出现即区间头
            ++ccnt[p];
        }
        for (uint32_t p = 0; p < n_dirs; ++p) child_sum += ccnt[p];
    }

    // ── 名池分块前缀压缩（front-coding，flags bit5 = 0x20）──────────────
    // 按名字字节序排序后每 64 名一块：u8 共享前缀 | varint 后缀长 | 后缀字节。
    // 排序只是重排名池的物理顺序，不改变任何语义（记录靠 frn 定位、dir_tree/children
    // 各自按 fold(name) 排），却让相邻名共享长前缀、重复名（index.html/Thumbs.db…）
    // 只用几字节 → 大幅压缩。records.name_off 改存**名字序号(ordinal)**，dir_tree 同字段
    // 一起改；旧字段名沿用，布局 27B 不变。
    std::vector<uint8_t> fcpool;
    fcpool.reserve(names.size());
    std::vector<uint32_t> blk_off;                 // 块起点（相对名池），末尾多一个哨兵
    // 块内检查点（flags bit6 = 0x40）：每 8 名一组，存该组首名相对**块首**的字节偏移。
    // 解码时不再从块首一路解 63 名，而是块首 → 组首 → 目标（≤15 步，实测平均 ~8）。
    // 组首（k%8==0 且非块首）的前缀相对**上一个组首**编码，这样组首可沿"锚点链"快速复现；
    // 块首仍 shared=0 绝对编码。偏移默认 u16（块内最大 64 名 × 平均 ~30B ≪ 64KB）；
    // 万一某块 >64KB 则整体改用 u32 并置 flags bit7=0x80（names_ckpt_u32）。
    std::vector<uint32_t> ckpt_off;                // ⌈n/8⌉ 个：各组首名在块内的字节偏移
    bool ckpt_u32 = false;
    {
        const uint32_t n = (uint32_t)recs.size();
        std::vector<uint32_t> ord(n);
        for (uint32_t k = 0; k < n; ++k) ord[k] = k;
        std::sort(ord.begin(), ord.end(), [&](uint32_t a, uint32_t b) {
            const Raw& ra = recs[a]; const Raw& rb = recs[b];
            const size_t la = ra.name_len, lb = rb.name_len;
            const int c = std::memcmp(names.data() + ra.name_off, names.data() + rb.name_off,
                                      la < lb ? la : lb);
            if (c) return c < 0;
            if (la != lb) return la < lb;
            return a < b;                          // 全等：按原序稳定，保证确定性
        });
        const uint32_t CH = 64;                    // 块大小（不变）
        const uint32_t GRP = 8;                    // 检查点粒度
        blk_off.reserve(n / CH + 2);
        ckpt_off.reserve(n / GRP + 2);
        bool have_prev = false;
        uint32_t prev_off = 0; uint16_t prev_len = 0;      // 上一条**已发射**名（前缀用）
        for (uint32_t k = 0; k < n; ++k) {
            const Raw& r = recs[ord[k]];
            const char* cur = names.data() + r.name_off;
            const size_t cl = r.name_len;
            const bool at_block = (k % CH) == 0;
            const bool at_group = (k % GRP) == 0;
            if (at_block) { blk_off.push_back((uint32_t)fcpool.size()); have_prev = false; }
            if (at_group) {
                const uint32_t rel = (uint32_t)fcpool.size() - blk_off.back();
                ckpt_off.push_back(rel);
                if (rel > 0xFFFFu) ckpt_u32 = true;        // 极端块溢出 → 整体升 u32
            }
            size_t shared = 0;
            if (at_block) {
                shared = 0;                                // 块首绝对编码
            } else if (at_group) {
                shared = 0;                                // 组首绝对编码（随机访问 1 次定位 + 组内 ≤7 步线性）
            } else if (have_prev) {
                const char* pv = names.data() + prev_off;
                const size_t ml = std::min<size_t>(std::min<size_t>(prev_len, cl), 255);
                while (shared < ml && pv[shared] == cur[shared]) ++shared;
            }
            const size_t suf = cl - shared;
            fcpool.push_back((uint8_t)shared);
            put_varint(fcpool, (uint64_t)suf);
            fcpool.insert(fcpool.end(), (const uint8_t*)(cur + shared), (const uint8_t*)(cur + cl));
            prev_off = r.name_off; prev_len = r.name_len; have_prev = true;
        }
        blk_off.push_back((uint32_t)fcpool.size());        // 哨兵：块尾
        for (uint32_t i = 0; i < n; ++i) recs[i].name_off = 0;   // 占位，下面填 ordinal
        for (uint32_t k = 0; k < n; ++k) recs[ord[k]].name_off = k;
    }

    hd.off_records = sizeof(VolHeader);
    // records SoA 仍是 27B/条；size 段（u64 × n）紧跟在它后面，再后面才是名池。
    // flags bit8 (0x100) = has_sizes：records.size 段 + dir_stat 第 4 个 varint 一起生效。
    // 位置不另存任何 header 字段（reserved[16] 已被 children/dirchild 占满），而是**推导**：
    //   size_base = off_records + 27*n_records
    // 读端同样推导，所以旧 0x75 快照（没有 0x100 位）的 off_names 仍然是老位置，照旧可读。
    const uint64_t kRecBytes = 8 + 8 + 1 + 4 + 4 + 2;
    const uint64_t off_sizes = hd.off_records + (uint64_t)recs.size() * kRecBytes;
    hd.off_names = off_sizes + (uint64_t)recs.size() * 8;
    hd.len_names = fcpool.size();
    // 名池之后依次是：块索引 u32[⌈n/64⌉+1] → 检查点 u16/u32[⌈n/8⌉] → dir tree。
    // off_nameckpt 无需单独存：恒等于 off_names+len_names+(n_blocks+1)*4（reserved 16B 已被
    // 两个 children 偏移占满，见下）。读端据 flags 0x40 自行推导。
    const uint64_t ckpt_bytes = (uint64_t)ckpt_off.size() * (ckpt_u32 ? 4u : 2u);
    hd.off_dirtree = hd.off_names + fcpool.size() + (uint64_t)blk_off.size() * 4 + ckpt_bytes;
    hd.off_dirstat = hd.off_dirtree + (uint64_t)n_dirs * 24;
    hd.off_blockidx = hd.off_dirstat + dirstat.size();
    hd.n_blocks = (uint32_t)block_index.size();
    hd.flags = (uint16_t)(hd.flags | 0x20);           // bit5 = names_frontcoded
    hd.flags = (uint16_t)(hd.flags | 0x40);           // bit6 = names_checkpointed
    if (ckpt_u32) hd.flags = (uint16_t)(hd.flags | 0x80);   // bit7 = 检查点用 u32
    hd.flags = (uint16_t)(hd.flags | 0x100);          // bit8 = has_sizes（records size 段 + dir_stat 第4 varint）

    // 两个新 offset 进 header.reserved（[0..7]=off_children, [8..15]=off_dirchild）。
    // len_children 不单独存：恒等于 n_records*4（设计上定长），读取端校验
    // off_dirchild == off_children + n_records*4，不一致就当没有索引 —— 省掉 4 字节
    // 才能把两个 offset 都放成 u64（u32 offset 会在大卷上溢出）。
    uint64_t off_children = 0, off_dirchild = 0;
    const bool have_children = want_children && !child_order.empty() && child_sum > 0;
    if (have_children) {
        off_children = hd.off_blockidx + (uint64_t)block_index.size() * 16;
        off_dirchild = off_children + (uint64_t)child_order.size() * 4;
        hd.flags = (uint16_t)(hd.flags | 0x10);
        std::memcpy(hd.reserved,     &off_children, 8);
        std::memcpy(hd.reserved + 8, &off_dirchild, 8);
    }
    hd.crc32 = crc32_ieee(&hd, 108);

    // 原子替换：先写 .new，成功后把旧快照挪成 .prev，再 rename —— 中途失败不留半成品
    const std::string tmp_path = out_path + ".new";
    const std::string prev_path = out_path + ".prev";
    FILE* f = std::fopen(tmp_path.c_str(), "wb");
    if (!f) { std::printf("[vol] 写不了 %s\n", tmp_path.c_str()); return 1; }
    std::setvbuf(f, nullptr, _IOFBF, 1u << 20);
    std::fwrite(&hd, sizeof(hd), 1, f);

    // records（分字段写，顺序与 spec 一致）
    for (const auto& r : recs) std::fwrite(&r.frn, 8, 1, f);
    for (const auto& r : recs) std::fwrite(&r.parent, 8, 1, f);
    for (const auto& r : recs) std::fwrite(&r.attr, 1, 1, f);
    for (const auto& r : recs) std::fwrite(&r.mtime, 4, 1, f);
    for (const auto& r : recs) std::fwrite(&r.name_off, 4, 1, f);
    for (const auto& r : recs) std::fwrite(&r.name_len, 2, 1, f);
    // size 段（u64 × n）：与 records 同序，读端按 off_records + 27*n + i*8 定位
    for (const auto& r : recs) std::fwrite(&r.size, 8, 1, f);

    // 名池（分块前缀压缩）+ 块索引 u32[⌈n/64⌉+1] + 检查点 u16/u32[⌈n/8⌉]
    if (!fcpool.empty()) std::fwrite(fcpool.data(), 1, fcpool.size(), f);
    if (!blk_off.empty()) std::fwrite(blk_off.data(), 4, blk_off.size(), f);
    if (ckpt_u32) {
        for (uint32_t v : ckpt_off) std::fwrite(&v, 4, 1, f);
    } else {
        for (uint32_t v : ckpt_off) { uint16_t w = (uint16_t)v; std::fwrite(&w, 2, 1, f); }
    }

    // dir tree（按 parent,name 排序）
    for (uint32_t k = 0; k < n_dirs; ++k) {
        const Raw& r = recs[dir_idx[k]];
        uint16_t pad = 0;
        std::fwrite(&r.parent, 8, 1, f);
        std::fwrite(&r.name_off, 4, 1, f);
        std::fwrite(&r.name_len, 2, 1, f);
        std::fwrite(&pad, 2, 1, f);
        std::fwrite(&r.frn, 8, 1, f);
    }
    std::fwrite(dirstat.data(), 1, dirstat.size(), f);
    // 块索引：first_frn / offset / count
    for (const auto& b : block_index) {
        std::fwrite(&b.first, 8, 1, f);
        std::fwrite(&b.off,   4, 1, f);
        std::fwrite(&b.cnt,   4, 1, f);
    }
    if (have_children) {
        // ① children：按 (parent, fold(name)) 排好的记录下标
        std::fwrite(child_order.data(), 4, child_order.size(), f);
        // ② dirchild：按 dir_by_frn 顺序（= dir_stat 块的目录顺序）每目录 8 字节
        for (uint32_t k = 0; k < n_dirs; ++k) {
            const uint32_t di = dir_pos[recs[dir_by_frn[k]].frn];
            std::fwrite(&cfirst[di], 4, 1, f);
            std::fwrite(&ccnt[di],  4, 1, f);
        }
    }
    // ── 子树区间（P1-2，flags bit9 0x200）────────────────────────────
    // 给每个目录分配 DFS 前/后序号：某目录的整棵子树 == dfs[tin..tout) 连续一段，
    // 递归列举/统计退化成顺序扫描（内存连续，零跳转）。
    uint64_t off_dfs = 0, off_interval = 0;
    std::vector<uint32_t> dfs_order;
    std::vector<uint32_t> tin, tout;
    if (have_children) {
        tin.assign(n_dirs, 0);
        tout.assign(n_dirs, 0);
        dfs_order.reserve(n_dirs);
        std::vector<char> done(n_dirs, 0);
        // 迭代 DFS：栈里放 (目录位置, 子项游标)
        struct Frame { uint32_t di; uint32_t cur; };
        std::vector<Frame> fs;
        fs.reserve(64);

        auto push_dir = [&](uint32_t di) {
            tin[di] = (uint32_t)dfs_order.size();
            dfs_order.push_back(di);
            fs.push_back({di, 0});
        };

        // 先从未被当作子目录出现过的目录起（根 + 孤儿），再兜底扫剩下的（环/断裂）
        std::vector<char> is_child(n_dirs, 0);
        for (uint32_t k = 0; k < n_dirs; ++k) {
            const uint32_t di = dir_pos[recs[dir_by_frn[k]].frn];
            for (uint32_t j = 0; j < ccnt[di]; ++j) {
                const Raw& c = recs[child_order[cfirst[di] + j]];
                if (!(c.attr & 0x10)) continue;
                auto it = dir_pos.find(c.frn);
                if (it != dir_pos.end() && it->second != di) is_child[it->second] = 1;
            }
        }
        auto dfs_from = [&](uint32_t root_di) {
            if (done[root_di]) return;
            push_dir(root_di);
            while (!fs.empty()) {
                Frame& fr = fs.back();
                const uint32_t di = fr.di;
                if (fr.cur < ccnt[di]) {
                    const Raw& c = recs[child_order[cfirst[di] + fr.cur++]];
                    if (!(c.attr & 0x10)) continue;
                    auto it = dir_pos.find(c.frn);
                    if (it == dir_pos.end() || done[it->second] || it->second == di) continue;
                    push_dir(it->second);
                    continue;
                }
                tout[di] = (uint32_t)dfs_order.size();
                done[di] = 1;
                fs.pop_back();
            }
        };
        for (uint32_t k = 0; k < n_dirs; ++k) if (!is_child[k]) dfs_from(k);
        for (uint32_t k = 0; k < n_dirs; ++k) dfs_from(k);   // 兜底（环或父缺失）

        off_dfs      = (uint64_t)ftell(f);
        std::fwrite(dfs_order.data(), 4, dfs_order.size(), f);
        off_interval = (uint64_t)ftell(f);
        // 必须按 **dir_stat 的目录顺序**（dir_by_frn，frn 升序）写，读侧用 blk_prefix+k 定位；
        // 而 tin/tout 是按 dir_pos（dir_idx 顺序）存的，两者是一个置换。
        for (uint32_t k = 0; k < n_dirs; ++k) {
            const uint32_t di = dir_pos[recs[dir_by_frn[k]].frn];
            std::fwrite(&tin[di], 4, 1, f);
            std::fwrite(&tout[di], 4, 1, f);
        }
        hd.flags |= 0x200;
    }
    // 尾部 trailer：offsets 无法塞进 header（reserved 已满），放在文件最后 40 字节
    {
        struct Trailer {
            char     magic[8];      // "PVIDXTRL"
            uint32_t version;       // 2
            uint32_t flags;         // bit0 = 有子树区间
            uint64_t off_dfs;
            uint64_t off_interval;
            uint32_t n_dirs;
            uint32_t crc;
        } tr{};
        std::memcpy(tr.magic, "PVIDXTRL", 8);
        tr.version = 2;
        tr.flags = off_dfs ? 1u : 0u;
        tr.off_dfs = off_dfs;
        tr.off_interval = off_interval;
        tr.n_dirs = (uint32_t)n_dirs;
        // header 已写过 flags，这里补写回去（flags 只多不少）
        std::fflush(f);
        std::fseek(f, 0, SEEK_SET);
        std::fwrite(&hd, sizeof(hd), 1, f);
        std::fseek(f, 0, SEEK_END);
        std::fwrite(&tr, sizeof(tr), 1, f);
    }
    std::fflush(f);
#ifdef _WIN32
    _commit(_fileno(f));                       // 落盘再换名，断电也不会留下截断的快照
#endif
    std::fclose(f);

    {   // 旧快照留一份 .prev（可回滚），再原子换名
        std::error_code ec;
        std::filesystem::remove(prev_path, ec);
        if (std::filesystem::exists(out_path, ec))
            std::filesystem::rename(out_path, prev_path, ec);
        std::filesystem::rename(tmp_path, out_path, ec);
        if (ec) {
            std::printf("[vol] 原子替换失败：%s（新快照留在 %s）\n", ec.message().c_str(), tmp_path.c_str());
            return 1;
        }
    }

    const double t_all = now_s() - t_start;
    std::printf("[vol] records=%zu dirs=%zu names=%.0fMB -> frontcoded=%.1fMB (%.0f%%) 枚举=%.1fs 总计=%.1fs -> %s\n",
                recs.size(), n_dirs, names.size() / 1048576.0,
                fcpool.size() / 1048576.0,
                100.0 * (double)fcpool.size() / (double)(names.size() ? names.size() : 1),
                t_enum, t_all, out_path.c_str());
    std::printf("[vol] nameckpt=%.2fMB (%zu 组 × %uB%s)  名池+块索引+检查点=%.2fMB  flags=0x%x\n",
                ckpt_bytes / 1048576.0, ckpt_off.size(), ckpt_u32 ? 4u : 2u,
                ckpt_u32 ? " u32" : "",
                (fcpool.size() + (uint64_t)blk_off.size() * 4 + ckpt_bytes) / 1048576.0,
                (unsigned)hd.flags);
    std::printf("[vol] dirstat=%.2fMB blocks=%u (页对齐 padding=%zu)  root_frn=0x%llx  journal=0x%llx base_usn=%lld\n",
                dirstat.size() / 1048576.0, hd.n_blocks, align_pads, (unsigned long long)root_frn,
                (unsigned long long)journal_id, (long long)base_usn);
    {
        uint64_t total_bytes = 0;
        for (uint32_t p = 0; p < n_dirs; ++p) if (p == 0 || sub_bytes[p] > total_bytes) total_bytes = std::max(total_bytes, sub_bytes[p]);
        std::printf("[vol] sizes=%.2fMB (%zu 条 u64 @0x%llx)  dir_stat 含子树字节  全卷最大子树=%.2fGB  "
                    "records+names 起点=0x%llx  flags=0x%x\n",
                    (double)recs.size() * 8.0 / 1048576.0, recs.size(),
                    (unsigned long long)off_sizes, (double)total_bytes / 1073741824.0,
                    (unsigned long long)hd.off_names, (unsigned)hd.flags);
    }
    if (have_children) {
        uint64_t own_sum = 0;
        for (uint32_t p = 0; p < n_dirs; ++p) own_sum += (uint64_t)own_files[p] + own_dirs[p];
        std::printf("[vol] children=%.2fMB (%zu 条 u32) dirchild=%.2fMB (%zu 目录 × 8B) "
                    "覆盖记录=%llu / 直属计数合计=%llu（%s）flags=0x%x\n",
                    (double)child_order.size() * 4.0 / 1048576.0, child_order.size(),
                    (double)n_dirs * 8.0 / 1048576.0, n_dirs,
                    (unsigned long long)child_sum, (unsigned long long)own_sum,
                    child_sum == own_sum ? "一致" : "不一致!", hd.flags);
    }
    if (t0_usn > 0) {
        std::printf("[vol] 追平 [0x%llx -> 0x%llx) events=%zu (+create=%lld -delete=%lld rename=%lld) "
                    "记录 +%zu -%zu ~%zu 孤儿=%zu  %.2fs\n",
                    (unsigned long long)t0_usn, (unsigned long long)cu.to_usn, cu.events,
                    (long long)cu.n_create, (long long)cu.n_delete, (long long)cu.n_rename,
                    cu.add, cu.del, cu.upd, cu.orphan, t_catchup);
        if (!cu_ok || cu.wrapped)
            std::printf("[vol] ⚠ 追平未完成（journal 在窗口内被重建/回卷），base_usn 保守保留 T0；"
                        "该窗口的变化留给后续 sync 重放\n");
    }
    return 0;
}

#else  // 非 Windows

int vol_build(const std::string&, const std::string&, bool, bool) {
    std::printf("[vol] 只有 Windows/NTFS 支持 MFT 索引（本平台不支持）\n");
    return 2;
}

#endif

} // namespace prodb
