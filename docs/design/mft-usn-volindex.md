# 卷级文件索引 volindex —— MFT + USN 设计（替换现有遍历扫描）

> 目标：把 projdb / hub 里"每次 scan 都递归走目录"的逻辑，换成一个**整卷文件树索引**：
> 首次用 NTFS MFT 建快照，之后用 USN Journal 只追增量，任意子树查询走内存结构。
> 本文所有数字都是本机实测（2026-12-02，F: 卷，NTFS，32GB 内存），探针代码在 `spike/`。

---

## 0. 一句话结论

**首次全量读一次 MFT（本机 7.4 GiB；冷缓存 222 s / 热缓存 12 s），之后每次同步只读 USN（<1 s），
任意目录的"文件数/目录数/最新时间"查询是 ms 级（实测 <root> 307 万文件 29.6 ms，FPSGame 8.5 万 2.0 ms）。**

三个实测反直觉点：
1. **冷缓存下 ENUM 很慢**（26.4k rec/s），热缓存却快 19 倍（495k rec/s）——瓶颈是磁盘不是内核；
   自己顺序读 `$MFT` 稳定在 37–38 MB/s（冷热一样），全量约 205 s。
2. **ENUM 不带 size，也不带时间戳**：本机 5,841,373 条记录里 `TimeStamp != 0` 的有 **0 条**。
   要 size/mtime 必须自己解析 raw `$MFT`（这正是选 raw 做首次全量的硬理由）。
3. **`find` 的"文件数"不能当基准**：<root> 下 find 数出 6,289,717 个条目，而**整个 F: 卷的 MFT
   只有 5,841,373 条记录** —— 多出来的是硬链接多命名与重解析点重复遍历。索引口径是"唯一 FRN"。

---

## 1. 现状：为什么换

| 现状 | 代价（实测） |
|---|---|
| `src/scanner.cpp` 每轮 `scan` 完整递归遍历目录 | `projdb scan <root> --dry` = **100.1 s**（还没写库） |
| 撞 `max_files` 截断（反编译目录 30 万文件封顶） | 大项目统计不准，且每次都要重走 |
| 没有"自上次以来变了什么"的能力 | 只能全量重扫；`last_touch` 靠遍历时顺手取 |
| hub（`test` 分支）也自己遍历一遍 | 同一份磁盘被扫两遍，成本线性叠加 |
| 卷规模 | 本机 F: 卷 **5,841,340** 条 MFT 记录 |

---

## 2. 实测基线（本机 F: 卷）

### 2.1 卷与日志

| 项 | 值 |
|---|---|
| 文件系统 | NTFS，簇 4096 B，扇区 512 B，串号 0xc43492f5（支持区分大小写） |
| MFT 位置/规模 | 起始偏移 3072.0 MB，有效长度 **7589.8 MB** |
| MFT 记录数（ENUM 实枚举） | **5,841,340** |
| USN 日志 | JournalID `0x01dcf4dbd3590509`，NextUsn `0x3fe81b500`，FirstUsn `0x3fc000000`，配额 **32 MB**，记录版本 2–4 |

> 32 MB 配额意味着历史只覆盖约 42 MB 的 USN 区间 —— 一次 `git checkout` 或编译就可能把它冲掉。
> 设计上必须把"journal wrap → 全量重建"当常态路径，而不是异常路径。

### 2.2 三条路的吞吐

| 方式 | 结果 | 换算 |
|---|---|---|
| `FSCTL_ENUM_USN_DATA`（4 MB 缓冲，冷） | 5,841,327 条 / 280.4 s / 682.9 MB | **20.8k rec/s，2.4 MB/s** |
| `FSCTL_ENUM_USN_DATA`（8 MB 缓冲，冷） | 5,841,373 条 / 221.7 s | **26.4k rec/s** |
| `FSCTL_ENUM_USN_DATA`（8 MB 缓冲，热） | 5,841,373 条 / **11.8 s** | **495k rec/s** |
| 原始顺序读 `$MFT`（512 MB 采样，冷/热一致） | 512 MB / 13.5–13.8 s | **37–38 MB/s** → 全量估 **~205 s** |
| `find` 全量遍历 <root> | 6,289,717 条目 / **218.6 s** | 含重复计数（见 §2.4） |
| 目录遍历 `find`（FPSGame） | 85,453 文件 / 3.46 s | **24.7k files/s** |
| `projdb scan <root> --dry` | 100.1 s（撞 300k 截断） | — |
| `projdb scan <root>/game --dry` | 1.7 s | — |

