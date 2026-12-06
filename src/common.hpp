// prodb/common.hpp —— 共用工具（实现由 common.cpp 提供，勿在别处重复实现）
#pragma once
#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <cstdint>
#include <cstdio>

namespace prodb {

// ---------- 字符串 ----------
std::string trim(std::string_view s);
std::string to_lower_ascii(std::string s);
bool starts_with(std::string_view s, std::string_view p);
bool ends_with(std::string_view s, std::string_view p);
std::vector<std::string> split(std::string_view s, char sep);
std::string join(const std::vector<std::string>& v, std::string_view sep);
std::string replace_all(std::string s, std::string_view from, std::string_view to);
// SQL 字符串字面量转义（单引号加倍），返回不含外层引号
std::string sql_escape(std::string_view s);

// ---------- 路径 ----------
// 绝对化 + 正斜杠 + 盘符大写 + 折叠 ./.. + 去尾斜杠
std::string norm_path(std::string p);
std::string path_basename(std::string_view p);
std::string path_ext(std::string_view p);   // 小写，含点；无扩展名返回 ""
bool is_dir(const std::string& p);
bool is_file(const std::string& p);

// ---------- 文件 ----------
// 读整个文件；超过 max_bytes 截断；不存在/读失败返回 nullopt
std::optional<std::string> read_file(const std::string& p, size_t max_bytes = 1u<<20);
bool write_file(const std::string& p, std::string_view data);
bool make_dirs(const std::string& p);
std::vector<std::string> list_dir(const std::string& p);   // 仅名字，不含 . / ..

// ---------- 时间 ----------
std::string now_iso();                       // 2026-11-28T17:50:00
std::string file_mtime_iso(const std::string& p);
int64_t     file_mtime_epoch(const std::string& p);

// ---------- 临时文件 ----------
std::string temp_file(const std::string& suffix = ".tmp");

// ---------- 日志 ----------
void log_info(const char* fmt, ...);
void log_err(const char* fmt, ...);

} // namespace prodb
