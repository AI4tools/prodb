// hub_cmd.cpp —— resource-hub C++ 命令层：17 个子命令 + 参数解析 + 分发
#include "hub.hpp"
#include "common.hpp"
#include "textproc.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <chrono>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <regex>
#include <map>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace projdb;

namespace projdb {

// file_time_point -> ISO 秒（避免再经路径读 mtime）
static std::string ftime_iso(const fs::file_time_type& ft){
    using namespace std::chrono;
    auto sctp = time_point_cast<system_clock::duration>(
        ft - fs::file_time_type::clock::now() + system_clock::now());
    std::time_t t = system_clock::to_time_t(sctp);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm,&t);
#else
    localtime_r(&t,&tm);
#endif
    char b[32]; std::strftime(b,sizeof(b),"%Y-%m-%dT%H:%M:%S",&tm);
    return b;
}

// UTF-8 <-> filesystem::path（MSVC 下 char* 按 ACP 解释，必须显式转换）
static fs::path u8path(const std::string& s){
#ifdef _WIN32
    int n=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,nullptr,0);
    if(n<=0) return fs::path();
    std::wstring w((size_t)n,L'\0');
    int k=MultiByteToWideChar(CP_UTF8,0,s.c_str(),-1,w.data(),n);
    w.resize((size_t)(k>0?k-1:0));   // 去掉结尾 NUL，否则 fs::path 构造异常
    return fs::path(w);
#else
    return fs::path(s);
#endif
}
static std::string path_u8(const fs::path& p){
#ifdef _WIN32
    std::wstring w=p.wstring();
    int n=WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,nullptr,0,nullptr,nullptr);
    if(n<=0) return "";
    std::string s((size_t)n,'\0');
    WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,s.data(),n,nullptr,nullptr);
    s.resize((size_t)n-1);
    return s;
#else
    return p.generic_string();
#endif
}

// ---------------- 输出工具 ----------------
void hub_out(const Json& j) { out_json(j); }
void hub_err(const std::string& msg) {
    Json j=Json::object(); j["ok"]=false; j["error"]=msg;
    std::fprintf(stderr,"%s\n", j.dump(-1).c_str());
}

std::string hub_fmt_size(double n) {
    if (n<=0) n=0;
    static const char* u[]={"B","KB","MB","GB","TB"};
    for(int i=0;i<5;++i){
        if(n<1024||i==4){
            char b[32];
            std::snprintf(b,sizeof(b), i==0?"%.0f%s":"%.1f%s", n, u[i]);
            return b;
        }
        n/=1024;
    }
    return "0B";
}

std::string hub_now_iso() {
    std::time_t t=std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm,&t);
#else
    localtime_r(&t,&tm);
#endif
    char b[32]; std::strftime(b,sizeof(b),"%Y-%m-%dT%H:%M:%S",&tm);
    return b;
}

// 显示宽度（CJK 全角算 2）
static int dwidth(const std::string& s) {
    int w=0;
    for(size_t i=0;i<s.size();){
        unsigned char c=s[i]; int len=1;
        if(c<0x80)len=1; else if((c&0xE0)==0xC0)len=2; else if((c&0xF0)==0xE0)len=3; else if((c&0xF8)==0xF0)len=4;
        if(len==3){ w+=2; } else if(len==4){ w+=2; } else { w+=1; }
        i+=len;
    }
    return w;
}
std::string hub_dwidth_pad(const std::string& s,int w,bool right){
    int d=w-dwidth(s); if(d<=0)return s;
    std::string pad((size_t)d,' ');
    return right?pad+s:s+pad;
}
void hub_table(const std::vector<std::string>& headers,
               const std::vector<std::vector<std::string>>& rows,
               const std::vector<bool>& right){
    std::vector<int> w(headers.size());
    for(size_t i=0;i<headers.size();++i) w[i]=dwidth(headers[i]);
    for(auto& r:rows) for(size_t i=0;i<r.size()&&i<w.size();++i) w[i]=std::max(w[i],dwidth(r[i]));
    std::string line;
    for(size_t i=0;i<headers.size();++i){ if(i)line+="  "; line+=hub_dwidth_pad(headers[i],w[i], i<right.size()&&right[i]); }
    std::printf("%s\n",line.c_str());
    line.clear();
    for(size_t i=0;i<headers.size();++i){ if(i)line+="  "; line+=std::string((size_t)w[i],'-'); }
    std::printf("%s\n",line.c_str());
    for(auto& r:rows){
        line.clear();
        for(size_t i=0;i<r.size()&&i<w.size();++i){ if(i)line+="  "; line+=hub_dwidth_pad(r[i],w[i], i<right.size()&&right[i]); }
        std::printf("%s\n",line.c_str());
    }
}

// ---------------- 辅助：读全表 ----------------
static std::vector<HubFile> query_files(Db& db, const std::string& sql, const std::vector<std::string>& p={}){
    auto q=p.empty()?db.query(sql):db.query_params(sql,p);
    std::vector<HubFile> out;
    for(size_t r=0;r<q.size();++r) out.push_back(hub_row(q,r));
    return out;
}

// ==================== init ====================
int hub_init(HubCtx& c, const HubArgs& a){
    const Json& roots=c.cfg["roots"];
    if(roots.is_arr()){
        for(size_t i=0;i<roots.size();++i){
            const Json& r=roots[(int)i];
            std::string label=r["label"].as_str(), path=r["path"].as_str();
            if(label.empty()||path.empty())continue;
            c.db.run_params("INSERT INTO roots(label,path,added) VALUES(?,?,?) "
                "ON CONFLICT(label) DO UPDATE SET path=excluded.path",
                {hq(label),hq(path),hub_now_iso()});
        }
    }
    std::printf("数据库已初始化: %s\n", c.db_path.c_str());
    auto q=c.db.query("SELECT label,path FROM roots");
    for(size_t r=0;r<q.size();++r) std::printf("  root %s: %s\n", q.get(r,"label").c_str(), q.get(r,"path").c_str());
    return 0;
}

