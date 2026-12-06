# global-storage — 给 AI 用的本地查找系统（Everything 式卷索引 + 项目库，单一可执行文件）

一个可执行文件、两套互补的本地索引库，放在同一个项目目录里，职责固定不变：

| 库 | 子命令 | 回答的问题 | 量级 |
|---|---|---|---|
| **vol** 卷级文件索引 | `projdb vol <命令>` | 某类文件在哪、多大、最近改了什么、这棵子树占多少空间 | 全卷 **518 万** 条记录，查询 **0.1 ms** |
| **projdb** 项目卡片库 | `projdb <命令>` | 哪个项目在哪、干什么、怎么跑、某个类在哪一行 | 61 张卡 / 23 万符号 |
| **resource-hub** 文件资源库 | `projdb res <命令>` | 某个文件在哪、压缩包里有什么、哪些重复、怎么备份 | 按需 |

两套库共用一套 C++20 代码、构建脚本、公共底层（`common`/`Db`/`Json`）和 CLI 约定
（`--json` / `--db` / 环境变量）；数据库各自独立、故意不入库。零第三方依赖
（SQLite amalgamation + miniz + 标准 C++20）。

| 你有的问题 | 命令 |
|---|---|
| 「上次那个做寻路的项目在哪？」 | `projdb find 寻路` → 项目名 + 路径 + 一句话定位 |
| 「这个工程怎么跑？」 | `projdb get <项目>` → 入口命令、坑、子系统清单 |
| 「`ConfigManager` 在哪个文件第几行？」 | `projdb sym ConfigManager` → 文件:行 |
| 「那个读写器开发包在哪、包里有什么？」 | `projdb res find 读写器` / `projdb res get <包>` |
| 想让 AI 自己查 | 任意命令加 `--json` → 结构化 JSON，接进 agent |

- **三层索引**：项目卡片 / 模块摘要 / 符号定位，不是文件全量索引
- **中文能搜**：FTS5 + bigram 预处理，2 字词（寻路、截图、武器）直接命中
- **判断字段有出处**：`origin`(scan/human/ai) + `confidence` + `verified`，AI 的猜测不会被当成事实
- **可移植**：`./build.sh` 或 `make` 一条命令，Windows / Linux / macOS
- **可验证**：21 条端到端断言 + 发布前隐私闸门，都在 `tests/`

---

## 卷级索引 vol：Everything 式，为 AI 查找而生

`find` / `grep` / `ls -R` 每次都要重新走盘，AI 一轮对话里查 10 次就烧掉几分钟。
`vol` 把整卷的**文件名、大小、修改时间、父子关系**一次性压进一个快照，
之后所有查询都是 mmap 上的二分/顺序扫描 —— **不碰文件系统，不需要任何服务常驻**。

```bash
projdb vol build F:              # 建快照（8.5 分钟；--fast 3.5 分钟）
projdb vol sync  data/volindex/F.snap F:   # 读 USN 日志，增量追平（毫秒级）
projdb vol query data/volindex/F.snap "F:/Project/game/FPSGame"   # 子树文件数/目录数/字节
projdb vol ls    data/volindex/F.snap "F:/Project/game/FPSGame" --files --size -n 20
projdb vol changed data/volindex/F.snap --hours 2                  # 最近两小时改过什么
projdb vol subtree data/volindex/F.snap "F:/Project" --check       # 子树区间自检
```

### 性能（同一台机、F: 卷 518 万条记录 / 503,686 目录，快照 277 MB）

| 操作 | 耗时 | 说明 |
|---|---|---|
| 子树文件数 / 目录数 / 字节 | **0.13 ms** | 预聚合的 `dir_stat`，查表即出 |
| 列一个目录（含大小） | **0.075 s** | 走 children 索引，不做 stat |
| 全盘 232k 目录的区间扫描 | **0.254 s** | DFS 前后序 → 子树是连续内存段 |
| 读 USN 增量（2 小时窗口） | **0.10 s** | 只读日志，不扫盘 |
| 抽检 194 个目录跟真实遍历对账 | **0.68 s** | 批量 `NtQueryDirectoryFile` |
| 建库（默认 / `--fast`） | 509.7 s / **206.5 s** | 单遍 `$MFT` 可省掉一次全盘读 |
| 常驻内存 | **5.2 MB** | mmap 按需触页，不是把索引读进内存 |

