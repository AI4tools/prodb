// prodb/db.cpp
#include "db.hpp"
#include "common.hpp"
#include "textproc.hpp"
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <set>

namespace prodb {

// ----------------------------- Cell -----------------------------
std::string Cell::text() const {
    switch (kind) {
        case Null:  return "";
        case Text:  return s;
        case Int:   return std::to_string(i);
        case Real: { char b[40]; std::snprintf(b, sizeof b, "%.10g", d); return b; }
        case Blob:  return "<blob>";
    }
    return "";
}

int64_t Cell::as_int() const {
    switch (kind) {
        case Int:   return i;
        case Real:  return (int64_t)d;
        case Text:  return std::strtoll(s.c_str(), nullptr, 10);
        default:    return 0;
    }
}

// --------------------------- QueryResult ---------------------------
const Cell* find_row_col(const QueryResult& qr, size_t r, const std::string& col) {
    if (r >= qr.rows.size()) return nullptr;
    for (size_t i = 0; i < qr.cols.size(); ++i)
        if (qr.cols[i] == col && i < qr.rows[r].size()) return &qr.rows[r][i];
    return nullptr;
}

std::string QueryResult::get(size_t r, const std::string& col, std::string def) const {
    auto* c = find_row_col(*this, r, col);
    return c ? c->text() : def;
}

int64_t QueryResult::get_int(size_t r, const std::string& col, int64_t def) const {
    auto* c = find_row_col(*this, r, col);
    return c && !c->is_null() ? c->as_int() : def;
}

// ------------------------------ Db ------------------------------
Db::Db() = default;

Db::~Db() { close(); }

void Db::close() {
    if (sqlite_) { sqlite3_close(sqlite_); sqlite_ = nullptr; }
}

std::string Db::last_error() const {
    if (!err_.empty()) return err_;
    return sqlite_ ? sqlite3_errmsg(sqlite_) : "db closed";
}

bool Db::open(const std::string& path, std::string* err) {
    close();
    path_ = path;
    int rc = sqlite3_open_v2(path.c_str(), &sqlite_,
                             SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                             nullptr);
    if (rc != SQLITE_OK) {
        if (err) *err = std::string("open failed: ") + (sqlite_ ? sqlite3_errmsg(sqlite_) : "?");
        if (sqlite_) { sqlite3_close(sqlite_); sqlite_ = nullptr; }
        return false;
    }
    sqlite3_busy_timeout(sqlite_, 5000);
    exec("PRAGMA journal_mode=WAL;");
    exec("PRAGMA synchronous=NORMAL;");
    exec("PRAGMA foreign_keys=ON;");
    return true;
}

bool Db::exec(const std::string& sql, std::string* err) {
    if (!sqlite_) { if (err) *err = "db not open"; return false; }
    char* e = nullptr;
    int rc = sqlite3_exec(sqlite_, sql.c_str(), nullptr, nullptr, &e);
    if (rc != SQLITE_OK) {
        err_ = e ? e : "exec failed";
        if (err) *err = err_;
        if (e) sqlite3_free(e);
        return false;
    }
    if (e) sqlite3_free(e);
    return true;
}

bool Db::apply_schema(const std::string& schema_sql) {
    std::string e;
    return exec(schema_sql, &e);
}

bool Db::apply_schema_file(const std::string& path) {
    auto s = read_file(path, 4u << 20);
    if (!s) { log_err("schema not found: %s", path.c_str()); return false; }
    std::string e;
    if (!apply_schema(*s)) { log_err("apply schema: %s", e.c_str()); return false; }
    return true;
}

bool Db::bind_all(sqlite3_stmt* st, const std::vector<std::string>& vals, std::string* err) {
    for (size_t i = 0; i < vals.size(); ++i) {
        int rc = sqlite3_bind_text(st, (int)i + 1, vals[i].c_str(), (int)vals[i].size(),
                                   SQLITE_TRANSIENT);
        if (rc != SQLITE_OK) {
            err_ = sqlite3_errmsg(sqlite_);
            if (err) *err = err_;
            return false;
        }
    }
    return true;
}

bool Db::run(const std::string& sql, std::string* err) {
    return run_params(sql, {}, err);
}

bool Db::run_params(const std::string& sql, const std::vector<std::string>& vals, std::string* err) {
    if (!sqlite_) { if (err) *err = "db not open"; return false; }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(sqlite_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        err_ = sqlite3_errmsg(sqlite_);
        if (err) *err = err_;
        return false;
    }
    bool ok = bind_all(st, vals, err);
    if (ok) {
        int rc = sqlite3_step(st);
        ok = (rc == SQLITE_DONE || rc == SQLITE_ROW);
        if (!ok) { err_ = sqlite3_errmsg(sqlite_); if (err) *err = err_; }
    }
    sqlite3_finalize(st);
    return ok;
}

QueryResult Db::query(const std::string& sql) {
    return query_params(sql, {});
}

QueryResult Db::query_params(const std::string& sql, const std::vector<std::string>& vals) {
    QueryResult qr;
    if (!sqlite_) { qr.ok = false; qr.error = "db not open"; return qr; }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(sqlite_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        qr.ok = false; qr.error = sqlite3_errmsg(sqlite_);
        return qr;
    }
    std::string be;
    if (!bind_all(st, vals, &be)) {
        qr.ok = false; qr.error = be;
        sqlite3_finalize(st);
        return qr;
    }
    int nc = sqlite3_column_count(st);
    for (int i = 0; i < nc; ++i)
        qr.cols.push_back(sqlite3_column_name(st, i) ? sqlite3_column_name(st, i) : "");

    int rc;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        std::vector<Cell> row;
        row.reserve(nc);
        for (int i = 0; i < nc; ++i) {
            Cell c;
            int t = sqlite3_column_type(st, i);
            switch (t) {
                case SQLITE_NULL: c.kind = Cell::Null; break;
                case SQLITE_INTEGER: c.kind = Cell::Int; c.i = sqlite3_column_int64(st, i); break;
                case SQLITE_FLOAT: c.kind = Cell::Real; c.d = sqlite3_column_double(st, i); break;
                case SQLITE_BLOB: c.kind = Cell::Blob; break;
                default: {
                    c.kind = Cell::Text;
                    const unsigned char* p = sqlite3_column_text(st, i);
                    int n = sqlite3_column_bytes(st, i);
                    if (p) c.s.assign((const char*)p, (size_t)n);
                    break;
                }
            }
            row.push_back(std::move(c));
        }
        qr.rows.push_back(std::move(row));
    }
    if (rc != SQLITE_DONE) { qr.ok = false; qr.error = sqlite3_errmsg(sqlite_); }
    sqlite3_finalize(st);
    return qr;
}