// ==================== root ====================
int hub_root(HubCtx& c, const HubArgs& a){
    std::string action=a.pos_at(0);
    if(action=="ls"){
        auto q=c.db.query("SELECT r.*, (SELECT COUNT(*) FROM files f WHERE f.root_id=r.id AND f.present=1) n, "
            "(SELECT COALESCE(SUM(size),0) FROM files f WHERE f.root_id=r.id AND f.present=1) s FROM roots r");
        for(size_t r=0;r<q.size();++r){
            std::printf("  %-12s %9s  %6s 个  %s\n", q.get(r,"label").c_str(),
                hub_fmt_size(q.get_int(r,"s")).c_str(), q.get(r,"n").c_str(), q.get(r,"path").c_str());
        }
        return 0;
    }
    if(action=="add"){
        std::string label=a.pos_at(1), p=a.get("path");
        if(label.empty()||p.empty()){ hub_err("需要 label 和 --path"); return 1; }
        // 用 u8path 判定，避免 norm_path 在 MSVC 下按 ACP 破坏中文
        std::string abs=p;
        std::replace(abs.begin(),abs.end(),'\\','/');
        std::error_code dec;
        bool okdir=fs::is_directory(u8path(abs),dec);
        if(!okdir){ std::printf("目录不存在: %s\n",abs.c_str()); return 0; }
        c.db.run_params("INSERT INTO roots(label,path,added) VALUES(?,?,?) ON CONFLICT(label) DO UPDATE SET path=excluded.path",
            {hq(label),hq(abs),hub_now_iso()});
        std::printf("已加入根目录 %s: %s\n下一步: projdb r scan\n",label.c_str(),abs.c_str());
        return 0;
    }
    if(action=="rm"){
        std::string label=a.pos_at(1);
        auto q=c.db.query_params("SELECT id FROM roots WHERE label=?",{hq(label)});
        if(!q.size()){ std::printf("无此根目录: %s\n",label.c_str()); return 0; }
        std::string id=q.get(0,"id");
        c.db.run_params("DELETE FROM files WHERE root_id=?",{id});
        c.db.run_params("DELETE FROM roots WHERE id=?",{id});
        std::printf("已移除（含其索引记录，原文件未动）\n");
        return 0;
    }
    hub_err("root 动作须为 ls/add/rm"); return 1;
}

// ==================== scan ====================
int hub_scan(HubCtx& c, const HubArgs& a){
    auto roots=c.db.query("SELECT * FROM roots");
    if(!roots.size()){ std::printf("没有配置根目录，先运行 projdb res init\n"); return 0; }
    bool full=a.has("full"), verbose=c.verbose||a.has("verbose");
    int64_t total_added=0,total_changed=0,total_missing=0;
    auto t0=std::chrono::steady_clock::now();

    for(size_t ri=0;ri<roots.size();++ri){
        std::string started=hub_now_iso();
        std::string base=roots.get(ri,"path");
        int64_t root_id=roots.get_int(ri,"id");
        std::string label=roots.get(ri,"label");
        if(!is_dir(base)){ std::printf("[!] 根目录不存在: %s\n",base.c_str()); continue; }

        std::map<std::string,HubFile> existing;
        auto ex=c.db.query_params("SELECT id,rel,size,mtime_ns,phash,fhash FROM files WHERE root_id=?",{std::to_string(root_id)});
        for(size_t r=0;r<ex.size();++r) existing[ex.get(r,"rel")]=hub_row(ex,r);

        std::set<std::string> seen;
        int64_t added=0,changed=0,nbytes=0,nfiles=0;

        std::error_code ec;
        fs::path basep=u8path(base);
        fs::recursive_directory_iterator it(basep,fs::directory_options::skip_permission_denied,ec), end;
        for(;it!=end;it.increment(ec)){
            std::error_code e2;
            if(it->is_directory(e2)) { if(path_u8(it->path().filename())==".git") it.disable_recursion_pending(); continue; }
            if(!it->is_regular_file(e2)) continue;
            std::string p=path_u8(it->path());
            std::string rel=path_u8(fs::relative(it->path(),basep,e2));
            while(!rel.empty()&&rel[0]=='/')rel.erase(rel.begin());
            std::replace(rel.begin(),rel.end(),'/','\\');
            uint64_t sz=it->file_size(e2);
            if(e2)continue;
            std::string ff=path_u8(it->path().filename());
            seen.insert(rel); nfiles++; nbytes+=(int64_t)sz;
            auto lwt=it->last_write_time(e2);
            auto mtime_ns=lwt.time_since_epoch().count();
            std::string mtime=ftime_iso(lwt);
            auto found=existing.find(rel);
            bool have=found!=existing.end();
            if(!full && have && found->second.size==(int64_t)sz && found->second.mtime_ns==(int64_t)mtime_ns){
                c.db.run_params("UPDATE files SET present=1, last_seen=? WHERE id=?",{hub_now_iso(),std::to_string(found->second.id)});
                if(verbose) std::printf("  = %9s  %s\n",hub_fmt_size((double)sz).c_str(),rel.c_str());
                continue;
            }
            std::string kind,domain,source;
            hub_classify(rel,ff,(int64_t)sz,p,kind,domain,source);
            std::string ph=partial_hash_impl(p,(int64_t)sz);
            std::string ext=path_ext(ff);
            int64_t fid=0;
            if(have){
                c.db.run_params("UPDATE files SET abspath=?,name=?,ext=?,size=?,mtime=?,mtime_ns=?,kind=?,domain=?,source=?,phash=?,fhash=NULL,present=1,last_seen=?,dup_group=NULL,dup_scope=NULL WHERE id=?",
                    {hq(p),hq(ff),hq(ext),std::to_string((int64_t)sz),
                     hq(mtime),std::to_string((int64_t)mtime_ns),hq(kind),hq(domain),hq(source),
                     hq(ph),hub_now_iso(),std::to_string(found->second.id)});
                changed++; fid=found->second.id;
            } else {
                c.db.run_params("INSERT INTO files(root_id,rel,abspath,name,ext,size,mtime,mtime_ns,kind,domain,source,phash,present,first_seen,last_seen) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,1,?,?)",
                    {std::to_string(root_id),hq(rel),hq(p),hq(ff),hq(ext),std::to_string((int64_t)sz),
                     hq(mtime),std::to_string((int64_t)mtime_ns),hq(kind),hq(domain),hq(source),
                     hq(ph),hub_now_iso(),hub_now_iso()});
                fid=c.db.last_insert_id(); added++;
            }
            if(verbose) std::printf("  + %9s  %s\n",hub_fmt_size((double)sz).c_str(),rel.c_str());
            if(ext==".zip"||ext==".jar"||ext==".apk"||ext==".nupkg")
                hub_index_zip_entries(c.db,fid,p);
        }
        int64_t missing=0;
        for(auto& kv:existing) if(!seen.count(kv.first)){
            c.db.run_params("UPDATE files SET present=0 WHERE id=?",{std::to_string(kv.second.id)});
            missing++;
        }
        auto secs=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();
        c.db.run_params("INSERT INTO scans(started,finished,root,nfiles,nbytes,added,changed,missing,seconds,note) VALUES(?,?,?,?,?,?,?,?,?,NULL)",
            {started,hub_now_iso(),hq(label),std::to_string(nfiles),std::to_string(nbytes),
             std::to_string(added),std::to_string(changed),std::to_string(missing),std::to_string(secs)});
        total_added+=added; total_changed+=changed; total_missing+=missing;
        std::printf("[scan] %s: %lld files / %s  +%lld ~%lld -%lld\n", label.c_str(),
            (long long)nfiles,hub_fmt_size((double)nbytes).c_str(),(long long)added,(long long)changed,(long long)missing);
    }
    int dup=hub_detect_dups(c.db);
    std::printf("[dup ] 发现 %d 个重复文件（按大小+首尾哈希）\n",dup);
    auto t1=std::chrono::steady_clock::now();
    hub_reindex_fts(c.db);
    double fts=std::chrono::duration<double>(std::chrono::steady_clock::now()-t1).count();
    auto cnt=c.db.query("SELECT COUNT(*) c FROM files WHERE present=1");
    std::printf("[fts ] 索引 %s 行 (%.1fs)\n",cnt.size()?cnt.get(0,"c").c_str():"0",fts);
    std::printf("总计 +%lld ~%lld -%lld\n",(long long)total_added,(long long)total_changed,(long long)total_missing);
    return 0;
}

