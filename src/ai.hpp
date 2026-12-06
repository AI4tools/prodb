// prodb/ai.hpp —— LLM 适配层（实现由 ai.cpp 提供）
//
// 设计：HTTP 走 curl 子进程（Windows 自带 curl.exe，天然支持 HTTPS + 代理），
// 不用 WinHTTP/WinSock，避免 TLS 与代理的坑。
// body 通过临时文件传给 curl（-d @file），绕开命令行长度限制与引号转义。
#pragma once
#include <string>
#include <vector>
#include <optional>

namespace prodb {

struct AiConfig {
    std::string endpoint = "https://api.openai.com/v1/chat/completions";
    std::string model    = "gpt-4o-mini";
    std::string api_key;          // 空则依次读 PRODB_API_KEY / OPENAI_API_KEY / DEEPSEEK_API_KEY
    double temperature = 0.2;
    int    timeout_s   = 120;
    std::string proxy;            // 例 http://127.0.0.1:7897，空=直连
    int    max_retries = 2;
    // 走 curl 的额外 header，如 {"X-Api-Key: xxx"}
    std::vector<std::string> extra_headers;
};

struct HttpResult {
    bool ok = false;
    int  code = 0;
    std::string body;
    std::string error;
};

// 同步 POST JSON
HttpResult http_post_json(const std::string& url,
                          const std::string& json_body,
                          const std::vector<std::string>& headers,
                          int timeout_s,
                          const std::string& proxy);

struct AiResp {
    bool ok = false;
    std::string content;      // 模型正文
    std::string raw;          // 原始响应（截断 4000 字）
    std::string error;
    int http_code = 0;
    int tokens_in = 0, tokens_out = 0;
};

class AiClient {
public:
    explicit AiClient(AiConfig cfg);
    // OpenAI 兼容 /chat/completions
    AiResp complete(const std::string& system_prompt, const std::string& user_prompt);
    // 只要 JSON 的场景：自动剥 ```json 围栏并解析，失败重试一次
    AiResp complete_json(const std::string& system_prompt, const std::string& user_prompt);
    const AiConfig& cfg() const { return cfg_; }
    void set_model(const std::string& m) { cfg_.model = m; }

private:
    AiConfig cfg_;
};

// 从环境变量装载配置；nlohmann 风格键取自 ~/.prodb/config.json（若存在）
AiConfig load_ai_config();

} // namespace prodb