**结论**：
1. 首次全量的瓶颈是**磁盘顺序读**（38 MB/s）不是解析，所以 raw $MFT 优于 ENUM（ENUM 是内核逐条拷贝，反而更慢）。
2. 真正赚的是：**重复查询 0 磁盘 IO** + **增量同步与变化量成正比**。
3. 内存索引实测：5.84M 记录 → **643 MB 工作集**（名字池 332 MB，排序索引 6.6 s 建完）。
4. ENUM 的时间戳字段实测全 0 —— 只有 raw `$MFT` 能同时给 size 与 mtime。

### 2.3 查询延迟（原型 `spike/mft_index.cpp`）

| 查询 | 索引（文件 / 目录） | 耗时 | `find` 对照 | 差异来源 |
|---|---|---|---|---|
| `<root>/game/FPSGame` | 85,453 / 5,323 | **2.0 ms** | 85,453 / 3.46 s | **完全一致** |
| `<root>/game` | 86,112 / 5,389 | **1.1 ms** | 86,112 / 0.79 s | **完全一致** |
| `<root>/maaproject` | 57,445 / 4,549 | **0.9 ms** | 58,625 / 0.61 s | 差 1,180 = 硬链接多命名（`links>1` 的文件有 1,582 个） |
| `<root>` | **3,076,894** / 231,307 | **29.6 ms** | 6,289,717 / 218.6 s | find 越过 reparse 点重复统计（7,696 个链接）；且 6.29M > 全卷 5.84M 记录，必然重复 |

原型构建成本（热缓存）：枚举 11.8 s + 排序建索引 **6.6 s**，**643 MB** 工作集。

### 2.4 口径必须写死：唯一 FRN ≠ 目录条目

| 口径 | 计数 | 谁在用 |
|---|---|---|
| **唯一 FRN**（一个文件算一个，硬链接合并） | <root> = 3,076,894 | 索引默认口径，适合"有多少代码文件/多大" |
| 目录条目（一个名字算一个） | **6,289,735** | `find`/资源管理器视角，适合"有多少路径" |
| 目录条目去重后（`-printf '%D:%i' \| sort -u`） | **3,129,070** | 实测：条目里 **50.3%** 是重复（硬链接 + 重解析点遍历） |
| 硬链接展开（raw `$MFT` 的多个 `$FILE_NAME`） | 需解析 0x30 属性 | 需要与 `find` 完全对账时 |

设计上：索引默认按唯一 FRN 统计，并额外提供 `link_count`，需要"条目口径"时按 `sum(link_count)` 换算。

**待归因的 1.7%**：索引当前统计 **3,076,916** 个文件，而 `find` 去重后是 **3,129,070**（差 52,154）。
初步怀疑两类原因，P2 要逐一定位：①快照是某个时刻的切片，之后的增删没算；
②记录里父目录找不到（例如卷根、或某些目录自身没有 MFT 记录被枚举到）时，其下文件被静默丢弃。

---

## 3. 技术选型（五条路，选三条组合）

