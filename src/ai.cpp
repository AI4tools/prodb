// prodb/ai.cpp —— LLM 适配层实现（curl 子进程 + dry-run 自测）
#include "ai.hpp"
#include "common.hpp"
#include "json.hpp"

namespace {
// PRODB_AI_* 优先，PROJDB_AI_* 兼容改名前的配置
inline const char* env2(const char* k, const char* oldk) {
    if (const char* p = std::getenv(k); p && *p) return p;
    return std::getenv(oldk);
}
}  // namespace

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace prodb {
namespace {

// ---------- 小工具（全部本地实现，避免依赖其它同事尚未就绪的 .cpp）----------

std::string fwd(std::string p) {
    for (char& c : p) if (c == '\\') c = '/';
    return p;
}

std::string quoted(const std::string& p) {
    return "\"" + fwd(p) + "\"";
}

std::string head(const std::string& s, size_t n) {
    return s.substr(0, std::min(n, s.size()));
}

std::string atrim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && static_cast<unsigned char>(s[a]) <= ' ') ++a;
    while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
    return std::string(s.substr(a, b - a));
}

std::string read_limited(const std::string& p, size_t limit) {
    std::ifstream in(fwd(p), std::ios::binary);
    if (!in) return {};
    std::string out;
    char buf[4096];
    while (out.size() < limit && in) {
        in.read(buf, static_cast<std::streamsize>(std::min<size_t>(sizeof(buf), limit - out.size())));
        std::streamsize n = in.gcount();
        if (n > 0) out.append(buf, static_cast<size_t>(n));
    }
    return out;
}

