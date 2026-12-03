# volindex 快照格式 v1（可实现的字节级 spec）

> 对应设计 `mft-usn-volindex.md` §5。目标：**mmap 即用**、T0 常驻 ~2 MB、冷载入 <50 ms。
> 全部小端（x86-64）；varint = LEB128 无符号。

## 1. 文件总布局

```
┌─────────────┬──────────────┬───────────────┬──────────────┬────────────┬─────────────┐
│ header(128) │ records SoA  │ names blob    │ dir tree idx │ dir_stat   │ block index │
└─────────────┴──────────────┴───────────────┴──────────────┴────────────┴─────────────┘
  off=0         off_records    off_names       off_dirtree    off_dirstat  off_blockidx
```

## 2. Header（128 字节）

| 偏移 | 类型 | 字段 | 说明 |
|---|---|---|---|
| 0 | char[8] | magic | `"PVIDX001"` |
| 8 | u16 | version | =1 |
| 10 | u16 | flags | bit0=has_dirstat, bit1=names_lowercased |
| 12 | u32 | volume_serial | NTFS 卷串号（`FSCTL_GET_NTFS_VOLUME_DATA`） |
| 16 | u64 | journal_id | 建库时的 USN JournalID（增量校验用，无则 0） |
| 24 | i64 | base_usn | 建库时已吸收到哪个 USN |
| 32 | u64 | root_frn | 卷根目录 FRN |
| 40 | u64 | n_records | 记录数（含文件与目录） |
| 48 | u64 | n_dirs | 目录数（= dir tree 行数 = dir_stat 行数） |
| 56 | u64 | off_records | 记录 SoA 起始 |
| 64 | u64 | off_names | 名池起始 |
| 72 | u64 | len_names | 名池字节数 |
| 80 | u64 | off_dirtree | 目录树索引起始 |
| 88 | u64 | off_dirstat | dir_stat（varint 块）起始 |
| 96 | u64 | off_blockidx | dir_stat 块索引起始 |
| 104 | u32 | n_blocks | dir_stat 块数（每块 ≤256 条） |
| 108 | u32 | crc32 | header[0..107] 的 CRC32（IEEE） |
| 112 | u8[16] | reserved | 置 0 |

## 3. 记录 SoA（`n_records` 行，按 frn 升序，= 枚举顺序，天然有序）

**struct-of-arrays，段内连续；每段按字段类型紧排，便于 mmap 后按需触碰**

| 段 | 类型 | 长度 | 说明 |
|---|---|---|---|
| frn | u64 | n×8 | 文件记录号（高 16 位是序列号） |
| parent | u64 | n×8 | 父目录 FRN |
| attr | u8 | n | 只要低 8 位（0x10 = 目录） |
| mtime | u32 | n×4 | unix 秒；ENUM 不给时间戳时为 0（见设计 §2 实测） |
| name_off | u32 | n×4 | 名池偏移 |
| name_len | u16 | n×2 | UTF-8 字节数 |

体积（本机 5.84M 条）：8+8+1+4+4+2 = 27 B/条 ≈ **150 MB**。

## 4. 名池 `names blob`

- 纯 UTF-8，**不带分隔符**；通过 `name_off/name_len` 定位。
- 目录名与文件名混放；同一字符串不共享（先按实测体积走，后续可做前缀压缩，格式版本 +1）。
- 查询侧做 ASCII 小写折叠比较，**不改写原始字节**（显示要用原名）。

## 5. 目录树索引 `dir tree`（`n_dirs` 行，按 `(parent, name)` 排序）

| 偏移 | 类型 | 字段 |
|---|---|---|
| 0 | u64 | parent |
| 8 | u32 | name_off |
| 12 | u16 | name_len |
| 14 | u16 | pad(0) |
| 16 | u64 | frn |

24 B × 231k 目录 ≈ **5.5 MB**（本机 Project 231k + 系统目录）。

用途：`path → frn` 逐级二分；**这是唯一必须随机访问的结构**，mmap 后热页 ~几十页。

## 6. dir_stat（varint 块，`n_dirs` 条按 frn 升序）

```
block := entry × ≤256
entry := varint(frn - prev_frn)  varint(files)  varint(dirs)
```
- `prev_frn` 在**块内**从块首 frn 开始（块间不连续，靠块索引定位）。
- `files` = 该目录下**直接**文件数；`dirs` = 直接子目录数 —— 存"直接"还是"子树"？
  **决定：存子树累计**（设计 §5.2 的 dir_stat 语义），因为查询要 O(1)；
  直接计数在构建期用完即弃。

实测体积：569,236 条 → **1.67 MB**（vs 固定 24 B = 13 MB）。

## 7. dir_stat 块索引（`n_blocks` 行 × 16 B）

| 偏移 | 类型 | 字段 |
|---|---|---|
| 0 | u64 | first_frn（块首条目的 frn） |
| 8 | u32 | offset（相对 off_dirstat 的字节偏移） |
| 12 | u32 | count（块内条数） |

`n_blocks = ceil(n_dirs / 256)`；本机 2,223 块 → **35 KB**。

查询：对 `first_frn` 二分 → 解码该块（~768 B）→ 块内线性扫描；**一次只碰 1–2 页**。

## 8. 载入与校验

1. mmap 整文件（`PAGE_READONLY`），**不预读**；
2. 校验 magic/version/`crc32(header)`；任一不符 → 视为无效快照，走全量重建；
3. `journal_id` + `base_usn` 与当前卷对比（设计 §6.3）：journal 变了或 `base_usn < FirstUsn` → 重建；
4. 查询路径按 §5/§7 走；名池与记录只在明细查询时触碰。

## 9. 版本与兼容

- `version` 变更即不兼容，旧快照直接丢弃重建（快照是可重建的派生数据，不做迁移）；
- 新增字段一律追加在尾部并升 `version`；
- 文件头 `reserved` 保留给"压缩标志/分片表"等后续扩展。

## 10. 冷启动预算（按本 spec 实算）

| 项 | 体积 | 37 MB/s 冷读 | 热 |
|---|---|---|---|
| header + 块索引 | 35 KB | ~1 ms | <1 ms |
| dir_stat 全量 | 1.67 MB | 45 ms | 2 ms |
| 目录树（仅查询涉及的页） | 5.5 MB 全量 / 2 页 | 9 ms | 2 µs |
| 记录 SoA | 150 MB | 不预读，按需 | — |
| 名池 | ~180 MB | 不预读，按需 | — |

## 11. 实现备注（v1 已落地）

- **卷根没有记录**：`FSCTL_ENUM_USN_DATA` 不返回卷根项，`root_frn` 靠"父目录不在记录里"
  推断（取出现最多的那个 parent）；子树计数按**深度倒序自底向上**累加，不依赖根记录。
- `dir tree` 排序键是 `(parent, fold(name))`，查询侧同样 fold 后二分，**不改写名池原始大小写**。
- `dir_stat` 块内首条 delta 恒为 0，块首 frn 从块索引取（不是从流里推）。
- `flags` bit2 = `blocks_page_aligned`：每个 dir_stat 块起始按 4 KB 对齐，块内条数动态（目标 3.8 KB/块），
  老读取器不受影响（仍按块索引 offset 定位）。
- 名池未压缩（v1 直接用 UTF-8，166 MB）；v2 可加前缀压缩把快照压到 ~200 MB。