对照：`find` 全盘 218.6 s 且**会漏/重**（junction 与硬链接），`vol` 是 0.13 ms 的查表。

### 为 AI 设计

- **`--json` 全命令覆盖**，字段名固定、不随版本漂移；空结果是 `{"ok":true,"found":false,...}` 而不是报错文本
- **`projdb mcp`** 提供 stdio JSON-RPC 工具（`vol_dir_stats` / `vol_find_files` / `vol_recent_changes` / `proj_search` / `proj_get`），常驻进程内查询 **0.1 ms 级**
- **单次 CLI 调用有 0.16–0.19 s 的进程启动成本**（Windows Defender + 进程创建，空 exe 也一样），所以高频查询建议走 `mcp` 而不是反复起进程
- **可自检**：`vol verify` 用真实遍历抽检索引，差异分 `hardlink`（pnpm store 别名）/ `drift`（快照后增删）/ `DIFF`（真回归）三类，只有 `DIFF` 算失败

### 三个关键取舍

1. **骨架来自 `FSCTL_ENUM_USN_DATA`，size/mtime 来自直接解析 `$MFT`**：ENUM 记录的 frn 与 USN 同编码，增量（`sync`）才能挂得上；`--fast` 用单遍 `$MFT` 换 2.47× 速度，代价是少 0.085% 记录（名字落在 `$ATTRIBUTE_LIST` 扩展记录的那批）。
2. **硬链接按唯一 FRN 记一份**：`dir_stat` 不会把 pnpm store 的别名重复计数，`du` 与 `find | wc -l` 的差异由 `verify` 显式归类，不假装相同。
3. **不做常驻服务**：快照是文件，用完退出；要快就走 `mcp` 的常驻进程，而不是守护进程。

---

## 1. 为什么这么设计

### 四层索引：全量文件走快照，不进 SQLite

| 层 | 内容 | 怎么做 |
|---|---|---|
| L1 项目卡片 | 一项目一行：路径、用途、怎么跑、逻辑、坑 | **主力**，人工/AI 写 + 扫描补机器字段 |
| L2 模块 | 子目录级摘要（可选） | 需要时再填 `module` 表 |
| L3 文件 | 具体文件 | **进 vol 快照**（MFT + USN），1 亿条也不进 SQLite |
| L4 内容 | 文件内容 | 不入库，用的时候现场读 |

反例：一个反编译目录能有 53 万文件、4000 万行——把它塞进 SQLite 既慢又占空间（实测 641 MB + 递归 CTE 129 ms），
而同样的数据放进 `vol` 快照只要 277 MB、查询 0.13 ms。所以"找项目"靠 L1/L2，"找文件"靠 L3 的 MFT 快照，
两者用不同介质，都别硬塞进同一张表。

### 双层元信息：机器字段 vs 判断字段

| 类型 | 例子 | 谁写 | 能否重建 |
|---|---|---|---|
| 机器字段 | file_count / loc / lang / git_remote / last_touch | 扫描器 | ✅ 随时重扫 |
| 判断字段 | purpose / how_to_run / key_logic / gotchas / tags | 人 or AI | ❌ 丢了要重做 |

靠 `origin`（scan/human/ai）+ `confidence` + `verified` 三个字段区分来源，避免以后 AI 写的猜测被当成事实。

### 中文检索必须 bigram

实测（`tests/` 里有复现脚本）：

| tokenizer | 中文两字词 | 索引用量 | 结论 |
|---|---|---|---|
| `unicode61` 原文 | ✗ 整段中文当一个 token | 1.64x | 不可用 |
| `trigram` | ✗ **<3 字符永不命中** | 3.74x | 缺「截图/寻路/武器」 |
| **bigram 预处理 + unicode61** | ✓ | 2.09x | **采用** |

入库和查询两侧都切 bigram：`重复截图` → `重复 复截 截图`，然后 AND 起来。单字查询走 `LIKE` 兜底。