int64_t Db::last_insert_id() const {
    return sqlite_ ? sqlite3_last_insert_rowid(sqlite_) : 0;
}

int Db::changes_count() const {
    return sqlite_ ? sqlite3_changes(sqlite_) : 0;
}

bool Db::begin(std::string* err)    { return exec("BEGIN IMMEDIATE;", err); }
bool Db::commit(std::string* err)   { return exec("COMMIT;", err); }
bool Db::rollback()                 { return exec("ROLLBACK;"); }

// --------------------------- FTS 维护 ---------------------------
bool Db::reindex_fts(int64_t pid, std::string* err) {
    auto q = query_params(
        "SELECT name, purpose, how_to_run, key_logic, gotchas, path, "
        "design_intent, architecture, product_logic FROM project WHERE id=?",
        {std::to_string(pid)});
    if (!q.ok) { if (err) *err = q.error; return false; }
    if (q.rows.empty()) {
        run_params("DELETE FROM project_fts WHERE rowid=?", {std::to_string(pid)});
        return true;
    }
    std::string name    = q.get(0, "name");
    std::string purpose = q.get(0, "purpose");
    std::string howrun  = q.get(0, "how_to_run");
    std::string logic   = q.get(0, "key_logic");
    std::string gotchas = q.get(0, "gotchas");
    std::string path    = q.get(0, "path");
    std::string design  = q.get(0, "design_intent");
    std::string arch    = q.get(0, "architecture");
    std::string plogic  = q.get(0, "product_logic");

    auto aliases = query_params(
        "SELECT group_concat(alias, ' ') AS a FROM project_alias WHERE project_id=?",
        {std::to_string(pid)});
    auto tags = query_params(
        "SELECT group_concat(t.name, ' ') AS a FROM project_tag pt JOIN tag t ON t.id=pt.tag_id "
        "WHERE pt.project_id=?", {std::to_string(pid)});
    auto kws = query_params(
        "SELECT group_concat(term, ' ') AS a FROM keyword WHERE project_id=?",
        {std::to_string(pid)});
    // 模块级摘要：让「战斗系统」「寻路」这类子系统词也能命中项目
    auto mods = query_params(
        "SELECT group_concat(rel_path || ' ' || coalesce(summary,'') || ' ' || coalesce(design_note,''), ' ') AS a "
        "FROM module WHERE project_id=?", {std::to_string(pid)});

    std::string a = aliases.ok && aliases.size() ? aliases.get(0, "a") : "";
    std::string t = tags.ok    && tags.size()    ? tags.get(0, "a")    : "";
    std::string k = kws.ok     && kws.size()     ? kws.get(0, "a")     : "";
    std::string m = mods.ok    && mods.size()    ? mods.get(0, "a")    : "";

    std::string e1, e2;
    run_params("DELETE FROM project_fts WHERE rowid=?", {std::to_string(pid)}, &e1);
    bool ok = run_params(
        "INSERT INTO project_fts(rowid, name, purpose, tags, keywords, modules, design, arch, plogic, "
        "how_run, key_logic, gotchas, aliases) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {std::to_string(pid),
         bigram_index(name + " " + path_basename(path)),
         bigram_index(purpose),
         bigram_index(t),
         bigram_index(k),
         bigram_index(m),
         bigram_index(design),
         bigram_index(arch),
         bigram_index(plogic),
         bigram_index(howrun),
         bigram_index(logic),
         bigram_index(gotchas),
         bigram_index(a)},
        &e2);
    if (!ok && err) *err = e2;
    return ok;
}

