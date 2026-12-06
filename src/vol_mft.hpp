// vol_mft.hpp —— 直接解析 NTFS $MFT（拿 size / mtime，ENUM 给不了）
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace projdb {

struct MftRec {
    uint64_t frn = 0;
    uint64_t parent = 0;      // 父目录 FRN（来自 $FILE_NAME）
    uint64_t size = 0;        // $DATA 逻辑大小（目录为 0）
    uint64_t mtime = 0;       // FILETIME（$STANDARD_INFORMATION 修改时间）
    std::string name;         // UTF-8
    uint16_t attr = 0;        // FILE_ATTRIBUTE_*（保留 16 位，REPARSE_POINT 不再丢）
    uint16_t recflags = 0;    // MFT 记录头 flags：0x0001 使用中、0x0002 目录
};

struct MftSize {
    uint64_t frn = 0;
    uint64_t size = 0;        // $DATA 逻辑大小（目录为 0）
    uint64_t mtime = 0;       // FILETIME（$STANDARD_INFORMATION 修改时间）
    uint16_t attr = 0;        // FILE_ATTRIBUTE_*
};

struct MftStats {
    uint64_t records = 0;     // 有效 FILE 记录
    uint64_t dirs = 0;
    uint64_t files = 0;
    uint64_t bytes = 0;       // 文件 size 之和
    uint64_t skipped = 0;     // 空洞/未用/坏签名
    uint64_t ext = 0;         // 扩展记录（属性溢出到 $ATTRIBUTE_LIST，已并入基记录）
    uint64_t empty_size = 0;  // 解析不到 size 的文件数
};

// 顺序读一遍 $MFT 并解析。limit_bytes=0 表示全量。verbose 时打印进度。
bool mft_scan(const std::string& volume, std::vector<MftRec>* out, MftStats* st,
              uint64_t limit_bytes = 0, bool verbose = true);

// 同上，但只收 frn/size/mtime/attr（不转名字）。构建期用这条：快而且省内存。
bool mft_scan_sizes(const std::string& volume, std::vector<MftSize>* out, MftStats* st,
                    uint64_t limit_bytes = 0, bool verbose = true);

} // namespace projdb