### 资料是证据，不是猜测

`how_to_run` 只从真实材料里提：README 的安装段、`package.json` 的 scripts、`CMakeLists.txt`、`.sln`、`docs/` 里的任务书标题。拿不到证据就留空，**不让模型编**。

---

## 2. 快速开始：一条命令，源码 → 空库

仓库里**没有任何数据库**，也没必要有。clone 下来跑一条命令，就地生成一个空的、schema 和 FTS 都齐的库：

```bash
git clone https://github.com/AI4tools/global-storage.git projdb && cd projdb
./build.sh          # Windows / MSYS / Linux / macOS 都行；有 make 的机器也可 `make`
```

输出就两样：

```
[3/3] ok -> 4.7M build/projdb.exe
[db] 新建空库：<repo>/data/projdb.db
db: <repo>/data/projdb.db
tables(20): ai_job ... tag          ← 13 张业务表 + 7 个 FTS 影子表
     project rows   0
     fts rows       0
     missing fts    0
```

`data/projdb.db` 已存在时只补 schema，**不会覆盖你的数据**。库位置可用 `PROJDB_DB` 或 `make DB=...` 改。

然后才是喂数据：

```bash
P=./build/projdb.exe
$P scan /你的项目根 --apply        # 按工程结构发现并入库（Unity 认 Assets+ProjectSettings）
$P add  /某个项目 --purpose "一句话定位" --tag "tag1,tag2"
$P find 寻路                        # 中文检索，2 字词可用
$P get your-project                 # 完整卡片
$P doctor                           # 一致性检查（自动修 FTS）
```

```bash
make test     # 端到端验收：21 条断言，自造假工程，PASS=21 FAIL=0
make gate     # 发布前隐私闸门
```

### 不想编译：直接用预编译包

`.github/workflows/build.yml` 在 ubuntu / macOS(arm64) / windows 三个 runner 上跑同一套
`build.sh` + 验收 + 闸门，产物见 [Releases](../../releases)：

| 包 | 内容 |
|---|---|
| `projdb-<版本>-win64.zip` | `projdb.exe`（静态链接，无需 DLL/MinGW）+ `schema/` + 文档 |
| `projdb-<版本>-linux-x86_64.zip` | `projdb` + `schema/` + 文档 |
| `projdb-<版本>-macos-arm64.zip` | `projdb` + `schema/` + 文档 |

解压后 `./projdb init` 就地建空库，`USAGE.txt` 里是常用命令。
包里**不含数据库**，自己 `scan` 出来的数据永远在你机器上。

> Windows 上**必须用 bash/MSYS 或 PowerShell 调**，exe 内部用 `GetCommandLineW` 取 Unicode 命令行，中文参数不会坏。
> 空库是正常起点：`find` 返回 `{"count":0,"ok":true}`，不报错。

---

## 3. CLI

```
init                                  建库/校验
add <path> [选项]                      新增项目（默认先扫描再入库）
  --name --purpose --kind --status --maturity
  --tag a,b --alias x,y --keywords k1,k2
  --how-to-run --key-logic --gotchas
  --no-scan --max-files N
get <id|name|path> [--json]            完整卡片
ls [--kind K] [--status S] [--tag T] [--lang L] [--limit N] [--json]
find <query...> [--limit N] [--json]   中文全文检索（FTS + LIKE 兜底）
set <ref> --purpose '...' --status ..  改字段（自动重建 FTS）
rm <ref> [--hard]                      软删 / 真删
tag add|rm <ref> <t1,t2>
kw  add|rm|ls <ref> [terms]
scan [root] [--apply] [--include p1;p2] 发现项目；不加 --apply 只预览
doctor [--json]                        检查并修复 FTS/关系
reindex                                重建全部 FTS
sql "SELECT ..." [--json]              逃生口
ai summary <ref> [--write] [--dry]     模型写一句话定位
ai keywords [<ref>|--all] [--write]    AI 批量生成关键词（默认只裁剪缺字段的项目）
ai fill [<ref>|--all] [--write]        AI 补 purpose/how_to_run/key_logic
ai config                              看当前模型配置
```

