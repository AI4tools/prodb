# 任务 D：实现 src/ai.cpp（LLM 适配层）

## 背景
项目 `prodb` 位于 `<PROJECT_ROOT>/prodb`。这一层负责把项目卡片的原始材料喂给大模型，拿回「一句话定位 / 关键词 / 怎么用」。必须能在**没有 API key** 的情况下也编译通过并可自测（dry-run）。接口头文件已写死。

## 文件所有权（违反即作废）
- 只准新建/覆盖：`src/ai.cpp`
- 允许新建临时测试：`build/t_ai.cpp`
- **禁止修改**：`src/*.hpp`、`schema/*`、`vendor/*`、其他任何 `src/*.cpp`

## 接口
完整实现 `src/ai.hpp` 所有声明（先读它）。可以 `#include "json.hpp"` 使用 `Json` 类（由另一位同事实现，你只管调用，不要改它）。

## 实现要求

### `http_post_json(url, body, headers, timeout_s, proxy)`
**用 curl 子进程实现**，不要写 WinSock/WinHTTP：
1. 用 `temp_file()`（从 `common.hpp` 取）把 body 写成临时文件。
2. 拼命令（Windows `std::system` 走 cmd.exe）：
   ```
   curl -sS --max-time <t> [-x <proxy>] -H "Content-Type: application/json" -H "<h1>" ... -X POST --data-binary "@<bodyfile>" -o "<outfile>" -w "%{http_code}" <url> > "<codefile>" 2> "<errfile>"
   ```
   - 所有路径必须用 `"..."` 包裹（路径可能含空格/中文）
   - 路径分隔符统一正斜杠
3. 执行后：读 codefile 得 HTTP 码，读 outfile 得 body，读 errfile 得错误文本。
4. `ok = (code 在 200..299)`。curl 不存在或返回码非 0 → `ok=false`，error 填 stderr 前 400 字。
5. **务必删除全部临时文件**（正常和失败路径都要删）。

### `AiClient::complete(system, user)`
1. 手工拼请求体（**不要**用 `Json` 拼，避免依赖顺序）：
   ```json
   {"model":"<model>","temperature":<t>,"messages":[{"role":"system","content":"<sys>"},{"role":"user","content":"<user>"}]}
   ```
2. 转义函数 `jesc(s)`：`"`→`\"`，`\`→`\\`，换行→`\n`，回车→`\r`，制表→`\t`，其他 <0x20 → `\u00XX`。UTF-8 中文原样保留。
3. headers：`Content-Type: application/json`；ak 非空时加 `Authorization: Bearer <ak>`；再加 `cfg.extra_headers`。
4. **dry-run**：环境变量 `PRODB_AI_DRY=1` 时，把请求 URL/headers/body 打印到 stderr，返回 `{ok=false, error="dry-run", http_code=0}`，**不发网络请求**。
5. 失败重试 `cfg.max_retries` 次（仅对网络失败/5xx 重试，4xx 不重试），每次重试 sleep 1 秒。
6. 解析响应：用 `Json::parse` 取 `choices[0].message.content` → `content`；`usage.prompt_tokens`/`completion_tokens` → `tokens_in/out`。`raw` 存响应前 4000 字。
7. 若响应不是预期结构，`ok=false`，error 写 `raw` 前 200 字。

### `AiClient::complete_json(system, user)`
在 `complete` 基础上：剥掉 ` ```json ... ``` ` 围栏（以及无语言标记的 ` ``` `），trim 后再 `Json::parse`。若解析失败，自动再请求一次（在 prompt 末尾追加「只输出纯 JSON，不要任何解释」），仍失败返回 `ok=false`。

### `load_ai_config()`
按顺序读取：
- 环境变量 `PRODB_AI_ENDPOINT`、`PRODB_AI_MODEL`、`PRODB_AI_PROXY`、`PRODB_AI_TIMEOUT`
- api_key：`PRODB_API_KEY` → `OPENAI_API_KEY` → `DEEPSEEK_API_KEY`
- 若存在 `%USERPROFILE%/.prodb/config.json`，用 `Json::parse` 读完用它覆盖上面所有字段（键名同环境变量去掉前缀：`endpoint`,`model`,`api_key`,`proxy`,`timeout_s`）

## 实现要求补充
- 只依赖 C++20 标准库 + `<cstdlib>` 的 `std::system`。
- 所有临时文件写到 `common.hpp` 的 `temp_file()` 返回位置。
- 不得把 api_key 打印到 stdout（dry-run 时也别打印完整 key，只打印前 6 位 + `...`）。

## 验收（你必须自己跑，贴输出）
```bash
cd <PROJECT_ROOT>/prodb
g++ -std=c++20 -O2 -Wall -Isrc -c src/ai.cpp -o build/ai.o
```
写 `build/t_ai.cpp`：
- `PRODB_AI_DRY=1` 时调 `complete("你是助手","测试一下")`，把 stderr 里的 body 抓到文件
- 验证 body 是合法 JSON（用 `Json::parse` 解析成功）
- 验证中文没被破坏
- 编译需要 json.cpp（同事产物）：若 `build/json.o` 不存在，就只做 `-c` 编译验证，并在回复里注明 `LINK=SKIPPED(json.o 未就绪)`

```bash
g++ -std=c++20 -O2 -Isrc build/t_ai.cpp build/ai.o build/json.o -o build/t_ai.exe && PRODB_AI_DRY=1 ./build/t_ai.exe
```

## 最终回复格式
```
FILES=src/ai.cpp
COMPILE=OK|FAIL
DRYRUN_BODY_JSON_VALID=true|false
LINK=OK|SKIPPED
NOTES=<不超过 5 行>
```
