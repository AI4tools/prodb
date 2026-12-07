<div align="center">
  <img src="docs/assets/logo.svg" width="112" alt="prodb">
  <h1>prodb</h1>
  <p><b>整卷 518 万个文件，0.1 ms 查到它在哪、多大、什么时候改的。<br>
  给 AI 和脚本用的本地索引 —— 一个可执行文件，没有服务，没有依赖。</b></p>

  <p>
    <a href="https://github.com/AI4tools/prodb/actions/workflows/build.yml"><img alt="CI" src="https://github.com/AI4tools/prodb/actions/workflows/build.yml/badge.svg?branch=main"></a>
    <img alt="platform" src="https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux-2ea44f">
    <img alt="deps" src="https://img.shields.io/badge/dependencies-0-brightgreen">
    <img alt="binary" src="https://img.shields.io/badge/binary-5.6%20MB-informational">
    <img alt="license" src="https://img.shields.io/badge/license-MIT-blue">
  </p>
</div>

---

```console
$ prodb vol query F.snap "<root>/game/FPSGame"
<root>/game/FPSGame            files=86947   dirs=5709   bytes=24033984905

$ prodb vol ls F.snap "<root>/game/FPSGame/Assets" --files --size -n 3
11442  ai.cpp
 2213  ai.hpp
 1843  app.hpp
```

`find` 要 218 秒，`prodb` 是 0.13 毫秒 —— 因为**盘只走一次**，之后全是内存里的二分。

---

## 为什么是 prodb

磁盘上的东西每天都在变，但「这个文件在哪」这个问题，99% 的时候只需要名字、大小、时间和父子关系。

| | `find` / `ls -R` / Everything | prodb |
|---|---|---|
| 每次查询 | 重新走盘（全卷 218 s） | 查快照（**0.13 ms**） |
| 结果准不准 | junction 会重复算、硬链接会漏 | 按唯一 FRN 记一份，差异有据可查 |
| 输出给人看 | 是 | 是，但**主要给 AI**：`--json` 字段稳定 |
| 变更追踪 | 自己 `stat` 对比 | 读 USN 日志，2 小时窗口 **0.10 s** |
| 常驻 | 要装服务 / 要管理员 | 一个文件，用完退出，RSS **5.2 MB** |

它同时管两件事，共用一套代码：

| 库 | 回答的问题 | 规模 |
|---|---|---|
| **vol** 卷索引 | 文件在哪、多大、最近改了什么、这棵子树占多少 | 全卷 518 万条记录 |
| **proj** 项目卡片 | 哪个项目干什么、怎么跑、某个类在哪一行 | 61 张卡 / 23 万符号 |

---

## 安装

**预编译包**（Windows / macOS / Linux，单文件，无依赖）：

```console
# 从 Releases 下载对应平台的小包，解压即用
$ ./prodb init          # 建空库，schema + FTS 就绪
```

**从源码**（C++20，无第三方依赖，SQLite 走 amalgamation）：

```console
$ git clone https://github.com/AI4tools/prodb.git prodb
$ cd prodb
$ ./build.sh            # 编译 + 建空库，一条命令
```

`build.sh` 自动认平台（`.exe` / 静态链接）、找编译器（gcc / clang），
把库建到 `./data/prodb.db`（已存在则只补 schema，**不覆盖数据**）。

---

## 30 秒上手

```console
# 1) 给整卷建一次索引（8.5 分钟；--fast 3.5 分钟）
$ prodb vol build F: --out data/volindex/F.snap

# 2) 之后每次会话只需增量追平（毫秒级）
$ prodb vol sync data/volindex/F.snap F:

# 3) 开始查
$ prodb vol query data/volindex/F.snap "<root>"              # 308 万文件 / 23 万目录
$ prodb vol ls    data/volindex/F.snap "<root>" --files -n 20
$ prodb vol changed data/volindex/F.snap --hours 2           # 两小时内动过什么
$ prodb vol subtree data/volindex/F.snap "<root>" --check    # 子树区间自检
```

项目卡片那套：

```console
$ prodb p find 寻路            # 「上次那个做寻路的项目在哪？」
$ prodb p get FPSGame          # 入口命令、坑、子系统清单
$ prodb p add <root>/game/New "一句话说清它是干什么的"
$ prodb p doctor               # 一致性检查（自动修 FTS）
```

---

## 性能

一台普通机器、单卷 5,181,921 条记录 / 503,686 个目录，快照 277 MB：

