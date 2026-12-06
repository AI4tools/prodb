// prodb/cmd_ai.cpp —— AI 适配：一句话定位 / 关键词批量生成 / 卡片补全
#include "app.hpp"
#include "common.hpp"
#include "json.hpp"
#include "scanner.hpp"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <chrono>

namespace prodb {

// ───────────────────── 材料收集 ─────────────────────
std::string build_material(Db& db, int64_t pid, size_t budget) {
    auto q = db.query_params("SELECT * FROM project WHERE id=?", {std::to_string(pid)});
    if (!q.size()) return "";
    std::string s;
    auto add = [&](const char* k, const std::string& v) {
        if (!v.empty()) { s += k; s += ": "; s += v; s += "\n"; }
    };
    add("path",          q.get(0, "path"));
    add("name",          q.get(0, "name"));
    add("kind_by_scan",  q.get(0, "kind"));
    add("lang",          q.get(0, "lang"));
    add("loc",           q.get(0, "loc"));
    add("files",         q.get(0, "file_count"));
    add("size_mb",       q.get(0, "size_mb"));
    add("git_remote",    q.get(0, "git_remote"));
    add("top_dirs",      q.get(0, "top_dirs"));
    add("build_files",   q.get(0, "build_files"));
    add("entry_candidates", q.get(0, "entry_candidates"));
    add("last_touch",    q.get(0, "last_touch"));

    auto tags = db.query_params(
        "SELECT group_concat(t.name,' ') a FROM project_tag pt JOIN tag t ON t.id=pt.tag_id WHERE pt.project_id=?",
        {std::to_string(pid)});
    if (tags.size()) add("tags", tags.get(0, "a"));

    auto kws = db.query_params("SELECT group_concat(term,' ') a FROM keyword WHERE project_id=?",
                               {std::to_string(pid)});
    if (kws.size()) add("keywords", kws.get(0, "a"));

    // README / AGENTS 摘要
    std::string root = q.get(0, "path");
    std::vector<std::string> readme_names;
    for (auto& n : list_dir(root)) {
        std::string ln = to_lower_ascii(n);
        if (starts_with(ln, "readme") && (ends_with(ln, ".md") || ends_with(ln, ".txt") || ln == "readme"))
            readme_names.push_back(n);
        if (ln == "agents.md" || ln == "claude.md") readme_names.push_back(n);
    }
    size_t read_budget = 3000;
    for (auto& n : readme_names) {
        auto t = read_file(root + "/" + n, read_budget);
        if (t && !t->empty()) {
            s += "\n--- " + n + " (前 " + std::to_string(read_budget) + " 字节) ---\n";
            s += *t;
            s += "\n";
            break;
        }
    }
    // docs 目录文件名（中文任务书是富矿）
    for (auto& dn : {"docs", "doc", "文档"}) {
        std::string dp = root + "/" + dn;
        if (!is_dir(dp)) continue;
        auto names = list_dir(dp);
        if (names.empty()) continue;
        s += "\ndocs/ 文件名: ";
        size_t n = 0;
        for (auto& x : names) {
            if (++n > 40) { s += " ..."; break; }
            s += x + " | ";
        }
        s += "\n";
        break;
    }
    if (s.size() > budget) {
        s.resize(budget);
        s += "\n...(材料已截断)";
    }
    return s;
}

// ───────────────────── 提示词 ─────────────────────
static std::string sys_prompt() {
    return "你是代码库分析助手。你只根据给定的材料推断，不确定就降低 confidence，不要编造。"
           "严格输出 JSON，不要 markdown 围栏，不要任何解释文字。";
}

static std::string user_prompt(const std::string& kind, const std::string& material) {
    std::string schema;
    if (kind == "summary") {
        schema = "{\"purpose\":\"一句话中文说明这个项目是干什么的（<=40字）\","
                 "\"kind\":\"game|web|engine|datapack|decompiled|doc|tool|lib|other 之一\","
                 "\"confidence\":0.0到1.0}";
    } else if (kind == "keywords") {
        schema = "{\"keywords\":[\"8到15个检索关键词，中英混合，覆盖功能/技术栈/业务名\"],"
                 "\"purpose\":\"一句话中文说明\",\"confidence\":0.0到1.0}";
    } else {
        schema = "{\"purpose\":\"一句话中文说明这个项目是干什么的（<=40字）\","
                 "\"kind\":\"game|web|engine|datapack|decompiled|doc|tool|lib|other 之一\","
                 "\"how_to_run\":\"怎么跑起来，给出可复现的命令；没有证据就留空字符串\","
                 "\"key_logic\":\"核心逻辑/模块结构，3句以内\","
                 "\"gotchas\":\"已知的坑或注意事项；没有就留空字符串\","
                 "\"keywords\":[\"8到15个检索关键词\"],"
                 "\"confidence\":0.0到1.0}";
    }
    return "下面是某个项目目录的扫描材料。请据此填写 JSON，字段结构必须完全一致：\n" + schema +
           "\n\n=== 材料开始 ===\n" + material + "\n=== 材料结束 ===";
}

// ───────────────────── 单项目生成 ─────────────────────
struct AiOutcome {
    bool ok = false;
    Json data;
    std::string error;
    int tokens_in = 0, tokens_out = 0;
    long ms = 0;
};

static AiOutcome run_one(Ctx& c, int64_t pid, const std::string& kind, bool dry, bool verbose) {
    AiOutcome out;
    std::string material = build_material(c.db, pid, 7000);
    std::string up = user_prompt(kind, material);
    std::string sp = sys_prompt();

    if (dry) {
        std::printf("=== DRY RUN pid=%lld kind=%s ===\n--- SYSTEM ---\n%s\n--- USER ---\n%s\n\n",
                    (long long)pid, kind.c_str(), sp.c_str(), up.c_str());
        out.ok = false;
        out.error = "dry-run";
        return out;
    }

    AiClient client(c.aicfg);
    auto t0 = std::chrono::steady_clock::now();
    AiResp r = client.complete_json(sp, up);
    out.ms = (long)std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - t0).count();
    out.tokens_in = r.tokens_in; out.tokens_out = r.tokens_out;
    if (!r.ok) { out.error = r.error; return out; }

