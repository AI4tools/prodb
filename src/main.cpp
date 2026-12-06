// prodb/main.cpp —— CLI 主体：增删改查 + 扫描 + 诊断
#include "app.hpp"
#include "common.hpp"
#include "json.hpp"
#include "scanner.hpp"
#include "textproc.hpp"
#include "hub.hpp"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <functional>
#include <map>
#include <set>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace prodb {

// proj_refresh.cpp 单独编译成一个 TU（build.sh / Makefile 的 SRC 里已加入 src/proj_refresh.cpp），
// 这里只保留声明，不要再 #include 实现文件（否则重复定义）。
int cmd_refresh(Ctx& c, const Args& a);
// mcp_vol.cpp：stdio JSON-RPC 服务（prodb mcp）
int cmd_mcp(Ctx& c, const Args& a);

// ───────────────────────── 输出 ─────────────────────────
void out_json(const Json& j) {
    std::printf("%s\n", j.dump(-1).c_str());
}

void die(const std::string& msg, int code) {
    Json j = Json::object();
    j["ok"] = false;
    j["error"] = msg;
    std::fprintf(stderr, "%s\n", j.dump(-1).c_str());
    std::exit(code);
}

static void ok_out(bool json_out, std::function<void(Json&)> fill, std::function<void()> human) {
    if (json_out) {
        Json j = Json::object();
        j["ok"] = true;
        fill(j);
        out_json(j);
    } else {
        human();
    }
}

// ───────────────────────── 引用解析 ─────────────────────────
int64_t resolve_ref(Db& db, const std::string& ref) {
    if (ref.empty()) return 0;
    bool all_digit = true;
    for (char ch : ref) if (!std::isdigit((unsigned char)ch)) { all_digit = false; break; }
    if (all_digit) {
        auto q = db.query_params("SELECT id FROM project WHERE id=?", {ref});
        if (q.size()) return q.rows[0][0].as_int();
        return 0;
    }
    if (ref.find('/') != std::string::npos || ref.find('\\') != std::string::npos) {
        auto q = db.query_params("SELECT id FROM project WHERE path=?", {norm_path(ref)});
        if (q.size()) return q.rows[0][0].as_int();
    }
    auto q1 = db.query_params("SELECT id FROM project WHERE lower(name)=lower(?)", {ref});
    if (q1.size()) return q1.rows[0][0].as_int();

    auto q2 = db.query_params("SELECT project_id FROM project_alias WHERE lower(alias)=lower(?)", {ref});
    if (q2.size()) return q2.rows[0][0].as_int();

    auto q3 = db.query_params("SELECT id FROM project WHERE path LIKE ? ESCAPE '\\'",
                              {"%/" + sql_like_escape(ref)});
    if (q3.size()) return q3.rows[0][0].as_int();

    auto q4 = db.query_params("SELECT id FROM project WHERE name LIKE ? ESCAPE '\\'",
                              {"%" + sql_like_escape(ref) + "%"});
    if (q4.size() == 1) return q4.rows[0][0].as_int();
    return 0;
}

// ───────────────────────── 标签 / 关键词 ─────────────────────────
bool set_tags(Db& db, int64_t pid, const std::string& csv, const std::string& source) {
    for (auto& t : split(csv, ',')) {
        std::string name = trim(t);
        if (name.empty()) continue;
        std::string e;
        db.run_params("INSERT OR IGNORE INTO tag(name) VALUES(?)", {name}, &e);
        auto q = db.query_params("SELECT id FROM tag WHERE name=?", {name});
        if (!q.size()) continue;
        db.run_params("INSERT OR IGNORE INTO project_tag(project_id,tag_id,source) VALUES(?,?,?)",
                      {std::to_string(pid), std::to_string(q.rows[0][0].as_int()), source});
    }
    return true;
}

bool add_keywords(Db& db, int64_t pid, const std::vector<std::string>& terms,
                  const std::string& source, double weight) {
    for (auto& raw : terms) {
        std::string t = trim(raw);
        if (t.empty()) continue;
        db.run_params("INSERT INTO keyword(project_id,term,weight,source) VALUES(?,?,?,?) "
                      "ON CONFLICT(project_id,term) DO UPDATE SET weight=excluded.weight, source=excluded.source",
                      {std::to_string(pid), t, std::to_string(weight), source});
    }
    return true;
}

// ───────────────────────── 扫描 → kv ─────────────────────────
static void fill_kv_from_scan(std::vector<std::pair<std::string, std::string>>& kv,
                              const ScanResult& r, const std::string& kind_override = "") {
    kv.push_back({"kind", kind_override.empty() ? detect_kind(r) : kind_override});
    kv.push_back({"lang", r.lang});
    kv.push_back({"loc", std::to_string(r.loc)});
    kv.push_back({"file_count", std::to_string(r.file_count)});
    { char b[32]; std::snprintf(b, sizeof b, "%.2f", r.size_mb); kv.push_back({"size_mb", b}); }
    kv.push_back({"git_remote", r.git_remote});
    kv.push_back({"git_branch", r.git_branch});
    kv.push_back({"git_head", r.git_head});
    kv.push_back({"has_git", r.has_git ? "1" : "0"});
    kv.push_back({"last_touch", r.last_touch});
    kv.push_back({"last_scan", now_iso()});
    kv.push_back({"top_dirs", r.top_dirs});
    kv.push_back({"build_files", join(r.build_files, ",")});
    kv.push_back({"entry_candidates", join(r.entry_candidates, ",")});
}

static const std::set<std::string>& manual_cols() {
    static const std::set<std::string> s = {
        "path","name","kind","purpose","status","maturity","how_to_run","key_logic","gotchas",
        "origin","confidence","verified","alias","tag","keywords","is_backup_of"
    };
    return s;
}

// ───────────────────────── init ─────────────────────────
static int cmd_init(Ctx& c, const Args& a) {
    (void)a;
    if (!c.json_out) std::printf("db: %s\n", c.db_path.c_str());
    auto q = c.db.query("SELECT name FROM sqlite_master WHERE type='table' AND name NOT LIKE 'sqlite_%' "
                        "AND name NOT LIKE 'project_fts_%' ORDER BY name");
    ok_out(c.json_out,
           [&](Json& j) {
               Json arr = Json::array();
               for (auto& r : q.rows) arr.push(r[0].text());
               j["tables"] = arr;
               j["path"] = c.db_path;
           },
           [&]() { std::printf("tables(%zu): ", q.size()); for (auto& r : q.rows) std::printf("%s ", r[0].text().c_str()); std::printf("\n"); });
    return 0;
}