bool write_all(const std::string& p, std::string_view data) {
    std::ofstream out(fwd(p), std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return out.good();
}

// 无论成功失败都删除全部临时文件
struct TempGuard {
    std::vector<std::string> paths;
    ~TempGuard() {
        for (const auto& p : paths) std::remove(fwd(p).c_str());
    }
};

int http_code_of(const std::string& s) {
    std::string t = atrim(s);
    if (t.empty()) return 0;
    int code = 0, digits = 0;
    for (char c : t) {
        if (c < '0' || c > '9') break;
        code = code * 10 + (c - '0');
        if (++digits > 9) return 0;
    }
    return digits ? code : 0;
}

// JSON 字符串转义：UTF-8 多字节原样保留
std::string jesc(std::string_view s) {
    static const char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out += hex[(c >> 4) & 0xF];
                    out += hex[c & 0xF];
                } else {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

std::string fnum(double d) {
    std::ostringstream os;
    os << std::setprecision(15) << d;
    return os.str();
}

std::string masked_key(const std::string& key) {
    if (key.empty()) return "";
    size_t n = std::min<size_t>(6, key.size());
    // 短 key 不能原样输出，否则等于打印完整 key
    std::string prefix = (n < key.size()) ? key.substr(0, n) : std::string(n, '*');
    return prefix + "...";
}

std::string mask_sensitive(std::string s, const std::string& key) {
    if (key.empty()) return s;
    const std::string m = masked_key(key);
    size_t pos = 0;
    while ((pos = s.find(key, pos)) != std::string::npos) {
        s.replace(pos, key.size(), m);
        pos += m.size();
    }
    return s;
}

std::string strip_fence(std::string s) {
    s = atrim(s);
    if (s.size() >= 3 && s.compare(0, 3, "```") == 0) {
        size_t nl = s.find('\n');
        if (nl != std::string::npos) {
            size_t begin = nl + 1;
            size_t end = s.rfind("```");
            s = (end != std::string::npos && end >= begin)
                    ? s.substr(begin, end - begin)
                    : s.substr(begin);
        }
    }
    return atrim(s);
}

AiResp& unexpected(AiResp& r) {
    r.ok = false;
    r.error = head(r.raw, 200);
    if (r.error.empty()) r.error = "unexpected response structure";
    return r;
}

} // namespace

// ---------- HTTP：curl 子进程 ----------

HttpResult http_post_json(const std::string& url,
                          const std::string& json_body,
                          const std::vector<std::string>& headers,
                          int timeout_s,
                          const std::string& proxy) {
    HttpResult res;
    TempGuard guard;

    std::string body_file = fwd(temp_file(".json"));
    std::string out_file  = fwd(temp_file(".out"));
    std::string code_file = fwd(temp_file(".code"));
    std::string err_file  = fwd(temp_file(".err"));
    guard.paths = {body_file, out_file, code_file, err_file};

    if (!write_all(body_file, json_body)) {
        res.error = "cannot write temp request body";
        return res;
    }

    std::ostringstream cmd;
    cmd << "curl -sS --max-time " << (timeout_s > 0 ? timeout_s : 1);
    if (!proxy.empty()) cmd << " -x " << quoted(proxy);
    cmd << " -H \"Content-Type: application/json\"";
    for (const auto& h : headers) cmd << " -H " << quoted(h);
    cmd << " -X POST --data-binary " << quoted("@" + body_file);
    cmd << " -o " << quoted(out_file);
    cmd << " -w \"%{http_code}\" " << quoted(url);
    cmd << " > " << quoted(code_file) << " 2> " << quoted(err_file);

    int rc = std::system(cmd.str().c_str());

    res.body = read_limited(out_file, 4u << 20);
    res.code = http_code_of(read_limited(code_file, 64));
    std::string err_text = head(read_limited(err_file, 4096), 400);

    if (rc != 0) {
        res.ok = false;
        res.error = err_text.empty() ? ("curl exited with " + std::to_string(rc)) : err_text;
        return res;
    }
    res.ok = (res.code >= 200 && res.code <= 299);
    if (!res.ok) res.error = err_text.empty() ? ("HTTP " + std::to_string(res.code)) : err_text;
    return res;
}

// ---------- AiClient ----------

AiClient::AiClient(AiConfig cfg) : cfg_(std::move(cfg)) {}

AiResp AiClient::complete(const std::string& system_prompt, const std::string& user_prompt) {
    AiResp r;

    // 手工拼请求体，字段顺序固定，不依赖 Json
    std::string body =
        "{\"model\":\"" + jesc(cfg_.model) +
        "\",\"temperature\":" + fnum(cfg_.temperature) +
        ",\"messages\":[{\"role\":\"system\",\"content\":\"" + jesc(system_prompt) +
        "\"},{\"role\":\"user\",\"content\":\"" + jesc(user_prompt) + "\"}]}";

    std::vector<std::string> headers{"Content-Type: application/json"};
    if (!cfg_.api_key.empty()) headers.push_back("Authorization: Bearer " + cfg_.api_key);
    for (const auto& h : cfg_.extra_headers) headers.push_back(h);

    // dry-run：只打印，不发网络请求；api_key 只留前 6 位
    if (const char* dry = env2("PRODB_AI_DRY", "PROJDB_AI_DRY"); dry && std::string(dry) == "1") {
        std::cerr << "[PRODB_AI_DRY] url: " << cfg_.endpoint << "\n";
        for (const auto& h : headers)
            std::cerr << "[PRODB_AI_DRY] header: " << mask_sensitive(h, cfg_.api_key) << "\n";
        std::cerr << "[PRODB_AI_DRY] body: " << body << "\n";
        r.error = "dry-run";
        return r;
    }

    HttpResult hr;
    const int retries = std::max(0, cfg_.max_retries);
    for (int attempt = 0;; ++attempt) {
        hr = http_post_json(cfg_.endpoint, body, headers, cfg_.timeout_s, cfg_.proxy);
        const bool retryable = !hr.ok && (hr.code == 0 || hr.code >= 500);
        if (!retryable || attempt >= retries) break;
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    r.http_code = hr.code;
    r.raw = head(hr.body, 4000);
    if (!hr.ok) {
        r.error = hr.error.empty() ? ("HTTP " + std::to_string(hr.code)) : hr.error;
        return r;
    }

    auto parsed = Json::parse(hr.body);
    if (!parsed) return unexpected(r);
    Json j = *parsed;
    if (!j.is_obj() || !j.has("choices")) return unexpected(r);

    Json& choices = j["choices"];
    if (!choices.is_arr() || choices.size() == 0) return unexpected(r);
    Json& first = choices[0];
    if (!first.is_obj() || !first.has("message")) return unexpected(r);
    Json& msg = first["message"];
    if (!msg.is_obj() || !msg.has("content") || !msg["content"].is_str()) return unexpected(r);

    r.content = msg["content"].as_str();
    if (j.has("usage")) {
        Json& u = j["usage"];
        if (u.is_obj()) {
            if (u.has("prompt_tokens"))     r.tokens_in  = static_cast<int>(u["prompt_tokens"].as_int());
            if (u.has("completion_tokens")) r.tokens_out = static_cast<int>(u["completion_tokens"].as_int());
        }
    }
    r.ok = true;
    return r;
}

AiResp AiClient::complete_json(const std::string& system_prompt, const std::string& user_prompt) {
    AiResp r = complete(system_prompt, user_prompt);
    if (!r.ok) return r;

    for (int attempt = 0; attempt < 2; ++attempt) {
        std::string text = strip_fence(r.content);
        auto parsed = Json::parse(text);
        if (parsed) {
            r.content = text;
            r.ok = true;
            r.error.clear();
            return r;
        }
        if (attempt == 0) {
            r = complete(system_prompt, user_prompt + "\n只输出纯 JSON，不要任何解释");
            if (!r.ok) return r;
        }
    }

    r.ok = false;
    r.error = "model did not return valid JSON: " + head(r.raw, 200);
    return r;
}

// ---------- 配置装载 ----------

AiConfig load_ai_config() {
    AiConfig c;

    if (const char* p = env2("PRODB_AI_ENDPOINT", "PROJDB_AI_ENDPOINT"); p && *p) c.endpoint = p;
    if (const char* p = env2("PRODB_AI_MODEL", "PROJDB_AI_MODEL"); p && *p) c.model = p;
    if (const char* p = env2("PRODB_AI_PROXY", "PROJDB_AI_PROXY"); p && *p) c.proxy = p;
    if (const char* p = env2("PRODB_AI_TIMEOUT", "PROJDB_AI_TIMEOUT"); p && *p) {
        int v = std::atoi(p);
        if (v > 0) c.timeout_s = v;
    }

    const char* key_vars[] = {"PRODB_API_KEY", "OPENAI_API_KEY", "DEEPSEEK_API_KEY"};
    for (const char* k : key_vars) {
        if (const char* p = std::getenv(k); p && *p) { c.api_key = p; break; }
    }

    std::string home;
    if (const char* p = std::getenv("USERPROFILE"); p && *p) home = p;
    else if (const char* p = std::getenv("HOME"); p && *p) home = p;

    if (!home.empty()) {
        std::string path = fwd(home) + "/.prodb/config.json";
        std::string text = read_limited(path, 1u << 20);
        if (!text.empty()) {
            auto parsed = Json::parse(text);
            if (parsed && parsed->is_obj()) {
                Json j = *parsed;
                auto override_str = [&](const char* key, std::string& out) {
                    if (j.has(key)) out = j[key].as_str();
                };
                override_str("endpoint", c.endpoint);
                override_str("model", c.model);
                override_str("api_key", c.api_key);
                override_str("proxy", c.proxy);
                if (j.has("timeout_s")) {
                    int v = static_cast<int>(j["timeout_s"].as_int());
                    if (v > 0) c.timeout_s = v;
                }
            }
        }
    }
    return c;
}

} // namespace prodb
