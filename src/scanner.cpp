// projdb/scanner.cpp —— 文件系统扫描（实现见 scanner.hpp）
#include "scanner.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace projdb {
namespace fs = std::filesystem;
namespace {

// path 的窄化统一走 UTF-8，避免 Windows 上 locale 造成的中文路径乱码。
template <class S>
std::string from_u8(const S& s) {
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}
std::string pstr(const fs::path& p) { return from_u8(p.u8string()); }
std::string rpstr(const fs::path& p) { return from_u8(p.generic_u8string()); }

// C++20 里 u8path 已弃用：从 UTF-8 字节直接构造 u8string 再转 path。
fs::path from_utf8(std::string_view s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return s;
}

std::string trim(std::string_view s) {
    const auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string_view::npos) return {};
    const auto e = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(b, e - b + 1));
}

bool starts_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(0, p.size(), p) == 0;
}

bool ends_with(std::string_view s, std::string_view p) {
    return s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0;
}

const std::set<std::string>& code_exts() {
    static const std::set<std::string> exts = {
        ".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx",
        ".cs", ".py", ".js", ".jsx", ".ts", ".tsx", ".java", ".kt",
        ".lua", ".rs", ".go", ".swift", ".m", ".mm", ".glsl", ".hlsl",
        ".shader", ".compute", ".sh", ".ps1", ".sql"
    };
    return exts;
}

const std::set<std::string>& doc_exts() {
    static const std::set<std::string> exts = {
        ".md", ".markdown", ".txt", ".rst", ".adoc", ".pdf", ".docx"
    };
    return exts;
}

bool is_build_name(std::string_view f) {
    if (f == "cmakelists.txt" || f == "makefile" || f == "package.json" ||
        f == "pyproject.toml" || f == "setup.py" || f == "cargo.toml" ||
        f == "build.gradle" || f == "pom.xml") {
        return true;
    }
    return ends_with(f, ".sln") || ends_with(f, ".csproj");
}

bool is_entry_name(std::string_view f) {
    static const std::set<std::string> names = {
        "main.cpp", "main.c", "main.py", "app.py", "server.py", "mcp_server.py",
        "program.cs", "main.cs", "index.js", "index.ts", "main.go", "main.rs",
        "manage.py"
    };
    return names.count(std::string(f)) != 0;
}

std::string lang_of(const std::string& ext) {
    if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c" ||
        ext == ".h" || ext == ".hpp" || ext == ".hxx") return "cpp";
    if (ext == ".cs") return "cs";
    if (ext == ".py") return "py";
    if (ext == ".js" || ext == ".jsx") return "js";
    if (ext == ".ts" || ext == ".tsx") return "ts";
    if (ext == ".lua") return "lua";
    if (ext == ".java") return "java";
    if (ext == ".rs") return "rs";
    if (ext == ".go") return "go";
    if (ext == ".sh") return "sh";
    return {};
}

std::string iso_local(std::chrono::system_clock::time_point tp) {
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#if defined(_WIN32)
    if (::localtime_s(&tm, &t) != 0) return {};
#else
    if (::localtime_r(&t, &tm) == nullptr) return {};
#endif
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d",
                  tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                  tm.tm_hour, tm.tm_min, tm.tm_sec);
    return std::string(buf);
}

// fs::file_time_type -> ISO。不用 std::chrono::clock_cast：
// Apple clang 的 libc++ 至今没有它（CI 实测 no member named 'clock_cast'）。
std::string fs_time_iso(std::filesystem::file_time_type t) {
    using SCD = std::chrono::system_clock::duration;
    const auto ft = std::chrono::duration_cast<SCD>(
        std::filesystem::file_time_type::clock::now().time_since_epoch());
    const auto st = std::chrono::duration_cast<SCD>(
        std::chrono::system_clock::now().time_since_epoch());
    const auto sys = std::chrono::system_clock::time_point(
        std::chrono::duration_cast<SCD>(t.time_since_epoch()) - (ft - st));
    return iso_local(sys);
}