// ==================== stat ====================
int hub_stat(HubCtx& c, const HubArgs& a){
    auto q=c.db.query("SELECT COUNT(*) n, COALESCE(SUM(size),0) s FROM files WHERE present=1");
    int64_t n=q.size()?q.get_int(0,"n"):0, sz=q.size()?q.get_int(0,"s"):0;
    if(c.json){
        Json j=Json::object(); j["ok"]=true; j["total_files"]=n; j["total_bytes"]=sz;
        for(const char* col:{"source","kind","domain"}){
            std::string key=std::string("by_")+col;
            Json m=Json::object();
            auto d=c.db.query(std::string("SELECT ")+col+" k, COUNT(*) n FROM files WHERE present=1 GROUP BY "+col);
            for(size_t r=0;r<d.size();++r){ std::string k=d.get(r,"k"); if(k.empty())k="-"; m[k]=d.get_int(r,"n"); }
            j[key]=m;
        }
        auto dup=c.db.query("SELECT COUNT(*) n, COALESCE(SUM(size),0) s FROM files WHERE present=1 AND dup_group IS NOT NULL AND dup_keep=0 AND dup_scope='cross'");
        j["reclaimable_dup_files"]=dup.size()?dup.get_int(0,"n"):0;
        j["reclaimable_dup_bytes"]=dup.size()?dup.get_int(0,"s"):0;
        hub_out(j); return 0;
    }
    std::error_code dsec;
    std::printf("资源总数 %lld 个 / %s   数据库 %s\n",(long long)n,hub_fmt_size((double)sz).c_str(),
        hub_fmt_size((double)fs::file_size(c.db_path,dsec)).c_str());
    std::printf("\n");
    for(auto& pair:std::vector<std::pair<const char*,const char*>>{{"source","来源"},{"kind","类型"},{"domain","领域"}}){
        std::printf("== %s\n",pair.second);
        auto d=c.db.query(std::string("SELECT ")+pair.first+" k, COUNT(*) n, SUM(size) s FROM files WHERE present=1 GROUP BY "+pair.first+" ORDER BY s DESC");
        std::vector<std::vector<std::string>> rows;
        for(size_t r=0;r<d.size();++r){ std::string k=d.get(r,"k"); if(k.empty())k="-";
            rows.push_back({k,d.get(r,"n"),hub_fmt_size((double)d.get_int(r,"s")).c_str()}); }
        hub_table({pair.second,"数量","体积"},rows,{false,true,true});
        std::printf("\n");
    }
    auto dup=c.db.query("SELECT COUNT(*) n, SUM(size) s FROM files WHERE present=1 AND dup_group IS NOT NULL AND dup_keep=0 AND dup_scope='cross'");
    std::printf("== 跨包重复可回收: %s 个 / %s\n",dup.size()?dup.get(0,"n").c_str():"0",hub_fmt_size(dup.size()?dup.get_int(0,"s"):0).c_str());
    auto inpk=c.db.query("SELECT COUNT(*) n, SUM(size) s FROM files WHERE present=1 AND dup_group IS NOT NULL AND dup_keep=0 AND dup_scope='pkg'");
    std::printf("== 包内重复（不占用额外空间，仅供了解）: %s 个 / %s\n",inpk.size()?inpk.get(0,"n").c_str():"0",hub_fmt_size(inpk.size()?inpk.get_int(0,"s"):0).c_str());
    auto last=c.db.query("SELECT * FROM scans ORDER BY id DESC LIMIT 1");
    if(last.size()) std::printf("== 上次扫描: %s  %s files  %s\n",last.get(0,"finished").c_str(),last.get(0,"nfiles").c_str(),hub_fmt_size((double)last.get_int(0,"nbytes")).c_str());
    return 0;
}

// ==================== ls ====================
int hub_ls(HubCtx& c, const HubArgs& a){
    std::vector<std::string> w,p;
    auto add=[&](const std::string& key,const char* clause){ if(a.has(key)){ w.push_back(clause); p.push_back(hq(a.get(key))); } };
    if(a.has("kind")){w.push_back("f.kind=?");p.push_back(hq(a.get("kind")));}
    if(a.has("domain")){w.push_back("f.domain=?");p.push_back(hq(a.get("domain")));}
    if(a.has("ext")){std::string e=a.get("ext");if(!e.empty()&&e[0]!='.')e="."+e;w.push_back("f.ext=?");p.push_back(hq(e));}
    if(a.has("source")){w.push_back("f.source=?");p.push_back(hq(a.get("source")));}
    if(a.has("origin")){w.push_back("f.origin=?");p.push_back(hq(a.get("origin")));}
    if(a.has("verified")){w.push_back("f.verified=1");}
    if(a.has("min-size")){w.push_back("f.size>=?");p.push_back(std::to_string((int64_t)(a.get_double("min-size")*1024*1024)));}
    if(a.has("since")){w.push_back("f.mtime>=?");p.push_back(hq(a.get("since")));}
    if(a.has("tag")){w.push_back("f.id IN (SELECT ft.file_id FROM file_tags ft JOIN tags t ON t.id=ft.tag_id WHERE t.name=?)");p.push_back(hq(a.get("tag")));}
    if(a.has("nodup")){w.push_back("(f.dup_group IS NULL OR f.dup_keep=1)");}
    std::string sql="SELECT f.* FROM files f WHERE f.present=1";
    if(!w.empty())sql+=" AND "+join(w," AND ");
    sql+=" ORDER BY f.size DESC LIMIT "+std::to_string(a.get_int("n",50));
    auto rows=query_files(c.db,sql,p);
    hub_qfmt(c,rows); return 0;
}