| 方案 | 能拿到 | 拿不到 | 本机实测 | 角色 |
|---|---|---|---|---|
| **A. `FSCTL_ENUM_USN_DATA`** | FRN、父 FRN、名字、属性、时间戳 | **文件大小**（USN_RECORD 无此字段） | 26.4k rec/s | 降级枚举（无 raw 权限时） |
| **B. 自己解析 `$MFT`** | 上面全部 + **size**、硬链接、ADS、稀疏/压缩 | 需要卷句柄；要写 FILE 记录解析 | 38 MB/s 顺序读 | **首次全量主路径** |
| **C. `FSCTL_READ_USN_JOURNAL`** | 增量事件（reason 位 + FRN + 名字） | 只覆盖日志窗口 | 与变化量成正比 | **增量主路径** |
| **D. `ReadDirectoryChangesW`** | 应用内实时事件 | 只覆盖进程活着期间；不覆盖全卷 | — | 可选：秒级新鲜度 |
| **E. 现有递归遍历** | 一切（含 size/loc） | 慢、无增量 | 24.7k files/s | **兜底**（非 NTFS/无权限） |

**决策**：`B 首次全量 → C 增量 → A/E 降级`；D 只在需要"事件驱动刷新"时挂上。

---

## 4. 架构

```
            ┌──────────────────── volindex（library 或常驻进程）────────────────────┐
            │  per-volume:  snapshot(SoA + 名池 + journalID/baseUsn)                  │
  build ────┼─▶ raw_mft_scan  ──▶  index(内存: 记录 + parent 排序区间 + dir_stat)     │
  sync  ────┼─▶ usn_read      ──▶  apply(delta)  ──▶  dir_stat 增量维护               │
  query ────┼─▶ path→FRN 二分缓存 ──▶ dir_stat O(1) / 子树 BFS 明细                   │
            └───────────────┬───────────────────────┬───────────────────────────────┘
                            │                       │
                   projdb scanner            hub 资源扫描 / MCP
```

- **模块**：`src/volindex/{vol_api.hpp, vol_mft.cpp, vol_usn.cpp, vol_store.cpp, vol_query.cpp}`
- **两种形态**：内嵌（扫描时进程内建，跑完可选保留快照）／常驻（计划任务开机预热，多 consumer 共享共享内存）
- **落盘**：每卷一个 `data/volindex/<serial>.snap` + `<serial>.ckpt`（journalID + baseUsn）
- **新鲜度契约**：`sync()` 返回"索引已追到 usn=X"；调用方可以据此判断是否要强制重建

---

## 5. 数据模型

### 5.1 内存（SoA，压缩友好）

```c
struct VolIndex {
  // 记录（按 frn 升序 = 枚举顺序，天然有序）
  uint64_t* frn;      // 记录号
  uint64_t* parent;
  uint64_t* size;     // 仅 raw 解析有
  int64_t*  mtime;
  uint32_t* name_off;  // 名池偏移
  uint16_t* name_len;  // UTF-16 字节数
  uint8_t*  attr;
  // 派生
  uint32_t* order;     // 按 (parent, name) 排序后的下标
  Range*    children;  // parent → [lo,hi)（有序数组 + 二分）
  DirStat*  dir_stat;  // 每个目录预聚合（见 5.2）
};
```

### 5.2 目录预聚合（O(1) 查询的关键）

```c
struct DirStat { uint64_t files, dirs, bytes; int64_t max_mtime; };
```
增量维护：新增/删除一个文件只改**父目录**一项（`dirs` 变则向上改祖先）；
rename 只改名字不动统计；大小变化按差值修正。这样"某目录下有多少文件/多大/最新"是数组查表。

> 明细查询（列出文件、按扩展名统计）仍走 `children` 区间 BFS，但只在需要时做。

### 5.3 快照格式

```
magic "PVIDX1\0" | version | volumeSerial | journalID | baseUsn | recordCount | flags
[ frn | parent | size | mtime | attr | nameLen ]  ×N   （delta/varint 编码）
[ name pool (UTF-16LE, front-coded) ]
[ dir_stat × dirCount ]
[ crc32 ]
```
- 压缩用仓库已有的 `miniz`（deflate），实测文本名池压缩比通常 2–3x
- 载入走 mmap，避免 600 MB 的解析峰值；版本不匹配直接重建

### 5.4 落盘的三种做法（本机实测，5,841,374 条记录）

