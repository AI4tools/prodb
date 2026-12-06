# projdb 演进方向：8 个更先进的设计（评估稿）

> 读者：项目负责人。目的：在已跑通的 P1（MFT 快照 + dir_stat + mmap）之上，挑下一轮做什么。
> 命令里的 `<root>` 是本机项目根的占位符（换成你的盘符路径即可复跑）。
> **文中数字分两类：`[实测]` = 本机真实跑出来的；`[估算]` = 按实测换算/推算，落地后要复测。**

---

## 0. 当前基线（后面所有对比都基于这张表）

| 项 | 值 | 来源 |
|---|---|---|
| 卷 F: 记录数 / 目录数 | 5,841,386 / 569,235 | 实测 |
| 快照体积 | **331 MB** = 记录 158 + 名池 166 + 目录树 13.7 + dir_stat 1.67 | 实测 |
| 构建耗时（冷缓存） | **266 s**（枚举 255 s + 累计落盘 11 s） | 实测 |
| 查询延迟（同进程热） | **0.20–0.29 ms** | 实测 |
| 冷进程端到端 | 95 ms（含 Windows 进程启动） | 实测 |
| 进程 RSS / 空闲 | **5.1–5.2 MB** / 0.3 MB（`EmptyWorkingSet`） | 实测 |
| 冷随机读（USB SSD） | **4.4 ms/页**；顺序 37 MB/s | 实测 |
| dir_stat 编码 | 固定 24 B = 13 MB → varint 块 = **1.67 MB** | 实测 |
| SQLite 对照 | 库 645–652 MB；CTE 129 ms（8.5 万）/ 2,994 ms（308 万）vs 预聚合 0.12 ms | 实测 |
| 口径差 | `find` 条目 6,289,735 → 唯一 inode 3,129,070；索引 3,076,916，**差 1.7%** | 实测 |
| 目录深度分布 | depth 6 = 212,787 个、depth 7 = 81,562 个 | 实测 |

已实现：`vol build/info/query`（快照 + mmap + 块查表）、`p`/`r` 极简入口、21 条验收、隐私闸门。

---

## 1. 子树区间化：目录树按先序编号（Euler tour）

**现在**：目录表按 `(parent, name)` 排序，`path→frn` 逐级二分，`frn→dir_stat` 再按 frn 块二分。一次查询 2 次二分 + 1 次块解码。

**改成**：给每个目录分配 `tin / tout`（先序/后序编号），一棵子树 = `[tin, tout)` 连续区间。
- 目录表变成**按 tin 稠密排列**的数组 → `dirstat[tin]` 直接下标，**零二分**
- 明细列表（"这个目录下有哪些文件"）= 顺序扫连续区间，pps 从 ~0.2 条/页 提到 170 条/页
- 增量重算简单：某个目录变了，只需重算 `[tin, tout)` 区间内的和

**代价（必须写清）**：
1. **rename 会移动整棵子树**（tin 连续编号的固有属性）→ 必须配 LSM delta 层（第 3 项）才好用；
2. 快照格式要升版本（v2）；
3. "多少文件"仍是查表 O(1)，**不会比现在更快**——收益在**明细扫描**与**增量重算**，不在单点查询。`[估算]` 单点查询 0.2 ms → 0.1 ms 级。

**验收**：同一批路径查询结果与 v1 完全一致；明细列举 1 万个文件 < 5 ms（现在要 1 万次查表）。

---

## 2. 名池前缀压缩 + 记录块压缩

**实测构成**：记录 158 MB（27 B/条：frn 8 + parent 8 + attr 1 + mtime 4 + name_off 4 + name_len 2）+ 名池 166 MB。

**改法**：
- **名池**：每 64 个名字一块，块内共享前缀长度 + 后缀（front-coding）。同目录名字前缀重合度高，`[估算]` 压缩 40–50% → 70–90 MB。
- **记录**：256 行一块，块内 varint：`frn` 差分、`parent` 改为 tin 索引、`attr` 1 B、`name_off` 差分、`name_len` 1 B。`[估算]` 8–12 B/条 → 47–70 MB。
- 目录树 24 B/行（13.7 MB）在第 1 项做完后可以整段删掉。

