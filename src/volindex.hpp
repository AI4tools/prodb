// volindex.hpp —— 卷级文件索引（MFT 枚举 + 快照 + mmap 查询）
// 格式见 docs/design/volindex-format.md（v1）
#pragma once
#include <cstdint>
#include <string>

namespace projdb {

// 快照文件头，128 字节，全小端；实现在 vol_store.cpp 里同样定义一份静态断言
struct VolHeader {
    char     magic[8];          // "PVIDX001"
    uint16_t version;
    uint16_t flags;
    uint32_t volume_serial;
    uint64_t journal_id;
    int64_t  base_usn;
    uint64_t root_frn;
    uint64_t n_records;
    uint64_t n_dirs;
    uint64_t off_records;
    uint64_t off_names;
    uint64_t len_names;
    uint64_t off_dirtree;
    uint64_t off_dirstat;
    uint64_t off_blockidx;
    uint32_t n_blocks;
    uint32_t crc32;             // header[0..107]
    uint8_t  reserved[16];
};
static_assert(sizeof(VolHeader) == 128, "VolHeader must be 128 bytes");

struct VolCounts {
    uint64_t files = 0;
    uint64_t dirs  = 0;
    bool     found = false;
};

// 构建：把整卷枚举成快照。vol 形如 "F:"。成功返回 0。
int vol_build(const std::string& volume, const std::string& out_path, bool verbose,
              bool fast = false);   // fast=true：单遍 $MFT（骨架+size 一起出），少 ~0.085% 记录

// 查询：某路径的子树文件数/目录数。成功返回 0（path 不存在时 found=false 也算成功）。
int vol_query(const std::string& snap_path, const std::string& path, VolCounts* out,
              bool do_prefetch = false, double* prefetch_ms = nullptr);

// 快照摘要（行数、体积、header 信息）
int vol_info(const std::string& snap_path);

// 当前进程 RSS（MB），用于验证 mmap 不预读
    double vol_rss_mb();

// 影子抽检：随机抽 sample_pct%% 的目录，用实际遍历核对 dir_stat。0=全一致
int vol_verify(const std::string& snap_path, const std::string& volume, double sample_pct, int max_samples);

// 子树区间自检：区间内目录数是否等于 dir_stat 的 dirs（P1-2）
int vol_subtree(const std::string& snap_path, const std::string& path, bool check);

// 列目录（快照 + delta 合并）
int vol_ls(const std::string& snap_path, const std::string& path, int limit, bool with_size = false);

// 读 USN 增量，折算成 <snap>.delta（每目录计数增减）；返回 1 = 必须全量重建
int vol_sync(const std::string& snap_path, const std::string& volume, bool dry);

// 时间旅行查询：列出 [since_unix, now_unix] 窗口内变化过的路径（卷内相对路径，不带盘符）。
// 依赖 <snap>.delta 的 v5 事件日志才能报纯内容修改。返回 0 成功。proj_refresh.cpp 也用它。
int vol_changed(const std::string& snap_path, int64_t since_unix, int64_t now_unix,
                unsigned kinds_mask, bool json, int limit);

// 快照落后当前卷 USN 多少（判断是否要重建）
int vol_lag(const std::string& snap_path, const std::string& volume);

// 该平台是否支持（只有 Windows/NTFS 支持）
bool vol_supported();

} // namespace projdb