// ==================== find ====================
// UTF-8 字符数（Python len 语义）
static int utf8_chars(const std::string& s){
    int n=0; for(unsigned char c:s) if((c&0xC0)!=0x80) ++n; return n;
}

int hub_find(HubCtx& c, const HubArgs& a){
    std::string q=a.pos_at(0);
    int64_t n=a.get_int("n",50);
    std::vector<HubFile> rows;
    if(utf8_chars(q)>=3){
        std::string match="\""+replace_all(q,"\"","\"\"")+"\"";
        rows=query_files(c.db,"SELECT f.* FROM search s JOIN files f ON f.id=s.rowid WHERE search MATCH ? AND f.present=1 ORDER BY f.size DESC LIMIT ?",{hq(match),std::to_string(n)});
        if(rows.empty()){
            std::string like=hq("%"+q+"%");
            rows=query_files(c.db,"SELECT * FROM files WHERE present=1 AND (name LIKE ? OR rel LIKE ? OR note LIKE ?) ORDER BY size DESC LIMIT ?",{like,like,like,std::to_string(n)});
        }
    } else {
        std::string like=hq("%"+q+"%");
        rows=query_files(c.db,"SELECT * FROM files WHERE present=1 AND (name LIKE ? OR rel LIKE ? OR note LIKE ? OR id IN (SELECT file_id FROM archive_entries WHERE name LIKE ?)) ORDER BY size DESC LIMIT ?",{like,like,like,like,std::to_string(n)});
    }
    hub_qfmt(c,rows); return 0;
}

// ==================== get ====================
// r rm <id...>：软删除（present=0），文件本身不动
int hub_rm(HubCtx& c, const HubArgs& a){
    if(a.pos.empty()){ hub_err("用法: projdb r rm <id...>"); return 1; }
    int n=0, missing=0;
    for(const auto& raw: a.pos){
        std::string id=raw;
        auto ex=c.db.query_params("SELECT id FROM files WHERE id=?", {id});
        if(!ex.size()){ ++missing; continue; }
        if(c.db.run_params("UPDATE files SET present=0 WHERE id=?", {id})) ++n;
    }
    if(missing) std::printf("(%d 个 id 不存在，已跳过)\n", missing);
    if(c.json){ Json j=Json::object(); j["ok"]=true; j["removed"]=n; hub_out(j); }
    else std::printf("已标记移除 %d 条（present=0，文件未删）\n", n);
    return 0;
}

int hub_get(HubCtx& c, const HubArgs& a){
    std::string ref=a.pos_at(0);
    HubFile f;
    if(!hub_resolve_ref(c.db,ref,&f)){
        hub_err("未找到: "+ref);
        if(!c.json) std::printf("未找到 %s\n",ref.c_str());
        return 0;
    }
    Json card=hub_get_card(c,f,(int)a.get_int("entries",20));
    if(c.json){ Json j=Json::object(); j["ok"]=true;
        for(auto& kv:card.items()) j[kv.first]=kv.second;
        hub_out(j);
    } else {
        const char* keys[]={"id","name","path","size","kind","domain","source","origin","confidence","verified","note","tags","dup_group"};
        for(auto* k:keys) std::printf("%-14s %s\n",k,card[k].as_str().c_str());
        const Json& ents=card["archive_entries"];
        if(ents.is_arr()&&ents.size()){
            std::printf("archive_entries (%zu):\n",ents.size());
            for(size_t i=0;i<ents.size();++i) std::printf("   %s\n",ents[(int)i]["name"].as_str().c_str());
        }
    }
    return 0;
}

// ==================== show ====================
int hub_show(HubCtx& c, const HubArgs& a){
    std::string id=a.pos_at(0);
    auto q=c.db.query_params("SELECT * FROM files WHERE id=?",{hq(id)});
    if(!q.size()){ std::printf("未找到 id %s\n",id.c_str()); return 0; }
    HubFile f=hub_row(q,0);
    auto cols=q.cols;
    for(auto& col:cols) std::printf("%-12s %s\n",col.c_str(),q.get(0,col).c_str());
    auto tags=c.db.query_params("SELECT t.name FROM file_tags ft JOIN tags t ON t.id=ft.tag_id WHERE ft.file_id=?",{id});
    std::string tagline; for(size_t r=0;r<tags.size();++r){if(r)tagline+=" ";tagline+=tags.get(r,"name");}
    std::printf("%-12s %s\n","tags",tagline.c_str());
    if(!f.dup_group.empty()){
        auto sibs=c.db.query_params("SELECT id,rel FROM files WHERE dup_group=? AND id<>?",{hq(f.dup_group),id});
        if(sibs.size()){
            std::printf("重复项:\n");
            for(size_t r=0;r<sibs.size();++r) std::printf("  #%s  %s\n",sibs.get(r,"id").c_str(),sibs.get(r,"rel").c_str());
        }
    }
    auto ents=c.db.query_params("SELECT COUNT(*) c, SUM(usize) s FROM archive_entries WHERE file_id=?",{id});
    if(ents.size()&&ents.get_int(0,"c")>0){
        std::printf("归档内容: %lld 个条目 / %s\n",(long long)ents.get_int(0,"c"),hub_fmt_size((double)ents.get_int(0,"s")).c_str());
        auto list=c.db.query_params("SELECT name,usize FROM archive_entries WHERE file_id=? LIMIT ?",{id,std::to_string(a.get_int("entries",20))});
        for(size_t r=0;r<list.size();++r) std::printf("   %9s  %s\n",hub_fmt_size((double)list.get_int(r,"usize")).c_str(),list.get(r,"name").c_str());
    }
    return 0;
}