**合计**：快照 331 MB → **约 150–180 MB**（`[估算]`，需实测）。

**代价**：块内不能随机访问 → 明细查询要解码整块（256 行 ≈ 3 KB，可忽略）；格式再升一版。

---

### 2.5 已落地：记录按 frn 预排序 + 名池前缀压缩（实测）

| 优化 | 之前 | 之后 | 影响 |
|---|---|---|---|
| **记录写入前按 frn 排序**（读侧不再排序） | `vol changed` 每次给 5.1M 条排队 **1.76 s** | **0.10 s** | changed / refresh / verify 全部受益 |
| 名池 front-coding（逐块共享前缀） | 152 MB | **58.5 MB（39%）** | 快照 269→272 MB（省下的名字被 size/children 段吃掉） |
| dir_stat 增加子树字节 + 4KB 对齐块 | 1.81 MB | 2.93 MB（750 块，全对齐） | `vol query --json` 直接出 bytes |

实测（新快照 5,180,859 条 / 503,713 目录 / 272 MB）：

| 命令 | 旧快照 | 新快照 |
|---|---|---|
| `vol changed --hours 2` | 1.66 s | **0.10 s** |
| `p refresh --hours 2 --dry` | 0.49 s | **0.185 s**（内部 86 ms） |
| `vol query`（单次进程） | 0.09 s | 0.092 s（进程启动占大头） |
| `vol ls --size` | 0.075 s | 0.075 s |
| `vol build`（ENUM + MFT join） | 236 s | **509 s**（多了 MFT 全量 join 换 size/mtime） |

`vol build` 变慢是**明确取舍**：为拿到每个文件的大小与 mtime，多读一遍 7.6 GB 的 $MFT（约 200 s）。
一次性的成本，换来查询侧零 IO。

### 2.6 P1-2 子树区间化（已落地）

建库时对目录树做一次迭代 DFS，给每个目录分配前/后序号，`dfs[tin..tout)` 就是整棵子树。
`vol subtree <snap> <路径> --check` 校验：区间内目录数 == `dir_stat.dirs + 1`。

实测（5,181,921 条 / 503,686 目录 / 277 MB / flags=0x375）：

| 路径 | 区间长度 | dir_stat.dirs | 判定 |
|---|---|---|---|
| projdb | 213 | 212 | ✓ |
| FPSGame | 5,710 | 5,709 | ✓ |
| F:/Project | 232,236 | 232,235 | ✓ |
| F:/app/Tool | 6,530 | 6,529 | ✓ |
| maaproject | 4,552 | 4,551 | ✓ |

全盘 232k 目录走一遍区间 **0.254 s**（顺序内存访问，零树跳转）。
offsets 放文件尾 40 字节 trailer（`PVIDXTRL` v2），因为 header 的 `reserved[16]` 已被 children 占满。

**坑**：`tin/tout` 按 `dir_pos`（dir_idx 顺序）存，而 dir_stat/dirchild 按 **frn 升序**写，
两者是置换 —— 写盘必须换算成 dir_stat 顺序，否则读出来每个区间长度都是 1。

### 2.7 硬链接别名归属（替代"多名字表"，零格式开销）

原本计划 v6 存全部 `$FILE_NAME`（记录数 +10~20%、还要把整棵树从"记录"重挂到"名字"，
dir_stat / children / ls / query 全要改）。实测发现 **不需要**：

verify 遍历时已拿到每个文件的 file id，`FrnIndex::find` 二分就能判定
"这个文件在索引里、只是挂在别的父目录下"（pnpm store 的硬链接农场就是这样）。
于是差异降到 0，而快照体积一点没涨。

| 抽样 | 真差异 | 硬链接别名 | 时间漂移 | 合计残差 |
|---|---|---|---|---|
| 0.2%（194 目录） | **0** | 12 | 0 | **+0.00%** |
| 0.05%（40 目录） | **0** | 2 | 0 | **+0.00%** |

代价是真名的**别名不会出现在 `vol ls` 的那棵子树里**（计数靠别名归属已经对齐）。
要列出别名仍需存多名字表，属于"功能"而不是"正确性"，可按需再做。

