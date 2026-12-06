# 任务 A：实现 src/json.cpp（JSON 库）

## 背景
项目 `prodb` 位于 `<PROJECT_ROOT>/prodb`，是 SQLite + C++ 的项目索引库。接口头文件已由总控写死，你只实现一个 .cpp。

## 文件所有权（违反即作废）
- 只准新建/覆盖：`src/json.cpp`
- 允许新建临时测试：`build/t_json.cpp`
- **禁止修改**：`src/*.hpp`、`schema/*`、`vendor/*`、其他任何 `src/*.cpp`

## 接口
完整实现 `src/json.hpp` 里声明的所有内容（先读这个文件）。类内私有成员名字已定，直接按它实现。

## 实现要求
1. 只依赖 C++20 标准库，**不得**引入第三方库、不得 `#include` 别的项目头文件。
2. `dump()`：`indent < 0` 输出紧凑单行；`indent >= 0` 每层缩进 indent 个空格、数组和对象多行展开。
3. 字符串转义：`"` → `\"`，`\` → `\\`，控制字符（<0x20）→ `\u00XX`，`\b \f \n \r \t` 用短形式。**中文等 UTF-8 多字节原样输出，不要转成 \u**。
4. `parse()`：支持 null / true / false / 整数 / 小数 / 字符串（含 `\uXXXX` 与代理对 `\uD800\uDC00` 合并成 UTF-8）/ 数组 / 对象。允许跳过空白。解析失败返回 `std::nullopt`，若 `err` 非空写入原因与位置。
5. 整数解析：无小数点且无 `e/E` 且能放进 int64 → `T::Int`；否则 `T::Real`。
6. 浮点 dump 用 `%.15g` 格式化。
7. `as_int()`：Int→i；Real→(int64_t)d；Str→`strtoll`；Bool→1/0；其余→默认值。
8. `operator[](size_t)` 越界自动 `resize(idx+1)`；`operator[](string)` 不存在则插入 Null。
9. `push()` 在非数组时先把自身转成数组。
10. 不要用递归下降时爆栈的写法（深度 > 512 直接判失败即可）。

## 验收（你必须自己跑，把输出贴进最终回复）
```bash
cd <PROJECT_ROOT>/prodb
g++ -std=c++20 -O2 -Isrc -c src/json.cpp -o build/json.o
```
然后写 `build/t_json.cpp` 自测并编译运行：
```bash
g++ -std=c++20 -O2 -Isrc build/t_json.cpp build/json.o -o build/t_json.exe
./build/t_json.exe
```
自测必须覆盖：
- 构造对象 → dump → parse → 再 dump，两次 dump 完全相等（往返一致）
- 含中文的字符串 `{"n":"重复截图修复","v":1.5}` dump 后中文不变成 \u
- 解析 `{"a":[1,2,{"b":null}],"c":true}` 各字段取值正确
- 解析非法输入 `{"a":` 返回 nullopt
- 转义往返：字符串含 `"` `\` 换行 制表符

## 最终回复格式
```
FILES=src/json.cpp
COMPILE=OK|FAIL（贴失败行）
SELFTEST=<通过条数>/<总条数>
NOTES=<不超过 5 行的实现说明/已知限制>
```