| 操作 | 耗时 | 手段 |
|---|---|---|
| 子树文件数 / 目录数 / 字节 | **0.13 ms** | 预聚合 `dir_stat`，查表即出 |
| 列一个目录（带大小） | 0.075 s | children 索引，不做 `stat` |
| 全盘 232k 目录的区间扫描 | 0.254 s | DFS 前后序 → 子树是连续内存段 |
| 读 USN 增量（2 小时窗） | 0.10 s | 只读日志，不扫盘 |
| 抽检 194 个目录跟真实遍历对账 | 0.68 s | 批量 `NtQueryDirectoryFile` |
| 建库（默认 / `--fast`） | 509.7 s / **206.5 s** | 单遍 `$MFT` 省掉一次全盘读 |
| 常驻内存 | 5.2 MB | mmap 按需触页 |

> 冷启动单次 CLI 有明显进程创建成本（Windows 上 0.16–0.19 s，空 exe 也一样）。
> 高频查询请走 `prodb mcp`，进程内 0.1 ms 级。

---

## 工作原理

```
       ┌──────────────┐  FSCTL_ENUM_USN_DATA   骨架：FRN / 父 FRN / 名字
 磁盘 ─┤  一次性枚举   ├──────────────────────────┐
       │  raw $MFT    │  size / mtime             │  构建
       └──────────────┘                           ▼
                                        ┌─────────────────┐
       ┌──────────────┐   USN 日志         │  F.snap (277MB) │
       │  vol sync    ├───────────────────▶│  mmap 只读快照   │
       └──────────────┘   增量 delta        └────────┬────────┘
                                                    │ 二分 / 顺序扫描
                                         ┌──────────▼────────┐
                                         │ query / ls /       │  0.13 ms
                                         │ changed / subtree  │
                                         └───────────────────┘
```

三个决定性的取舍：

1. **骨架来自 `FSCTL_ENUM_USN_DATA`，size/mtime 来自直接解析 `$MFT`** —— ENUM 的 FRN 与 USN 同编码，
   增量（`sync`）才挂得上；`--fast` 用单遍 `$MFT` 换 2.47× 速度，代价是少 0.085% 记录
   （名字落在 `$ATTRIBUTE_LIST` 扩展记录的那批）。
2. **硬链接按唯一 FRN 记一份** —— `dir_stat` 不会把 pnpm store 的别名重复计数；
   与 `du` / `find | wc -l` 的口径差异由 `vol verify` 显式归类，不假装相同。
3. **不做常驻服务** —— 快照就是一个文件，用完退出；要更快就用 `mcp`，而不是守护进程。

### 四层索引：全量文件走快照，不进 SQLite

| 层 | 内容 | 怎么做 |
|---|---|---|
| L1 项目卡片 | 一项目一行：路径、用途、怎么跑、逻辑、坑 | **主力**，人工/AI 写 + 扫描补机器字段 |
| L2 模块 | 子目录级摘要（可选） | 需要时再填 `module` 表 |
| L3 文件 | 具体文件 | **进 vol 快照**（MFT + USN），1 亿条也不进 SQLite |
| L4 内容 | 文件内容 | 不入库，用的时候现场读 |

反例：一个反编译目录能有 53 万文件、4000 万行 —— 把它塞进 SQLite 既慢又占空间
（实测 641 MB + 递归 CTE 129 ms），同样的数据放进 `vol` 快照只要 277 MB、查询 0.13 ms。

---

## 给 AI 用

- **`--json` 全命令覆盖**，字段名固定不漂移；空结果是 `{"ok":true,"found":false,...}` 而不是报错文本
- **`prodb mcp`** 起一个 stdio JSON-RPC 服务，暴露 5 个工具：
  `vol_dir_stats` / `vol_find_files` / `vol_recent_changes` / `proj_search` / `proj_get`
- **`vol verify`** 用真实遍历抽检索引，把差异分成
  `hardlink`（pnpm 别名）/ `drift`（快照后增删）/ `DIFF`（真回归）—— 只有 `DIFF` 算失败

```jsonc
// $ prodb vol query F.snap "<root>/build" --json
{"ok":true,"found":true,"files":41,"dirs":13,"bytes":1599502612,"bytes_ok":true,"path":"<root>/build"}
```

原来那批 MCP 工具都有等价 CLI（任何 agent 能执行 shell 就能用）：

