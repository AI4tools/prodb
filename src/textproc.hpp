// prodb/textproc.hpp —— 中文检索预处理（实现由 textproc.cpp 提供）
//
// 核心结论（已实测）：
//   trigram tokenizer 对 <3 字符的查询永不命中，中文两字词（截图/寻路/武器）全废；
//   unicode61 把连续 CJK 当一个 token，整段中文无法子串匹配。
//   → 入库与查询两侧都做 bigram 切分，交给 unicode61。
#pragma once
#include <string>
#include <string_view>
#include <vector>

namespace prodb {

// 把文本切成 FTS5 索引形态：CJK 按相邻两字一组（单字段保留原字），
// 非 CJK 段原样保留。结果用单空格分隔。
// 例："重复截图修复 NavMesh" -> "重复 复截 截图 图修 修复 NavMesh"
std::string bigram_index(std::string_view text);

// 用户查询 -> FTS5 MATCH 表达式。内部同样 bigram 切分，各 token 用 AND 连接。
// 例："重复截图" -> "\"重复\" AND \"复截\" AND \"截图\""
// 空查询返回 ""。
std::string build_fts_query(std::string_view user_query);

// 抽 ASCII 词（字母数字下划线，长度>=2，小写），给关键词提取用
std::vector<std::string> extract_ascii_terms(std::string_view text);

// 是否含 CJK 汉字
bool has_cjk(std::string_view s);

// LIKE ... ESCAPE '\' 用的转义
std::string sql_like_escape(std::string_view s);

// 自检：跑全部内建断言，返回失败条数（0 = 全过），并向 out 打印明细
int textproc_selftest(std::string* out = nullptr);

} // namespace prodb