`--json` 输出统一为 `{"ok":true,"...}`，出错 `{"ok":false,"error":"..."}`，方便脚本和 AI 消费。

### 文件资源库：`projdb res <命令>`（第二套库，独立数据库）

```
projdb res init                          初始化 + 导入 config.json 的扫描根
projdb res root ls|add|rm <label> [--path]  管理扫描根目录
projdb res scan [-v] [--full]             增量扫描建库（含 zip 包内条目）
projdb res stat [--json]                  总览：文件数/体积/分布/可回收重复
projdb res ls [--kind --domain --ext --source --min-size --origin --verified --since --tag --nodup -n] [--json]
projdb res find <词> [-n] [--json]        全文检索（文件名/路径/备注/标签/包内条目）
projdb res get <ref> [--entries] [--json] 完整卡片（ref = id/文件名/相对路径）
projdb res show <id> [--entries]          单条详情
projdb res dup [-n] [--all]               重复文件组（按大小+SHA1 首尾哈希）
projdb res pairs                          压缩包 + 解压目录并存
projdb res bundles [--min-entries]        压缩包清单
projdb res items [--domain --min-size -n] 按「一次收发」聚合查看
projdb res tag ls|add|rm [标签] [--ids --query]  标签管理
projdb res note <id> <文本>               写备注（标 origin=human）
projdb res set <id> [--note --domain --confidence --verified --human --force]  写判断字段
projdb res stash <ids> --to <目录>        测试性复制归档（不动原文件）
projdb res report                         生成 Markdown 报表
```

全局选项 `--json`、`--db <路径>`；环境变量 `RESOURCE_DB`（库路径）、`RESOURCE_JSON=1`（默认 JSON）。
数据库默认 `data/resource.db`，与原 Python 版 `resource-hub/db/resource.db` 字段完全兼容（可直接沿用）。

---

## 4. 接到 AI 上

### 4.1 CLI（任何 agent 都能用）

统一走指令型调用，加 `--json` 拿结构化输出（出错写 stderr）：

```bash
projdb find "重复截图" --json
projdb get maaproject --json
projdb sym ConfigManager --json
projdb ls --kind game --json
```

原 MCP 工具全部有等价 CLI 命令，故移除 MCP 中间层：

| 原 MCP 工具 | 等价 CLI |
|---|---|
| `find_projects` | `projdb find <词> --json` |
| `get_project` | `projdb get <ref> --json` |
| `list_projects` | `projdb ls --json` |
| `find_symbol` | `projdb sym <name> --json` |
| `remember` / `recall` | `projdb note add/search --json` |
| `upsert_project` | `projdb add / set` |

AI 接入只需能执行 shell，无需额外 server 配置。

### 4.2 直接查库

```sql
SELECT name, purpose, how_to_run FROM project WHERE status='active';
```

---

## 5. AI 配置

优先级：`%USERPROFILE%/.projdb/config.json` > 环境变量。

```json
{
  "endpoint": "https://api.deepseek.com/v1/chat/completions",
  "model": "deepseek-chat",
  "api_key": "sk-...",
  "proxy": "http://127.0.0.1:7897",
  "timeout_s": 120
}
```

环境变量：`PROJDB_AI_ENDPOINT` / `PROJDB_AI_MODEL` / `PROJDB_AI_PROXY` / `PROJDB_AI_TIMEOUT`，
key：`PROJDB_API_KEY` → `OPENAI_API_KEY` → `DEEPSEEK_API_KEY`。

HTTP 走 `curl` 子进程（Windows 自带，天然支持 HTTPS + 代理），body 用临时文件传，不受命令行长度限制。

试跑不烧钱：

```bash
PROJDB_AI_DRY=1 ./build/projdb.exe ai summary maaproject --dry
```

批量生成时每个项目一条 `ai_job` 记录（模型、token 数、耗时、错误），可以断点续跑、核算成本；遇到 429 会自动停。

### 5.1 用编辑器的免费额度（不花 API 钱）

`tools/gen_kw.py` 把材料喂给外部 AI 编辑器的免费模型，拿回 JSON 再写库，全程不需要 API key：