    auto parsed = Json::parse(r.content);
    if (!parsed) { out.error = "model returned non-JSON: " + r.content.substr(0, 200); return out; }
    out.ok = true;
    out.data = *parsed;
    return out;
}

// 把模型结果写回库；不覆盖 verified=1 的卡片（除非 force）
static int write_back(Ctx& c, int64_t pid, const std::string& kind, const Json& d, bool force) {
    auto cur = c.db.query_params("SELECT verified, origin FROM project WHERE id=?", {std::to_string(pid)});
    if (cur.size() && cur.get_int(0, "verified") == 1 && !force) {
        log_info("skip id=%lld verified=1 (use --force)", (long long)pid);
        return 0;
    }
    std::vector<std::pair<std::string, std::string>> kv;
    auto pth = c.db.query_params("SELECT path FROM project WHERE id=?", {std::to_string(pid)});
    if (!pth.size()) return 0;
    kv.push_back({"path", pth.get(0, "path")});

    if (d.has("purpose"))    kv.push_back({"purpose", d["purpose"].as_str()});
    if (d.has("kind"))       kv.push_back({"kind", d["kind"].as_str()});
    if (kind == "fill") {
        if (d.has("how_to_run")) kv.push_back({"how_to_run", d["how_to_run"].as_str()});
        if (d.has("key_logic"))  kv.push_back({"key_logic", d["key_logic"].as_str()});
        if (d.has("gotchas"))    kv.push_back({"gotchas", d["gotchas"].as_str()});
    }
    kv.push_back({"origin", "ai"});
    if (d.has("confidence")) {
        char b[32]; std::snprintf(b, sizeof b, "%.2f", d["confidence"].as_double());
        kv.push_back({"confidence", b});
    }

    Db::Txn t(c.db);
    bool created = false; std::string err;
    int64_t id = c.db.upsert_project_by_path(kv, &created, &err);
    if (!id) { log_err("write_back %s", err.c_str()); return 0; }

    if (d.has("keywords") && d["keywords"].is_arr()) {
        std::vector<std::string> terms;
        for (auto& e : d["keywords"].elems()) {
            std::string s = trim(e.as_str());
            if (!s.empty()) terms.push_back(s);
        }
        add_keywords(c.db, id, terms, "ai", 1.0);
    }
    c.db.reindex_fts(id);
    if (!t.commit()) { log_err("write_back commit failed"); return 0; }
    return 1;
}

static void log_job(Ctx& c, int64_t pid, const std::string& kind, const std::string& status,
                    const AiOutcome& o) {
    c.db.run_params(
        "INSERT INTO ai_job(project_id,kind,status,model,resp_excerpt,tokens_in,tokens_out,error,finished_at) "
        "VALUES(?,?,?,?,?,?,?,?,strftime('%Y-%m-%dT%H:%M:%S','now','localtime'))",
        {std::to_string(pid), kind, status, c.aicfg.model,
         o.ok ? o.data.dump(-1).substr(0, 500) : o.error.substr(0, 500),
         std::to_string(o.tokens_in), std::to_string(o.tokens_out), o.ok ? "" : o.error});
}