// ───────────────────────── add ─────────────────────────
static int cmd_add(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb add <path> [--purpose ..] [--tag a,b] [--no-scan]");
    std::string p = norm_path(a.pos[0]);
    if (!is_dir(p)) die("not a directory: " + p);

    std::vector<std::pair<std::string, std::string>> kv;
    kv.push_back({"path", p});
    kv.push_back({"name", a.get("name", path_basename(p))});

    bool do_scan = !a.has("no-scan");
    ScanResult sr;
    if (do_scan) {
        ScanOpts o;
        if (a.has("max-files")) o.max_files = std::atoll(a.get("max-files", "200000").c_str());
        sr = scan_project(p, o);
        fill_kv_from_scan(kv, sr);
    }
    for (auto& [k, v] : a.opt) {
        if (manual_cols().count(k) && k != "tag" && k != "alias" && k != "keywords" && k != "is_backup_of")
            kv.push_back({k, v});
    }
    if (a.has("is-backup-of")) kv.push_back({"is_backup_of", a.get("is-backup-of")});
    if (!a.has("origin")) kv.push_back({"origin", do_scan ? "scan" : "human"});

    Db::Txn txn(c.db);
    if (!txn.ok()) die("begin failed");
    bool created = false; std::string err;
    int64_t id = c.db.upsert_project_by_path(kv, &created, &err);
    if (!id) die("upsert failed: " + err);
    if (a.has("tag")) set_tags(c.db, id, a.get("tag"), "human");
    if (a.has("alias")) {
        for (auto& al : split(a.get("alias"), ',')) {
            std::string s = trim(al);
            if (!s.empty())
                c.db.run_params("INSERT OR IGNORE INTO project_alias(project_id,alias,source) VALUES(?,?,?)",
                                {std::to_string(id), s, "human"});
        }
    }
    if (a.has("keywords")) {
        std::vector<std::string> ts;
        for (auto& al : split(a.get("keywords"), ',')) { std::string s = trim(al); if (!s.empty()) ts.push_back(s); }
        add_keywords(c.db, id, ts, "human");
    }
    c.db.reindex_fts(id);
    if (!txn.commit()) die("commit failed");

    ok_out(c.json_out,
           [&](Json& j) { j["id"] = id; j["created"] = created; j["path"] = p; j["name"] = a.get("name", path_basename(p)); },
           [&]() { std::printf("%s id=%lld %s\n", created ? "created" : "updated", (long long)id, p.c_str());
                   if (sr.file_count) std::printf("  files=%lld loc=%lld lang=%s kind=%s\n",
                                                  (long long)sr.file_count, (long long)sr.loc,
                                                  sr.lang.c_str(), detect_kind(sr).c_str()); });
    return 0;
}

// ───────────────────────── get ─────────────────────────
static Json project_json(Db& db, int64_t id, bool detail) {
    auto q = db.query_params(
        "SELECT * FROM project WHERE id=?", {std::to_string(id)});
    Json j = Json::object();
    if (!q.size()) { j["ok"] = false; j["error"] = "not found"; return j; }
    const auto& row = q.rows[0];
    for (size_t i = 0; i < q.cols.size() && i < row.size(); ++i) {
        if (row[i].is_null()) continue;
        std::string k = q.cols[i];
        if (k == "id" || k == "loc" || k == "file_count" || k == "has_git" || k == "verified" || k == "is_backup_of")
            j[k] = row[i].as_int();
        else if (k == "size_mb" || k == "confidence")
            j[k] = (double)std::atof(row[i].text().c_str());
        else
            j[k] = row[i].text();
    }
    auto tags = db.query_params(
        "SELECT t.name FROM project_tag pt JOIN tag t ON t.id=pt.tag_id WHERE pt.project_id=? ORDER BY t.name",
        {std::to_string(id)});
    Json ta = Json::array();
    for (auto& r : tags.rows) ta.push(r[0].text());
    j["tags"] = ta;

    auto aliases = db.query_params("SELECT alias FROM project_alias WHERE project_id=? ORDER BY alias",
                                   {std::to_string(id)});
    Json aa = Json::array();
    for (auto& r : aliases.rows) aa.push(r[0].text());
    j["aliases"] = aa;

    if (detail) {
        auto kws = db.query_params("SELECT term,weight FROM keyword WHERE project_id=? ORDER BY weight DESC, term",
                                   {std::to_string(id)});
        Json ka = Json::array();
        for (auto& r : kws.rows) ka.push(r[0].text());
        j["keywords"] = ka;

        auto ent = db.query_params("SELECT kind,label,command,target,evidence,source FROM entry_point "
                                   "WHERE project_id=? ORDER BY kind,id", {std::to_string(id)});
        Json ea = Json::array();
        for (auto& r : ent.rows) {
            Json e = Json::object();
            e["kind"] = r[0].text(); e["label"] = r[1].text();
            e["command"] = r[2].text(); e["target"] = r[3].text();
            e["evidence"] = r[4].text(); e["source"] = r[5].text();
            ea.push(e);
        }
        j["entries"] = ea;

        auto mod = db.query_params(
            "SELECT rel_path, role, summary, coalesce(design_note,'') AS dn, loc "
            "FROM module WHERE project_id=? ORDER BY loc DESC", {std::to_string(id)});
        Json ma = Json::array();
        for (auto& r : mod.rows) {
            Json e = Json::object();
            e["rel_path"] = r[0].text(); e["role"] = r[1].text();
            e["summary"] = r[2].text(); e["design_note"] = r[3].text();
            e["loc"] = r[4].as_int();
            ma.push(e);
        }
        j["modules"] = ma;

        auto rel = db.query_params(
            "SELECT r.kind, p.name FROM project_relation r JOIN project p ON p.id=r.dst_id WHERE r.src_id=?"
            " UNION ALL SELECT r.kind, p.name FROM project_relation r JOIN project p ON p.id=r.src_id WHERE r.dst_id=?",
            {std::to_string(id), std::to_string(id)});
        Json ra = Json::array();
        for (auto& r : rel.rows) { Json e = Json::object(); e["kind"] = r[0].text(); e["project"] = r[1].text(); ra.push(e); }
        j["relations"] = ra;
    }
    return j;
}

static int cmd_get(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb get <id|name|path> [--json]");
    int64_t id = resolve_ref(c.db, a.pos[0]);
    if (!id) die("project not found: " + a.pos[0]);
    Json j = project_json(c.db, id, true);
    if (c.json_out) { out_json(j); return 0; }

    std::printf("id       %s\n", j["id"].dump(-1).c_str());
    std::printf("name     %s\n", j["name"].as_str().c_str());
    std::printf("path     %s\n", j["path"].as_str().c_str());
    std::printf("kind     %s   status %s\n", j["kind"].as_str().c_str(), j["status"].as_str().c_str());
    std::printf("purpose  %s\n", j["purpose"].as_str().c_str());
    std::printf("lang     %-12s loc=%lld files=%lld size=%.1fMB\n", j["lang"].as_str().c_str(),
                (long long)j["loc"].as_int(), (long long)j["file_count"].as_int(), j["size_mb"].as_double());
    if (j.has("git_remote") && !j["git_remote"].as_str().empty())
        std::printf("git      %s [%s]\n", j["git_remote"].as_str().c_str(), j["git_branch"].as_str().c_str());
    std::printf("tags     "); for (auto& t : j["tags"].elems()) std::printf("%s ", t.as_str().c_str()); std::printf("\n");
    if (j.has("aliases") && j["aliases"].size())
        { std::printf("aliases  "); for (auto& t : j["aliases"].elems()) std::printf("%s ", t.as_str().c_str()); std::printf("\n"); }
    if (!j["how_to_run"].as_str().empty()) std::printf("how_run  %s\n", j["how_to_run"].as_str().c_str());
    if (!j["key_logic"].as_str().empty())  std::printf("logic    %s\n", j["key_logic"].as_str().c_str());
    if (!j["design_intent"].as_str().empty()) std::printf("design   %s\n", j["design_intent"].as_str().c_str());
    if (!j["architecture"].as_str().empty())  std::printf("arch     %s\n", j["architecture"].as_str().c_str());
    if (!j["product_logic"].as_str().empty()) std::printf("plogic   %s\n", j["product_logic"].as_str().c_str());
    if (!j["gotchas"].as_str().empty())    std::printf("gotchas  %s\n", j["gotchas"].as_str().c_str());
    if (j.has("modules")) for (auto& m : j["modules"].elems()) {
        std::printf("module   %-8s %-42s %lld 行\n", m["role"].as_str().c_str(),
                    m["rel_path"].as_str().c_str(), (long long)m["loc"].as_int());
        if (!m["summary"].as_str().empty()) std::printf("         %s\n", m["summary"].as_str().c_str());
        if (!m["design_note"].as_str().empty()) std::printf("         设计：%s\n", m["design_note"].as_str().c_str());
    }
    if (j.has("entries")) for (auto& e : j["entries"].elems())
        std::printf("entry    [%s] %s %s\n", e["kind"].as_str().c_str(),
                    e["command"].as_str().c_str(), e["target"].as_str().c_str());
    if (j.has("relations")) for (auto& e : j["relations"].elems())
        std::printf("relation %s %s\n", e["kind"].as_str().c_str(), e["project"].as_str().c_str());
    std::printf("origin   %s (confidence %.2f, verified %lld)\n",
                j["origin"].as_str().c_str(), j["confidence"].as_double(), (long long)j["verified"].as_int());
    return 0;
}