```bash
python tools/gen_kw.py --all                    # 默认 CodeBuddy CLI 的 hy4flash
python tools/gen_kw.py maaproject jxgy2         # 指定项目
python tools/gen_kw.py --all --limit 5 --dry    # 只看 prompt 不发请求
python tools/gen_kw.py --all --backend trae     # Trae 国际版（CDP 9225，已可脚本驱动）
```

| 后端 | 入口 | 前提 | 实测速度 |
|---|---|---|---|
| `codebuddy` | `node <cb-entry> -p -` | 无需登录，`hy4flash` 免费额度 | ~15s/项目 |
| `trae` | Trae 国际版 CDP 9225（`tools/trae_drive.py`） | 需登录（账号授权人工完成） | ~16s/项目 |

> ZCode 后端已移除（应用已卸载）。原 `--backend zcode` 会报错退出。

材料由 `projdb material <ref>` 输出（扫描字段 + README 摘要 + `docs/` 文件名），保证模型只能基于真实证据推断。

**人工写的 `purpose` 不会被 AI 覆盖**：`origin='human'` 且非空时只补关键词（`tools/gen_kw.py` 里的 `write_back` 保护）。

已知限制：英文复合词（`StableDiffusion` 对 `Stable Diffusion`）不吃 bigram，查询要带空格或分开写。

---

## 6. 数据模型

```
project ──┬── project_alias      别名（maa / maaproject / 明日方舟）
          ├── project_tag/tag    标签
          ├── keyword            AI 批量生成的关键词（检索主力）
          ├── entry_point        run/build/test/entry/doc 结构化条目
          ├── evidence           每个断言的文件+行号
          ├── module             子目录级摘要（可选）
          ├── project_relation   backup_of / fork_of / depends_on
          └── note               教训/笔记
project_fts         FTS5（rowid = project.id，bigram 预处理后入库）
scan_run            每次扫描的统计
ai_job              AI 任务台账
v_card              视图：一眼看全
```

一致性由 `Db::reindex_fts(id)` 保证：**所有写 project 的路径都在同一事务里重建 FTS**，`doctor` 会兜底修复。

### 派生副本检测

同名前缀 + 体积较小 → 自动标 `is_backup_of` 并写 `project_relation(kind='backup_of')`。
（`jxgy2` / `jxgy2_backup_20261018` / `jxgy2_local_backup` 这类不再互相混淆。）

---

## 7. 目录（两库已物理合并为单一项目）

```
global-storage/
├── build.sh / Makefile     一条命令：编译 + 建空库（build.bat 用 MSVC）
├── build.bat               Windows/MSVC 编译（不依赖 vcvars）
├── LICENSE / THIRD-PARTY-NOTICES.md
├── config.json             两库共用配置：扫描根目录 / 数据库路径 / 备份策略
├── schema/
│   ├── schema.sql          项目卡片库 DDL（含 FTS5）
│   └── resource.sql        文件资源库 DDL（files/archive_entries/search…）
├── vendor/
│   ├── sqlite3.c/.h        SQLite 3.54.1 amalgamation
│   └── miniz*.c/.h         miniz 3.x（读 zip 条目，零依赖）
├── src/
│   ├── common.* / json.* / db.* / textproc.*    共用底层
│   ├── scanner.* / ai.* / cmd_ai.*             项目卡片业务
│   ├── hub.hpp / hub_core.* / hub_cmd.*         文件资源库业务（projdb res）
│   └── main.cpp            CLI（res 子命令分流到 hub）
├── tools/
│   ├── backup.py/.cmd      备份服务（Python 过渡，含计划任务/守护进程）
│   ├── common.py           备份侧公共配置层
│   ├── sanitize_export.py  脱敏导出（发布前必跑）
│   ├── discover_all.py / index_symbols.py / gen_kw.py …
├── tests/
│   ├── acceptance.sh / test_miniz.bat / privacy_gate.sh
├── tasks/                  并行派工任务书（实现规格）
├── data/                   两套 .db（不入库；projdb.db + resource.db）
├── docs/                   生成物落在本地
└── dist/                   脱敏导出物（不入库）
```