bool csv_contains(std::string_view csv, std::string_view want) {
    size_t pos = 0;
    while (pos <= csv.size()) {
        const size_t comma = csv.find(',', pos);
        const size_t n = (comma == std::string_view::npos) ? csv.size() - pos : comma - pos;
        if (csv.substr(pos, n) == want) return true;
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool build_has_name(const ScanResult& r, std::string_view name) {
    for (const auto& f : r.build_files) {
        const fs::path p = from_utf8(f);
        if (lower_ascii(pstr(p.filename())) == name) return true;
    }
    return false;
}

bool build_has_ext(const ScanResult& r, std::string_view ext) {
    for (const auto& f : r.build_files) {
        if (ends_with(lower_ascii(f), ext)) return true;
    }
    return false;
}

int64_t ext_count(const ScanResult& r, const std::string& ext) {
    const auto it = r.ext_files.find(ext);
    return it == r.ext_files.end() ? 0 : it->second;
}

} // namespace

bool is_code_ext(const std::string& ext) { return code_exts().count(ext) != 0; }
bool is_doc_ext(const std::string& ext) { return doc_exts().count(ext) != 0; }

void read_git(const std::string& root, ScanResult& r) {
    try {
        const fs::path rootp = from_utf8(root);
        std::error_code ec;
        const fs::path dotgit = rootp / ".git";
        if (!fs::exists(dotgit, ec) || ec) return;
        r.has_git = true;

        // worktree 的 .git 是一个文件，内容为 "gitdir: <path>"。
        fs::path gd = dotgit;
        if (fs::is_regular_file(dotgit, ec) && !ec) {
            std::ifstream f(dotgit, std::ios::binary);
            std::string line;
            if (std::getline(f, line)) {
                const std::string t = trim(line);
                if (starts_with(lower_ascii(t), "gitdir:")) {
                    fs::path target = from_utf8(trim(std::string_view(t).substr(7)));
                    if (target.is_relative()) target = rootp / target;
                    std::error_code gec;
                    if (fs::exists(target, gec) && !gec) gd = target;
                }
            }
        }

        const fs::path cfg = gd / "config";
        if (fs::is_regular_file(cfg, ec) && !ec) {
            std::ifstream f(cfg, std::ios::binary);
            bool in_origin = false;
            std::string line;
            while (std::getline(f, line)) {
                const std::string t = trim(line);
                if (t.empty() || t[0] == '#') continue;
                if (t[0] == '[') {
                    in_origin = (lower_ascii(t) == "[remote \"origin\"]");
                    continue;
                }
                if (!in_origin) continue;
                const size_t eq = t.find('=');
                if (eq == std::string::npos) continue;
                if (lower_ascii(trim(std::string_view(t).substr(0, eq))) == "url") {
                    r.git_remote = trim(std::string_view(t).substr(eq + 1));
                }
            }
        }

        const fs::path headp = gd / "HEAD";
        if (fs::is_regular_file(headp, ec) && !ec) {
            std::ifstream f(headp, std::ios::binary);
            std::string line;
            if (std::getline(f, line)) {
                const std::string t = trim(line);
                const std::string prefix = "ref: refs/heads/";
                if (starts_with(lower_ascii(t), prefix)) {
                    r.git_branch = t.substr(prefix.size());
                    fs::path bp = gd / "refs" / "heads";
                    for (const auto& part : fs::path(r.git_branch)) bp /= part;
                    std::ifstream bf(bp, std::ios::binary);
                    if (bf) {
                        std::string sha;
                        if (std::getline(bf, sha)) r.git_head = trim(sha);
                    }
                } else {
                    r.git_head = t;
                }
            }
        }
    } catch (...) {
        // 元信息解析失败不影响扫描主结果
    }
}


#ifdef _WIN32
// ── 批量遍历（FindFirstFileW）：一次系统调用拿到整目录条目的 size/mtime/attr ──
// 语义与下面的 recursive_directory_iterator 版本一致（同样的排除规则与字段口径）。
static bool scan_walk_win32(const fs::path& scan_root, const ScanOpts& opts, ScanResult& r) {
    const std::set<std::string> excluded = [&] {
        std::set<std::string> s;
        for (const auto& d : opts.exclude_dirs) s.insert(lower_ascii(d));
        s.insert(".git");
        return s;
    }();

    struct DirTask { std::wstring path; int depth; std::string rel; };
    std::vector<DirTask> stack;
    stack.push_back({scan_root.wstring(), -1, std::string()});

    std::map<std::string, int64_t> code_bytes;
    int64_t loc_files = 0;
    uint64_t max_ft = 0;
    bool have_mtime = false;

    auto ft_to_unix = [](const FILETIME& ft) -> int64_t {
        ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
        return (int64_t)((u.QuadPart - 116444736000000000ull) / 10000000ull);
    };

    while (!stack.empty()) {
        const DirTask task = stack.back();
        stack.pop_back();

        std::wstring pattern = task.path;
        if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
        pattern += L"*";

        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) { ++r.errors; continue; }
        do {
            const std::wstring wname = fd.cFileName;
            if (wname == L"." || wname == L"..") continue;

            int wn = WideCharToMultiByte(CP_UTF8, 0, wname.c_str(), (int)wname.size(), nullptr, 0, nullptr, nullptr);
            std::string name((size_t)(wn > 0 ? wn : 0), '\0');
            if (wn > 0) WideCharToMultiByte(CP_UTF8, 0, wname.c_str(), (int)wname.size(), name.data(), wn, nullptr, nullptr);
            const std::string lname = lower_ascii(name);

            const bool is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (is_dir) {
                const int child_depth = task.depth + 1;
                bool skip = excluded.count(lname) > 0 || child_depth >= opts.max_depth;
                if (!skip && !lname.empty()) {
                    if (lname[0] == '.') skip = true;
                    else if (lname.find("venv") != std::string::npos) skip = true;
                    else if (lname.find("node_modules") != std::string::npos) skip = true;
                }
                if (!skip) {
                    std::wstring child = task.path;
                    if (!child.empty() && child.back() != L'\\') child += L'\\';
                    child += wname;
                    stack.push_back({child, child_depth, task.rel.empty() ? name : task.rel + "/" + name});
                }
                continue;
            }

            // 普通文件
            const int depth = task.depth + 1;
            ++r.file_count;
            if (r.file_count > opts.max_files) { r.truncated = true; stack.clear(); break; }

            const uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            r.size_mb += (double)sz / 1048576.0;

            const size_t dot = lname.find_last_of('.');
            const std::string ext = (dot == std::string::npos) ? std::string() : lname.substr(dot);
            if (!ext.empty()) ++r.ext_files[ext];

            const uint64_t ft = ((uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
            if (!have_mtime || ft > max_ft) { max_ft = ft; have_mtime = true; }

            const bool code = is_code_ext(ext);
            if (code) code_bytes[ext] += (int64_t)sz;

            if (!opts.skip_loc && code && (int64_t)sz <= opts.big_file && loc_files < 50000) {
                ++loc_files;
                std::wstring full = task.path;
                if (!full.empty() && full.back() != L'\\') full += L'\\';
                full += wname;
                std::ifstream in(fs::path(full), std::ios::binary);
                if (in) {
                    char buf[65536];
                    while (in.read(buf, (std::streamsize)sizeof(buf)) || in.gcount() > 0)
                        r.loc += std::count(buf, buf + in.gcount(), '\n');
                }
            }

            const std::string rel = task.rel.empty() ? name : task.rel + "/" + name;
            if (depth <= 2 && is_build_name(lname) && r.build_files.size() < 20) r.build_files.push_back(rel);
            if (depth <= 3 && is_entry_name(lname) && r.entry_candidates.size() < 20) r.entry_candidates.push_back(rel);

            if (r.file_count % 20000 == 0) { /* 保持可中断 */ }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    // 语言归并 top3
    std::map<std::string, int64_t> by_lang;
    for (const auto& [ext, bytes] : code_bytes) {
        const std::string l = lang_of(ext);
        if (!l.empty()) by_lang[l] += bytes;
    }
    std::vector<std::pair<int64_t, std::string>> ranked;
    for (const auto& [l, bytes] : by_lang) ranked.emplace_back(bytes, l);
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });
    for (size_t i = 0; i < ranked.size() && i < 3; ++i) {
        if (i) r.lang += ',';
        r.lang += ranked[i].second;
    }

    if (have_mtime) {
        FILETIME ft{};
        ft.dwLowDateTime = (DWORD)(max_ft & 0xFFFFFFFFull);
        ft.dwHighDateTime = (DWORD)(max_ft >> 32);
        const int64_t unix_s = ft_to_unix(ft);
        r.last_touch = iso_local(std::chrono::system_clock::from_time_t((time_t)unix_s));
    }
    return true;
}
#endif // _WIN32

ScanResult scan_project(const std::string& root, const ScanOpts& opts) {
    ScanResult r;

    fs::path rootp;
    fs::path scan_root;
    try {
        rootp = from_utf8(root);
        std::error_code ec;
        scan_root = fs::weakly_canonical(rootp, ec);
        if (ec || scan_root.empty()) scan_root = fs::absolute(rootp, ec);
    } catch (...) {
        scan_root = fs::path(root);
    }
    r.path = rpstr(scan_root);
    r.name = pstr(scan_root.filename());
    if (r.name.empty()) r.name = r.path;

    std::set<std::string> excluded;
    for (const auto& d : opts.exclude_dirs) excluded.insert(lower_ascii(d));
    excluded.insert(".git");

    std::map<std::string, int64_t> code_bytes;
    int64_t loc_files = 0;
    fs::file_time_type max_mtime{};
    bool have_mtime = false;

    bool used_fast = false;
#ifdef _WIN32
    used_fast = scan_walk_win32(scan_root, opts, r);   // 批量 FindFirstFileW
#endif

    if (!used_fast) {
    // 主遍历
    try {
        std::error_code ec;
        for (fs::recursive_directory_iterator it(scan_root, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) { ++r.errors; break; }
            const fs::directory_entry& e = *it;

            std::error_code sec;
            const bool is_dir = e.is_directory(sec);
            if (sec) { ++r.errors; continue; }
            if (is_dir) {
                const std::string dn = lower_ascii(pstr(e.path().filename()));
                bool skip = excluded.count(dn) > 0 || it.depth() >= opts.max_depth;
                // 隐藏目录 / 虚拟环境 / 依赖目录：整枝剪掉（.venv-orchestrator、node_modules_xxx 等）
                if (!skip && !dn.empty()) {
                    if (dn[0] == '.') skip = true;
                    else if (dn.find("venv") != std::string::npos) skip = true;
                    else if (dn.find("node_modules") != std::string::npos) skip = true;
                }
                if (skip) it.disable_recursion_pending();
                continue;
            }
            const bool is_reg = e.is_regular_file(sec);
            if (sec) { ++r.errors; continue; }
            if (!is_reg) continue;

            ++r.file_count;
            if (r.file_count > opts.max_files) {
                r.truncated = true;
                break;
            }

            const uintmax_t sz = e.file_size(sec);
            if (sec) { ++r.errors; continue; }
            r.size_mb += static_cast<double>(sz) / 1048576.0;

            const std::string ext = lower_ascii(pstr(e.path().extension()));
            if (!ext.empty()) ++r.ext_files[ext];

            const auto ft = e.last_write_time(sec);
            if (sec) {
                ++r.errors;
            } else if (!have_mtime || ft > max_mtime) {
                max_mtime = ft;
                have_mtime = true;
            }

            const bool code = is_code_ext(ext);
            if (code) code_bytes[ext] += static_cast<int64_t>(sz);

            if (!opts.skip_loc && code && static_cast<int64_t>(sz) <= opts.big_file && loc_files < 50000) {
                ++loc_files;
                std::ifstream in(e.path(), std::ios::binary);
                if (in) {
                    char buf[65536];
                    while (in.read(buf, static_cast<std::streamsize>(sizeof(buf))) || in.gcount() > 0) {
                        r.loc += std::count(buf, buf + in.gcount(), '\n');
                    }
                }
            }

            const std::string fname = lower_ascii(pstr(e.path().filename()));
            const int depth = it.depth();
            if (depth <= 2 && is_build_name(fname) && r.build_files.size() < 20) {
                r.build_files.push_back(rpstr(e.path().lexically_relative(scan_root)));
            }
            if (depth <= 3 && is_entry_name(fname) && r.entry_candidates.size() < 20) {
                r.entry_candidates.push_back(rpstr(e.path().lexically_relative(scan_root)));
            }
        }
    } catch (...) {
        ++r.errors;
    }

    // 根目录特判（不递归）
    std::vector<std::string> top_dirs;
    try {
        std::error_code ec;
        for (fs::directory_iterator it(scan_root, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) { ++r.errors; break; }
            const fs::directory_entry& e = *it;
            const std::string fn = pstr(e.path().filename());
            const std::string fl = lower_ascii(fn);

            std::error_code sec;
            const bool is_reg = e.is_regular_file(sec);
            if (!sec && is_reg) {
                const std::string rel = rpstr(e.path().lexically_relative(scan_root));
                if (starts_with(fl, "readme")) {
                    r.has_readme = true;
                    if (r.readme_paths.size() < 6) r.readme_paths.push_back(rel);
                }
                if ((fl == "agents.md" || fl == "claude.md") && r.agents_paths.size() < 6) {
                    r.has_agents = true;
                    r.agents_paths.push_back(rel);
                }
            }
            const bool is_dir = e.is_directory(sec);
            if (!sec && is_dir && !fn.empty() && fn[0] != '.') top_dirs.push_back(fn);
        }
    } catch (...) {
        ++r.errors;
    }
    std::sort(top_dirs.begin(), top_dirs.end());
    if (top_dirs.size() > 12) top_dirs.resize(12);
    for (size_t i = 0; i < top_dirs.size(); ++i) {
        if (i) r.top_dirs += ',';
        r.top_dirs += top_dirs[i];
    }

    // 语言归并 top3
    std::map<std::string, int64_t> by_lang;
    for (const auto& [ext, bytes] : code_bytes) {
        std::string l = lang_of(ext);
        if (!l.empty()) by_lang[l] += bytes;
    }
    std::vector<std::pair<int64_t, std::string>> ranked;
    ranked.reserve(by_lang.size());
    for (const auto& [l, bytes] : by_lang) ranked.emplace_back(bytes, l);
    std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second < b.second;
    });
    for (size_t i = 0; i < ranked.size() && i < 3; ++i) {
        if (i) r.lang += ',';
        r.lang += ranked[i].second;
    }

    if (have_mtime) {
        try {
            r.last_touch = fs_time_iso(max_mtime);   // 跨平台：不用 clock_cast
        } catch (...) {
            ++r.errors;
        }
    }

    } // !used_fast

    if (opts.skip_loc) r.loc = -1;      // -1 = 未计算（调用方保留旧值）
    read_git(root, r);
    return r;
}