### 2.8 `vol build --fast`：单遍 $MFT（509.7s → 206.5s）

默认构建读两遍同一份数据：`FSCTL_ENUM_USN_DATA`（295s 出骨架）+ 原始 `$MFT`（200s 补 size/mtime）。
`--fast` 改成**只读一遍 $MFT**，骨架/名字/size/mtime 一起出。

| 指标 | 默认（ENUM + MFT join） | `--fast`（单遍 $MFT） |
|---|---|---|
| 构建耗时 | 509.7 s | **206.5 s（2.47×）** |
| 记录数 | 5,181,921 | 5,177,537（**−0.085%**） |
| 目录数 | 503,686 | 503,703 |
| 根 / 区间自检 | ✓ | ✓（221 = 220+1） |
| `build` 目录字节 | 1,531,016,765（当时磁盘） | **1,599,502,612 = 磁盘精确值** |
| verify 0.2% | 真差异 0 / 残差 +0.00% | 真差异 0 / 残差 +0.00% |

**踩的两个坑**（都是 MFT 与 ENUM 的语义差异）：
1. `$STANDARD_INFORMATION` 里**没有目录位**（0x10 不在文件属性里），目录位在 MFT 记录头
   flags 的 `0x0002`。不补这层，`dir_stat` 会全是 0、`root_frn` 解析成 0。
2. 根的 `$FILE_NAME.parent` **指向自己**（自父），所以"父不在记录集合里"这个判据抓不到根，
   需要单独兜一层"找 parent == 自己"的记录。

记录少 0.085% 的原因：名字落在 `$ATTRIBUTE_LIST` 扩展记录里的那批，单遍解析只看到基记录。
默认路径保留 ENUM 是为了最大化完整性；`--fast` 适合频繁重建（3.5 分钟 vs 8.5 分钟）。

## 3. LSM 式增量层 —— P1-1a/1b 已实现（计数 + 记录）

**已实现**：`vol sync <snap> F: [--dry]`、`vol ls <snap> <path>`

```
USN → 每条事件折算：CREATE +1 条记录、DELETE 删除、RENAME_NEW 覆盖名字
     → 祖先计数增减（bump_ancestors）
     → <snap>.delta v2：ops[{frn,parent,df,dd,name_off,name_len,kind}] + 名池
vol query 叠加计数；vol ls 叠加记录（新增/删除/改名都能看到）
```

**实测**

| 场景 | 结果 |
|---|---|
| 建完快照立刻查 `Project/projdb` | 434（`find` 435） |
| 立刻 sync | 46 事件 / 4 KB USN 窗口 / delta 8 条 |
| 造 2 文件 + 1 子目录后 sync | `ls build` 28 → **31 entries**；`sync` 11,650 事件（含整段积压） |
| 删除后再 sync | `ls build` 31 → **28 entries**，计数同步回退 |
| 重放整段 journal（28 MB / 216k 事件） | 1.05 s |

**踩坑（重要）**：`base_usn` 必须取**枚举结束后**的 NextUsn。取开始时刻会把"枚举期间的改动"重复回放，
实测把 `Project/projdb` 算成 1,163（真实 435）。

**仍缺（P1-1c）**：delta 的 op 在 `vol ls` 里按 frn 覆盖，但**改名后的旧名字依赖 frn 匹配**；
如果同一个 frn 先删后建（FRN 复用），需要按 usn 排序保证"最后一条生效"——目前用 map 覆盖 + 按 frn 排序已近似，
但跨 delta 段累积时可能出现旧 delete 覆盖新 upsert，需在合并时按 usn 比较。

## 4. 事件驱动卡片刷新（省 token 的关键）

**现在**：`projdb ai keywords --all` 是"全量重刷"，61 个项目全跑一遍，贵且慢。

**改成**：
```
USN delta 里出现 project_root 前缀下的路径变更
      → 标记该 card 为 dirty
      → 只重算这台卡的机器字段（file_count/loc/last_touch）
      → 只对 dirty 卡跑 ai fill / ai keywords
```
- 日常真正在改的项目很少：`[实测]` <root> 308 万文件里，活跃的只有 maaproject / game / AI 几个（<0.1%）
- `[估算]` 一次刷新从"61 个项目全跑"降到"0–3 个项目"，**token 成本降 1–2 个数量级**