// ───────────────────────── ls ─────────────────────────
static int cmd_ls(Ctx& c, const Args& a) {
    std::string where = " WHERE 1=1";
    std::vector<std::string> vals;
    if (a.has("kind"))   { where += " AND kind=?";   vals.push_back(a.get("kind")); }
    if (a.has("status")) { where += " AND status=?"; vals.push_back(a.get("status")); }
    else                 { where += " AND status!='deleted'"; }
    if (a.has("tag")) {
        where += " AND id IN (SELECT pt.project_id FROM project_tag pt JOIN tag t ON t.id=pt.tag_id WHERE t.name=?)";
        vals.push_back(a.get("tag"));
    }
    if (a.has("lang")) { where += " AND lang LIKE ?"; vals.push_back("%" + a.get("lang") + "%"); }
    int limit = a.has("limit") ? std::atoi(a.get("limit").c_str()) : 200;
    std::string sql = "SELECT id,name,kind,status,lang,loc,purpose,path FROM project" + where +
                      " ORDER BY id LIMIT " + std::to_string(limit);
    auto q = c.db.query_params(sql, vals);
    if (!q.ok) die(q.error);

    if (c.json_out) {
        Json j = Json::object(); j["ok"] = true;
        Json arr = Json::array();
        for (size_t i = 0; i < q.size(); ++i) {
            Json e = Json::object();
            e["id"] = q.get_int(i, "id"); e["name"] = q.get(i, "name");
            e["kind"] = q.get(i, "kind"); e["status"] = q.get(i, "status");
            e["lang"] = q.get(i, "lang"); e["loc"] = q.get_int(i, "loc");
            e["purpose"] = q.get(i, "purpose"); e["path"] = q.get(i, "path");
            arr.push(e);
        }
        j["count"] = (int64_t)q.size(); j["projects"] = arr;
        out_json(j); return 0;
    }
    for (size_t i = 0; i < q.size(); ++i) {
        std::printf("%-4lld %-22s %-10s %-8s %-8s %8lld  %s\n",
                    (long long)q.get_int(i, "id"), q.get(i, "name").c_str(), q.get(i, "kind").c_str(),
                    q.get(i, "status").c_str(), q.get(i, "lang").c_str(), (long long)q.get_int(i, "loc"),
                    q.get(i, "purpose").c_str());
    }
    std::printf("-- %zu projects\n", q.size());
    return 0;
}

// ───────────────────────── find ─────────────────────────
static int cmd_find(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb find <query> [--limit N] [--json]");
    std::string qtext = join(a.pos, " ");
    int limit = a.has("limit") ? std::atoi(a.get("limit").c_str()) : 10;

    struct Hit { int64_t id; std::string name, path, kind, purpose; double score; std::string via; };
    std::vector<Hit> hits;
    std::set<int64_t> seen;

    // 1) FTS
    std::string mq = build_fts_query(qtext);
    if (!mq.empty()) {
        auto run_fts = [&](const std::string& expr) {
            return c.db.query_params(
                "SELECT p.id,p.name,p.path,p.kind,p.purpose,bm25(project_fts) AS s "
                "FROM project_fts JOIN project p ON p.id=project_fts.rowid "
                "WHERE project_fts MATCH ? AND p.status!='deleted' ORDER BY s LIMIT ?",
                {expr, std::to_string(limit)});
        };
        auto q = run_fts(mq);
        // 多词 AND 无果时降级为 OR：用户写「NPC对话」但只命中「对话」时不该返回空
        if (q.size() == 0 && mq.find(" AND ") != std::string::npos)
            q = run_fts(replace_all(mq, " AND ", " OR "));
        if (!q.ok && c.verbose) log_err("fts: %s", q.error.c_str());
        for (size_t i = 0; i < q.size(); ++i) {
            Hit h{q.get_int(i, "id"), q.get(i, "name"), q.get(i, "path"), q.get(i, "kind"),
                  q.get(i, "purpose"), (double)std::atof(q.get(i, "s").c_str()), "fts"};
            if (seen.insert(h.id).second) hits.push_back(h);
        }
    }
    // 2) LIKE 兜底（覆盖单字/短词与未索引字段）
    if (hits.size() < (size_t)limit) {
        std::string like = "%" + sql_like_escape(qtext) + "%";
        auto q = c.db.query_params(
            "SELECT id,name,path,kind,purpose FROM project "
            "WHERE status!='deleted' AND (name LIKE ? ESCAPE '\\' OR path LIKE ? ESCAPE '\\' "
            "OR purpose LIKE ? ESCAPE '\\' OR gotchas LIKE ? ESCAPE '\\' "
            "OR id IN (SELECT project_id FROM project_alias WHERE alias LIKE ? ESCAPE '\\') "
            "OR id IN (SELECT project_id FROM keyword WHERE term LIKE ? ESCAPE '\\')) LIMIT ?",
            {like, like, like, like, like, like, std::to_string(limit)});
        for (size_t i = 0; i < q.size() && hits.size() < (size_t)limit; ++i) {
            int64_t id = q.get_int(i, "id");
            if (seen.insert(id).second)
                hits.push_back({id, q.get(i, "name"), q.get(i, "path"), q.get(i, "kind"),
                                q.get(i, "purpose"), 0.0, "like"});
        }
    }
    if (c.json_out) {
        Json j = Json::object(); j["ok"] = true; j["query"] = qtext;
        Json arr = Json::array();
        for (auto& h : hits) {
            Json e = Json::object();
            e["id"] = h.id; e["name"] = h.name; e["path"] = h.path;
            e["kind"] = h.kind; e["purpose"] = h.purpose; e["via"] = h.via;
            arr.push(e);
        }
        j["count"] = (int64_t)hits.size(); j["hits"] = arr;
        out_json(j); return 0;
    }
    if (hits.empty()) { std::printf("no match: %s\n", qtext.c_str()); return 0; }
    for (auto& h : hits)
        std::printf("%-4lld %-20s %-8s %s\n      %s\n", (long long)h.id, h.name.c_str(), h.kind.c_str(),
                    h.purpose.c_str(), h.path.c_str());
    return 0;
}

