// prodb/db.hpp —— SQLite RAII 封装 + 业务级 FTS 维护（实现由 db.cpp 提供）
#pragma once
#include <string>
#include <vector>
#include <utility>
#include <cstdint>
#include "sqlite3.h"   // 编译时 -Ivendor

namespace prodb {

struct Cell {
    enum K { Null, Text, Int, Real, Blob } kind = Null;
    std::string s;
    int64_t     i = 0;
    double      d = 0.0;
    bool is_null() const { return kind == Null; }
    std::string text() const;          // Null->"" ; Int/Real 转字符串 ; Blob->"<blob>"
    int64_t     as_int() const;
};

struct QueryResult {
    bool ok = true;
    std::string error;
    std::vector<std::string> cols;
    std::vector<std::vector<Cell>> rows;
    size_t size() const { return rows.size(); }
    // 便捷取值：越界或空 -> 默认
    std::string get(size_t r, const std::string& col, std::string def = "") const;
    int64_t     get_int(size_t r, const std::string& col, int64_t def = 0) const;
};

class Db {
public:
    Db();
    ~Db();
    Db(const Db&) = delete;
    Db& operator=(const Db&) = delete;

    bool open(const std::string& path, std::string* err = nullptr);
    void close();
    bool is_open() const { return sqlite_ != nullptr; }

    bool exec(const std::string& sql, std::string* err = nullptr);   // 多语句，如 schema
    bool apply_schema(const std::string& schema_sql);
    bool apply_schema_file(const std::string& path);

    bool run(const std::string& sql, std::string* err = nullptr);
    bool run_params(const std::string& sql, const std::vector<std::string>& vals, std::string* err = nullptr);

    QueryResult query(const std::string& sql);
    QueryResult query_params(const std::string& sql, const std::vector<std::string>& vals);

    int64_t last_insert_id() const;
    int     changes_count() const;

    sqlite3* raw() { return sqlite_; }
    std::string last_error() const;

    // ---- 事务（不可嵌套） ----
    bool begin(std::string* err = nullptr);
    bool commit(std::string* err = nullptr);
    bool rollback();
    class Txn {
    public:
        explicit Txn(Db& db) : db_(db), active_(db.begin()) {}
        ~Txn() { if (active_) db_.rollback(); }
        bool ok() const { return active_; }
        bool commit() { if (!active_) return false; active_ = false; return db_.commit(); }
    private:
        Db& db_;
        bool active_;
    };

    // ---- 业务：FTS 索引维护 ----
    // 按 project.id 重建该行（读 project/alias/tag/keyword 表，bigram 后写入 project_fts）
    // 所有写 project 的路径都必须在同一事务里调用它
    bool reindex_fts(int64_t project_id, std::string* err = nullptr);
    bool reindex_all(std::string* err = nullptr);

    struct DoctorReport {
        int64_t project_rows = 0;
        int64_t fts_rows = 0;
        int64_t missing_fts = 0;             // project 有、fts 无
        int64_t orphan_fts = 0;              // fts 有、project 无
        std::vector<int64_t> missing_ids;
        std::vector<int64_t> orphan_ids;
        int64_t broken_relations = 0;        // 指向不存在项目的 relation
        int64_t projects_without_purpose = 0;
        int64_t projects_without_keyword = 0;
    };
    DoctorReport doctor();

    // UPSERT 项目（按 path 唯一），返回 id；changed 传出是否新建
    int64_t upsert_project_by_path(const std::vector<std::pair<std::string, std::string>>& col_vals,
                                   bool* created, std::string* err = nullptr);

private:
    sqlite3* sqlite_ = nullptr;
    std::string path_;
    std::string err_;
    bool bind_all(sqlite3_stmt* st, const std::vector<std::string>& vals, std::string* err);
};

} // namespace prodb