// ==================== dup ====================
int hub_dup(HubCtx& c, const HubArgs& a){
    int64_t n=a.get_int("n",30);
    std::string scope=a.has("all")?"1=1":"dup_scope='cross'";
    auto groups=c.db.query("SELECT dup_group, COUNT(*) n, SUM(size) s, MAX(size) unit FROM files "
        "WHERE present=1 AND dup_group IS NOT NULL AND "+scope+" GROUP BY dup_group HAVING n>1 ORDER BY s DESC LIMIT "+std::to_string(n));
    int64_t waste=0;
    for(size_t g=0;g<groups.size();++g){
        std::string dg=hq(groups.get(g,"dup_group"));
        auto rows=c.db.query_params("SELECT id,rel,size,dup_keep,source,dup_scope FROM files WHERE dup_group=?",{dg});
        int64_t unit=groups.get_int(g,"unit"), sum=groups.get_int(g,"s");
        std::string sc=rows.size()?rows.get(0,"dup_scope"):"";
        int64_t w=sc=="cross"?sum-unit:0; waste+=w;
        std::printf("\n[%s] %s 份 · 单份 %s · %s\n",groups.get(g,"dup_group").c_str(),groups.get(g,"n").c_str(),
            hub_fmt_size((double)unit).c_str(), w?("可省 "+hub_fmt_size((double)w)).c_str():"包内重复，无额外占用");
        for(size_t r=0;r<rows.size();++r)
            std::printf("   %s  #%-5s %9s  %s\n", rows.get_int(r,"dup_keep")?"KEEP":"DROP",
                rows.get(r,"id").c_str(),hub_fmt_size((double)rows.get_int(r,"size")).c_str(),rows.get(r,"rel").c_str());
    }
    std::printf("\n合计可回收（跨包重复副本）: %s\n",hub_fmt_size((double)waste).c_str());
    return 0;
}

// 归一化包名：去扩展名、去 (数字) 副本后缀、去前导序号、去空格、小写
static std::string norm_name(std::string s){
    size_t dot=s.find_last_of('.'); if(dot!=std::string::npos && dot>0) s=s.substr(0,dot);
    s=std::regex_replace(s,std::regex("\\(\\d+\\)"),"");
    s=std::regex_replace(s,std::regex("^\\d+[.\\-_ ]+"),"");
    s=std::regex_replace(s,std::regex("\\s+"),"");
    return to_lower_ascii(s);
}
struct PairRow{ int64_t zip_id,zip_size,dir_files,dir_size,entries; int copies; std::string zip_rel,dir; };
static std::vector<PairRow> detect_pairs(Db& db){
    auto zips=db.query("SELECT id,rel,size,name FROM files WHERE present=1 AND kind='archive' AND ext='.zip'");
    struct DirAgg{int64_t s=0,files=0;std::string dir;std::vector<size_t> zips;};
    std::map<std::string,DirAgg> dirs;
    auto dq=db.query("SELECT rel, COUNT(*) n, SUM(size) s FROM files WHERE present=1 AND source='msg_file' GROUP BY rel");
    for(size_t r=0;r<dq.size();++r){
        auto segs=split(dq.get(r,"rel"),'\\');
        if(!segs.empty()&&to_lower_ascii(segs[0]).rfind("wxid_",0)==0) segs.erase(segs.begin());
        if(segs.size()<5) continue;
        std::string pkg=segs[3];
        if(!path_ext(pkg).empty()) continue;
        std::string key=norm_name(pkg);
        auto& d=dirs[key];
        d.s+=dq.get_int(r,"s"); d.files+=dq.get_int(r,"n");
        if(d.dir.empty()) d.dir=join(std::vector<std::string>(segs.begin(),segs.begin()+4),"\\");
    }
    for(size_t i=0;i<zips.size();++i){ auto key=norm_name(zips.get(i,"name")); if(dirs.count(key)) dirs[key].zips.push_back(i); }
    std::vector<PairRow> out;
    for(auto& kv:dirs){
        if(kv.second.zips.empty())continue;
        size_t zi=kv.second.zips[0];
        auto ec=db.query_params("SELECT COUNT(*) c FROM archive_entries WHERE file_id=?",{zips.get(zi,"id")});
        PairRow p;
        p.zip_id=zips.get_int(zi,"id"); p.zip_rel=zips.get(zi,"rel"); p.zip_size=zips.get_int(zi,"size");
        p.copies=(int)kv.second.zips.size(); p.dir=kv.second.dir; p.dir_files=kv.second.files;
        p.dir_size=kv.second.s; p.entries=ec.size()?ec.get_int(0,"c"):0;
        out.push_back(p);
    }
    std::sort(out.begin(),out.end(),[](const PairRow&a,const PairRow&b){return a.dir_size>b.dir_size;});
    return out;
}

// ==================== pairs ====================
int hub_pairs(HubCtx& c, const HubArgs& a){
    auto pairs=detect_pairs(c.db);
    int64_t waste=0; for(auto& p:pairs) waste+=p.dir_size;
    std::vector<std::vector<std::string>> rows;
    for(auto& p:pairs){
        auto ds=split(p.dir,'\\');
        std::string tail=ds.empty()?p.dir:ds.back();
        if(tail.size()>40)tail=tail.substr(0,40);
        rows.push_back({"#"+std::to_string(p.zip_id),hub_fmt_size((double)p.zip_size)+(p.copies>1?"*":""),
            std::to_string(p.entries),tail,std::to_string(p.dir_files),hub_fmt_size((double)p.dir_size)});
    }
    hub_table({"id","压缩包","包内条目","解压目录","目录文件数","目录体积"},rows,{true,true,true,false,true,true});
    std::printf("\n压缩包 + 解压目录并存：%zu 组，解压目录合计 %s\n",pairs.size(),hub_fmt_size((double)waste).c_str());
    bool multic=false; for(auto& p:pairs) if(p.copies>1)multic=true;
    if(multic) std::printf("* 表示这个目录同时存在多份压缩包副本\n");
    std::printf("（解压目录内容与压缩包重复，保留其一即可）\n");
    return 0;
}

// ==================== bundles ====================
int hub_bundles(HubCtx& c, const HubArgs& a){
    auto q=c.db.query("SELECT f.id,f.name,f.rel,f.size,COUNT(a.id) n,SUM(a.usize) us FROM files f "
        "JOIN archive_entries a ON a.file_id=f.id WHERE f.present=1 GROUP BY f.id HAVING n>="+std::to_string(a.get_int("min-entries",1))+" ORDER BY f.size DESC");
    std::vector<std::vector<std::string>> rows;
    for(size_t r=0;r<q.size();++r){
        std::string name=q.get(r,"name"); if(name.size()>56)name=name.substr(0,56);
        rows.push_back({q.get(r,"id"),hub_fmt_size((double)q.get_int(r,"size")),q.get(r,"n"),
            hub_fmt_size((double)q.get_int(r,"us")),name});
    }
    hub_table({"id","体积","条目数","解压后","包名"},rows,{true,true,true,true,false});
    return 0;
}