| 做法 | 磁盘 | 内存常驻 | 建库耗时 | 子树查询 | 说明 |
|---|---|---|---|---|---|
| **纯内存 + 每次重建**（原型） | 0 | **643 MB** | 枚举 + 建索引 6.6 s | 1.5–29.6 ms | 进程退出即释放，不持久 |
| **SQLite 落盘**（`files` 表 + `(parent,name)` 索引） | **635–641 MB**（含 dir_stat 569,236 行 → 645–652 MB） | 只需 page cache（给 128 MB） | insert **5.1 s** + index **4.6 s**（单事务、journal=OFF） | 递归 CTE **129 ms**（8.5 万）/ **2 994 ms**（308 万）；预聚合查表 **0.13 ms** | 可直接用 SQL 与业务表 JOIN；写放大与 B-tree 维护是代价 |
| **二进制快照 + mmap**（推荐终态） | 估 150–250 MB（deflate 名池） | 只算触碰页 | 落盘 <1 s（dump 内存结构） | 与内存版同级（ms） | 自己写格式，换取体积与冷启动 |

实测要点：
1. **SQLite 不适合"每次现算子树"**：同一条查询递归 CTE 129 ms（FPSGame，8.5 万文件），而预聚合表 0.39 ms —— 差 330 倍；查全 `<root>`（308 万文件）时 CTE **2 994 ms / 预聚合 0.12 ms**，差距 **2.5 万倍**。`dir_stat` 不是优化项，是能不能用的分界线。
   所以落盘方案**必须**把 `dir_stat`（每个目录的 files/dirs/bytes/max_mtime）物化，查询才不退化。
2. 建库比想象中快（10 s 级），因为单事务 + `journal_mode=OFF`；生产环境开 WAL 后写入会慢 2–3 倍，
   但这是"一次性建库"的成本，不是查询成本。

> 口径：`dir_stat.dirs` 比递归 CTE 少 1 —— CTE 把"被查询目录自身"也算进 dirs，`dir_stat` 只数后代；两侧 files 完全一致（85,453 / 3,076,909），差 1 是预期的，不是 bug。
3. **不要塞进 `projdb.db`**：那个库 68 MB、装的是不可重建的判断字段（purpose/key_logic/gotchas），
   备份/脱敏/doctor 都按"小而稳定"设计；混进 641 MB 可重建数据会把这三条流程全拖慢。
   **落盘目标应是要淘汰的 `data/resource.db`**（`files` 表本来就记录文件位置），或者独立的 `volindex.db`。

### 5.4 要不要进 SQLite

默认**不进**：查询全在内存里，SQLite 只存 projdb 自己的 L1/L2/L3。
只有在需要"索引与业务表 JOIN"时才物化 `file(frn,parent,name,size,mtime,attr)` 到库，
并明确它是**可丢弃的派生表**（重建代价 = 一次全量）。

---

### 5.5 把常驻内存压到"接近 0"（实测，`spike/mmap_probe.cpp`）

结论先说：**能做到，但"0 常驻"和"查询快"是互斥的**，本机磁盘类型决定了两者的分界线。

实测（F: 卷的 651 MB 索引文件，整体 mmap，随机读 2000 页 = 8 MB）：

| 阶段 | 进程 WorkingSet |
|---|---|
| 刚 mmap 完（映射 651 MB，一页没读） | **4.1 MB** —— 映射本身不占物理内存 |
| 随机读 2000 页之后 | 11.9 MB |
| `OfferVirtualMemory`(32 次, 全成功) + `EmptyWorkingSet` | **0.3 MB** |
| 再读同一批 2000 页（页面仍在 OS standby） | 8.1 MB，耗时 **2.1 ms**（≈1 µs/页） |
| **冷读**（页面不在 OS 缓存，第一次） | **4.4 ms/页** |

最后一行是关键约束：**F: 是 USB 外置 SSD**（Realtek RTL9210 / USB 总线），随机 4 KB 读 **~4.4 ms**，
顺序读只有 37 MB/s。所以：

