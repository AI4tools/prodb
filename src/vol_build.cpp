// vol_build.cpp —— 枚举 NTFS MFT 并写出 volindex 快照（格式见 docs/design/volindex-format.md）
//
// 只在 Windows 上实现；其它平台编译成"不支持"，保证 Linux/macOS 也能构建整个项目。
#include "volindex.hpp"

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

namespace projdb {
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
    uint32_t mtime = 0;
};

std::string fold(const std::string& s) {              // 只折 ASCII，查询/排序共用
    std::string o = s;
    for (auto& c : o) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return o;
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

int vol_build(const std::string& volume, const std::string& out_path, bool verbose) {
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
    if (DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
        journal_id = jd.UsnJournalID;
        base_usn = (int64_t)jd.NextUsn;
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
    CloseHandle(h);
    if (recs.empty()) { std::printf("[vol] 枚举结果为空\n"); return 1; }
    const double t_enum = now_s() - t_start;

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

    // ── 直接计数：每个目录下直属文件/子目录数 ─────────────────
    std::vector<uint32_t> own_files(n_dirs, 0), own_dirs(n_dirs, 0);
    for (const auto& r : recs) {
        auto it = dir_pos.find(r.parent);
        if (it == dir_pos.end()) continue;
        if (r.attr & 0x10) own_dirs[it->second]++; else own_files[it->second]++;
    }

    // ── 子树累计：按深度自底向上 ─────────────────────────────
    // 注意：ENUM 不一定给卷根发记录，所以不能从 root_frn 往下 DFS；
    // 用"深度倒序 + 子加父"更稳，且不依赖根记录存在。
    std::vector<uint64_t> sub_files(own_files.begin(), own_files.end());
    std::vector<uint64_t> sub_dirs(own_dirs.begin(), own_dirs.end());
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
            for (uint64_t v : {v1, (uint64_t)sub_files[di], (uint64_t)sub_dirs[di]}) {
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
            pv = frn;
        }
        i += cnt;
    }

    hd.off_records = sizeof(VolHeader);
    hd.off_names = hd.off_records + (uint64_t)recs.size() * (8 + 8 + 1 + 4 + 4 + 2);
    hd.len_names = names.size();
    hd.off_dirtree = hd.off_names + names.size();
    hd.off_dirstat = hd.off_dirtree + (uint64_t)n_dirs * 24;
    hd.off_blockidx = hd.off_dirstat + dirstat.size();
    hd.n_blocks = (uint32_t)block_index.size();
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

    std::fwrite(names.data(), 1, names.size(), f);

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
    std::printf("[vol] records=%zu dirs=%zu names=%.0fMB 枚举=%.1fs 总计=%.1fs -> %s\n",
                recs.size(), n_dirs, names.size() / 1048576.0, t_enum, t_all, out_path.c_str());
    std::printf("[vol] dirstat=%.2fMB blocks=%u (页对齐 padding=%zu)  root_frn=0x%llx  journal=0x%llx base_usn=%lld\n",
                dirstat.size() / 1048576.0, hd.n_blocks, align_pads, (unsigned long long)root_frn,
                (unsigned long long)journal_id, (long long)base_usn);
    return 0;
}

#else  // 非 Windows

int vol_build(const std::string&, const std::string&, bool) {
    std::printf("[vol] 只有 Windows/NTFS 支持 MFT 索引（本平台不支持）\n");
    return 2;
}

#endif

} // namespace projdb