// ==================== items ====================
int hub_items(HubCtx& c, const HubArgs& a){
    struct Agg{int64_t s=0;int n=0;std::set<std::string> doms,kinds;std::string mtime,top,source;int64_t top_size=-1;};
    std::map<std::string,Agg> agg;
    auto rows=c.db.query("SELECT id,rel,name,size,domain,kind,mtime,source FROM files WHERE present=1");
    for(size_t r=0;r<rows.size();++r){
        std::string src=rows.get(r,"source");
        std::string key=package_of_impl(rows.get(r,"rel"),src);
        auto& g=agg[key];
        g.n++; g.s+=rows.get_int(r,"size");
        g.doms.insert(rows.get(r,"domain")); g.kinds.insert(rows.get(r,"kind"));
        if(g.source.empty())g.source=src;
        std::string mt=rows.get(r,"mtime"); if(mt>g.mtime)g.mtime=mt;
        int64_t sz=rows.get_int(r,"size");
        if(sz>g.top_size){g.top_size=sz;g.top=rows.get(r,"name");}
    }
    std::vector<std::pair<std::string,Agg*>> order;
    for(auto& kv:agg) order.push_back({kv.first,&kv.second});
    std::sort(order.begin(),order.end(),[](const std::pair<std::string,Agg*>&x,const std::pair<std::string,Agg*>&y){return x.second->s>y.second->s;});
    std::vector<std::vector<std::string>> data;
    for(auto& kv:order){
        Agg& g=*kv.second;
        if(a.has("domain")&&!g.doms.count(a.get("domain")))continue;
        if(a.has("min-size")&&g.s<(int64_t)(a.get_double("min-size")*1024*1024))continue;
        auto ds=split(kv.first,'\\'); std::string label=ds.empty()?kv.first:ds.back();
        if(g.n>1&&!g.top.empty()){
            size_t dot=g.top.find_last_of('.'); std::string stem=dot?g.top.substr(0,dot):g.top;
            label=(g.top_size>=g.s*0.95)?stem:(label+"\\");
        }
        if(label.size()>52)label=label.substr(0,52);
        std::string doms; for(auto& d:g.doms){if(!doms.empty())doms+="/";doms+=d;} if(doms.size()>18)doms=doms.substr(0,18);
        std::string kinds; for(auto& k:g.kinds){if(!kinds.empty())kinds+="/";kinds+=k;} if(kinds.size()>14)kinds=kinds.substr(0,14);
        std::string date=g.mtime.size()>=10?g.mtime.substr(0,10):g.mtime;
        data.push_back({std::to_string(g.n),hub_fmt_size((double)g.s),date,doms,kinds,label,g.source});
        if((int64_t)data.size()>=a.get_int("n",60))break;
    }
    hub_table({"文件","合计","最新","领域","类型","条目","来源"},data,{true,true,false,false,false,false,false});
    return 0;
}

// ==================== tag ====================
int hub_tag(HubCtx& c, const HubArgs& a){
    std::string action=a.pos_at(0);
    if(action=="ls"){
        auto q=c.db.query("SELECT t.id,t.name,COUNT(ft.file_id) n,SUM(f.size) s FROM tags t "
            "LEFT JOIN file_tags ft ON ft.tag_id=t.id LEFT JOIN files f ON f.id=ft.file_id AND f.present=1 "
            "GROUP BY t.id ORDER BY t.name");
        std::vector<std::vector<std::string>> rows;
        for(size_t r=0;r<q.size();++r)
            rows.push_back({q.get(r,"id"),q.get(r,"name"),q.size()?q.get(r,"n"):"0",hub_fmt_size((double)q.get_int(r,"s"))});
        hub_table({"id","标签","文件数","体积"},rows,{true,false,true,true});
        return 0;
    }
    std::vector<int64_t> ids;
    std::string idcsv=a.get("ids");
    if(!idcsv.empty()) for(auto& s:split(idcsv,',')){ try{ids.push_back(std::stoll(s));}catch(...){} }
    if(a.has("query")){
        std::string like=hq("%"+a.get("query")+"%");
        auto q=c.db.query_params("SELECT id FROM files WHERE present=1 AND (name LIKE ? OR rel LIKE ?)",{like,like});
        for(size_t r=0;r<q.size();++r)ids.push_back(q.get_int(r,"id"));
    }
    if(ids.empty()){ std::printf("需要 --ids 或 --query\n"); return 0; }
    std::string tag=a.pos_at(1);
    if(tag.empty()){ hub_err("需要标签名"); return 1; }
    if(action=="add"||action=="rm"){
        c.db.run_params("INSERT OR IGNORE INTO tags(name,created) VALUES(?,?)",{hq(tag),hub_now_iso()});
        auto q=c.db.query_params("SELECT id FROM tags WHERE name=?",{hq(tag)});
        if(!q.size())return 0;
        std::string tid=q.get(0,"id");
        for(int64_t fid:ids){
            if(action=="add")c.db.run_params("INSERT OR IGNORE INTO file_tags(file_id,tag_id) VALUES(?,?)",{std::to_string(fid),tid});
            else c.db.run_params("DELETE FROM file_tags WHERE file_id=? AND tag_id=?",{std::to_string(fid),tid});
        }
        std::printf("%s %s: %zu 个文件\n",action.c_str(),tag.c_str(),ids.size());
    }
    return 0;
}

// ==================== note ====================
int hub_note(HubCtx& c, const HubArgs& a){
    std::string id=a.pos_at(0), text=a.pos_at(1);
    c.db.run_params("UPDATE files SET note=?, origin='human', verified=1 WHERE id=?",{hq(text),hq(id)});
    std::printf("#%s 备注已更新（origin=human, verified=1）\n",id.c_str());
    return 0;
}

// ==================== set ====================
int hub_set(HubCtx& c, const HubArgs& a){
    std::string id=a.pos_at(0);
    auto q=c.db.query_params("SELECT origin FROM files WHERE id=?",{hq(id)});
    if(!q.size()){ std::printf("未找到 id %s\n",id.c_str()); return 0; }
    std::string origin=a.has("human")?"human":"ai";
    if(origin=="ai"&&q.get(0,"origin")=="human"&&!a.has("force")){
        std::printf("#%s 已有人工判断（origin=human），AI 不覆盖；如要强制请加 --force\n",id.c_str()); return 0;
    }
    std::vector<std::string> fields,vals;
    if(a.has("note")){fields.push_back("note=?");vals.push_back(a.get("note"));}
    if(a.has("domain")){fields.push_back("domain=?");vals.push_back(a.get("domain"));}
    if(a.has("confidence")){fields.push_back("confidence=?");vals.push_back(std::to_string(a.get_double("confidence")));}
    if(a.has("verified")){fields.push_back("verified=?");vals.push_back(std::to_string(a.get_int("verified")));}
    if(fields.empty()){ std::printf("需要至少写一个字段：--note / --domain / --confidence / --verified\n"); return 0; }
    fields.push_back("origin=?");vals.push_back(origin);
    vals.push_back(id);
    c.db.run_params("UPDATE files SET "+join(fields,", ")+" WHERE id=?", vals);
    std::printf("#%s 已更新 origin=%s\n",id.c_str(),origin.c_str());
    return 0;
}

