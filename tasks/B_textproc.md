# 任务 B：实现 src/textproc.cpp（中文 bigram 检索预处理）

## 背景
项目 `prodb` 位于 `<PROJECT_ROOT>/prodb`，SQLite FTS5 全文本检索层。**中文必须走 bigram 预处理**，这是实测结论：trigram tokenizer 对 <3 字符查询永不命中；unicode61 把整段中文当一个 token。接口头文件已写死。

## 文件所有权（违反即作废）
- 只准新建/覆盖：`src/textproc.cpp`
- 允许新建临时测试：`build/t_textproc.cpp`
- **禁止修改**：`src/*.hpp`、`schema/*`、`vendor/*`、其他任何 `src/*.cpp`

## 接口
完整实现 `src/textproc.hpp` 所有声明（先读它）。

## 算法（照此实现，不要自创）

### `bigram_index(text)`
1. 按 UTF-8 逐码点遍历（首字节 0xxxxxxx=1字节, 110xxxxx=2, 1110xxxx=3, 11110xxx=4；非法首字节按 1 字节跳过）。
2. 码点是否 CJK：`U+4E00–U+9FFF`、`U+3400–U+4DBF`、`U+F900–U+FAFF`、`U+3000–U+303F` 不算（标点跳过）。
3. 连续的 CJK 段（中间不夹空白/ASCII）：
   - 长度 1 → 输出该单字作为 1 个 token
   - 长度 >= 2 → 输出 `[c0c1] [c1c2] [c2c3] ...`，即相邻两码点一组、步长 1 码点
4. 非 CJK 段：按空白切词，每个词原样输出（保留大小写）
5. 所有 token 用**单个空格**连接；丢弃空 token；trim 首尾。
6. 例：`"重复截图修复 NavMesh"` → `"重复 复截 截图 图修 修复 NavMesh"`
7. 例：`"A中B"`：`A` 是非 CJK 段、`中` 是 CJK 段长 1 → 输出 `"A 中 B"`

### `build_fts_query(user_query)`
1. 对用户查询调 `bigram_index`。
2. 每个 token 用双引号包裹；token 内若含 `"` 则整个丢弃该 token。
3. 用 `" AND "` 连接。
4. 无 token 返回 `""`。
5. 例：`"重复截图"` → `"\"重复\" AND \"复截\" AND \"截图\""`

### `extract_ascii_terms(text)`
扫描 `[A-Za-z0-9_]` 连续串，转小写，长度 >= 2，**去重且保持首次出现顺序**。

### `has_cjk(s)`
任一码点在 CJK 范围（同上）返回 true。

### `sql_like_escape(s)`
在 `\`、`%`、`_` 前各加一个 `\`。

### `textproc_selftest(out)`
写至少 10 条断言，逐条 `PASS:`/`FAIL:名称` 打到 out（若 out 是 nullptr 则打到 stdout），返回**失败条数**。必须覆盖：
- `bigram_index("重复截图") == "重复 复截 截图"`
- `bigram_index("截图") == "截图"`
- `bigram_index("单") == "单"`
- `bigram_index("NavMesh 寻路") == "NavMesh 寻路"`
- `bigram_index("") == ""`
- `build_fts_query("重复截图") == "\"重复\" AND \"复截\" AND \"截图\""`
- `build_fts_query("") == ""`
- `has_cjk("abc") == false` / `has_cjk("a中") == true`
- `extract_ascii_terms("MCP server v2 _x")` 含 `mcp`,`server`,`v2`
- `sql_like_escape("a%b_c") == "a\\%b\\_c"`

## 实现要求
- 只依赖 C++20 标准库；不得引入第三方库；不得 `#include` 别的项目头文件（可以 `#include "textproc.hpp"`）。
- 不得分配 O(n²) 的中间拷贝。
- 必须正确处理 4 字节 emoji（按单码点处理，不崩、不切坏 UTF-8）。

## 验收（你必须自己跑，贴输出）
```bash
cd <PROJECT_ROOT>/prodb
g++ -std=c++20 -O2 -Wall -Isrc -c src/textproc.cpp -o build/textproc.o
```
写 `build/t_textproc.cpp` 调用 `textproc_selftest(&s)` 打印明细：
```bash
g++ -std=c++20 -O2 -Isrc build/t_textproc.cpp build/textproc.o -o build/t_textproc.exe
./build/t_textproc.exe
```

## 最终回复格式
```
FILES=src/textproc.cpp
COMPILE=OK|FAIL
SELFTEST=<通过>/<总数>
NOTES=<不超过 5 行>
```