- 想"RSS ≈ 0"：空闲时 `EmptyWorkingSet` 把工作集刷回 standby，实测 **0.3 MB**；
  热查询靠系统 standby 缓存（不计入进程 RSS，但占可回收内存）。
- 一旦页面被真正淘汰，每次缺页 **4.4 ms**。一个 231k 目录的 `dir_stat`（5.5 MB）若全冷，
  查一次要 1400 页 × 4.4 ms ≈ **6 s** —— 不可接受。

因此推荐**三层**，而不是"全 0"：

| 层 | 内容 | 体积（紧凑编码） | 常驻策略 |
|---|---|---|---|
| T0 热 | `dir_stat`（每目录 files/dirs/bytes/max_mtime）+ 顶层目录名 | **≈6 MB** | **常驻**，永不淘汰 |
| T1 温 | 记录 SoA（frn 6B / parent 6B / mtime 4B / attr 1B） | ≈130 MB | mmap，按需；空闲 30 s 后可 `EmptyWorkingSet` |
| T2 冷 | 名池（UTF-8 + 前缀压缩） | ≈90–160 MB | mmap，仅明细查询触碰 |

这样稳态 RSS ≈ **6–15 MB**（对比全内存 643 MB，降 40 倍以上），
而"目录级统计"这类 99% 的查询仍然是**内存数组查表**，不受磁盘随机读影响。

实现要点：
- 用 `CreateFileMapping` + `MapViewOfFile`，文件头写 magic/版本/journalID/baseUsn，载入即校验；
- 空闲定时器（如 30 s 无查询）调 `EmptyWorkingSet(GetCurrentProcess())`，RSS 立刻回落到 1 MB 内；
- `OfferVirtualMemory` 在本机对**文件映射视图**只标记不回收（实测 ok 但 WS 不降），**真正有效的是 `EmptyWorkingSet`**；
- 常驻服务也可以"按需唤醒"：查询到达 → 触发缺页 → 页面从 standby 回来（1 µs/页，只要系统还有空闲内存）。

### 5.6 内存压到极低：把 T0 编码压干（实测）

`dir_stat` 的 569,236 行如果用固定 24 B 存是 13 MB；换成 **frn 差分 + varint** 只要 **1.67 MB**
（8 倍），且大部分目录根本不需要常驻。

实测（本机 F: 卷）：

| 方案 | 行数 | 常驻体积 |
|---|---|---|
| 固定宽度 24 B/行（原型） | 569,236 | 13.03 MB |
| **差分 + varint（全量）** | 569,236 | **1.67 MB** |
| 去掉 `decompilation` 冻结层（115,640 个目录） | 453,596 | **1.33 MB** |
| 只留浅层（深度 ≤ 4） | 6,410 | **0.02 MB（20 KB）** |
| 项目级聚合 manifest（61 个项目） | 61 | **2 KB** |

目录深度分布也解释了这个效果：`depth=6` 有 **212,787** 个目录、`depth=7` 有 81,562 个 ——
绝大多数是 `node_modules` / `Library` 这种深树，而查询只用到项目根附近。

**极低内存布局（稳态 ≈ 2 MB，空闲 0.3 MB）**

| 层 | 内容 | 常驻 |
|---|---|---|
| L0 | manifest：61 个项目的 files/dirs/bytes/max_mtime | 2 KB |
| L1 | 浅层目录表（深度 ≤ 4，6,410 条） | 20 KB |
| T0 | 全量 dir_stat：按 frn 升序、**256 行一块 + 块起始 frn 索引（2,223 条 × 8 B = 18 KB）** | 1.67 MB + 18 KB |
| T1 | 记录 SoA（frn/parent/mtime/attr） | mmap，0 常驻 |
| T2 | 名池（UTF-8 + 前缀压缩） | mmap，0 常驻 |
| 空闲 | 30 s 无查询 → `EmptyWorkingSet` | **0.3 MB** |

- varint 数组不能直接二分，所以按 **256 行一块**切分：块索引常驻（18 KB），命中块现场解码
  （~768 B，微秒级）；查询一次只碰 1–2 页。