// ==================== stash ====================
int hub_stash(HubCtx& c, const HubArgs& a){
    std::string dest=a.get("to");
    if(dest.empty()){ hub_err("需要 --to"); return 1; }
    if(dest.size()>=2&&dest[1]==':') dest=norm_path(dest);
    else dest=(c.root_dir.empty()?c.exe_dir:c.root_dir)+"/"+dest;
    std::string idcsv=a.pos_at(0);
    int copied=0;
    for(auto& sid:split(idcsv,',')){
        auto q=c.db.query_params("SELECT * FROM files WHERE id=?",{hq(sid)});
        if(!q.size()){ std::printf("  ! 无此 id %s\n",sid.c_str()); continue; }
        HubFile f=hub_row(q,0);
        if(!is_file(f.abspath)){ std::printf("  ! 源文件缺失 %s\n",f.abspath.c_str()); continue; }
        std::string sub=(f.domain.empty()?"unsorted":f.domain)+"/"+(f.mtime.size()>=7?f.mtime.substr(0,7):"unknown");
        std::string outdir=dest+"/"+sub;
        make_dirs(outdir);
        std::string target=outdir+"/"+f.name;
        int guard=0;
        while(is_file(target)&&guard<1000){
            size_t dot=f.name.find_last_of('.');
            std::string stem=dot?f.name.substr(0,dot):f.name, ext=dot?f.name.substr(dot):"";
            target=outdir+"/"+stem+"__"+f.name+"_"+sid+ext; guard++;
        }
        { std::ifstream src(f.abspath,std::ios::binary); std::ofstream dst(target,std::ios::binary); dst<<src.rdbuf(); }
        std::error_code sec;
        int64_t tsz=(int64_t)fs::file_size(target,sec);
        std::string ph=partial_hash_impl(target,tsz);
        bool ok=!ph.empty()&&ph==f.phash; copied++;
        std::printf("  %s #%s %9s -> %s\n",ok?"OK ":"BAD",sid.c_str(),hub_fmt_size((double)f.size).c_str(),
            path_u8(fs::relative(u8path(target),u8path(dest),sec)).c_str());
    }
    std::printf("测试归档完成: %d 个 -> %s（原文件未改动）\n",copied,dest.c_str());
    return 0;
}

// ==================== report ====================
int hub_report(HubCtx& c, const HubArgs& a){
    std::string rdir=c.cfg["reports"].as_str(); if(rdir.empty())rdir="reports";
    if(rdir.size()<2||rdir[1]!=':') rdir=(c.root_dir.empty()?c.exe_dir:c.root_dir)+"/"+rdir;
    make_dirs(rdir);
    std::vector<std::string> L;
    auto q=c.db.query("SELECT COUNT(*) n, COALESCE(SUM(size),0) s FROM files WHERE present=1");
    int64_t n=q.size()?q.get_int(0,"n"):0,sz=q.size()?q.get_int(0,"s"):0;
    auto dup=c.db.query("SELECT COUNT(*) n, COALESCE(SUM(size),0) s FROM files WHERE present=1 AND dup_group IS NOT NULL AND dup_keep=0 AND dup_scope='cross'");
    auto appdb=c.db.query("SELECT COALESCE(SUM(size),0) s FROM files WHERE present=1 AND source='appdata'");
    L.push_back("# 本地资源总览"); L.push_back("");
    L.push_back("- 生成时间："+hub_now_iso());
    L.push_back("- 数据库：`"+c.db_path+"`");
    L.push_back("- 资源：**"+std::to_string(n)+"** 个 / **"+hub_fmt_size((double)sz)+"**");
    L.push_back("- 重复副本可回收：**"+hub_fmt_size((double)dup.get_int(0,"s"))+"**（"+dup.get(0,"n")+" 个）");
    L.push_back("- 微信自身数据（db/config/表情缓存）："+hub_fmt_size((double)appdb.get_int(0,"s")));
    L.push_back(""); L.push_back("> 扫描是只读的：不移动、不改名、不删除任何原始文件。"); L.push_back("");
    for(auto& pair:std::vector<std::pair<const char*,const char*>>{{"source","来源"},{"kind","类型"},{"domain","领域"}}){
        std::string title=pair.second;
        L.push_back("## "+title); L.push_back("");
        L.push_back("| "+title+" | 数量 | 体积 |"); L.push_back("|---|---:|---:|");
        auto d=c.db.query(std::string("SELECT ")+pair.first+" k, COUNT(*) n, SUM(size) s FROM files WHERE present=1 GROUP BY "+pair.first+" ORDER BY s DESC");
        for(size_t r=0;r<d.size();++r){std::string k=d.get(r,"k");if(k.empty())k="-";
            L.push_back("| "+k+" | "+d.get(r,"n")+" | "+hub_fmt_size((double)d.get_int(r,"s"))+" |");}
        L.push_back("");
    }
    L.push_back("## 大文件 Top 40"); L.push_back("");
    L.push_back("| # | 体积 | 日期 | 领域 | 文件 |"); L.push_back("|---:|---:|---|---|---|");
    auto top=c.db.query("SELECT id,size,mtime,domain,rel FROM files WHERE present=1 AND (dup_group IS NULL OR dup_keep=1) ORDER BY size DESC LIMIT 40");
    for(size_t r=0;r<top.size();++r){std::string dt=top.get(r,"mtime").substr(0,std::min<size_t>(10,top.get(r,"mtime").size()));
        L.push_back("| "+top.get(r,"id")+" | "+hub_fmt_size((double)top.get_int(r,"size"))+" | "+dt+" | "+top.get(r,"domain")+" | `"+top.get(r,"rel")+"` |");}
    L.push_back("");
    L.push_back("## 重复文件组（可回收空间）"); L.push_back("");
    L.push_back("只列跨包重复：同一开发包内部的同名文件不算可回收空间。"); L.push_back("");
    auto dg=c.db.query("SELECT dup_group, COUNT(*) n, SUM(size) s, MAX(size) unit FROM files WHERE present=1 AND dup_group IS NOT NULL AND dup_scope='cross' GROUP BY dup_group HAVING n>1 ORDER BY s DESC LIMIT 40");
    if(!dg.size()){L.push_back("（无）");L.push_back("");}
    for(size_t g=0;g<dg.size();++g){
        int64_t save=dg.get_int(g,"s")-dg.get_int(g,"unit");
        L.push_back("### "+dg.get(g,"dup_group")+" · "+dg.get(g,"n")+" 份 · 可省 "+hub_fmt_size((double)save));
        auto rows=c.db.query_params("SELECT id,rel,dup_keep FROM files WHERE dup_group=?",{hq(dg.get(g,"dup_group"))});
        for(size_t r=0;r<rows.size();++r)
            L.push_back(std::string("- ")+(rows.get_int(r,"dup_keep")?"**保留**":"可删")+" `#"+rows.get(r,"id")+"` `"+rows.get(r,"rel")+"`");
        L.push_back("");
    }
    L.push_back("## 压缩包与解压目录并存"); L.push_back("");
    auto pairs=detect_pairs(c.db);
    if(pairs.empty()){L.push_back("（无）");}
    else{
        L.push_back("| 压缩包 | 包内条目 | 解压目录 | 目录文件数 | 目录体积 |"); L.push_back("|---|---:|---|---:|---:|");
        int64_t sum=0; for(auto&p:pairs)sum+=p.dir_size;
        for(auto&p:pairs)
            L.push_back("| #"+std::to_string(p.zip_id)+" `"+p.zip_rel+"` | "+std::to_string(p.entries)+" | `"+p.dir+"` | "+std::to_string(p.dir_files)+" | "+hub_fmt_size((double)p.dir_size)+" |");
        L.push_back(""); L.push_back("解压目录合计 "+hub_fmt_size((double)sum)+"，与压缩包内容重复，可只保留其一。");
    }
    L.push_back("");
    std::string out=rdir+"/资源总览.md";
    { std::ofstream f(out,std::ios::binary); for(auto& line:L){ f.write(line.data(),line.size()); f.put('\n'); } }
    std::printf("报表已生成: %s (%zu 行)\n",out.c_str(),L.size());
    return 0;
}