// ───────────────────────── set ─────────────────────────
static const std::set<std::string> kSettable = {
    "name","kind","purpose","status","maturity","how_to_run","key_logic","gotchas",
    "design_intent","architecture","product_logic",
    "origin","confidence","verified","lang","loc","file_count","size_mb","is_backup_of"
};

static int cmd_set(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb set <id|name> --purpose '...' [--status active]");
    int64_t id = resolve_ref(c.db, a.pos[0]);
    if (!id) die("project not found: " + a.pos[0]);

    std::vector<std::pair<std::string, std::string>> kv;
    kv.push_back({"path", ""});   // 占位：upsert 需要 path 定位，这里改走 UPDATE
    kv.clear();
    auto cur = c.db.query_params("SELECT path FROM project WHERE id=?", {std::to_string(id)});
    if (!cur.size()) die("project vanished");
    kv.push_back({"path", cur.get(0, "path")});
    int n = 0;
    for (auto& [k, v] : a.opt) {
        std::string col = replace_all(k, "-", "_");   // --design-intent -> design_intent
        if (!kSettable.count(col)) continue;
        if (col == "name") { c.db.run_params("UPDATE project SET name=?, updated_at=strftime('%Y-%m-%dT%H:%M:%S','now','localtime') WHERE id=?",
                                           {v, std::to_string(id)}); ++n; continue; }
        kv.push_back({col, v}); ++n;
    }
    if (a.has("tag")) { set_tags(c.db, id, a.get("tag"), "human"); ++n; }
    if (a.has("alias")) {
        for (auto& al : split(a.get("alias"), ',')) {
            std::string s = trim(al);
            if (!s.empty()) c.db.run_params("INSERT OR IGNORE INTO project_alias(project_id,alias,source) VALUES(?,?,?)",
                                            {std::to_string(id), s, "human"});
        }
        ++n;
    }
    if (a.has("add-keywords")) {
        std::vector<std::string> ts;
        for (auto& al : split(a.get("add-keywords"), ',')) { std::string s = trim(al); if (!s.empty()) ts.push_back(s); }
        add_keywords(c.db, id, ts, "human"); ++n;
    }
    if (n == 0) die("nothing to set");
    std::string err;
    if (kv.size() > 1) {
        bool created = false;
        c.db.upsert_project_by_path(kv, &created, &err);
    }
    c.db.reindex_fts(id);
    ok_out(c.json_out,
           [&](Json& j) { j["id"] = id; j["fields"] = n; },
           [&]() { std::printf("updated id=%lld fields=%d\n", (long long)id, n); });
    return 0;
}

// ───────────────────────── rm ─────────────────────────
static int cmd_rm(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb rm <id|name> [--hard]");
    int64_t id = resolve_ref(c.db, a.pos[0]);
    if (!id) die("project not found: " + a.pos[0]);
    Json old = project_json(c.db, id, false);
    if (a.has("hard")) {
        Db::Txn t(c.db);
        c.db.run_params("DELETE FROM project_fts WHERE rowid=?", {std::to_string(id)});
        c.db.run_params("DELETE FROM project WHERE id=?", {std::to_string(id)});
        if (!t.commit()) die("commit failed");
        ok_out(c.json_out, [&](Json& j){ j["id"]=id; j["hard"]=true; j["name"]=old["name"].as_str(); },
               [&](){ std::printf("hard deleted id=%lld %s\n", (long long)id, old["name"].as_str().c_str()); });
    } else {
        c.db.run_params("UPDATE project SET status='deleted', updated_at=strftime('%Y-%m-%dT%H:%M:%S','now','localtime') WHERE id=?",
                        {std::to_string(id)});
        ok_out(c.json_out, [&](Json& j){ j["id"]=id; j["hard"]=false; j["name"]=old["name"].as_str(); },
               [&](){ std::printf("soft deleted id=%lld %s (--hard 真删)\n", (long long)id, old["name"].as_str().c_str()); });
    }
    return 0;
}

// ───────────────────────── tag / kw ─────────────────────────
static int cmd_tag(Ctx& c, const Args& a) {
    if (a.pos.size() < 2) die("usage: prodb tag add|rm <proj> <t1,t2>");
    std::string sub = a.pos[0];
    int64_t id = resolve_ref(c.db, a.pos[1]);
    if (!id) die("project not found: " + a.pos[1]);
    std::string csv = a.pos.size() > 2 ? a.pos[2] : a.get("tags");
    if (csv.empty()) die("no tags given");
    if (sub == "add") set_tags(c.db, id, csv, "human");
    else if (sub == "rm") {
        for (auto& t : split(csv, ',')) {
            std::string s = trim(t);
            c.db.run_params("DELETE FROM project_tag WHERE project_id=? AND tag_id IN (SELECT id FROM tag WHERE name=?)",
                            {std::to_string(id), s});
        }
    } else die("usage: prodb tag add|rm <proj> <tags>");
    c.db.reindex_fts(id);
    std::printf("tag %s ok id=%lld\n", sub.c_str(), (long long)id);
    return 0;
}

static int cmd_kw(Ctx& c, const Args& a) {
    if (a.pos.size() < 2) die("usage: prodb kw add|rm|ls <proj> [terms]");
    std::string sub = a.pos[0];
    int64_t id = resolve_ref(c.db, a.pos[1]);
    if (!id) die("project not found: " + a.pos[1]);
    if (sub == "ls") {
        auto q = c.db.query_params("SELECT term,weight,source FROM keyword WHERE project_id=? ORDER BY weight DESC,term",
                                   {std::to_string(id)});
        if (c.json_out) {
            Json j = Json::object(); j["ok"]=true; Json arr=Json::array();
            for (size_t i=0;i<q.size();++i) arr.push(q.get(i,"term"));
            j["keywords"]=arr; out_json(j); return 0;
        }
        for (size_t i=0;i<q.size();++i)
            std::printf("%-24s %.2f %s\n", q.get(i,"term").c_str(),
                        std::atof(q.get(i,"weight").c_str()), q.get(i,"source").c_str());
        return 0;
    }
    std::string csv = a.pos.size() > 2 ? a.pos[2] : a.get("terms");
    if (csv.empty()) die("no terms");
    std::vector<std::string> ts;
    for (auto& t : split(csv, ',')) { std::string s = trim(t); if (!s.empty()) ts.push_back(s); }
    if (sub == "add") { add_keywords(c.db, id, ts, "human"); c.db.reindex_fts(id); }
    else if (sub == "rm") {
        for (auto& s : ts) c.db.run_params("DELETE FROM keyword WHERE project_id=? AND term=?", {std::to_string(id), s});
        c.db.reindex_fts(id);
    } else die("usage: prodb kw add|rm|ls <proj> [terms]");
    std::printf("kw %s ok id=%lld n=%zu\n", sub.c_str(), (long long)id, ts.size());
    return 0;
}

