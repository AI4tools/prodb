// hub.hpp —— resource-hub 的 C++ 实现：文件资源库（第二套库）
// 与 prodb 共用 Db/Json/common 基础设施；独立 db，独立 schema，独立 CLI 子树。
#pragma once
#include "db.hpp"
#include "json.hpp"
#include <string>
#include <vector>
#include <map>
#include <set>
#include <cstdint>

namespace prodb {

// 由 main.cpp 提供（app.hpp）
void out_json(const Json& j);

// 参数化查询的值直通（Db::bind_all 直接绑定，不转义；与拼 SQL 用的 sql_escape 区分）
inline std::string hq(const std::string& s) { return s; }

// hub 参数：支持长选项(--k v)、短选项(-n v)、开关(--json)、位置参数
struct HubArgs {
    std::string cmd;
    std::vector<std::string> pos;
    std::map<std::string, std::string> opt;
    std::set<std::string> flag;
    bool json = false;
    std::string db;

    bool has(const std::string& k) const { return opt.count(k) || flag.count(k); }
    std::string get(const std::string& k, const std::string& d = "") const {
        auto it = opt.find(k); return it == opt.end() ? d : it->second;
    }
    int64_t get_int(const std::string& k, int64_t d = 0) const {
        auto it = opt.find(k);
        if (it == opt.end()) return d;
        try { return std::stoll(it->second); } catch (...) { return d; }
    }
    double get_double(const std::string& k, double d = 0) const {
        auto it = opt.find(k);
        if (it == opt.end()) return d;
        try { return std::stod(it->second); } catch (...) { return d; }
    }
    std::string pos_at(size_t i, const std::string& d = "") const {
        return i < pos.size() ? pos[i] : d;
    }
};

// hub 上下文
struct HubCtx {
    Db db;
    std::string db_path;
    std::string exe_dir;   // 可执行文件所在目录（build/）
    std::string root_dir;  // 项目根（config/schema/data/reports 的锚点）
    Json cfg;              // config.json
    bool json = false;
    bool verbose = false;
};

inline void hub_set_root(HubCtx& c, const std::string& root) { c.root_dir = root; }

// 文件行（files 表 + 聚合标签/条目）
struct HubFile {
    int64_t id = 0, root_id = 0;
    std::string rel, abspath, name, ext, mtime;
    int64_t mtime_ns = 0, size = 0;
    std::string kind, domain, source, phash, fhash, dup_group, dup_scope;
    int dup_keep = 0, present = 1;
    std::string first_seen, last_seen, note, origin = "scan";
    double confidence = 0;
    int verified = 0;
    std::vector<std::string> tags;
    std::vector<std::string> entries;   // archive_entries.name
};

// ---- 入口 ----
// 由 main.cpp 在检测到 argv[1]=="res" 时调用；argc/argv 为完整命令行（UTF-8，已重建）
int cmd_hub(int argc, char** argv);

// ---- 输出辅助（hub_cmd.cpp 提供给 core 复用）----
void hub_out(const Json& j);                       // stdout 打印 JSON（仅 json 模式）
void hub_err(const std::string& msg);              // stderr 打印 {"ok":false,...}
std::string hub_fmt_size(double n);                // 体积格式化
std::string hub_now_iso();                         // 秒级 ISO 时间
std::string hub_dwidth_pad(const std::string& s, int w, bool right = false);
void hub_table(const std::vector<std::string>& headers,
               const std::vector<std::vector<std::string>>& rows,
               const std::vector<bool>& right = {});

// ---- 核心层（hub_core.cpp）----
Json hub_load_cfg(const std::string& exe_dir);
std::string hub_resolve_db(const HubCtx& c, const std::string& override);
bool hub_connect(HubCtx& c, const std::string& schema_path, std::string* err);
void hub_migrate(Db& db);

HubFile hub_row(const QueryResult& q, size_t r);
Json hub_file_json(HubCtx& c, const HubFile& f);
void hub_qfmt(HubCtx& c, const std::vector<HubFile>& rows);
Json hub_get_card(HubCtx& c, const HubFile& f, int max_entries);
bool hub_resolve_ref(Db& db, const std::string& ref, HubFile* out);

void hub_reindex_fts(Db& db);
int  hub_detect_dups(Db& db);
void hub_index_zip_entries(Db& db, int64_t file_id, const std::string& abspath);
std::string partial_hash_impl(const std::string& path, int64_t size);
std::string package_of_impl(const std::string& rel, const std::string& source);
void hub_classify(const std::string& rel, const std::string& name, int64_t size,
                  const std::string& abspath, std::string& kind, std::string& domain, std::string& source);

// 命令实现
int hub_init(HubCtx& c, const HubArgs& a);
int hub_root(HubCtx& c, const HubArgs& a);
int hub_scan(HubCtx& c, const HubArgs& a);
int hub_stat(HubCtx& c, const HubArgs& a);
int hub_ls(HubCtx& c, const HubArgs& a);
int hub_find(HubCtx& c, const HubArgs& a);
int hub_get(HubCtx& c, const HubArgs& a);
int hub_show(HubCtx& c, const HubArgs& a);
int hub_dup(HubCtx& c, const HubArgs& a);
int hub_pairs(HubCtx& c, const HubArgs& a);
int hub_bundles(HubCtx& c, const HubArgs& a);
int hub_items(HubCtx& c, const HubArgs& a);
int hub_tag(HubCtx& c, const HubArgs& a);
int hub_note(HubCtx& c, const HubArgs& a);
int hub_set(HubCtx& c, const HubArgs& a);
int hub_stash(HubCtx& c, const HubArgs& a);
int hub_report(HubCtx& c, const HubArgs& a);

} // namespace prodb
