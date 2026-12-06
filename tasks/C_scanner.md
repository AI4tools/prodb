# 任务 C：实现 src/scanner.cpp（文件系统扫描器）

## 背景
项目 `prodb` 位于 `<PROJECT_ROOT>/prodb`，把 `<PROJECT_ROOT>/` 下的几十个项目建成索引库。你实现扫描器：给定项目根目录，产出统计与元信息文件名。接口头文件已写死。

## 文件所有权（违反即作废）
- 只准新建/覆盖：`src/scanner.cpp`
- 允许新建临时测试：`build/t_scanner.cpp`
- **禁止修改**：`src/*.hpp`、`schema/*`、`vendor/*`、其他任何 `src/*.cpp`

## 接口
完整实现 `src/scanner.hpp` 所有声明（先读它）。

## 实现要求

### `scan_project(root, opts)`
用 `std::filesystem::recursive_directory_iterator`，构造时传 `skip_permission_denied`。
1. **目录剪枝**：进入目录前，若目录名（转小写）命中 `opts.exclude_dirs`（各项也转小写比较）或等于 `.git`，则 `disable_recursion_pending()`。
2. 深度超过 `opts.max_depth` 也剪枝。
3. 普通文件：
   - `file_count++`（超过 `opts.max_files` 立即置 `truncated=true` 并停止递归）
   - `size_mb += file_size/1048576.0`（出错则 `errors++` 并 continue）
   - `ext = 小写扩展名含点`；非空则 `ext_files[ext]++`
   - `mtime` 取最大者 → `last_touch`（ISO 格式 `YYYY-MM-DDTHH:MM:SS`，用 `std::chrono` + `localtime_s`/`gmtime` 均可，但必须本地时间）
   - 若 `is_code_ext(ext)` 且文件 <= `opts.big_file`：**流式**逐块（64KB）读，统计 `'\n'` 数累加进 `loc`。代码行数统计总量上限 50000 个文件，超出不再统计（不置 truncated 标志，静默停止）
   - 若 `is_code_ext(ext)`：`code_bytes[ext] += file_size`
4. **根目录特判**（只查根目录，不递归）：`README*`（大小写不敏感）→ `has_readme=true` 并把相对路径塞进 `readme_paths`（最多 6 个）；`AGENTS.md`/`agents.md`/`CLAUDE.md` → `has_agents=true` + `agents_paths`（最多 6 个）
5. `build_files`：深度 <= 2，文件名命中 `CMakeLists.txt`、`Makefile`、`makefile`、`package.json`、`pyproject.toml`、`setup.py`、`Cargo.toml`、`build.gradle`、`pom.xml`、`*.sln`、`*.csproj`，最多 20 个（相对路径）
6. `entry_candidates`：深度 <= 3，文件名（小写）在集合内：`main.cpp`、`main.c`、`main.py`、`app.py`、`server.py`、`mcp_server.py`、`program.cs`、`main.cs`、`index.js`、`index.ts`、`main.go`、`main.rs`、`manage.py`，最多 20 个
7. `top_dirs`：根目录一级子目录名（跳过隐藏目录），最多 12 个，逗号连接
8. `lang`：把 `code_bytes` 按语言归并（`.cpp .cc .cxx .c .h .hpp .hxx`→`cpp`；`.cs`→`cs`；`.py`→`py`；`.js .jsx`→`js`；`.ts .tsx`→`ts`；`.lua`→`lua`；`.java`→`java`；`.rs`→`rs`；`.go`→`go`；`.sh`→`sh`），取字节量前 3 名，逗号连接
9. 最后调 `read_git(root, r)` 填充 git 字段

### `read_git(root, r)`
不调用 git 二进制：
- `root/.git` 是目录或文件（worktree 时是文件 `gitdir: ...`）→ `has_git = true`
- 读 `.git/config`：找 `[remote "origin"]` 段内的 `url = <远程地址>` → `git_remote`
- 读 `.git/HEAD`：`ref: refs/heads/xxx` → `git_branch = xxx`；否则把内容当 SHA → `git_head`
- 若 HEAD 是 ref，尝试读 `.git/refs/heads/<branch>` 得 SHA（读不到就留空）

### `detect_kind(r)`
按顺序命中即返回：
1. 存在 `Assets` 且有 `ProjectSettings`，或 `build_files` 含 `*.sln`/`*.csproj` → `"game"`
2. `build_files` 含 `pack.mcmeta` 或 `ext_files` 里 `.mcfunction` > 0 → `"datapack"`
3. `.cs` 文件数 > 20000 → `"decompiled"`
4. `build_files` 含 `package.json` → `"web"`
5. `build_files` 含 `CMakeLists.txt` 或 `Cargo.toml` → `"engine"`
6. `.md` 文件数 > (代码文件总数) → `"doc"`
7. 主语言 `py` 且 `entry_candidates` 非空 → `"tool"`
8. 否则 `"other"`

### `is_code_ext` / `is_doc_ext`
`is_code_ext`：`.c .cc .cpp .cxx .h .hh .hpp .hxx .cs .py .js .jsx .ts .tsx .java .kt .lua .rs .go .swift .m .mm .glsl .hlsl .shader .compute .sh .ps1 .sql`
`is_doc_ext`：`.md .markdown .txt .rst .adoc .pdf .docx`

## 实现要求补充
- 只依赖 C++20 标准库（`<filesystem>` 允许）。
- 整个函数**不得**抛异常出界（外面套 try/catch，`errors++` 并返回已收集结果）。
- 不得读取大文件全文（除了数换行的流式读）。
- 在 Windows 上路径可能含中文，所有路径处理走 `std::filesystem::path`，不要在 char* 上做字符串切割。

## 验收（你必须自己跑，贴输出）
```bash
cd <PROJECT_ROOT>/prodb
g++ -std=c++20 -O2 -Wall -Isrc -c src/scanner.cpp -o build/scanner.o
```
写 `build/t_scanner.cpp`：对 `<PROJECT_ROOT>/maaproject`、`<PROJECT_ROOT>/game/FPSGame`、`<PROJECT_ROOT>/ComfyUI` 三个目录各跑一次，打印 `path | kind | files | loc | size_mb | lang | has_git | remote | truncated | last_touch`。
编译运行：
```bash
g++ -std=c++20 -O2 -Isrc build/t_scanner.cpp build/scanner.o -o build/t_scanner.exe
./build/t_scanner.exe
```
**注意**：`<PROJECT_ROOT>/` 下有 53 万文件的反编译目录，你的测试只跑上面三个，不要扫整个 <PROJECT_ROOT>/。

## 最终回复格式
```
FILES=src/scanner.cpp
COMPILE=OK|FAIL
TEST=<三行扫描结果>
ELAPSED=<总耗时秒>
NOTES=<不超过 5 行>
```