// ───────────────────────── scan ─────────────────────────
static bool has_project_marker(const std::string& dir) {
    if (is_dir(dir + "/.git")) return true;
    // 结构判定：Unity 工程常常既没 README 也没 .git，但 Assets + ProjectSettings 就是铁证
    if (is_dir(dir + "/Assets") && is_dir(dir + "/ProjectSettings")) return true;
    for (auto& n : list_dir(dir)) {
        std::string ln = to_lower_ascii(n);
        if (ln == "agents.md" || ln == "claude.md" || ln == "cmakelists.txt" ||
            ln == "package.json" || ln == "pyproject.toml" || ln == "cargo.toml" ||
            ln == "makefile" || ln == "pack.mcmeta" || ln == "setup.py" ||
            ln == "build.gradle" || ln == "pom.xml" || ln == "go.mod")
            return true;
        if (starts_with(ln, "readme")) return true;
        if (ends_with(ln, ".sln") || ends_with(ln, ".csproj")) return true;
    }
    return false;
}

static std::vector<std::string> discover_projects(const std::string& root) {
    std::vector<std::string> out;
    // 根本身就是一个项目时（scan D:/某个项目），别再往下找子项目，直接收它
    if (has_project_marker(root)) { out.push_back(norm_path(root)); return out; }
    static const std::set<std::string> skip = {".git",".vscode",".idea","node_modules"};
    for (auto& n : list_dir(root)) {
        std::string p = root + "/" + n;
        if (!is_dir(p) || skip.count(n)) continue;
        if (has_project_marker(p)) { out.push_back(norm_path(p)); continue; }
        // 展开一层
        for (auto& s : list_dir(p)) {
            std::string sp = p + "/" + s;
            if (!is_dir(sp) || s == ".git") continue;
            if (has_project_marker(sp)) out.push_back(norm_path(sp));
        }
    }
    return out;
}

static std::string base_name_of(std::string n) {
    n = to_lower_ascii(n);
    static const char* sufs[] = {"_local_backup","_backup","-backup","_bak","-bak","_old","-old","_copy","-copy"};
    for (auto s : sufs) {
        size_t p = n.find(s);
        if (p != std::string::npos && p > 0) { n = n.substr(0, p); break; }
    }
    // 只剥掉残留的分隔符，不动名字自带的数字（jxgy2 是独立项目，不是 jxgy 的副本）
    while (!n.empty() && (n.back() == '_' || n.back() == '-')) n.pop_back();
    return n;
}

static void detect_backups(Db& db) {
    auto q = db.query("SELECT id,name,size_mb,loc FROM project WHERE status!='deleted'");
    std::map<std::string, std::vector<size_t>> groups;
    for (size_t i = 0; i < q.size(); ++i) groups[base_name_of(q.get(i, "name"))].push_back(i);
    int n = 0;
    for (auto& [base, idxs] : groups) {
        if (idxs.size() < 2) continue;
        // 本体：size_mb 最大
        size_t best = idxs[0];
        for (size_t i : idxs)
            if (std::atof(q.get(i, "size_mb").c_str()) > std::atof(q.get(best, "size_mb").c_str())) best = i;
        for (size_t i : idxs) {
            if (i == best) continue;
            db.run_params("UPDATE project SET is_backup_of=? WHERE id=?",
                          {q.get(best, "id"), q.get(i, "id")});
            db.run_params("INSERT OR IGNORE INTO project_relation(src_id,dst_id,kind,note) VALUES(?,?,'backup_of',?)",
                          {q.get(i, "id"), q.get(best, "id"), "自动检测：同名前缀，体积较小"});
            ++n;
        }
    }
    if (n) log_info("detect_backups: %d marked", n);
}

static int cmd_scan(Ctx& c, const Args& a) {
    std::string root = a.pos.empty() ? "." : a.pos[0];   // 默认扫当前目录，不写死盘符
    root = norm_path(root);
    if (!is_dir(root)) die("not a directory: " + root);

    std::vector<std::string> cands = discover_projects(root);
    // --include 手工追加
    if (a.has("include")) {
        for (auto& inc : split(a.get("include"), ';')) {
            std::string p = norm_path(trim(inc));
            if (is_dir(p)) cands.push_back(p);
        }
    }
    // 库里已有但本次没发现的，保留（避免误删）
    std::sort(cands.begin(), cands.end());
    cands.erase(std::unique(cands.begin(), cands.end()), cands.end());

    bool apply = a.has("apply");
    Json arr = Json::array();
    int added = 0, updated = 0;

    for (auto& p : cands) {
        ScanOpts o;
        std::string bn = path_basename(p);
        // 反编译产物（decompilation/Arknights 这类几十万文件的）只浅扫，否则一次扫描要几分钟
        bool in_decomp_dir = p.find("decompilation") != std::string::npos;
        if (in_decomp_dir) o.max_files = 4000;
        ScanResult sr = scan_project(p, o);
        // 只有撞到上限的大目录才判 decompiled；同目录下的小工具按内容正常分类
        std::string kind = (in_decomp_dir && sr.truncated) ? "decompiled" : detect_kind(sr);

        Json e = Json::object();
        e["path"] = p; e["name"] = bn; e["kind"] = kind;
        e["files"] = sr.file_count; e["loc"] = sr.loc;
        { char b[32]; std::snprintf(b, sizeof b, "%.1f", sr.size_mb); e["size_mb"] = b; }
        e["lang"] = sr.lang;
        e["git"] = sr.has_git; e["truncated"] = sr.truncated;
        arr.push(e);

        if (!apply) {
            std::printf("%-34s %-10s files=%-7lld loc=%-8lld %-10s %s\n",
                        bn.c_str(), kind.c_str(), (long long)sr.file_count, (long long)sr.loc,
                        sr.lang.c_str(), sr.has_git ? sr.git_remote.c_str() : "");
            continue;
        }
        std::vector<std::pair<std::string, std::string>> kv;
        kv.push_back({"path", p});
        kv.push_back({"name", bn});
        fill_kv_from_scan(kv, sr, kind);
        bool created = false; std::string err;
        Db::Txn t(c.db);
        int64_t id = c.db.upsert_project_by_path(kv, &created, &err);
        if (!id) { log_err("upsert %s: %s", bn.c_str(), err.c_str()); continue; }
        c.db.reindex_fts(id);
        t.commit();
        if (created) ++added; else ++updated;
    }

    if (apply) {
        detect_backups(c.db);
        Db::DoctorReport r = c.db.doctor();
        if (!c.json_out)
            std::printf("scan applied: root=%s candidates=%zu added=%d updated=%d | projects=%lld fts=%lld missing_fts=%lld\n",
                        root.c_str(), cands.size(), added, updated,
                        (long long)r.project_rows, (long long)r.fts_rows, (long long)r.missing_fts);
        ok_out(c.json_out, [&](Json& j){ j["added"]=added; j["updated"]=updated;
                                         j["candidates"]=(int64_t)cands.size();
                                         j["projects"]=r.project_rows; j["fts_rows"]=r.fts_rows; },
               [](){});
    } else if (c.json_out) {
        Json j = Json::object(); j["ok"] = true; j["count"] = (int64_t)arr.size(); j["projects"] = arr;
        out_json(j);
    }
    return 0;
}