| 原 MCP 工具 | 等价 CLI |
|---|---|
| `find_projects` | `prodb find <词> --json` |
| `get_project` | `prodb get <ref> --json` |
| `list_projects` | `prodb ls --json` |
| `find_symbol` | `prodb sym <name> --json` |
| `remember` / `recall` | `prodb note add/search --json` |
| `upsert_project` | `prodb add` / `prodb set` |

---

## 命令速查

| 命令 | 作用 |
|---|---|
| `prodb vol build <盘符> [--fast]` | 建全卷快照 |
| `prodb vol sync <snap> <盘符>` | 读 USN 增量，追平快照 |
| `prodb vol query <snap> <路径>` | 子树文件数 / 目录数 / 字节 |
| `prodb vol ls <snap> <路径> [--files] [--size]` | 列目录（快照 + delta 合并） |
| `prodb vol changed <snap> --hours N` | 时间旅行：最近 N 小时的变化 |
| `prodb vol subtree <snap> <路径> --check` | 子树区间自检 |
| `prodb vol verify <snap> --sample N --max M` | 抽检索引与实际文件系统 |
| `prodb p ls\|find\|get\|add\|set\|rm` | 项目卡片库 |
| `prodb r ls\|find\|add\|scan\|get\|set\|rm` | 文件资源库（压缩包 / 重复检测） |
| `prodb scan <路径>` | 扫目录补机器字段（files / loc / lang） |
| `prodb sym <名字>` | 符号定位（文件:行） |
| `prodb mcp` | stdio JSON-RPC 服务，给 agent 用 |

环境变量：`PRODB_DB`（库路径，默认 `./data/prodb.db`）、`PRODB_JSON=1`、
`PRODB_HOME`（schema 位置）、`PRODB_AI_*`（模型配置）。
改名前的 `PROJDB_*` 仍然认，老库 `data/projdb.db` 也会自动沿用。

### 中文检索必须 bigram

| tokenizer | 中文两字词 | 索引用量 | 结论 |
|---|---|---|---|
| `unicode61` 原文 | ✗ 整段中文当一个 token | 1.64x | 不可用 |
| `trigram` | ✗ **<3 字符永不命中** | 3.74x | 缺「截图/寻路/武器」 |
| **bigram 预处理 + unicode61** | ✓ | 2.09x | **采用** |

入库和查询两侧都切 bigram：`重复截图` → `重复 复截 截图`，然后 AND 起来。单字查询走 `LIKE` 兜底。

### 判断字段 vs 机器字段

| 类型 | 例子 | 谁写 | 能否重建 |
|---|---|---|---|
| 机器字段 | file_count / loc / lang / git_remote / last_touch | 扫描器 | ✅ 随时重扫 |
| 判断字段 | purpose / how_to_run / key_logic / gotchas / tags | 人 or AI | ❌ 丢了要重做 |

靠 `origin`（scan/human/ai）+ `confidence` + `verified` 区分来源，AI 的猜测不会被当成事实。
`how_to_run` 只从真实材料里提（README 安装段、`package.json` scripts、`CMakeLists.txt`、`.sln`），
拿不到证据就留空。

---

