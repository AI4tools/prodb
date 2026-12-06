// prodb/json.cpp —— 仅依赖 C++20 标准库的极简 JSON 实现
#include "json.hpp"

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace prodb {
namespace {

inline bool is_digit(char c) { return c >= '0' && c <= '9'; }

void append_hex4(std::string& out, uint32_t v) {
    static const char* hex = "0123456789ABCDEF";
    out += "\\u";
    out += hex[(v >> 12) & 0xF];
    out += hex[(v >> 8) & 0xF];
    out += hex[(v >> 4) & 0xF];
    out += hex[v & 0xF];
}

void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7F) {
        out += static_cast<char>(cp);
    } else if (cp <= 0x7FF) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

void dump_string(const std::string& s, std::string& out) {
    static const char* hex = "0123456789ABCDEF";
    out += '"';
    for (unsigned char uc : s) {
        char c = static_cast<char>(uc);
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (uc < 0x20) {
                    out += "\\u00";
                    out += hex[(uc >> 4) & 0xF];
                    out += hex[uc & 0xF];
                } else {
                    // UTF-8 多字节原样输出
                    out += c;
                }
        }
    }
    out += '"';
}

class Parser {
public:
    Parser(std::string_view text, std::string* err) : s_(text), err_(err) {}

    bool parse(Json& out) {
        skip_ws();
        if (!value(out)) return false;
        skip_ws();
        if (p_ != s_.size()) {
            fail("trailing characters");
            return false;
        }
        return true;
    }

private:
    std::string_view s_;
    size_t p_ = 0;
    int depth_ = 0;
    std::string* err_;
    bool failed_ = false;

    void fail(const char* msg) {
        if (failed_) return;
        failed_ = true;
        if (err_) {
            *err_ = std::string(msg) + " at byte " + std::to_string(p_);
        }
    }

    void skip_ws() {
        while (p_ < s_.size()) {
            char c = s_[p_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++p_;
            else break;
        }
    }

    bool literal(std::string_view word, Json& out, Json value) {
        if (s_.substr(p_, word.size()) != word) {
            fail("invalid literal");
            return false;
        }
        p_ += word.size();
        out = std::move(value);
        return true;
    }

    // 从当前位置读 4 位十六进制，成功返回 true
    bool hex4(uint32_t& v) {
        if (p_ + 4 > s_.size()) {
            fail("incomplete \\u escape");
            return false;
        }
        uint32_t r = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s_[p_++];
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else {
                fail("bad hex digit in \\u escape");
                return false;
            }
            r = (r << 4) | static_cast<uint32_t>(d);
        }
        v = r;
        return true;
    }

    bool string(std::string& out) {
        if (p_ >= s_.size() || s_[p_] != '"') {
            fail("expected string");
            return false;
        }
        ++p_;
        out.clear();
        while (true) {
            if (p_ >= s_.size()) {
                fail("unterminated string");
                return false;
            }
            unsigned char uc = static_cast<unsigned char>(s_[p_++]);
            if (uc == '"') return true;
            if (uc == '\\') {
                if (p_ >= s_.size()) {
                    fail("unterminated escape");
                    return false;
                }
                char e = s_[p_++];
                switch (e) {
                    case '"':  out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/':  out += '/'; break;
                    case 'b':  out += '\b'; break;
                    case 'f':  out += '\f'; break;
                    case 'n':  out += '\n'; break;
                    case 'r':  out += '\r'; break;
                    case 't':  out += '\t'; break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            if (p_ + 2 > s_.size() || s_[p_] != '\\' || s_[p_ + 1] != 'u') {
                                fail("high surrogate without low surrogate");
                                return false;
                            }
                            p_ += 2;
                            uint32_t lo = 0;
                            if (!hex4(lo)) return false;
                            if (lo < 0xDC00 || lo > 0xDFFF) {
                                fail("invalid low surrogate");
                                return false;
                            }
                            cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            fail("unpaired low surrogate");
                            return false;
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default:
                        fail("unknown escape");
                        return false;
                }
            } else if (uc < 0x20) {
                fail("raw control character in string");
                return false;
            } else {
                // UTF-8 字节原样保留
                out += static_cast<char>(uc);
            }
        }
    }