// ───────────────────────── doctor ─────────────────────────
static int cmd_doctor(Ctx& c, const Args& a) {
    (void)a;
    auto r = c.db.doctor();
    // 自动修复：重建缺失 FTS
    int fixed = 0;
    for (int64_t id : r.missing_ids) if (c.db.reindex_fts(id)) ++fixed;
    for (int64_t id : r.orphan_ids) {
        c.db.run_params("DELETE FROM project_fts WHERE rowid=?", {std::to_string(id)}); ++fixed;
    }
    ok_out(c.json_out,
           [&](Json& j) {
               j["project_rows"] = r.project_rows; j["fts_rows"] = r.fts_rows;
               j["missing_fts"] = r.missing_fts; j["orphan_fts"] = r.orphan_fts;
               j["broken_relations"] = r.broken_relations;
               j["without_purpose"] = r.projects_without_purpose;
               j["without_keyword"] = r.projects_without_keyword;
               j["repaired"] = fixed;
               j["healthy"] = (r.missing_fts - fixed <= 0 && r.orphan_fts == 0);
           },
           [&]() {
               std::printf("project rows   %lld\nfts rows       %lld\nmissing fts    %lld (repaired %d)\n"
                           "orphan fts     %lld\nbroken rel     %lld\nwithout purpose %lld\nwithout keyword %lld\n",
                           (long long)r.project_rows, (long long)r.fts_rows, (long long)r.missing_fts, fixed,
                           (long long)r.orphan_fts, (long long)r.broken_relations,
                           (long long)r.projects_without_purpose, (long long)r.projects_without_keyword);
           });
    return 0;
}

// ───────────────────────── sql / reindex ─────────────────────────
static int cmd_sql(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb sql \"SELECT ...\"");
    std::string sql = join(a.pos, " ");
    auto q = c.db.query(sql);
    if (!q.ok) die(q.error);
    if (c.json_out) {
        Json j = Json::object(); j["ok"] = true;
        Json arr = Json::array();
        for (size_t i = 0; i < q.size(); ++i) {
            Json e = Json::object();
            for (auto& col : q.cols) e[col] = q.get(i, col);
            arr.push(e);
        }
        j["count"] = (int64_t)q.size(); j["rows"] = arr;
        out_json(j); return 0;
    }
    for (auto& col : q.cols) std::printf("%-20s ", col.c_str());
    std::printf("\n");
    for (size_t i = 0; i < q.size(); ++i) {
        for (auto& col : q.cols) std::printf("%-20s ", q.get(i, col).c_str());
        std::printf("\n");
    }
    std::printf("-- %zu rows\n", q.size());
    return 0;
}

// 重建 FTS 表（改了列定义后必须跑一次：模块摘要等新列才会进索引）
static int cmd_rebuild_fts(Ctx& c, const Args& a) {
    (void)a;
    std::string e;
    if (!c.db.exec("DROP TABLE IF EXISTS project_fts", &e)) die("drop fts: " + e);
    if (!c.db.apply_schema_file(c.schema_path)) die("recreate fts failed: " + c.schema_path);
    if (!c.db.reindex_all(&e)) die("reindex: " + e);
    auto r = c.db.doctor();
    std::printf("fts rebuilt: rows=%lld missing=%lld orphan=%lld broken_rel=%lld\n",
                (long long)r.fts_rows, (long long)r.missing_fts,
                (long long)r.orphan_fts, (long long)r.broken_relations);
    return 0;
}

// 自由文本：结构化了不了的东西先记下来，以后能搜到
static int cmd_note(Ctx& c, const Args& a) {
    std::string sub = a.pos.empty() ? "ls" : a.pos[0];

    if (sub == "add") {
        if (a.pos.size() < 2) die("usage: prodb note add \"文本\" [--project ref] [--tags a,b]");
        std::vector<std::string> parts(a.pos.begin() + 1, a.pos.end());
        std::string body = join(parts, " ");
        std::string pid = "NULL";
        if (a.has("project")) {
            int64_t id = resolve_ref(c.db, a.get("project"));
            if (!id) {
                // 项目还没入库也允许记，用 path 存成全局便签
                log_info("project not in db, saving as global note: %s", a.get("project").c_str());
                body = "[" + a.get("project") + "] " + body;
            } else {
                pid = std::to_string(id);
            }
        }
        std::string tags = a.get("tags");
        if (!c.db.run_params("INSERT INTO note(project_id, body, tags) VALUES(" + pid + ",?,?)",
                             {body, tags})) die("insert note failed");
        int64_t nid = c.db.last_insert_id();
        c.db.run_params("INSERT INTO note_fts(rowid, body, tags) VALUES(?,?,?)",
                        {std::to_string(nid), bigram_index(body), bigram_index(tags)});
        ok_out(c.json_out, [&](Json& j) { j["id"] = nid; j["body"] = body; },
               [&]() { std::printf("note #%lld saved\n", (long long)nid); });
        return 0;
    }

    if (sub == "rm") {
        if (a.pos.size() < 2) die("usage: prodb note rm <id>");
        std::string id = a.pos[1];
        c.db.run_params("DELETE FROM note_fts WHERE rowid=?", {id});
        c.db.run_params("DELETE FROM note WHERE id=?", {id});
        std::printf("note %s deleted\n", id.c_str());
        return 0;
    }

    if (sub == "search") {
        if (a.pos.size() < 2) die("usage: prodb note search <query>");
        std::string mq = build_fts_query(join(std::vector<std::string>(a.pos.begin() + 1, a.pos.end()), " "));
        if (mq.empty()) die("empty query");
        auto q = c.db.query_params(
            "SELECT n.id, coalesce(p.name,'(全局)') AS proj, n.body, n.tags, n.created_at "
            "FROM note_fts JOIN note n ON n.id=note_fts.rowid "
            "LEFT JOIN project p ON p.id=n.project_id WHERE note_fts MATCH ? ORDER BY n.id DESC LIMIT 20",
            {mq});
        if (!q.size()) { std::printf("no note matched\n"); return 0; }
        for (size_t i = 0; i < q.size(); ++i)
            std::printf("#%lld [%s] %s  %s\n", (long long)q.get_int(i, "id"), q.get(i, "proj").c_str(),
                        q.get(i, "created_at").c_str(), q.get(i, "body").c_str());
        return 0;
    }

    // ls
    std::string where;
    std::vector<std::string> vals;
    if (a.has("project")) {
        int64_t id = resolve_ref(c.db, a.get("project"));
        if (!id) die("project not found: " + a.get("project"));
        where = " WHERE n.project_id=?";
        vals.push_back(std::to_string(id));
    }
    int limit = a.has("limit") ? std::atoi(a.get("limit").c_str()) : 30;
    vals.push_back(std::to_string(limit));
    auto q = c.db.query_params(
        "SELECT n.id, coalesce(p.name,'(全局)') AS proj, n.body, n.tags, n.created_at "
        "FROM note n LEFT JOIN project p ON p.id=n.project_id" + where +
        " ORDER BY n.id DESC LIMIT ?", vals);
    if (c.json_out) {
        Json j = Json::object(); j["ok"] = true; j["count"] = (int64_t)q.size();
        Json arr = Json::array();
        for (size_t i = 0; i < q.size(); ++i) {
            Json e = Json::object();
            e["id"] = q.get_int(i, "id"); e["project"] = q.get(i, "proj");
            e["body"] = q.get(i, "body"); e["tags"] = q.get(i, "tags");
            e["created_at"] = q.get(i, "created_at");
            arr.push(e);
        }
        j["notes"] = arr; out_json(j); return 0;
    }
    if (!q.size()) { std::printf("(没有便签)\n"); return 0; }
    for (size_t i = 0; i < q.size(); ++i)
        std::printf("#%-4lld [%-18s] %s  %s\n", (long long)q.get_int(i, "id"),
                    q.get(i, "proj").c_str(), q.get(i, "created_at").c_str(), q.get(i, "body").c_str());
    std::printf("-- %zu notes\n", q.size());
    return 0;
}