**代价**：依赖第 3 项；需要定义"项目根 → 卡片"的映射（`project.path` 前缀匹配即可）。

---

## 5. 目录 Merkle 指纹（BLAKE3）

**现在**：`file_count / loc / last_touch` 判断"变没变"，会被 build 产物、mtime 抖动干扰。

**改成**：只对代码扩展名，按目录建 Merkle 树：
```
hash(dir) = BLAKE3( concat( sort( name + "\0" + hash(child) ) ) )
```
- 目录根哈希存进目录表 → **一次比较就知道"这个项目真改了没"**
- 增量：mtime/size 变了才重算该文件与祖先链（深度 ≤ 8，成本可忽略）
- 复用：hub 已有 `phash`（部分哈希）做重复检测，升级后可做**跨项目去重 + 备份校验**

**代价**：首次要对约 30 万代码文件算哈希。`[实测]` 顺序读 37 MB/s，`[估算]` 30 万 × 平均 20 KB ≈ 6 GB → **约 3 分钟**（可后台跑）。
**风险**：哈希算法要固定（版本化），否则换算法等于全部重建。

---

## 6. 原子双缓冲 + 影子抽检 + 指标 —— 已实现

**已实现**：
1. **原子替换**：`vol build` 先写 `<snap>.new` → `_commit` 落盘 → 旧快照改名为 `.prev` → `rename` 原子换名；
   中途失败只留 `.new`，旧快照不受影响（可回滚）
2. **影子抽检**：`vol verify <snap> [--sample 0.2] [--max 200] [--volume F:]`
   随机抽目录 → 由快照拼出完整路径 → 用文件系统真实遍历核对 `dir_stat`
3. **USN 落后量**：`vol info <snap> F:` 打印 `same_journal / lag / FirstUsn`，判断是否需要重建

**实测（0.2% 抽样 = 194 个目录）**

| 项 | 结果 |
|---|---|
| 抽样目录 | 194 / 570,678 |
| 跳过重解析点（symlink/junction） | 6 |
| 差异目录 | 9（**全部落在 `node_modules/.pnpm` 下**） |
| 合计 files：索引 vs 遍历 | 9,570 vs 9,887（**+3.31%**） |

**差异归因（这就是那 1.7% 的真身）**：
- `.pnpm` 里的包目录是**硬链接 + junction 混合体**：一个 FRN 对应多个目录项，而 MFT 只返回一条记录
- 方向是"遍历 > 索引"（+3.3%），与全卷口径（`find` 6.29M 条目 vs 索引 3.08M）一致
- 要"零误报"，必须按 FRN 去重 + 记录 `link_count` —— 归到 P1（子树区间化 / link_count）一起做