// ==================== 参数解析 ====================
static const std::set<std::string> kHubFlags = {
    "json","verbose","v","full","verified","nodup","all","human","force","dry"
};

static HubArgs parse_hub(int argc, char** argv, int start){
    HubArgs a;
    bool cmd_set=false;
    for(int i=start;i<argc;++i){
        std::string s=argv[i];
        if(s.size()>1&&s[0]=='-'){
            std::string k=s;
            while(!k.empty()&&k[0]=='-')k.erase(k.begin());
            if(kHubFlags.count(k)){ a.flag.insert(k); if(k=="v")a.flag.insert("verbose"); continue; }
            std::string val;
            if(i+1<argc){ val=argv[++i]; }
            a.opt[k]=val;
        } else if(!cmd_set){ a.cmd=s; cmd_set=true; }
        else a.pos.push_back(s);
    }
    a.json=a.flag.count("json")>0;
    { const char* env=std::getenv("RESOURCE_JSON"); if(env&&std::string(env)=="1")a.json=true; }
    if(a.opt.count("db"))a.db=a.opt["db"];
    return a;
}

// ==================== 入口 ====================
int cmd_hub(int argc, char** argv){
    HubArgs a=parse_hub(argc,argv,2);   // argv[0]=exe, argv[1]="res"
    if(a.cmd.empty()||a.cmd=="help"||a.has("help")){
        std::printf("resource-hub（文件资源库）— 用法：projdb res <命令> [选项]\n"
            "  init | root <ls|add|rm> | scan [-v] [--full] | stat | ls [--kind --domain --ext --source --min-size --origin --verified --since --tag --nodup -n]\n"
            "  find <词> [-n] | get <ref> [--entries] | show <id> | dup [-n] [--all] | pairs | bundles [--min-entries]\n"
            "  items [--domain --min-size -n] | tag <ls|add|rm> [标签] [--ids --query] | note <id> <文本>\n"
            "  set <id> [--note --domain --confidence --verified --human --force] | stash <ids> --to <目录> | rm <id...> | report\n"
            "全局：--json  --db <路径>  （环境变量 RESOURCE_DB / RESOURCE_JSON）\n");
        return 0;
    }
    HubCtx c;
    c.json=a.json; c.verbose=a.flag.count("verbose")>0;
    // exe 在 <root>/build/，项目根为 exe 目录的上级；config/schema/data 都锚定项目根
    std::string exe=argc>0?argv[0]:"";
    size_t slash=exe.find_last_of("/\\");
    std::string exe_dir=(slash==std::string::npos)?".":exe.substr(0,slash);
    c.exe_dir=exe_dir;                                   // 保留 exe 目录（报表等用）
    std::string root_dir=exe_dir+"/..";                  // 项目根
    // 若已直接从根运行（exe 不在 build/），回退为 exe_dir
    if(!is_file(root_dir+"/config.json")) root_dir=exe_dir;
    hub_set_root(c, root_dir);
    c.cfg=hub_load_cfg(root_dir);
    c.db_path=hub_resolve_db(c,a.db);
    // schema 定位
    std::string schema;
    for(auto& cand:{root_dir+"/schema/resource.sql", c.exe_dir+"/../schema/resource.sql",
                     c.exe_dir+"/schema/resource.sql", std::string("schema/resource.sql")}){
        if(is_file(cand)){schema=norm_path(cand);break;}
    }
    if(schema.empty()){ hub_err("resource.sql not found"); return 1; }
    std::string err;
    if(!hub_connect(c,schema,&err)){ hub_err("open db failed: "+err); return 1; }

    try{
        if(a.cmd=="init")return hub_init(c,a);
        if(a.cmd=="root")return hub_root(c,a);
        if(a.cmd=="scan")return hub_scan(c,a);
        if(a.cmd=="stat")return hub_stat(c,a);
        if(a.cmd=="ls")return hub_ls(c,a);
        if(a.cmd=="find")return hub_find(c,a);
        if(a.cmd=="get")return hub_get(c,a);
        if(a.cmd=="show")return hub_show(c,a);
        if(a.cmd=="dup")return hub_dup(c,a);
        if(a.cmd=="pairs")return hub_pairs(c,a);
        if(a.cmd=="bundles")return hub_bundles(c,a);
        if(a.cmd=="items")return hub_items(c,a);
        if(a.cmd=="tag")return hub_tag(c,a);
        if(a.cmd=="note")return hub_note(c,a);
        if(a.cmd=="set")return hub_set(c,a);
        if(a.cmd=="rm")return hub_rm(c,a);
        if(a.cmd=="stash")return hub_stash(c,a);
        if(a.cmd=="report")return hub_report(c,a);
    } catch(const std::exception& e){
        hub_err(std::string("exception: ")+e.what()); return 1;
    }
    hub_err("unknown res command: "+a.cmd); return 1;
}

} // namespace projdb