bool Db::reindex_all(std::string* err) {
    auto q = query("SELECT id FROM project");
    if (!q.ok) { if (err) *err = q.error; return false; }
    int64_t n = 0;
    for (auto& r : q.rows) {
        if (!reindex_fts(r[0].as_int(), err)) return false;
        ++n;
    }
    log_info("reindex_fts: %lld rows", (long long)n);
    return true;
}

// --------------------------- doctor ---------------------------
Db::DoctorReport Db::doctor() {
    DoctorReport r;
    auto a = query("SELECT count(*) c FROM project");
    auto b = query("SELECT count(*) c FROM project_fts");
    r.project_rows = a.size() ? a.get_int(0, "c") : 0;
    r.fts_rows     = b.size() ? b.get_int(0, "c") : 0;

    auto miss = query("SELECT id FROM project WHERE id NOT IN (SELECT rowid FROM project_fts)");
    for (auto& row : miss.rows) { r.missing_ids.push_back(row[0].as_int()); }
    r.missing_fts = (int64_t)r.missing_ids.size();

    auto orph = query("SELECT rowid FROM project_fts WHERE rowid NOT IN (SELECT id FROM project)");
    for (auto& row : orph.rows) { r.orphan_ids.push_back(row[0].as_int()); }
    r.orphan_fts = (int64_t)r.orphan_ids.size();

    auto rel = query("SELECT count(*) c FROM project_relation WHERE src_id NOT IN (SELECT id FROM project) "
                     "OR dst_id NOT IN (SELECT id FROM project)");
    r.broken_relations = rel.size() ? rel.get_int(0, "c") : 0;

    auto np = query("SELECT count(*) c FROM project WHERE purpose IS NULL OR trim(purpose)=''");
    r.projects_without_purpose = np.size() ? np.get_int(0, "c") : 0;

    auto nk = query("SELECT count(*) c FROM project WHERE id NOT IN (SELECT project_id FROM keyword)");
    r.projects_without_keyword = nk.size() ? nk.get_int(0, "c") : 0;
    return r;
}

// --------------------------- upsert ---------------------------
static bool valid_col(const std::string& c) {
    static const std::set<std::string> allow = {
        "path","name","kind","purpose","status","maturity","lang","loc","file_count","size_mb",
        "git_remote","git_branch","git_head","has_git","is_backup_of","how_to_run","key_logic",
        "gotchas","top_dirs","build_files","entry_candidates","origin","confidence","verified","last_scan","last_touch",
        "design_intent","architecture","product_logic","summary",
        "design_intent","architecture","product_logic"
    };
    return allow.count(c) > 0;
}

int64_t Db::upsert_project_by_path(const std::vector<std::pair<std::string, std::string>>& kv,
                                   bool* created, std::string* err) {
    if (created) *created = false;
    std::string path;
    for (auto& [k, v] : kv) if (k == "path") path = v;
    if (path.empty()) { if (err) *err = "path required"; return 0; }

    auto ex = query_params("SELECT id FROM project WHERE path=?", {path});
    if (!ex.ok) { if (err) *err = ex.error; return 0; }
    bool exists = !ex.rows.empty();
    int64_t id = exists ? ex.rows[0][0].as_int() : 0;

    std::vector<std::string> cols, marks, vals, sets;
    for (auto& [k, v] : kv) {
        if (!valid_col(k)) continue;
        cols.push_back(k); marks.push_back("?"); vals.push_back(v);
        if (k != "path") sets.push_back(k + "=?");
    }
    if (cols.empty()) { if (err) *err = "no valid columns"; return 0; }

    if (!exists) {
        std::string sql = "INSERT INTO project(" + join(cols, ",") + ") VALUES(" + join(marks, ",") + ")";
        if (!run_params(sql, vals, err)) return 0;
        id = last_insert_id();
    } else {
        std::vector<std::string> v2;
        for (auto& [k, v] : kv) { if (valid_col(k) && k != "path") v2.push_back(v); }
        std::string sql = "UPDATE project SET " + join(sets, ",") +
                          ", updated_at=strftime('%Y-%m-%dT%H:%M:%S','now','localtime') WHERE id=?";
        v2.push_back(std::to_string(id));
        if (!run_params(sql, v2, err)) return 0;
    }
    if (created) *created = !exists;
    return id;
}

} // namespace prodb
