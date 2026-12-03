# projdb — AI 使用手册（给人看的在 README，这份只写给模型）

三个库，一套动词。**先查库再 grep**，要机器可读一律 `--json`。

```
P = build/projdb.exe          # Linux/macOS: build/projdb
```

## 1 库与环境

| 库 | 变量 | 默认 | 可重建 |
|---|---|---|---|
| 项目卡片 | `PROJDB_DB` | `./data/projdb.db` | 否，判断字段，勿删 |
| 资源（文件位置） | `RESOURCE_DB` | `./data/resource.db` | 是 |
| 卷索引快照 | 路径直传 | `data/volindex/<X>.snap` | 是 |

## 2 命令

```
P p  ls|find <词>|add <路径> <定位>|get <ref>|set <ref> <定位>|rm <ref>
P p  refresh [--hours N] [--dry] [--json] [--snap <path>]     只重扫有变的项目卡片（默认 data/volindex/<盘符>.snap）
P r  ls|find <词>|add <目录> [--label X]|scan|get <id>|set <id> <备注>|rm <id...>
P vol build <X:>|info <snap> [X:]|query <snap> <path> [--json]|ls <snap> <path> [--files] [--size]
P vol sync <snap> [X:] [--dry]  读 USN 增量写 <snap>.delta（查询自动叠加）| verify <snap> [--sample 0.2]
P vol changed <snap> --hours N [--json]                       最近 N 小时变了什么（new/mod/del/rename）
P mcp                                                         stdio JSON-RPC 服务（5 个工具，给 agent 直连）
```

- `p ls` 无词 = 列表；有词 = 全文检索（FTS + LIKE 兜底）。
- `p add` / `p set` 的第二段是**位置参数**，自动拼成 `--purpose`，不用写 flag。
- `r add` **只登记根，不扫**；必须再 `r scan` 才有数据。
- `r rm` 软删（`present=0`），文件不动；`p rm` 软删（`status=deleted`），`--hard` 才真删。

## 3 JSON 形状（字段名照抄，别猜）

```jsonc
// P p ls --json
{"ok":true,"count":2,"projects":[{"id":1,"name":"x","kind":"game","status":"active",
  "lang":"cs","path":"...","purpose":"...","file_count":2,"loc":1}]}

// P p find <词> --json      （空结果也是 ok:true, count:0）
{"ok":true,"count":0,"hits":[{"id":2,"name":"x","kind":"game","purpose":"...","path":"...","via":"fts"}],"query":"..."}

// P p get <ref> --json      （查不到：{"ok":false,"error":"project not found: x"}，退出码 1）
{"ok":true,"id":1,"name":"x","path":"...","kind":"game","status":"active","purpose":"...",
 "lang":"cs","loc":1,"file_count":2,"size_mb":0,"git_remote":"","tags":[],"keywords":[],
 "modules":[],"entries":[],"relations":[],"origin":"scan","verified":0,
 "last_scan":"...","last_touch":"..."}

// P r ls --json
{"ok":true,"count":2,"files":[{"id":1,"name":"a.txt","rel":"a.txt","path":"...",
  "size":6,"kind":"doc","domain":"doc","source":"unknown","origin":"ai","mtime":"...",
  "tags":[],"note":"","verified":0,"confidence":0}]}

// P r get <id> --json      （在上面基础上多 archive_entries[]、dup_group）
// P vol query <snap> <path> --json   （未命中也是退出码 0）
{"ok":true,"found":true,"files":85453,"dirs":5323,"path":"..."}

// P doctor --json
{"ok":true,"healthy":true,"project_rows":61,"fts_rows":61,"missing_fts":0,"orphan_fts":0,
 "broken_relations":0,"without_purpose":0,"without_keyword":0,"repaired":0}

// P vol info 是纯文本（records/dirs/root_frn/journal/dirstat/rss）

// P vol changed <snap> --hours 1 --json
//   kind ∈ new/mod/del/rename；path 是卷内相对路径（不带盘符）；拼不出路径计入 unresolved
{"ok":true,"count":119,"window":[1796323048,1796326648],"truncated":false,"unresolved":0,
 "items":[{"ts":1796326627,"kind":"mod","path":"app/office/hermes/.../task-0.log",
           "frn":"0x42000000108352","is_dir":false}]}

// P p refresh [--hours N] [--dry] [--json]
//   skipped 最多 20 条，总数看 skipped_count；只改机器字段，不碰 purpose/keywords/origin/verified
{"ok":true,"dry":true,"elapsed_ms":272,
 "scanned":[{"id":28,"name":"projdb","path":"<项目绝对路径>",
             "files_before":1,"files_after":171,"loc_before":1,"loc_after":636209}],
 "skipped":[{"path":"_xfer/farm_watch2.log","reason":"no-card"}],
 "skipped_count":73,"skipped_by_reason":{"no-card":73}}
```

## 4 口径（混了就错）

- `p` 的 `file_count/loc` = 扫描时排除 `.git`/`Library`/`node_modules` 等之后的数字，**不等于**资源管理器。
- `vol` 按**唯一 FRN**统计（硬链接合并）；`find` 的条目数约是它的 2 倍（硬链接 + 重解析点重复遍历）。
- `vol` 的快照里 `TimeStamp` 全为 0（ENUM 不带时间戳），要 mtime 只能自己解析 raw `$MFT`。
- `vol` 的 `size`/`bytes` 来自 raw `$MFT`（flags 0x100）；**`sync` 不会更新已有记录的 size**，要新 size 得重建快照；`bytes` 与 `du -sb --apparent-size` 同口径（不含命名数据流）。
- 判断卡片是否过期看 `last_touch`（源目录最新 mtime），不是 `last_scan`。
- `vol sync` 同时更新计数与记录：`vol ls` 能看到新增/删除/改名；`未归因>0` 表示有目录是快照后新建的。
- `vol verify` 的差异**集中在 `node_modules/.pnpm`**：那是硬链接/junction，索引按唯一 FRN 统计，天然比遍历少（+3% 级）。

## 5 退出码

| 码 | 含义 |
|---|---|
| 0 | 成功（**含空结果**：`count:0` / `found:false`） |
| 1 | 运行失败（`{"ok":false,"error":"..."}`） |
| 2 | 用法错误 |

> `--json` 时先看 `ok` 字段，不要只看退出码。

## 6 常见错误

| 现象 | 原因 |
|---|---|
| `unknown command: res` | 把 r 的子命令当顶层命令了；用 `P r ...` |
| `r ls` 一直是空 | 只 `r add` 没 `r scan` |
| `p ls` 搜不到 | 中文要 ≥2 字（FTS bigram）；换词或 `p get <名字>` |
| `vol query` `found:false` | 路径不在快照里：先 `P vol build <X:>`；路径大小写不敏感、用正斜杠 |
| `p add` 报 `not a directory` | 传了 MSYS 的 `/f/...`；改用 `F:/...` |

## 7 不该用它的时候

- 已知文件路径 → 直接读文件，别查库。
- 找字符串 → 单项目内 grep，**不要扫盘根**。
- 要最新状态 → 先 `p add` / `r scan` / `vol build` 刷新；库是快照。

## 8 设计与格式

`docs/design/mft-usn-volindex.md`（选型/实测/分期）、`docs/design/volindex-format.md`（快照字节布局）。