// 符号检索：精确到 项目 / 文件:行
static int cmd_sym(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb sym <name> [--kind K] [--limit N] [--json]");
    std::string pat = a.pos[0];
    int limit = a.has("limit") ? std::atoi(a.get("limit").c_str()) : 30;
    std::string kindw;
    std::vector<std::string> vals;
    vals.push_back(pat);                       // 精确
    vals.push_back("%" + sql_like_escape(pat) + "%");
    if (a.has("kind")) { kindw = " AND s.kind=?"; vals.push_back(a.get("kind")); }
    vals.push_back(pat);
    vals.push_back(std::to_string(limit));
    auto q = c.db.query_params(
        "SELECT p.name AS project, p.path AS ppath, s.name, s.kind, s.file, s.line, s.container "
        "FROM symbol s JOIN project p ON p.id=s.project_id "
        "WHERE (s.name=? OR s.name LIKE ? ESCAPE '\\')" + kindw +
        " ORDER BY (s.name=?) DESC, length(s.name), p.name LIMIT ?", vals);
    if (!q.ok) die(q.error);

    if (c.json_out) {
        Json j = Json::object(); j["ok"] = true; j["query"] = pat;
        Json arr = Json::array();
        for (size_t i = 0; i < q.size(); ++i) {
            Json e = Json::object();
            e["project"] = q.get(i, "project"); e["name"] = q.get(i, "name");
            e["kind"] = q.get(i, "kind"); e["file"] = q.get(i, "file");
            e["line"] = q.get_int(i, "line"); e["container"] = q.get(i, "container");
            e["path"] = q.get(i, "ppath");
            arr.push(e);
        }
        j["count"] = (int64_t)q.size(); j["symbols"] = arr;
        out_json(j); return 0;
    }
    if (!q.size()) { std::printf("no symbol: %s\n", pat.c_str()); return 0; }
    for (size_t i = 0; i < q.size(); ++i)
        std::printf("%-24s %-28s %-8s %s%s:%lld\n",
                    q.get(i, "project").c_str(), q.get(i, "name").c_str(), q.get(i, "kind").c_str(),
                    q.get(i, "container").empty() ? "" : (q.get(i, "container") + ".").c_str(),
                    q.get(i, "file").c_str(), (long long)q.get_int(i, "line"));
    std::printf("-- %zu symbols\n", q.size());
    return 0;
}

static int cmd_reindex(Ctx& c, const Args& a) {
    (void)a;
    std::string err;
    if (!c.db.reindex_all(&err)) die("reindex failed: " + err);
    std::printf("reindex ok\n");
    return 0;
}

// 把喂模型的材料原样吐给外部 AI 编辑器（ZCode/Trae/CodeBuddy 等）
static int cmd_material(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb material <ref> [--budget N]");
    int64_t id = resolve_ref(c.db, a.pos[0]);
    if (!id) die("project not found: " + a.pos[0]);
    size_t budget = a.has("budget") ? (size_t)std::atoi(a.get("budget").c_str()) : 7000;
    std::string m = build_material(c.db, id, budget);
    std::fwrite(m.data(), 1, m.size(), stdout);
    return 0;
}

static void print_help() {
    std::printf(
"prodb — 项目索引库 (SQLite + C++)\n"
"\n"
"极简入口（推荐日常用）:\n"
"  prodb p ls|find|add|get|set|rm        项目卡片库（data/prodb.db）\n"
"  prodb r ls|find|add|scan|get|set|rm   资源库（data/resource.db）\n"
"  prodb p refresh [--hours N] [--dry] [--json] [--snap P]   卷索引增量驱动的卡片刷新\n"
"  例: prodb p add <项目路径> \"这个项目干什么\"   prodb r ls 截图\n"
"\n"
"完整命令:\n"
"\n"
"用法:\n"
"  prodb init [--json]                       初始化/校验数据库\n"
"  prodb add <path> [--name N] [--purpose P] [--kind K] [--status S]\n"
"                   [--tag a,b] [--alias x,y] [--keywords k1,k2]\n"
"                   [--how-to-run CMD] [--key-logic TXT] [--gotchas TXT]\n"
"                   [--no-scan] [--max-files N]\n"
"  prodb get <id|name|path> [--json]         查一个项目（含标签/关键词/入口/关系）\n"
"  prodb ls [--kind K] [--status S] [--tag T] [--lang L] [--limit N] [--json]\n"
"  prodb find <query...> [--limit N] [--json] 中文全文检索（FTS + LIKE 兜底）\n"
"  prodb set <ref> --purpose '...' [--status ..] [--add-keywords a,b] [--tag a,b]\n"
"  prodb rm <ref> [--hard]                   软删（默认）/ 真删\n"
"  prodb tag add|rm <ref> <t1,t2>\n"
"  prodb kw add|rm|ls <ref> [terms]\n"
"  prodb scan [root] [--apply] [--include p1;p2] [--json]   发现项目并写库\n"
"  prodb ai summary <ref> [--write]          让模型写一句话定位\n"
"  prodb ai keywords [<ref>|--all] [--limit N] [--write] [--dry]  AI 批量生成关键词\n"
"  prodb ai fill [<ref>|--all] [--limit N] [--write]           AI 补 purpose/how_to_run/key_logic\n"
"  prodb doctor [--json]                     一致性检查并自动修复 FTS\n"
"  prodb reindex                             重建全部 FTS\n"
"  prodb sql \"SELECT ...\" [--json]          逃生口：直接查\n"
"  prodb vol build|info|query              卷级 MFT 索引（快照）\n"
"  prodb mcp                                stdio JSON-RPC 服务（vol_dir_stats/vol_find_files/vol_recent_changes/proj_search/proj_get）\n"
"\n"
"环境:\n"
"  PRODB_DB    数据库路径（默认 ./data/prodb.db）\n"
"  PRODB_JSON  设为 1 时默认 JSON 输出\n"
"  PRODB_AI_*  模型配置（ENDPOINT/MODEL/PROXY/TIMEOUT）\n"
"  PRODB_API_KEY / OPENAI_API_KEY / DEEPSEEK_API_KEY\n"
);
}

} // namespace prodb

// ───────────────────────── 参数解析 ─────────────────────────
using namespace prodb;

static const std::set<std::string> kFlagKeys = {
    "json","hard","write","all","apply","force","verbose","no-scan","dry","help","version","incremental"
};

