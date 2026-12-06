// prodb/common.cpp
#include "common.hpp"
#include <filesystem>
#include <fstream>
#include <chrono>
#include <ctime>
#include <cstdarg>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <atomic>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace prodb {

// ---------------- 字符串 ----------------
std::string trim(std::string_view s) {
    size_t b = 0, e = s.size();
    auto ws = [](char c){ return c==' '||c=='\t'||c=='\r'||c=='\n'||c=='\f'||c=='\v'; };
    while (b < e && ws(s[b])) ++b;
    while (e > b && ws(s[e-1])) --e;
    return std::string(s.substr(b, e-b));
}

std::string to_lower_ascii(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(s.size()-p.size(), p.size(), p) == 0;
}

std::vector<std::string> split(std::string_view s, char sep) {
    std::vector<std::string> out;
    size_t st = 0;
    while (true) {
        size_t pos = s.find(sep, st);
        if (pos == std::string_view::npos) { out.emplace_back(s.substr(st)); break; }
        out.emplace_back(s.substr(st, pos-st));
        st = pos + 1;
    }
    return out;
}

std::string join(const std::vector<std::string>& v, std::string_view sep) {
    std::string out;
    for (size_t i = 0; i < v.size(); ++i) {
        if (i) out.append(sep);
        out.append(v[i]);
    }
    return out;
}

std::string replace_all(std::string s, std::string_view from, std::string_view to) {
    if (from.empty()) return s;
    size_t pos = 0;
    while ((pos = s.find(from, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        pos += to.size();
    }
    return s;
}

std::string sql_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) { if (c == '\'') out += "''"; else out += c; }
    return out;
}

// ---------------- 路径 ----------------
std::string norm_path(std::string p) {
    if (p.empty()) return p;
    std::error_code ec;
    fs::path fp = fs::path(p);
    if (!fp.is_absolute()) {
        fs::path a = fs::absolute(fp, ec);
        if (!ec) fp = a;
    }
    fp = fp.lexically_normal();
    std::string s = fp.generic_string();   // 正斜杠
    if (s.size() > 1 && s.back() == '/') s.pop_back();
    // 盘符大写：f:/x -> F:/x
    if (s.size() >= 2 && s[1] == ':' && s[0] >= 'a' && s[0] <= 'z')
        s[0] = char(s[0] - 'a' + 'A');
    return s;
}

std::string path_basename(std::string_view p) {
    if (p.empty()) return "";
    size_t e = p.size();
    while (e > 1 && (p[e-1] == '/' || p[e-1] == '\\')) --e;
    size_t pos = p.find_last_of("/\\", e == 0 ? 0 : e-1);
    size_t st = (pos == std::string_view::npos) ? 0 : pos + 1;
    return std::string(p.substr(st, e - st));
}

std::string path_ext(std::string_view p) {
    std::string b = path_basename(p);
    size_t pos = b.find_last_of('.');
    if (pos == std::string::npos || pos == 0) return "";
    return to_lower_ascii(b.substr(pos));
}

bool is_dir(const std::string& p)  { std::error_code ec; return fs::is_directory(p, ec); }
bool is_file(const std::string& p) { std::error_code ec; return fs::is_regular_file(p, ec); }

// ---------------- 文件 ----------------
std::optional<std::string> read_file(const std::string& p, size_t max_bytes) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return std::nullopt;
    std::string out;
    out.resize(max_bytes);
    f.read(out.data(), (std::streamsize)max_bytes);
    out.resize((size_t)f.gcount());
    return out;
}

bool write_file(const std::string& p, std::string_view data) {
    std::error_code ec;
    fs::path fp(p);
    if (fp.has_parent_path()) fs::create_directories(fp.parent_path(), ec);
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(data.data(), (std::streamsize)data.size());
    return f.good();
}

bool make_dirs(const std::string& p) {
    std::error_code ec;
    fs::create_directories(p, ec);
    return !ec;
}

std::vector<std::string> list_dir(const std::string& p) {
    std::vector<std::string> out;
    std::error_code ec;
    fs::directory_iterator it(p, ec), end;
    if (ec) return out;
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        out.push_back(it->path().filename().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

// ---------------- 时间 ----------------
namespace {
std::string fmt_local(std::time_t t) {
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S", &tmv);
    return buf;
}
} // anon

std::string now_iso() {
    return fmt_local(std::time(nullptr));
}

std::chrono::system_clock::time_point to_sys(fs::file_time_type t) {
    // 用两个 now() 的差值换算（file_clock 与 system_clock 的 duration 类型不同，先统一）
    using SCD = std::chrono::system_clock::duration;
    auto ft = std::chrono::duration_cast<SCD>(fs::file_time_type::clock::now().time_since_epoch());
    auto st = std::chrono::duration_cast<SCD>(std::chrono::system_clock::now().time_since_epoch());
    auto diff = ft - st;
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<SCD>(t.time_since_epoch()) - diff);
}

std::string file_mtime_iso(const std::string& p) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return "";
    auto sys = to_sys(t);
    return fmt_local(std::chrono::system_clock::to_time_t(sys));
}

int64_t file_mtime_epoch(const std::string& p) {
    std::error_code ec;
    auto t = fs::last_write_time(p, ec);
    if (ec) return 0;
    return (int64_t)std::chrono::system_clock::to_time_t(to_sys(t));
}

// ---------------- 临时文件 ----------------
std::string temp_file(const std::string& suffix) {
    static std::atomic<unsigned> seq{0};
    const char* td = std::getenv("TMPDIR");
    std::string dir = (td && *td) ? td : ".";
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) dir = ".";
#ifdef _WIN32
    int pid = (int)_getpid();
#else
    int pid = (int)getpid();
#endif
    char name[160];
    std::snprintf(name, sizeof name, "%s/prodb_%d_%u%s",
                  dir.c_str(), pid, (unsigned)seq.fetch_add(1), suffix.c_str());
    return std::string(name);
}

// ---------------- 日志 ----------------
void log_info(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    std::fprintf(stderr, "[prodb] ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

void log_err(const char* fmt, ...) {
    va_list ap; va_start(ap, fmt);
    std::fprintf(stderr, "[prodb][ERR] ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

} // namespace prodb