    bool number(Json& out) {
        size_t start = p_;
        bool is_real = false;
        if (p_ < s_.size() && s_[p_] == '-') ++p_;
        if (p_ >= s_.size()) {
            fail("expected number");
            return false;
        }
        if (s_[p_] == '0') {
            ++p_;
            if (p_ < s_.size() && is_digit(s_[p_])) {
                fail("leading zero in number");
                return false;
            }
        } else if (s_[p_] >= '1' && s_[p_] <= '9') {
            while (p_ < s_.size() && is_digit(s_[p_])) ++p_;
        } else {
            fail("expected number");
            return false;
        }
        if (p_ < s_.size() && s_[p_] == '.') {
            is_real = true;
            ++p_;
            if (p_ >= s_.size() || !is_digit(s_[p_])) {
                fail("expected digit after decimal point");
                return false;
            }
            while (p_ < s_.size() && is_digit(s_[p_])) ++p_;
        }
        if (p_ < s_.size() && (s_[p_] == 'e' || s_[p_] == 'E')) {
            is_real = true;
            ++p_;
            if (p_ < s_.size() && (s_[p_] == '+' || s_[p_] == '-')) ++p_;
            if (p_ >= s_.size() || !is_digit(s_[p_])) {
                fail("expected digit in exponent");
                return false;
            }
            while (p_ < s_.size() && is_digit(s_[p_])) ++p_;
        }

        const char* first = s_.data() + start;
        const char* last = s_.data() + p_;
        if (!is_real) {
            int64_t v = 0;
            auto res = std::from_chars(first, last, v);
            if (res.ec == std::errc() && res.ptr == last) {
                out = Json(v);
                return true;
            }
            is_real = true; // 超出 int64 范围按浮点数处理
        }
        std::string tmp(first, last);
        out = Json(std::strtod(tmp.c_str(), nullptr));
        return true;
    }

    bool array(Json& out) {
        if (depth_ >= 512) {
            fail("nesting too deep");
            return false;
        }
        ++depth_;
        ++p_; // '['
        out = Json::array();
        skip_ws();
        if (p_ < s_.size() && s_[p_] == ']') {
            ++p_;
            --depth_;
            return true;
        }
        while (true) {
            Json v;
            if (!value(v)) return false;
            out.push(std::move(v));
            skip_ws();
            if (p_ >= s_.size()) {
                fail("unterminated array");
                return false;
            }
            if (s_[p_] == ']') {
                ++p_;
                --depth_;
                return true;
            }
            if (s_[p_] != ',') {
                fail("expected ',' or ']' in array");
                return false;
            }
            ++p_;
            skip_ws();
        }
    }

    bool object(Json& out) {
        if (depth_ >= 512) {
            fail("nesting too deep");
            return false;
        }
        ++depth_;
        ++p_; // '{'
        out = Json::object();
        skip_ws();
        if (p_ < s_.size() && s_[p_] == '}') {
            ++p_;
            --depth_;
            return true;
        }
        while (true) {
            std::string key;
            if (!string(key)) return false;
            skip_ws();
            if (p_ >= s_.size() || s_[p_] != ':') {
                fail("expected ':' in object");
                return false;
            }
            ++p_;
            skip_ws();
            Json v;
            if (!value(v)) return false;
            out.set(key, std::move(v));
            skip_ws();
            if (p_ >= s_.size()) {
                fail("unterminated object");
                return false;
            }
            if (s_[p_] == '}') {
                ++p_;
                --depth_;
                return true;
            }
            if (s_[p_] != ',') {
                fail("expected ',' or '}' in object");
                return false;
            }
            ++p_;
            skip_ws();
        }
    }

    bool value(Json& out) {
        if (p_ >= s_.size()) {
            fail("unexpected end of input");
            return false;
        }
        char c = s_[p_];
        if (c == 'n') return literal("null", out, Json(nullptr));
        if (c == 't') return literal("true", out, Json(true));
        if (c == 'f') return literal("false", out, Json(false));
        if (c == '"') {
            std::string tmp;
            if (!string(tmp)) return false;
            out = Json(std::move(tmp));
            return true;
        }
        if (c == '[') return array(out);
        if (c == '{') return object(out);
        if (c == '-' || is_digit(c)) return number(out);
        fail("unexpected character");
        return false;
    }
};

} // namespace

Json::Json() = default;
Json::Json(std::nullptr_t) : type_(T::Null) {}
Json::Json(bool v) : type_(T::Bool), b_(v) {}
Json::Json(int v) : type_(T::Int), i_(v) {}
Json::Json(int64_t v) : type_(T::Int), i_(v) {}
Json::Json(double v) : type_(T::Real), d_(v) {}
Json::Json(std::string v) : type_(T::Str), s_(std::move(v)) {}
Json::Json(const char* v) : type_(T::Str), s_(v ? v : "") {}

Json Json::array() {
    Json j;
    j.type_ = T::Arr;
    return j;
}

Json Json::object() {
    Json j;
    j.type_ = T::Obj;
    return j;
}