// ───────────────────── 命令入口 ─────────────────────
static int ai_one(Ctx& c, const Args& a, const std::string& kind) {
    if (a.pos.size() < 2) die("usage: prodb ai " + kind + " <ref> [--write] [--dry]");
    int64_t pid = resolve_ref(c.db, a.pos[1]);
    if (!pid) die("project not found: " + a.pos[1]);

    bool dry = a.has("dry");
    bool write = a.has("write");
    auto o = run_one(c, pid, kind, dry, c.verbose);

    if (a.has("json") || c.json_out) {
        Json j = Json::object();
        j["ok"] = o.ok; j["id"] = pid; j["kind"] = kind;
        if (o.ok) j["data"] = o.data; else j["error"] = o.error;
        j["ms"] = (int64_t)o.ms;
        out_json(j);
    } else if (o.ok) {
        std::printf("%s id=%lld (%ldms, %d+%d tok)\n", kind.c_str(), (long long)pid, o.ms, o.tokens_in, o.tokens_out);
        std::printf("%s\n", o.data.dump(2).c_str());
    } else {
        std::printf("FAILED id=%lld: %s\n", (long long)pid, o.error.c_str());
    }

    if (o.ok && write) {
        int n = write_back(c, pid, kind, o.data, a.has("force"));
        std::printf("written=%d\n", n);
    }
    if (!dry) log_job(c, pid, kind, o.ok ? (write ? "done" : "done") : "failed", o);
    return o.ok ? 0 : 2;
}

static int ai_batch(Ctx& c, const Args& a, const std::string& kind) {
    bool all = a.has("all");
    bool dry = a.has("dry");
    bool write = a.has("write");
    int limit = a.has("limit") ? std::atoi(a.get("limit").c_str()) : (all ? 1000 : 1);

    std::vector<int64_t> ids;
    if (!all) {
        if (a.pos.size() < 2) die("usage: prodb ai " + kind + " <ref>|--all [--limit N] [--write]");
        int64_t pid = resolve_ref(c.db, a.pos[1]);
        if (!pid) die("project not found: " + a.pos[1]);
        ids.push_back(pid);
    } else {
        // 只处理缺字段 / 扫描生成的卡片，避免重复烧额度
        std::string sql =
            "SELECT id FROM project WHERE status='active' AND ("
            "(purpose IS NULL OR trim(purpose)='') OR origin='scan' OR "
            "id NOT IN (SELECT project_id FROM keyword)" ") ORDER BY id LIMIT " + std::to_string(limit);
        auto q = c.db.query(sql);
        for (auto& r : q.rows) ids.push_back(r[0].as_int());
    }
    if (ids.empty()) { std::printf("nothing to do\n"); return 0; }

    int okn = 0, failn = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        int64_t pid = ids[i];
        std::string nm;
        { auto q = c.db.query_params("SELECT name FROM project WHERE id=?", {std::to_string(pid)});
          if (q.size()) nm = q.get(0, "name"); }
        std::printf("[%zu/%zu] id=%lld %s ... ", i + 1, ids.size(), (long long)pid, nm.c_str());
        std::fflush(stdout);

        auto o = run_one(c, pid, kind, dry, c.verbose);
        if (o.ok) {
            ++okn;
            std::printf("ok %ldms %s\n", o.ms, o.data["purpose"].as_str().c_str());
            if (write) write_back(c, pid, kind, o.data, a.has("force"));
            if (!dry) log_job(c, pid, kind, "done", o);
        } else {
            ++failn;
            std::printf("FAIL: %s\n", o.error.c_str());
            if (!dry) log_job(c, pid, kind, "failed", o);
            if (o.error.find("429") != std::string::npos || o.error.find("quota") != std::string::npos) {
                std::printf("  限流，停止批处理\n");
                break;
            }
        }
        // 温和限速，避免 429
        if (!dry && i + 1 < ids.size())
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
    }
    std::printf("-- ai %s: ok=%d fail=%d\n", kind.c_str(), okn, failn);
    return failn ? 2 : 0;
}

int cmd_ai(Ctx& c, const Args& a) {
    if (a.pos.empty()) die("usage: prodb ai summary|keywords|fill <ref> [--all] [--write] [--dry]");
    std::string sub = a.pos[0];
    if (sub == "summary")  return ai_one(c, a, "summary");
    if (sub == "keywords") return ai_batch(c, a, "keywords");
    if (sub == "fill")     return ai_batch(c, a, "fill");
    if (sub == "config") {
        Json j = Json::object();
        j["endpoint"] = c.aicfg.endpoint;
        j["model"] = c.aicfg.model;
        j["proxy"] = c.aicfg.proxy;
        j["timeout_s"] = (int64_t)c.aicfg.timeout_s;
        j["api_key"] = c.aicfg.api_key.empty() ? "" : c.aicfg.api_key.substr(0, 6) + "...";
        out_json(j);
        return 0;
    }
    die("unknown ai subcommand: " + sub);
}

} // namespace prodb