static Args parse_args(int argc, char** argv) {
    Args a;
    bool cmd_set = false;
    for (int i = 1; i < argc; ++i) {
        std::string s = argv[i];
        if (s.size() > 2 && s[0] == '-' && s[1] == '-') {
            std::string k = s.substr(2);
            std::string val; bool hasval = false;
            if (i + 1 < argc && !kFlagKeys.count(k)) {
                std::string nxt = argv[i + 1];
                bool nxt_opt = (nxt.size() > 2 && nxt[0] == '-' && nxt[1] == '-');
                if (!nxt_opt) { val = nxt; hasval = true; ++i; }
            }
            if (hasval) a.opt[k] = val; else a.flag.insert(k);
        } else if (!cmd_set) {
            a.cmd = s; cmd_set = true;
        } else {
            a.pos.push_back(s);
        }
    }
    return a;
}

static std::string guess_schema(const char* argv0) {
    std::string exe = argv0 ? argv0 : "";
    std::string dir = ".";
    size_t p = exe.find_last_of("/\\");
    if (p != std::string::npos) dir = exe.substr(0, p);
    // PRODB_HOME（旧名 PROJDB_HOME）也在候选里，和报错文案保持一致
    const char* home = std::getenv("PRODB_HOME");
    if (!home) home = std::getenv("PROJDB_HOME");
    std::vector<std::string> cands = {dir + "/../schema/schema.sql", dir + "/schema/schema.sql",
                                      std::string("schema/schema.sql")};
    if (home && *home) {
        cands.insert(cands.begin(), std::string(home) + "/schema/schema.sql");
        cands.insert(cands.begin(), std::string(home) + "/schema.sql");
    }
    for (auto& cand : cands) {
        if (is_file(cand)) return norm_path(cand);
    }
    return "";
}

#ifdef _WIN32
static std::vector<std::string> win_utf8_args() {
    std::vector<std::string> out;
    int n = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &n);
    if (!wargv) return out;
    for (int i = 0; i < n; ++i) {
        int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s;
        if (len > 1) {
            s.resize((size_t)len - 1);
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), len, nullptr, nullptr);
        }
        out.push_back(std::move(s));
    }
    LocalFree(wargv);
    return out;
}
#endif

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    // bash/MSYS 传给原生 exe 的 argv 是 ANSI(GBK)，中文必坏。改用 Unicode 命令行重建。
    std::vector<std::string> uargs = win_utf8_args();
    std::vector<char*> uargv;
    uargv.reserve(uargs.size());
    for (auto& s : uargs) uargv.push_back(s.data());
    if (!uargv.empty()) { argc = (int)uargv.size(); argv = uargv.data(); }
#endif
    // 极简入口：prodb p ... / prodb r ...（改写成原有命令后继续走老路径）
    std::vector<std::string> rewrite_buf;
    std::vector<char*> rewrite_argv;
    // p refresh 由 main 直接分发（不归 short_rewrite 管）：p refresh ... -> refresh ...
    if (argc >= 3 && std::string(argv[1]) == "p" && std::string(argv[2]) == "refresh") {
        rewrite_buf.push_back(argv[0]);
        rewrite_buf.push_back("refresh");
        for (int i = 3; i < argc; ++i) rewrite_buf.push_back(argv[i]);
        for (auto& s2 : rewrite_buf) rewrite_argv.push_back(s2.data());
        argc = (int)rewrite_argv.size();
        argv = rewrite_argv.data();
    } else if (argc >= 2 && (std::string(argv[1]) == "p" || std::string(argv[1]) == "r")) {
        if (!short_rewrite(argc, argv, rewrite_buf)) return 2;
        for (auto& s2 : rewrite_buf) rewrite_argv.push_back(s2.data());
        argc = (int)rewrite_argv.size();
        argv = rewrite_argv.data();
    }

    // 第二套库：prodb res <...> 分流到 resource-hub C++ 实现
    if (argc >= 2 && std::string(argv[1]) == "res") return cmd_hub(argc, argv);
    // 卷级 MFT 索引：prodb vol <build|info|query>
    if (argc >= 2 && std::string(argv[1]) == "vol") return cmd_vol(argc - 1, argv + 1);

    Args a = parse_args(argc, argv);
    if (a.cmd.empty() || a.has("help") || a.cmd == "help") { print_help(); return a.cmd.empty() ? 1 : 0; }

    Ctx c;
    auto env_is_1 = [](const char* a1, const char* a2) {
        for (const char* k : {a1, a2}) if (const char* v = std::getenv(k)) return std::string(v) == "1";
        return false;
    };
    c.json_out = a.has("json") || env_is_1("PRODB_JSON", "PROJDB_JSON");
    c.verbose = a.has("verbose");

    // 环境变量/库文件名都从 projdb 改名而来：旧名字仍然认，避免老脚本和老库失效
    const char* envdb = std::getenv("PRODB_DB");
    if (!envdb || !*envdb) envdb = std::getenv("PROJDB_DB");
    c.db_path = a.has("db") ? a.get("db") : (envdb && *envdb ? envdb : "./data/prodb.db");
    if (!a.has("db") && !(envdb && *envdb) &&
        !is_file(c.db_path) && is_file("./data/projdb.db"))
        c.db_path = "./data/projdb.db";                      // 沿用改名前的库，不动用户数据
    if (c.db_path == ":memory:") c.db_path = ":memory:";
    else make_dirs(c.db_path.substr(0, c.db_path.find_last_of('/')));

    std::string err;
    if (!c.db.open(c.db_path, &err)) die("open db failed: " + err);

    // 确保 schema 就绪
    {
        std::string sc = guess_schema(argv[0]);
        if (sc.empty()) die("schema.sql not found (set PRODB_HOME or run from prodb dir)");
        c.schema_path = sc;
        if (!c.db.apply_schema_file(sc)) die("apply schema failed");
    }

    if (a.cmd == "init")     return cmd_init(c, a);
    if (a.cmd == "add")      return cmd_add(c, a);
    if (a.cmd == "get")      return cmd_get(c, a);
    if (a.cmd == "ls")       return cmd_ls(c, a);
    if (a.cmd == "find")     return cmd_find(c, a);
    if (a.cmd == "set")      return cmd_set(c, a);
    if (a.cmd == "rm")       return cmd_rm(c, a);
    if (a.cmd == "tag")      return cmd_tag(c, a);
    if (a.cmd == "kw")       return cmd_kw(c, a);
    if (a.cmd == "scan")     return cmd_scan(c, a);
    if (a.cmd == "refresh")  return cmd_refresh(c, a);
    if (a.cmd == "doctor")   return cmd_doctor(c, a);
    if (a.cmd == "sql")      return cmd_sql(c, a);
    if (a.cmd == "reindex")  return cmd_reindex(c, a);
    if (a.cmd == "rebuild-fts") return cmd_rebuild_fts(c, a);
    if (a.cmd == "material") return cmd_material(c, a);
    if (a.cmd == "sym")      return cmd_sym(c, a);
    if (a.cmd == "note")     return cmd_note(c, a);
    if (a.cmd == "ai")       { c.aicfg = load_ai_config(); return cmd_ai(c, a); }
    if (a.cmd == "mcp")      return cmd_mcp(c, a);

    std::fprintf(stderr, "unknown command: %s\n\n", a.cmd.c_str());
    print_help();
    return 1;
}