Json& Json::operator[](const std::string& key) {
    if (type_ != T::Obj) {
        *this = object();
    }
    return obj_[key];
}

Json& Json::operator[](size_t idx) {
    if (type_ != T::Arr) {
        *this = array();
    }
    if (arr_.size() <= idx) arr_.resize(idx + 1);
    return arr_[idx];
}

void Json::push(Json v) {
    if (type_ != T::Arr) {
        *this = array();
    }
    arr_.push_back(std::move(v));
}

void Json::set(const std::string& key, Json v) {
    if (type_ != T::Obj) {
        *this = object();
    }
    obj_[key] = std::move(v);
}

bool Json::has(const std::string& key) const {
    return type_ == T::Obj && obj_.find(key) != obj_.end();
}

size_t Json::size() const {
    if (type_ == T::Arr) return arr_.size();
    if (type_ == T::Obj) return obj_.size();
    return 0;
}

Json::T Json::type() const { return type_; }
bool Json::is_null() const { return type_ == T::Null; }
bool Json::is_obj() const { return type_ == T::Obj; }
bool Json::is_arr() const { return type_ == T::Arr; }
bool Json::is_str() const { return type_ == T::Str; }
bool Json::is_num() const { return type_ == T::Int || type_ == T::Real; }

std::string Json::as_str(std::string def) const {
    return type_ == T::Str ? s_ : std::move(def);
}

int64_t Json::as_int(int64_t def) const {
    switch (type_) {
        case T::Int:  return i_;
        case T::Real: return static_cast<int64_t>(d_);
        case T::Str:  return std::strtoll(s_.c_str(), nullptr, 10);
        case T::Bool: return b_ ? 1 : 0;
        default:      return def;
    }
}

double Json::as_double(double def) const {
    switch (type_) {
        case T::Int:  return static_cast<double>(i_);
        case T::Real: return d_;
        case T::Str:  return std::strtod(s_.c_str(), nullptr);
        case T::Bool: return b_ ? 1.0 : 0.0;
        default:      return def;
    }
}

bool Json::as_bool(bool def) const {
    switch (type_) {
        case T::Bool: return b_;
        case T::Int:  return i_ != 0;
        case T::Real: return d_ != 0.0;
        default:      return def;
    }
}

const std::map<std::string, Json>& Json::items() const { return obj_; }
const std::vector<Json>& Json::elems() const { return arr_; }

std::string Json::dump(int indent) const {
    std::string out;
    dump_to(out, indent, 0);
    return out;
}

void Json::dump_to(std::string& out, int indent, int depth) const {
    const bool pretty = indent >= 0;
    switch (type_) {
        case T::Null:
            out += "null";
            break;
        case T::Bool:
            out += b_ ? "true" : "false";
            break;
        case T::Int:
            out += std::to_string(i_);
            break;
        case T::Real: {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.15g", d_);
            out += buf;
            break;
        }
        case T::Str:
            dump_string(s_, out);
            break;
        case T::Arr: {
            out += '[';
            if (arr_.empty()) {
                out += ']';
                break;
            }
            if (pretty) {
                for (size_t k = 0; k < arr_.size(); ++k) {
                    out += '\n';
                    out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth + 1), ' ');
                    arr_[k].dump_to(out, indent, depth + 1);
                    if (k + 1 < arr_.size()) out += ',';
                }
                out += '\n';
                out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth), ' ');
            } else {
                for (size_t k = 0; k < arr_.size(); ++k) {
                    if (k) out += ',';
                    arr_[k].dump_to(out, indent, depth + 1);
                }
            }
            out += ']';
            break;
        }
        case T::Obj: {
            out += '{';
            if (obj_.empty()) {
                out += '}';
                break;
            }
            if (pretty) {
                size_t k = 0;
                for (const auto& kv : obj_) {
                    out += '\n';
                    out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth + 1), ' ');
                    dump_string(kv.first, out);
                    out += ": ";
                    kv.second.dump_to(out, indent, depth + 1);
                    if (++k < obj_.size()) out += ',';
                }
                out += '\n';
                out.append(static_cast<size_t>(indent) * static_cast<size_t>(depth), ' ');
            } else {
                bool first = true;
                for (const auto& kv : obj_) {
                    if (!first) out += ',';
                    first = false;
                    dump_string(kv.first, out);
                    out += ':';
                    kv.second.dump_to(out, indent, depth + 1);
                }
            }
            out += '}';
            break;
        }
    }
}

std::optional<Json> Json::parse(std::string_view text, std::string* err) {
    Parser p(text, err);
    Json out;
    if (!p.parse(out)) return std::nullopt;
    return out;
}

} // namespace prodb