## 数据模型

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
```

一致性由 `Db::reindex_fts(id)` 保证：所有写 `project` 的路径都在同一事务里重建 FTS，`doctor` 兜底修复。

同名前缀 + 体积较小 → 自动标 `is_backup_of` 并写 `project_relation(kind='backup_of')`。

---

## AI 配置

优先级：`%USERPROFILE%/.prodb/config.json` > 环境变量。

```json
{
  "endpoint": "https://api.deepseek.com/v1/chat/completions",
  "model": "deepseek-chat",
  "api_key": "sk-...",
  "proxy": "http://127.0.0.1:7897",
  "timeout_s": 120
}
```

环境变量：`PRODB_AI_ENDPOINT` / `PRODB_AI_MODEL` / `PRODB_AI_PROXY` / `PRODB_AI_TIMEOUT`，
key：`PRODB_API_KEY` → `OPENAI_API_KEY` → `DEEPSEEK_API_KEY`。

HTTP 走 `curl` 子进程（Windows 自带，天然支持 HTTPS + 代理），body 用临时文件传，不受命令行长度限制。

试跑不烧钱：

```console
$ PRODB_AI_DRY=1 ./build/prodb ai summary maaproject --dry
```

批量生成时每个项目一条 `ai_job` 记录（模型、token 数、耗时、错误），可以断点续跑、核算成本；遇到 429 自动停。

---

## 目录

```
global-storage/
├── build.sh / Makefile / build.bat   一条命令：编译 + 建空库
├── schema/                           schema.sql（项目卡片）+ resource.sql（资源库）
├── vendor/                           sqlite3.c/.h（amalgamation）、miniz*.c/.h
├── src/                              common / json / db / textproc / scanner / ai
│                                     hub_*（资源库）/ vol_*（卷索引）/ mcp_vol
├── tools/                            sanitize_export.py（脱敏）、package.py（打包）
├── tests/                            acceptance.sh（21 条断言）/ privacy_gate.sh
├── data/                             *.db（不入库）
└── docs/                             设计文档 + assets/logo.svg
```

---

## 已知限制

- **`vol` 目前只在 Windows 可用** —— 它读 NTFS 的 `$MFT` 与 USN 日志。Linux / macOS 上
  `p` / `r` 两套库照常工作，`vol` 子命令返回明确的"不支持"提示。
- **硬链接只记一个规范路径** —— store 之外的别名不进那棵子树的 `dir_stat`（计数正确，列目录时不列别名）。
- **`--fast` 建库少 0.085% 记录** —— 名字落在 `$ATTRIBUTE_LIST` 扩展记录的那批。
- **不索引文件内容** —— 要搜内容用 `grep` / `rg`，prodb 只回答"在哪"。
- **`loc` 统计在 5 万个代码文件后停止**（防失控）；扫描是单线程。

---

## 数据与隐私

**数据库本身永不入库。** 一张卡片里天然装着本机绝对路径、私有 git remote、内网设备地址 ——
这些是「本机事实」，不该跟着代码走。

| 东西 | 进版本库？ | 原因 |
|---|---|---|
| `src/` `schema/` `tools/` `tests/` `README` | ✅ | 代码与设计，可移植 |
| `vendor/sqlite3.c/.h` | ✅ | 编译必需 |
| `data/*.db`、`*.db-wal`、`logs/`、`build/` | ❌ | 真实路径 / 私有信息 / 产物 |

发布或分享数据前有两道闸门：

```console
$ bash tests/privacy_gate.sh                                    # 命中即失败
$ python tools/sanitize_export.py --out dist/prodb.public.db    # 导出脱敏副本
```

| 原文 | 替换为 |
|---|---|
| `F:/Project/...`、`F:\Project\...`、`/f/Project/...` | `<PROJECT_ROOT>/...` |
| `C:/Users/<name>/...`、`/c/Users/<name>/...` | `<USER_HOME>/...` |
| 其它盘符绝对路径 | `<LOCAL_PATH>` |
| `192.168.x.x`、`10.x.x.x`、`172.16-31.x.x` | `<LAN_HOST>` |
| 本人账号名 / 邮箱 | `<user>` |
| `git_remote` 的 owner | `<owner>`（host 与仓库名保留） |

导出器逐字段替换后重建 FTS，最后自检：**文本列与原始字节都必须 0 命中**，否则退出码 1。
仓库文本也可就地脱敏（幂等）：`python tools/sanitize_export.py --scrub . --apply`。

---

## 参与贡献

```console
$ ./build.sh && bash tests/acceptance.sh && bash tests/privacy_gate.sh
```

三平台 CI（win64 / linux-x86_64 / macos-arm64）在每次 push 时跑同一套门禁：
**21 条端到端断言 + 隐私闸门全绿**才算过。

---

## 发版

Release 只在**打 tag** 时更新（推分支只跑构建，不动 Release）：

```console
$ printf '0.2.1\n' > VERSION && git commit -am "chore: 版本 0.2.1"
$ git tag -a v0.2.1 -m "prodb v0.2.1"
$ git push origin main test v0.2.1        # 推 tag → CI 三平台构建 → 自动挂 Release
```

产物：`prodb-<版本>-{win64,linux-x86_64,macos-arm64}.zip` + `SHA256SUMS.txt`，
由 `.github/workflows/build.yml` 的 `attach to release` 作业（`softprops/action-gh-release`）上传。

---

## 许可

本项目以 **MIT License** 发布，全文见 [`LICENSE`](LICENSE)。

随仓库分发的第三方组件（SQLite 3.54.1 amalgamation，公有领域；miniz，MIT）见
[`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。`vendor/sqlite3.c` 未做任何修改。

```
Copyright (c) 2026 AI4tools
```