- 这样 **T0 冷载入只要 1.67 MB / 37 MB/s ≈ 45 ms**（原来是 13 MB → 352 ms）；mmap 时启动 0 读盘。
- `bytes` 与 `max_mtime` 不必逐目录常驻：USN 事件自带时间戳，增量维护；全量重建时只在项目根算一次。

## 6. 关键算法

### 6.1 路径 → FRN
逐级 `(parent, name)` 在对 `order` 的区间里二分；名字侧统一 UTF-16 小写折叠
（ASCII 走查表，非 ASCII 用 `LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE)`，且**只在装载时折一次**）。
结果进 LRU（项目根、常用目录几乎全命中）。

### 6.2 增量应用（USN reason → 动作）

| USN_REASON_* | 动作 |
|---|---|
| `FILE_CREATE` | 插入记录，父目录 files+1，bytes += size |
| `FILE_DELETE` | 删记录（按 FRN），父目录计数 -1；**延迟到 rename 对消后**再删 |
| `RENAME_OLD_NAME`/`RENAME_NEW_NAME` | 同一 FRN 的一对记录：只改 name/parent，不动 size；统计按"移出/移入"两目录各改一次 |
| `DATA_OVERWRITE/EXTEND/TRUNCATION` | 改 size 与 mtime（增量只给时间，size 变化需按需 `OpenFileById` 或标记脏、下次全量校） |
| `CLOSE` | 作为"该文件事件结束"的合并点，避免一文件多事件重复处理 |

- **rename 必须在同一批 USN 里配对**：否则会出现"文件消失"的假象（先 OLD 后 NEW）。
- **delete 后 FRN 可能被复用**：应用增量前先校验 `journalID` 与 usn 单调；跨 wrap 直接重建。

### 6.3 一致性判定（什么时候必须重建）

```
if (snapshot.journalID != current.journalID)                  → 重建
if (snapshot.baseUsn < current.FirstUsn)                      → 重建（wrap）
if (mft_valid_len 变化 > 20% 且 记录数差 > 5%)                → 重建（疑损坏/大量删除）
否则 READ_USN_JOURNAL(from=baseUsn) 追平，更新 baseUsn
```

---

## 7. 坑清单（每条都给处理）

| 坑 | 处理 |
|---|---|
| **硬链接**：一个 FRN 多个路径 | 记录按 (frn,parent,name) 多行；统计按 FRN 去重，`bytes` 只算一次 |
| **ADS（:Zone.Identifier 等）** | 只认 `$DATA` 无名流；命名流忽略 |
| **重解析点**（symlink/junction） | `attr & REPARSE_POINT` 标记，**不展开**；避免环 |
| **稀疏/压缩文件** | size 用 `$DATA` 的逻辑大小；`AllocatedSize` 另存（统计可选） |
| **FRN 复用** | 见 6.3：journalID + usn 单调校验，跨 wrap 重建 |
| **大小写** | 名字装 UTF-16 + 小写折叠，查询折叠；保留原名用于显示 |
| **长路径 >260** | 我们从记录拼路径，不受 MAX_PATH 限制（比遍历更稳） |
| **UNC/网络盘、ReFS、exFAT** | 没有 MFT → 自动降级 E（遍历） |
| **权限** | raw/ENUM 需要卷句柄 `GENERIC_READ`；本机实测**非提权也能打开**（`net session` 显示非管理员），但不能保证 —— 必须有 E 兜底 |
| **杀软/EDR** | 读原始卷可能被拦或限速；首次全量要能中断续跑（按 FRN 断点） |
| **USN 记录版本** | 本机支持 2–4；解析按 `MajorVersion` 分派，未知版本跳过并计数 |
| **系统元文件**（`$MFT`/`$UsnJrnl` 等） | 保留但标记 `system=1`，默认不计入项目统计 |
| **MFT 稀疏区**（NTFS 3.1 空洞） | 读到 `0xFFFFFFFF` 的 FILE 记录直接跳过（不是 EOF） |
| **卷快照/VSS** | 索引只对"当前卷"有效；VSS 路径单独识别并拒绝 |

