// short_cmd.cpp —— 极简入口：`p ...` / `r ...` 改写成两套库原有命令
//
//   p = 项目卡片库（PROJDB_DB，默认 data/projdb.db）
//   r = 资源库（RESOURCE_DB，默认 data/resource.db）
//
// 设计原则（给 AI 用，参数契约要稳）：
//   1. 位置参数优先，不逼用户写 --purpose / --note
//   2. flag 全部透传（--json / --limit / -n ...），绝不吞掉 JSON 契约
//   3. 只改写 argv，不碰业务；原有命令保持可用
#include "app.hpp"

#include <cstring>
#include <string>
#include <vector>

namespace projdb {
namespace {

bool takes_value(const std::string& f) {
    static const char* k[] = {"--limit", "-n", "--kind", "--domain", "--ext", "--source",
                              "--min-size", "--status", "--tag", "--lang", "--db",
                              "--since", "--out", "--purpose", "--note", "--ids",
                              "--query", "--to", "--max-symbols", "--label"};
    for (auto s : k) if (f == s) return true;
    return false;
}

struct Split {
    std::vector<std::string> pos;
    std::vector<std::string> flags;    // 原样透传（值也一起）
};

Split split_args(int argc, char** argv, int from) {
    Split s;
    for (int i = from; i < argc; ++i) {
        std::string a = argv[i];
        if (a.size() > 1 && a[0] == '-') {
            s.flags.push_back(a);
            if (takes_value(a) && i + 1 < argc && !(argv[i + 1][0] == '-' && argv[i + 1][1]))
                s.flags.push_back(argv[++i]);
        } else {
            s.pos.push_back(a);
        }
    }
    return s;
}

std::string join(const std::vector<std::string>& v, size_t from) {
    std::string out;
    for (size_t i = from; i < v.size(); ++i) {
        if (!out.empty()) out += ' ';
        out += v[i];
    }
    return out;
}

void put_flags(std::vector<std::string>& out, const std::vector<std::string>& flags) {
    for (auto& f : flags) out.push_back(f);
}

} // namespace

bool short_rewrite(int argc, char** argv, std::vector<std::string>& out) {
    const std::string who = argv[1];                          // "p" | "r"
    const std::string sub = argc >= 3 ? argv[2] : "ls";
    const Split a = split_args(argc, argv, 3);
    out.clear();
    out.push_back(argv[0]);

    if (who == "p") {
        if (sub == "ls" || sub == "find") {
            if (a.pos.empty()) { out.push_back("ls"); put_flags(out, a.flags); }
            else               { out.push_back("find"); out.push_back(join(a.pos, 0)); put_flags(out, a.flags); }
            return true;
        }
        if (sub == "add") {
            if (a.pos.empty()) { std::printf("用法: projdb p add <路径> [一句话定位] [--json]\n"); return false; }
            out.push_back("add"); out.push_back(a.pos[0]);
            if (a.pos.size() > 1) { out.push_back("--purpose"); out.push_back(join(a.pos, 1)); }
            put_flags(out, a.flags);
            return true;
        }
        if (sub == "get" || sub == "show" || sub == "rm") {
            if (a.pos.empty()) { std::printf("用法: projdb p %s <id|名字|路径> [--json]\n", sub.c_str()); return false; }
            out.push_back(sub == "show" ? "get" : sub);
            out.push_back(a.pos[0]);
            put_flags(out, a.flags);
            return true;
        }
        if (sub == "set") {
            if (a.pos.empty()) { std::printf("用法: projdb p set <ref> [一句话定位] [--json]\n"); return false; }
            out.push_back("set"); out.push_back(a.pos[0]);
            if (a.pos.size() > 1) { out.push_back("--purpose"); out.push_back(join(a.pos, 1)); }
            put_flags(out, a.flags);
            return true;
        }
        std::printf("p 支持: ls|find|add|get|set|rm（其它用原命令，见 projdb help）\n");
        return false;
    }

    // r = resource-hub（底层命令仍是 res）
    if (sub == "ls" || sub == "find") {
        if (a.pos.empty()) { out.push_back("res"); out.push_back("ls"); put_flags(out, a.flags); }
        else               { out.push_back("res"); out.push_back("find"); out.push_back(join(a.pos, 0)); put_flags(out, a.flags); }
        return true;
    }
    if (sub == "add") {                       // 登记资源根（之后用 r scan 入库）
        if (a.pos.empty()) { std::printf("用法: projdb r add <目录> [--label 名字]\n"); return false; }
        std::string label;
        for (size_t i = 0; i < a.flags.size(); ++i)
            if (a.flags[i] == "--label" && i + 1 < a.flags.size()) label = a.flags[i + 1];
        if (label.empty()) {
            std::string p = a.pos[0];
            while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.pop_back();
            size_t s = p.find_last_of("/\\");
            label = (s == std::string::npos) ? p : p.substr(s + 1);
        }
        out.push_back("res"); out.push_back("root"); out.push_back("add");
        out.push_back(label);                 // root add <label> --path <dir>（label 是位置参数）
        out.push_back("--path"); out.push_back(a.pos[0]);
        for (size_t i = 0; i < a.flags.size(); ++i) {
            if (a.flags[i] == "--label") { ++i; continue; }   // 已转成位置参数
            out.push_back(a.flags[i]);
        }
        return true;
    }
    if (sub == "scan") {
        out.push_back("res"); out.push_back("scan");
        for (auto& p : a.pos) out.push_back(p);
        put_flags(out, a.flags);
        return true;
    }
    if (sub == "get" || sub == "set" || sub == "rm" || sub == "note") {
        if (a.pos.empty()) { std::printf("用法: projdb r %s <id> [文本] [--json]\n", sub.c_str()); return false; }
        out.push_back("res"); out.push_back(sub);
        out.push_back(a.pos[0]);
        if (a.pos.size() > 1 && (sub == "set" || sub == "note"))
            out.push_back(sub == "set" ? "--note" : join(a.pos, 1));
        if (a.pos.size() > 1 && sub == "rm")
            for (size_t i = 1; i < a.pos.size(); ++i) out.push_back(a.pos[i]);
        put_flags(out, a.flags);
        return true;
    }
    std::printf("r 支持: ls|find|add|scan|get|set|rm|note\n");
    return false;
}

} // namespace projdb
