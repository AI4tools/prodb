// projdb/app.hpp —— CLI 上下文与命令间共享的工具
#pragma once
#include "db.hpp"
#include "ai.hpp"
#include "json.hpp"
#include <string>
#include <vector>
#include <map>
#include <set>

namespace projdb {

struct Args {
    std::string cmd;
    std::vector<std::string> pos;
    std::map<std::string, std::string> opt;
    std::set<std::string> flag;

    bool has(const std::string& k) const { return opt.count(k) || flag.count(k); }
    std::string get(const std::string& k, const std::string& d = "") const {
        auto it = opt.find(k);
        return it == opt.end() ? d : it->second;
    }
};

struct Ctx {
    Db db;
    AiConfig aicfg;
    std::string db_path;
    std::string schema_path;
    bool json_out = false;
    bool verbose = false;
};

// ---- main.cpp 提供的共用工具 ----
// id / 路径 / 名字 / 别名 → project.id；0 = 未找到
int64_t resolve_ref(Db& db, const std::string& ref);
// 逗号分隔的标签串写入 project_tag（自动建 tag）
bool set_tags(Db& db, int64_t pid, const std::string& csv, const std::string& source);
bool add_keywords(Db& db, int64_t pid, const std::vector<std::string>& terms,
                  const std::string& source, double weight = 1.0);
// 收集喂给模型的原始材料（只读磁盘 + 库，不写）
std::string build_material(Db& db, int64_t pid, size_t budget = 7000);

// ---- 子命令 ----
int cmd_ai(Ctx& c, const Args& a);    // cmd_ai.cpp
int cmd_vol(int argc, char** argv);   // vol_build/vol_store/vol_cmd.cpp
// 极简入口 p/r：只改写 argv，不改业务（short_cmd.cpp）
bool short_rewrite(int argc, char** argv, std::vector<std::string>& out);

// ---- 输出 ----
void out_json(const Json& j);
void die(const std::string& msg, int code = 1);

} // namespace projdb