---

## 8. 与 projdb 的接线（"替换现有逻辑"具体改哪）

| 位置 | 现在 | 换后 |
|---|---|---|
| `src/scanner.cpp` `discover_projects` | 逐层 `list_dir` + 标记文件判定 | `volindex.Subtree(root, depth)` + 结构判定（同一套判据，数据源换） |
| `src/scanner.cpp` `scan_project` | 递归 `fs::directory_iterator` 统计 | `dir_stat(frn)` 直接取 files/bytes/max_mtime；`lang` 按扩展名统计走区间 BFS |
| `loc`（代码行数） | 逐文件读 | **不放进首次全量**：只对"代码扩展名 + size 变化"的文件按需读；其余用 `size/平均行宽` 估算并标注 `loc_estimated=1` |
| `last_touch` | 遍历时取最大值 | `dir_stat.max_mtime`（增量维护，零成本） |
| 新命令 | — | `projdb vol build\|sync\|stat\|query <path>`、`scan --source=mft\|walk` |
| 配置 | — | `config.json: {volindex:{enabled,volumes:["F:"],usnQuotaMB:512,refreshSec:60}}` |
| MCP | `find_projects`/`get_project`/`find_symbol` | 新增 `find_files{name?,ext?,minSize?,since?}`（卷内，ms 级） |
| 缓存 | 卡片里的 file_count 每次重算 | 物化：`project_stat` 每次 `sync` 后刷新受影响的项目（按 path 前缀匹配） |

**不动的东西**：L1/L2/L3 的数据模型、FTS 检索、`doctor` 语义、MCP 现有工具。
替换只发生在"文件从哪来"这一层，接口保持一致，出问题 `--source=walk` 一行回退。

---

### 8.5 三个需要拍板的点（影响工作量与风险）

| 选择 | 选项 A（保守） | 选项 B（激进） | 代价差 |
|---|---|---|---|
| **权限/形态** | 内嵌：`projdb vol sync` 用时提权（或用户自己开管理员终端） | 常驻服务/计划任务，开机预热，多 consumer 共享 | B 多 ~200 行 + 常驻 643 MB 内存 |
| **替换范围** | 只替换"发现 + 统计"（文件数/大小/时间） | 连 `loc` 与符号扫描也改成"只读变化的文件" | B 收益小（loc 必须读内容），但能省 90% 重复读 |
| **统计口径** | 唯一 FRN（硬链接合并，与 find 自然不同） | 目录条目（跟 `find` 完全对账，需解析多 `$FILE_NAME`） | B 多 ~150 行，换来"数字和资源管理器一致" |

我的建议：**内嵌 + 只替换发现与统计 + 唯一 FRN 口径** 先落地（P1–P3），
把常驻服务与条目口径留到有明确需求再上。

---

## 9. 验收判据（能复现的命令 + 数字）

| # | 判据 | 命令 | 通过标准 |
|---|---|---|---|
| A1 | 与遍历一致 | `find <root>/game/FPSGame -type f \| wc -l` vs `projdb vol query <root>/game/FPSGame --json` | 文件数**完全相等**（本机 85,453），查询 < 50 ms |
| A2 | 二次启动不枚举 | 第二次 `projdb vol stat` | < 5 s，且 `enum_calls=0`（打点） |
| A3 | 增量正确 | 造 50 个文件：create/rename/delete 各一轮，每次跑 `vol sync` | 每次 sync < 200 ms，结果与 `find` 一致 |
| A4 | 资源 | `vol stat --json` | 6M 记录 ≤ 700 MB 内存；快照 ≤ 250 MB |
| A5 | 不回归 | `bash tests/acceptance.sh` + 3 个样板 walk vs mft 输出 diff | 21 PASS；diff = 0 行 |
| A6 | 降级 | 对 exFAT/网络盘跑 `scan` | 自动走 walk，结果与改前一致 |
| A7 | 坏快照 | 篡改 `baseUsn` 使旧于 `FirstUsn` | 自动全量重建并告警，不产出错数据 |

