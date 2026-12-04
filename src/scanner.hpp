// projdb/scanner.hpp —— 文件系统扫描（实现由 scanner.cpp 提供）
#pragma once
#include <string>
#include <vector>
#include <map>
#include <cstdint>

namespace projdb {

struct ScanOpts {
    std::vector<std::string> exclude_dirs = {
        ".git","node_modules","Library","obj","bin","Build","Builds","Temp","Logs",
        ".venv","venv","__pycache__",".next","dist","target",".idea",".vs",
        "packages",".cache",".gradle","Intermediate","DerivedDataCache"
    };
    int64_t max_files  = 300000;             // 单项目文件数上限（超出标 truncated）
    int     max_depth  = 32;
    int64_t big_file   = 20LL << 20;         // 大于此不读内容，只计数
    bool    skip_loc   = false;              // 只数文件不读内容（loc 置 -1，表示未知）
};

struct ScanResult {
    std::string path;                        // 规范绝对路径
    std::string name;                        // 末段目录名

    int64_t file_count = 0;
    int64_t loc        = 0;                  // 代码行数（仅源码扩展名）
    double  size_mb    = 0.0;
    bool    truncated  = false;              // 触到 max_files
    int64_t errors     = 0;

    std::map<std::string, int64_t> ext_files;   // 扩展名(小写含点) -> 文件数
    std::string lang;                        // "cpp,cs,py"：按代码字节量 top3

    bool has_git = false, has_readme = false, has_agents = false;
    std::string git_remote, git_branch, git_head;

    std::vector<std::string> readme_paths;      // 相对路径
    std::vector<std::string> agents_paths;
    std::vector<std::string> build_files;       // CMakeLists.txt / package.json / *.sln / Makefile / pyproject.toml / *.csproj
    std::vector<std::string> entry_candidates;  // main.cpp / Main.cs / index.js / *.py 里带 main / Program.cs

    std::string last_touch;                  // 最新文件 mtime ISO
    std::string top_dirs;                    // 一级子目录 csv（最多 12 个）
};

// 扫描单个项目根目录。不递归读内容，只统计 + 抓少量元信息文件名。
ScanResult scan_project(const std::string& root, const ScanOpts& opts = ScanOpts());

// 根据扫描结果推断项目类别
std::string detect_kind(const ScanResult& r);

// 解析 .git/config 与 .git/HEAD（不调 git 二进制）
void read_git(const std::string& root, ScanResult& r);

// 统计代码行数用的扩展名集合
bool is_code_ext(const std::string& ext);
bool is_doc_ext(const std::string& ext);

} // namespace projdb