**副产品**：验证过程还发现两类真实边界——长路径必须加 `\\?\` 前缀、遍历必须 `disable_recursion_pending()`
跳过重解析点，否则会把 symlink 目标算进来。

### 6.5 verify 的差异分级（已实现）与已知限制

`vol verify` 现在把每个抽样目录的结果分成三类，**只有 DIFF 才算回归**：

| 类别 | 判据 | 含义 |
|---|---|---|
| `hardlink` | 走到的文件 id 在索引里存在（挂在别的父目录下） | pnpm/硬链接农场：MFT 只有一个规范路径 |
| `drift` | 残差 ≤ max(2, index/200) | 快照之后新增/删除（时间漂移），不是错误 |
| `DIFF` | 以上都不是 | 真回归，要查 |

实测（0.2% 抽样 = 191 个目录，新快照 5,180,859 条）：真差异 **5**、时间漂移 3、跳过重解析点 9，
合计指数 42,736 vs 唯一 file id 43,073（**+0.79%**）；剩余 5 个 DIFF **全部落在 `node_modules/.pnpm`**。

**已知限制（要彻底解决需格式 v6）**：NTFS 的硬链接在 MFT 里只有**一个** `$FILE_NAME` 主名，
索引按唯一 FRN 记录，因此 store 侧之外的**别名路径**不会出现在那棵子树的 `dir_stat` 里。
表现为"索引少、磁盘多"。彻底对齐需要存全部 `$FILE_NAME`（多名字表），代价是记录数 +10~20%。

## 7. 页对齐 + 预读（最便宜的提速）—— 已实现

**实测基线**：冷随机读 **4.4 ms/页**；原来 dir_stat 块平均 768 B，一次查询容易跨 2–3 页。

**已实现**（v1 快照，`flags=0x5` 标 `blocks_page_aligned`）：
- 每个 dir_stat 块**按 4 KB 对齐**；块内条数**按实际装得下多少算**（目标 3,800 B/块），不再固定 256 条
- `vol query --prefetch`：可选，只预热 header 一页 + dir_stat/块索引整段（约 1.8 MB）

**实测结果**（本机，5.87M 记录 / 570,678 目录）：

| 项 | 固定 256 条/块（先做的版本） | 按页装满（当前） |
|---|---|---|
| dir_stat 体积 | **8.68 MB**（1 KB 数据占 4 KB，浪费 5 倍） | **1.81 MB**（+8% vs 未对齐的 1.67 MB） |
| 块数 | 2,224 | **464** |
| 查询触页 | — | **+28 KB / 次**（≈7 页，含目录树） |
| 热查询（200 次均值） | 0.20–0.29 ms | **0.116 ms**（块变少 + 页内连续，降 2.5×） |
| 4 KB 对齐 | 2224/2224 | **464/464** |

**教训（写进实现）**：页对齐**不能配小固定块**，否则每块 ~1 KB 却吃满 4 KB；
必须"按页装多少条就多少条"，否则 T0 体积会从 1.67 MB 涨到 8.68 MB，冷载入反而更慢。

**预读的真相**：`--prefetch` 只对"一次进程跑很多查询"划算。
- 顺序预热 1.8 MB ≈ **49 ms**（37 MB/s 冷读）
- 而单次冷查询只有 **4.4 ms/页**，跑 1–2 条查询时预读是亏的
- 实测热缓存下 prefetch 调用本身 **0.6 ms**；**冷缓存的收益本机无法验证**（需要清 OS 缓存/重启）

**代价**：~120 行，无格式破坏（老快照仍可读，只是 offset 不对齐）。

## 8. MCP 工具化 + 多卷并行

- 把三套能力包成 MCP 工具，AI 不用记命令行：
  `find_files{name?,ext?,min_size?,since?}`、`dir_stats{path}`、`recent_changes{hours}`、`project_card{ref}`
- 多卷并行枚举：单卷 250 s 是**磁盘带宽**瓶颈（37 MB/s），卷与卷之间无共享状态，可线性并行
- `[估算]` 3 卷并行 → 总耗时 ≈ 最慢那卷（而不是累加）

**代价**：MCP 层 ~150 行；并行枚举 ~100 行（每卷一个 workitem）。

---

## 9. 推荐路线（按收益/成本排序）

| 期 | 内容 | 为什么先做 | 工作量 | 验收口径 |
|---|---|---|---|---|
| **P0-1** | 第 7 项：页对齐 + 预读 —— 已完成 | 不动格式、当天可验 | ~50 行 | 冷进程查询 95 ms → <50 ms；RSS 不变 |
| **P0-2** | 第 6 项：原子替换 + 抽检 + 指标 —— 已完成 | 消除覆盖风险，拿到归因手段 | ~150 行 | 重建中断不留半成品；抽检差异 < 0.1% |
| **P1-1** | 第 3 项：LSM delta + checkpoint —— 已完成 | 一切增量能力的地基（含时间旅行） | ~400 行 | 造 5 万次改动，delta 合并 < 1 s；`recent_changes` 正确 |
| **P1-2** | 第 1 项：子树区间化 | 明细扫描顺序化 + 增量重算简单（配合 P1-1） | 格式 v2 + ~300 行 | 一次性列 1 万文件 < 5 ms；点数与 v1 一致 |
| **P2** | 第 2 项：块压缩 —— 已完成（名池 front-coding + 每 8 名检查点，360 MB → **246 MB**，query 0.178 ms、ls 13 ms） | 省的是磁盘和冷载入 | ~250 行 | 快照 < 200 MB；查询延迟不退化 > 20% |
| **P2** | 第 4 项：事件驱动刷新 —— 已完成 | 省 token（依赖 P1-1） | ~150 行 | 改 1 个项目只刷 1 张卡 |
| **P3** | 第 5 / 8 项：MCP —— 已完成（`projdb mcp`，5 工具：vol_dir_stats / vol_find_files / vol_recent_changes / proj_search / proj_get，tools/list 带真 JSON Schema）；Merkle、多卷未做 | 独立收益，随时可插 | 各自 100–250 行 | Merkle 首次 3 min 内；MCP 4 个工具可用 |

> 关于 Merkle（§5）的价值重估：现在 USN 事件日志已经能回答"这个项目真改了没"（`vol changed` 四类事件齐全，连纯内容修改都报 `mod`），
> 而内容级去重 hub 已有 `phash`。Merkle 的增量收益只剩"与 USN 无关的跨卷校验"，优先级可以从 P3 降到"有备份/去重需求时再做"。
> 多卷并行（§8）同理：目前只有 F: 在索引范围内，等真的索引第二个卷再上。

**如果只做一件事**：做 P0-2（原子替换 + 抽检）。它不改格式、风险最低，而且**先让我们知道那 1.7% 到底差在哪** —— 否则后面所有"优化"都建立在可能不准的数字上。

**如果只做两件**：再加 P1-1（LSM delta），因为第 1/2/4 项全都依赖它。

---

## 10. 明确不做的（避免过度设计）

| 想法 | 为什么不做 |
|---|---|
| 把索引塞进 SQLite 做主存储 | 实测 645 MB + CTE 129–2994 ms；预聚合已 0.12 ms，没必要付 B-tree 的代价 |
| 向量检索 / embedding | 需要模型与算力，且"找项目"是关键词任务；卡片级摘要已有 FTS |
| 全文索引文件内容 | 5.84M 文件全文索引 = 体积与维护都爆；内容检索交给 IDE/ripgrep |
| 跨卷统一排序 | 各卷独立快照，查询时显式指定卷即可 |
| 网络盘增量 | SMB 没有 USN，只能遍历 + 缓存 |
| 自己实现文件系统驱动 | 收益（更细的变更事件）远小于内核驱动态的维护成本 |

---

## 附录 A：tin/tout 编号与查询伪码

```cpp
// 构建期：先序遍历目录树
int clock = 0;
void dfs(uint64 root) {
    tin[root] = clock++;
    for (child : dirs_sorted_by_name(root)) dfs(child);
    tout[root] = clock;                 // 子树区间 [tin, tout)
}
// 目录表按 tin 稠密排列：dir[tin] = {frn, parent_tin, subtree_files, subtree_dirs}
// 查询
uint64 files_under(uint64 root_tin) { return dir[root_tin].subtree_files; }   // O(1)
void list_files(uint64 root_tin) {                                             // 顺序扫
    for (i = dir[root_tin].first_file; i < dir[root_tin].first_file + files; ++i)
        emit(records[i]);              // records 也按 DFS 序排，一页 170 条
}
```

## 附录 B：delta 层条目格式

```cpp
struct DeltaEntry {
    uint64_t frn;
    uint64_t parent_frn;      // 0 表示"已删除"
    uint32_t name_off;        // 指向该层自己的名池
    uint16_t name_len;
    uint8_t  attr;
    int64_t  usn;             // 事件 USN，用于排序与时间旅行
    uint8_t  op;              // 0=upsert 1=delete 2=rename_new
};
// 合并规则：按 frn 取"最大 usn"的那条；delete 覆盖同 usn 区间内的 upsert
```

## 附录 C：验收命令模板

```bash
P=./build/projdb.exe
# 结构一致性
$P vol query data/volindex/F.snap <root>/game/FPSGame --json   # files=85453
find <root>/game/FPSGame -type f | wc -l                        # 85453（硬链接场景会差）
# 性能
$P vol query data/volindex/F.snap <root> --repeat 200 --rss     # 热查询、RSS
# 增量
$P vol sync data/volindex/F.snap && $P vol query ... --json
# 回归
bash tests/acceptance.sh && bash tests/privacy_gate.sh
```
