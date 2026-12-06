#include "textproc.hpp"

#include <cstdint>
#include <cstdio>
#include <unordered_set>

namespace prodb {
namespace {

// Decode one UTF-8 code point starting at i. Invalid lead bytes (or
// truncated sequences) consume exactly one byte so we never cut into
// a valid multi-byte sequence and never loop forever.
struct Decoded {
    uint32_t cp;
    size_t len;
};

Decoded decode_cp(std::string_view s, size_t i) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
        return {b0, 1};
    }
    const auto cont = [&](size_t k) {
        return (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80;
    };
    if ((b0 & 0xE0) == 0xC0) {           // 110xxxxx -> 2 bytes
        if (i + 1 < s.size() && cont(i + 1)) {
            return {((static_cast<uint32_t>(b0 & 0x1F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1])) & 0x3F)), 2};
        }
        return {b0, 1};
    }
    if ((b0 & 0xF0) == 0xE0) {           // 1110xxxx -> 3 bytes
        if (i + 2 < s.size() && cont(i + 1) && cont(i + 2)) {
            return {((static_cast<uint32_t>(b0 & 0x0F) << 12) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1])) & 0x3F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 2])) & 0x3F)), 3};
        }
        return {b0, 1};
    }
    if ((b0 & 0xF8) == 0xF0) {           // 11110xxx -> 4 bytes
        if (i + 3 < s.size() && cont(i + 1) && cont(i + 2) && cont(i + 3)) {
            return {((static_cast<uint32_t>(b0 & 0x07) << 18) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(s[i + 1])) & 0x3F) << 12) |
                     ((static_cast<uint32_t>(static_cast<unsigned char>(s[i + 2])) & 0x3F) << 6) |
                     (static_cast<uint32_t>(static_cast<unsigned char>(s[i + 3])) & 0x3F)), 4};
        }
        return {b0, 1};
    }
    // Stray continuation byte (10xxxxxx) or other invalid lead byte.
    return {b0, 1};
}

bool is_cjk_cp(uint32_t cp) {
    // U+3000..U+303F (CJK punctuation) is deliberately excluded.
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0xF900 && cp <= 0xFAFF);
}

bool is_space_byte(unsigned char b) {
    return b == ' ' || b == '\t' || b == '\n' || b == '\r' || b == '\v' || b == '\f';
}

void append_token(std::string& out, bool& first, std::string_view tok) {
    if (tok.empty()) return;
    if (!first) out.push_back(' ');
    out.append(tok);
    first = false;
}

// Split a raw non-CJK byte buffer on ASCII whitespace and emit each word.
void flush_noncjk(std::string& buf, std::string& out, bool& first) {
    const size_t n = buf.size();
    size_t start = 0;
    for (size_t i = 0; i <= n; ++i) {
        if (i == n || is_space_byte(static_cast<unsigned char>(buf[i]))) {
            if (i > start) {
                append_token(out, first, std::string_view(buf).substr(start, i - start));
            }
            start = i + 1;
        }
    }
    buf.clear();
}

// Emit one maximal CJK run: single char as-is, otherwise adjacent pairs.
void flush_cjk(std::vector<std::string>& run, std::string& out, bool& first) {
    if (run.empty()) return;
    if (run.size() == 1) {
        append_token(out, first, run[0]);
    } else {
        for (size_t i = 0; i + 1 < run.size(); ++i) {
            std::string big;
            big.reserve(run[i].size() + run[i + 1].size());
            big += run[i];
            big += run[i + 1];
            append_token(out, first, big);
        }
    }
    run.clear();
}

} // namespace