std::string detect_kind(const ScanResult& r) {
    const std::string first_lang = r.lang.substr(0, r.lang.find(','));

    // 只在根目录出现的构建文件（不含路径分隔符）
    auto root_build = [&](const char* nm) {
        const std::string want = lower_ascii(nm);
        for (const auto& f : r.build_files) {
            std::string lf = lower_ascii(f);
            if (lf.find('/') == std::string::npos && lf == want) return true;
        }
        return false;
    };
    bool has_sln = false, has_cmake = false, has_cargo = false;
    for (const auto& f : r.build_files) {
        std::string lf = lower_ascii(f);
        if (ends_with(lf, ".sln") || ends_with(lf, ".csproj")) has_sln = true;
        if (ends_with(lf, "cmakelists.txt")) has_cmake = true;
        if (lf == "cargo.toml") has_cargo = true;
    }

    // 1. 反编译产物（先判，避免被其它规则抢走）
    if (ext_count(r, ".cs") > 20000) return "decompiled";
    // 2. Minecraft 数据包
    if (build_has_name(r, "pack.mcmeta") || ext_count(r, ".mcfunction") > 0) return "datapack";
    // 3. 游戏工程：C# 主导 / 解决方案 / Unity 结构
    if (has_sln || first_lang == "cs" ||
        (csv_contains(r.top_dirs, "Assets") && csv_contains(r.top_dirs, "ProjectSettings")))
        return "game";
    // 4. Web 前端：根目录前端工程 + JS/TS 主导
    if ((root_build("package.json") || root_build("vite.config.ts") || root_build("vite.config.js")) &&
        (first_lang == "js" || first_lang == "ts"))
        return "web";
    // 5. 原生引擎/库
    if (has_cargo) return "engine";
    if (has_cmake && first_lang == "cpp") return "engine";
    // 6. 文档为主
    int64_t code_files = 0;
    for (const auto& [ext, count] : r.ext_files) if (is_code_ext(ext)) code_files += count;
    if (code_files > 0 && ext_count(r, ".md") > code_files) return "doc";
    // 7. 脚本工具
    if (first_lang == "py") return "tool";
    if (first_lang == "cpp") return "engine";
    return "other";
}

} // namespace projdb