---

### 9.5 P1 已落地（实测，`src/vol_*.cpp` + `projdb vol`）

| 项 | 实测 |
|---|---|
| 快照构建（冷缓存，整卷 F:） | **266 s**（枚举 255 s + 累计/落盘 11 s） |
| 快照体积 | **331 MB**（记录 158 MB + 名池 166 MB + 目录树 13.7 MB + dir_stat 1.67 MB） |
| dir_stat | **1.67 MB / 2,224 块**（spec 预估 1.67 MB / 2,223 块） |
| 查询正确性 | FPSGame **85,453** = `find`；game 86,112 = `find`；maaproject 57,445 = SQLite 版 |
| 查询延迟（同进程热） | **0.20–0.29 ms** |
| 冷进程端到端（含进程启动） | **95 ms** |
| 进程 RSS（mmap 331 MB，未预读） | **5.1–5.2 MB** |
| 回归 | `tests/acceptance.sh` 21 PASS / 0 FAIL；隐私闸门 56 文件 0 命中 |

命令：
```bash
projdb vol build F: --out data/volindex/F.snap --verbose   # 建快照（~4.5 min 冷缓存）
projdb vol info  data/volindex/F.snap                      # 摘要 + RSS
projdb vol query data/volindex/F.snap "<root>/game/FPSGame" [--json] [--rss] [--repeat N]
```

**踩到的坑（已写进实现）**：`FSCTL_ENUM_USN_DATA` **不给卷根目录发记录**，
所以不能用"从 root_frn 往下 DFS"来累计子树计数（那样只会得到直接子项数）——
改成**按深度自底向上累加**（父不在目录表里即视为顶层），与根记录是否存在无关。

## 10. 分期与回滚

| 期 | 交付 | 判据 | 回滚 |
|---|---|---|---|
| **P0**（已完成） | `spike/probe_usn.cpp`、`probe_raw.cpp`、`mft_index.cpp` + 本文数字 | 见 §2 | 无副作用（只读探针） |
| **P1** | `vol_mft` + 快照载入 + 查询 CLI（不动 projdb） | A1/A2/A4 | 删 `data/volindex/*` |
| **P2** | `vol_usn` 增量 + wrap 重建 | A3/A7 | 关闭 `enabled` |
| **P3** | scanner 接 `--source=mft`，灰度 3 个项目 | A5/A6 | `--source=walk` |
| **P4** | hub 接入、常驻预热、监控面板（journal 覆盖率/重建次数/查询 p99） | A2 + 指标 | 停服务 |

估算：P1 ≈ 800 行 C++（raw FILE 记录解析是大头：`0x10` 标准信息 / `0x30` 文件名 / `0x80` 数据），
P2 ≈ 400 行，P3 ≈ 200 行改动。

---

## 11. 明确不做

- 不做文件内容哈希（那是备份/去重的事，`hub` 已有单独设计）
- 不做全文索引（projdb 的 FTS 只索引卡片与符号名）
- 不做跨卷统一排序（按卷独立，查询时显式指定卷）
- 不追求"网络盘增量"（SMB 没有 USN；只能遍历 + 缓存）

---

## 附录：探针复现

```bash
export PATH="/f/env/cpp/mingw64/bin:$PATH"      # 本机工具链
cd spike
g++ -std=c++20 -O2 probe_usn.cpp  -o probe_usn.exe                 # ENUM 吞吐 + 权限
g++ -std=c++20 -O2 probe_raw.cpp  -o probe_raw.exe                 # 原始 $MFT 顺序读
g++ -std=c++20 -O2 mft_index.cpp  -o mft_index.exe -lpsapi         # 建索引 + 子树查询

./probe_usn.exe F                 # open/usn/enum 三段实测
./probe_raw.exe F 512            # 顺序读速率与外推
./mft_index.exe F "<root>/game/FPSGame" "<root>"   # 索引构建 + 查询延迟
```