std::string bigram_index(std::string_view text) {
    std::string out;
    bool first = true;
    std::string noncjk;
    std::vector<std::string> cjk_run;

    for (size_t i = 0; i < text.size();) {
        const Decoded d = decode_cp(text, i);
        const std::string_view raw = text.substr(i, d.len);
        if (is_cjk_cp(d.cp)) {
            flush_noncjk(noncjk, out, first);
            cjk_run.emplace_back(raw);
        } else {
            flush_cjk(cjk_run, out, first);
            noncjk.append(raw);
        }
        i += d.len;
    }
    flush_noncjk(noncjk, out, first);
    flush_cjk(cjk_run, out, first);
    return out;
}

std::string build_fts_query(std::string_view user_query) {
    const std::string indexed = bigram_index(user_query);
    std::string out;
    bool first = true;
    const size_t n = indexed.size();
    size_t start = 0;
    for (size_t i = 0; i <= n; ++i) {
        if (i == n || indexed[i] == ' ') {
            if (i > start) {
                const std::string_view tok(indexed.data() + start, i - start);
                if (tok.find('"') == std::string_view::npos) {
                    if (!first) out += " AND ";
                    out.push_back('"');
                    out.append(tok);
                    out.push_back('"');
                    first = false;
                }
            }
            start = i + 1;
        }
    }
    return out;
}

std::vector<std::string> extract_ascii_terms(std::string_view text) {
    std::vector<std::string> out;
    std::unordered_set<std::string> seen;
    std::string cur;

    const auto flush = [&]() {
        if (cur.size() >= 2) {
            for (char& c : cur) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            }
            if (seen.insert(cur).second) out.push_back(cur);
        }
        cur.clear();
    };

    for (char ch : text) {
        const unsigned char b = static_cast<unsigned char>(ch);
        const bool word = (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') ||
                          (b >= '0' && b <= '9') || b == '_';
        if (word) {
            cur.push_back(ch);
        } else {
            flush();
        }
    }
    flush();
    return out;
}

bool has_cjk(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const Decoded d = decode_cp(s, i);
        if (is_cjk_cp(d.cp)) return true;
        i += d.len;
    }
    return false;
}

std::string sql_like_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        if (ch == '\\' || ch == '%' || ch == '_') out.push_back('\\');
        out.push_back(ch);
    }
    return out;
}

int textproc_selftest(std::string* out) {
    int fails = 0;
    const auto check = [&](const char* name, bool ok) {
        std::string line = std::string(ok ? "PASS:" : "FAIL:") + name + "\n";
        if (out) out->append(line);
        else std::fputs(line.c_str(), stdout);
        if (!ok) ++fails;
    };

    check("bigram_4chars", bigram_index("重复截图") == "重复 复截 截图");
    check("bigram_2chars", bigram_index("截图") == "截图");
    check("bigram_1char", bigram_index("单") == "单");
    check("mixed_navmesh", bigram_index("NavMesh 寻路") == "NavMesh 寻路");
    check("empty", bigram_index("") == "");
    check("spec_example", bigram_index("重复截图修复 NavMesh") == "重复 复截 截图 图修 修复 NavMesh");
    check("A_zhong_B", bigram_index("A中B") == "A 中 B");
    check("fts_query", build_fts_query("重复截图") == "\"重复\" AND \"复截\" AND \"截图\"");
    check("fts_query_empty", build_fts_query("") == "");
    check("has_cjk_false", has_cjk("abc") == false);
    check("has_cjk_true", has_cjk("a中") == true);
    check("ascii_terms", [&]() {
        const auto v = extract_ascii_terms("MCP server v2 _x");
        const auto has = [&](const char* t) {
            for (const auto& s : v) if (s == t) return true;
            return false;
        };
        return has("mcp") && has("server") && has("v2");
    }());
    check("like_escape", sql_like_escape("a%b_c") == "a\\%b\\_c");
    check("like_escape_backslash", sql_like_escape("a\\b") == "a\\\\b");
    check("emoji_4byte", bigram_index("😀") == "😀");
    check("emoji_mixed", bigram_index("中😀文") == "中 😀 文");

    return fails;
}

} // namespace prodb