> resource-hub 原 Python 实现（`res.py`）已由 C++ `projdb res` 全量取代并删除；
> 仅 `backup.py` 暂留 Python（下一轮再迁 C++）。两套库合并前分处 `projdb/`、
> `resource-hub/` 两个目录，现已平铺到单一项目根。

---

## 8. 已知限制

- `loc` 统计在 5 万个代码文件后静默停止（防失控），超大规模项目只统计到上限。
- 扫描是单线程；`decompilation/` 这类目录按 4000 文件截断（`truncated` 标记）。
- 项目边界靠目录标记文件自动发现（`.git` / README / AGENTS.md / 构建文件），识别不到的可 `--include` 手工加，或直接 `add`。
- 向量检索没做。L1 卡片 + FTS 已经够「找项目」；真要语义检索时再加 `sqlite-vec` 扩展，schema 不用改。

---

## 9. 数据与隐私

**数据库本身永不入库。** 一张卡片里天然装着本机绝对路径、私有 git remote、内网设备地址、仓库名——
这些是「本机事实」，不该跟着代码走。所以：

| 东西 | 进版本库？ | 原因 |
|---|---|---|
| `src/` `schema/` `tools/` `tests/` `tasks/` `README` | ✅ | 代码与设计，可移植 |
| `vendor/sqlite3.c/.h` | ✅ | 编译必需 |
| `data/*.db`、`*.db-wal`、`logs/`、`build/` | ❌ | 真实路径 / 私有信息 / 产物 |
| `docs/` 下的清单、批次 JSON、全景 HTML | ❌ | 都是扫描产物，换个机器就没意义 |
| 脱敏导出 `dist/projdb.public.db` | 按需 | 想公开样本时单独取用，见下 |

### 脱敏导出

```bash
python tools/sanitize_export.py                       # -> dist/projdb.public.db（默认截断符号表到 5000）
python tools/sanitize_export.py --max-symbols 0        # 符号全量
python tools/sanitize_export.py --verify-only dist/projdb.public.db   # 只自检
```

导出器逐字段替换，然后重建 FTS（`project_fts` 交给 `projdb reindex`，`note_fts` 用与 C++ 同一套 bigram），
最后自检——**文本列与原始字节都必须 0 命中**，否则退出码 1。

| 原文 | 替换为 |
|---|---|
| `F:/Project/...`、`F:\Project\...`、`/f/Project/...` | `<PROJECT_ROOT>/...` |
| `C:/Users/<name>/...`、`/c/Users/<name>/...` | `<USER_HOME>/...` |
| 其它盘符绝对路径 | `<LOCAL_PATH>` |
| `192.168.x.x`、`10.x.x.x`、`172.16-31.x.x` | `<LAN_HOST>` |
| 本人账号名 / 邮箱 | `<user>` |
| `git_remote` 的 owner | `<owner>`（host 与仓库名保留） |

### 就地脱敏仓库文本

```bash
python tools/sanitize_export.py --scrub .            # 只看会改什么
python tools/sanitize_export.py --scrub . --apply    # 改（幂等，可反复跑）
```

### 发布闸门

```bash
bash tests/privacy_gate.sh    # 0 命中才允许 push
```

闸门用 `git ls-files` 取「将要发布的内容」，命中绝对路径 / 用户名 / 内网 IP 就返回 1。
CI 里直接挂这一步即可。

> 默认路径全部可移植：`PROJDB_DB` 不设就是 `./data/projdb.db`，`scan` 不传根就扫当前目录，
> schema 按 exe 相对位置找。换机器 clone 下来 `./build.sh` 就能跑。

---

## 10. 许可

本项目以 **MIT License** 发布，全文见 [`LICENSE`](LICENSE)。

```
Copyright (c) 2026 AI4tools
```

随仓库分发的第三方组件（SQLite 3.54.1 amalgamation，公有领域）与其许可差异见
[`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。`vendor/sqlite3.c` 未做任何修改。

编译自己的派生版本、嵌入到商业产品、内部二次分发都允许；唯一要求是保留版权与许可声明。
