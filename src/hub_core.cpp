// hub_core.cpp —— resource-hub C++ 核心：配置/路径/分类/哈希/扫描/重复/FTS/行转换
#include "hub.hpp"
#include "common.hpp"
#include "textproc.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <regex>
#include <chrono>
#include <ctime>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <map>
#include <set>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;
using namespace prodb;

namespace prodb {

// ---------------- 输出 / 格式化（hub_cmd 提供实现，这里声明已在 hpp） ----------------

// ---------------- 配置 ----------------
Json hub_load_cfg(const std::string& exe_dir) {
    std::string p = exe_dir + "/config.json";
    auto txt = read_file(p);
    if (!txt) return Json::object();
    auto j = Json::parse(*txt);
    return j ? *j : Json::object();
}

std::string hub_resolve_db(const HubCtx& c, const std::string& override) {
    std::string p = override;
    if (p.empty()) {
        const char* env = std::getenv("RESOURCE_DB");
        if (env && *env) p = env;
    }
    if (p.empty()) {
        const Json& j = c.cfg["db"];
        if (j.is_str() && !j.as_str().empty()) p = j.as_str();
    }
    if (p.empty()) p = "data/resource.db";
    if (p.size() >= 2 && p[1] == ':') return p;   // Windows 绝对路径原样交给 sqlite（避免 norm_path 按 ACP 破坏中文）
    if (!p.empty() && p[0] == '/') return p;
    const std::string& base = c.root_dir.empty() ? c.exe_dir : c.root_dir;
    return base + "/" + p;
}

bool hub_connect(HubCtx& c, const std::string& schema_path, std::string* err) {
    if (!c.db.open(c.db_path, err)) return false;
    if (!c.db.apply_schema_file(schema_path)) {
        if (err) *err = "apply resource schema failed: " + c.db.last_error();
        return false;
    }
    hub_migrate(c.db);
    return true;
}

void hub_migrate(Db& db) {
    static const std::vector<std::pair<std::string, std::string>> cols = {
        {"dup_scope", "TEXT"}, {"note", "TEXT"},
        {"origin", "TEXT NOT NULL DEFAULT 'scan'"},
        {"confidence", "REAL NOT NULL DEFAULT 0"},
        {"verified", "INTEGER NOT NULL DEFAULT 0"},
    };
    auto have = db.query("PRAGMA table_info(files)");
    std::set<std::string> names;
    for (size_t r = 0; r < have.size(); ++r) names.insert(have.get(r, "name"));
    for (auto& col : cols) {
        if (!names.count(col.first))
            db.run("ALTER TABLE files ADD COLUMN " + col.first + " " + col.second);
    }
}

// ---------------- 分类规则（对齐 res.py） ----------------
static const std::map<std::string, std::string> kExtKind = {
    {".jpg","image"},{".jpeg","image"},{".png","image"},{".webp","image"},{".gif","image"},{".bmp","image"},{".ico","image"},{".heic","image"},
    {".mp4","video"},{".mkv","video"},{".mov","video"},{".avi","video"},{".flv","video"},
    {".mp3","audio"},{".wav","audio"},{".m4a","audio"},{".flac","audio"},{".aac","audio"},
    {".pdf","doc"},{".doc","doc"},{".docx","doc"},{".xls","doc"},{".xlsx","doc"},{".ppt","doc"},{".pptx","doc"},{".md","doc"},{".txt","doc"},{".rtf","doc"},{".csv","doc"},{".readme","doc"},
    {".zip","archive"},{".7z","archive"},{".rar","archive"},{".gz","archive"},{".tar","archive"},{".apk","archive"},{".jar","archive"},{".nupkg","archive"},
    {".cpp","code"},{".c","code"},{".h","code"},{".hpp","code"},{".py","code"},{".cs","code"},{".js","code"},{".ts","code"},{".java","code"},{".ui","code"},
    {".vbp","code"},{".frm","code"},{".bas","code"},{".dsp","code"},{".dsw","code"},{".vcxproj","code"},{".sln","code"},{".pro","code"},{".qrc","code"},{".rc","code"},
    {".db","data"},{".sqlite","data"},{".sdf","data"},{".db-wal","data"},{".db-shm","data"},{".mmkv","data"},{".sqlite-wal","data"},
    {".xml","config"},{".json","config"},{".yaml","config"},{".yml","config"},{".ini","config"},{".toml","config"},{".dat","wxdata"},
    {".dll","binary"},{".exe","binary"},{".ocx","binary"},{".so","binary"},
    {".obj","build"},{".pch","build"},{".ipch","build"},{".pdb","build"},{".ilk","build"},{".tlog","build"},{".lib","build"},{".a","build"},
    {".o","build"},{".dcu","build"},{".idb","build"},{".plg","build"},{".ncb","build"},{".opt","build"},{".aps","build"},{".clw","build"},
    {".class","build"},{".dcr","build"},{".res","build"},{".resources","build"},{".exp","build"},{".cache","build"},{".log","build"},{".ilk2","build"},
    {".manifest","build"},{".lastbuildstate","build"},{".scc","build"},{".frx","build"},{".vbw","build"},{".suo","build"},{".user","build"},
    {".thumb","thumb"},{".material","config"},
};

struct DomainRule { const char* domain; std::vector<std::string> kws; };
static const std::vector<DomainRule> kDomainRules = {
    {"hardware", {"rfid","ic卡","读写器","读卡器","写卡","串口","rs232","rs485","xk600","xk610","mcu","单片机","stm32","k230","激光","laser","14443","15693","ultralight","s50","s70","em4135","天线","扫描枪","hid转换","kvm","modbus","can总线","pcb","原理图","通讯协议","通信协议","module","ch9350","3310"}},
    {"academic", {"论文","作业","课程","考试","实验报告","开题","答辩","综述","毕设","文献","paper","simfir","mowa","专业2027","同学录","大模型","unity_新版本"}},
    {"product", {"prd","需求","npc","策划","workbuddy","原型","交互","产品文档","npcconfig","协议v1","json v1"}},
    {"design", {"素材","psd","图标","界面","ui_","建模","模型","场景","贴图","unity","unreal","ue5","动画","渲染","字体","png","webp","c4d","blender","spine","live2d"}},
    {"software", {"sdk","demo","源码","代码","程序","工具","apk","安装包","驱动","插件","开发包","library","npk","函数库"}},
    {"media", {"视频","剪辑","录音","bgm","音乐","mv","花絮"}},
    {"archive", {"压缩","打包","合集","备份"}},
};

static std::string domain_by_source(const std::string& s) {
    if (s == "emoticon") return "expression";
    if (s == "cache") return "cache";
    if (s == "chat_media" || s == "chat_video") return "chat";
    if (s == "appdata" || s == "business") return "appdata";
    if (s == "unknown") return "unsorted";
    return "";
}

struct MagicSig { std::string sig; std::string kind; };
static const std::vector<MagicSig> kMagic = {
    {"\x89PNG","image"},{"\xff\xd8\xff","image"},{"GIF8","image"},{"RIFF","media"},{"%PDF","doc"},
    {"PK\x03\x04","archive"},{"Rar!","archive"},{"7z\xbc\xaf","archive"},{"\x7f""ELF","binary"},
    {"MZ","binary"},{"SQLite format 3","data"},{"ID3","audio"},{"OggS","audio"},{"\x1f\x8b","archive"},
    {"{\\rtf","doc"},{"BM","image"},{"II*\x00","image"},{"MM\x00*","image"},{"\xd0\xcf\x11\xe0","doc"},
};

static std::string sniff(const std::string& path) {
    std::string head;
    {
#ifdef _WIN32
        int n=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,nullptr,0);
        if(n<=0) return "";
        std::wstring w((size_t)n,L'\0');
        int k=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,w.data(),n);
        w.resize((size_t)(k>0?k-1:0));
        std::ifstream f(std::filesystem::path(w), std::ios::binary);   // MinGW 没有 wstring 重载
#else
        std::ifstream f(path, std::ios::binary);
#endif
        if (!f) return "";
        char buf[32]; f.read(buf, sizeof(buf));
        head.assign(buf, (size_t)f.gcount());
    }
    for (auto& m : kMagic) {
        if (head.size() >= m.sig.size() && head.compare(0, m.sig.size(), m.sig) == 0)
            return m.kind == "media" ? "media" : m.kind;
    }
    if (head.size() >= 4 && head[0]==(char)0x1a && head[1]==(char)0x45 && head[2]==(char)0xdf && head[3]==(char)0xa3)
        return "video";
    int printable = 0;
    for (unsigned char b : head) if ((b >= 9 && b <= 13) || (b >= 32 && b < 127)) ++printable;
    if ((double)printable / (double)std::max<size_t>(head.size(),1) > 0.9) return "text";
    return "";
}

void hub_classify(const std::string& rel, const std::string& name, int64_t size,
                  const std::string& abspath, std::string& kind, std::string& domain, std::string& source) {
    auto segs = split(rel, '\\');
    for (auto& s : segs) s = to_lower_ascii(s);
    std::string low = "\\" + join(segs, "\\");
    std::string ext = path_ext(name);

    std::vector<std::string> parts = segs;
    if (!parts.empty() && parts[0].rfind("wxid_", 0) == 0) parts.erase(parts.begin());
    std::string sub = join(parts, "\\");

    if (sub.rfind("business\\emoticon", 0) == 0) source = "emoticon";
    else if (sub.rfind("cache\\", 0) == 0 || sub.rfind("temp\\", 0) == 0) source = "cache";
    else if (sub.rfind("msg\\file", 0) == 0) source = "msg_file";
    else if (sub.rfind("msg\\attach", 0) == 0) source = "chat_media";
    else if (sub.rfind("msg\\video", 0) == 0) source = "chat_video";
    else if (sub.rfind("db_storage",0)==0 || sub.rfind("config",0)==0 || sub.rfind("all_users",0)==0 ||
             sub.rfind("apm_record",0)==0 || sub.rfind("resource",0)==0) source = "appdata";
    else if (sub.rfind("business", 0) == 0) source = "business";
    else source = "unknown";

    bool is_thumb = ext == ".thumb" || ends_with(name, "_t") || ends_with(name, "_thumb") ||
                    low.find("_thumb.") != std::string::npos || low.find("\\thumb\\") != std::string::npos ||
                    low.find("\\thumbstore\\") != std::string::npos;
    if (is_thumb) kind = "thumb";
    else {
        auto it = kExtKind.find(ext);
        if (it != kExtKind.end() && it->second != "wxdata") kind = it->second;
        else {
            kind = "other";
            if (low.find("\\img\\") != std::string::npos || low.find("\\image\\") != std::string::npos || low.find("\\head_image") != std::string::npos) kind = "image";
            else if (low.find("\\video\\") != std::string::npos || low.find("\\voice\\") != std::string::npos || low.find("\\rec\\") != std::string::npos) kind = "video";
            else if (low.find("\\mmkv\\") != std::string::npos || sub.rfind("db_storage",0)==0 || low.find("\\dat\\") != std::string::npos) kind = "data";
            else if (ext == ".dat") kind = "wxdata";
            else if (is_file(abspath)) { std::string s = sniff(abspath); if (!s.empty()) kind = s; }
        }
    }

    domain.clear();
    for (auto& rule : kDomainRules) {
        for (auto& kw : rule.kws) if (low.find(kw) != std::string::npos) { domain = rule.domain; break; }
        if (!domain.empty()) break;
    }
    if (domain.empty()) {
        domain = domain_by_source(source);
        if (source == "msg_file" || source == "unknown") {
            static const std::map<std::string,std::string> by_kind = {
                {"image","media"},{"video","media"},{"audio","media"},{"doc","doc"},{"archive","archive"},
                {"code","software"},{"data","doc"},{"config","doc"},{"binary","software"},{"build","build"},
                {"thumb","cache"},{"wxdata","chat"},{"text","doc"},
            };
            auto it = by_kind.find(kind);
            domain = it == by_kind.end() ? "unsorted" : it->second;
        }
        if (domain.empty()) domain = "unsorted";
    }
}

static std::string scope_key(const std::string& rel, const std::string& source) {
    auto segs = split(rel, '\\');
    if (!segs.empty() && to_lower_ascii(segs[0]).rfind("wxid_", 0) == 0) segs.erase(segs.begin());
    if (source == "msg_file" && segs.size() >= 4)
        return join(std::vector<std::string>(segs.begin(), segs.begin()+4), "\\");
    if (segs.size() > 1) return join(std::vector<std::string>(segs.begin(), segs.end()-1), "\\");
    return rel;
}

static const int PKG_DEPTH = 4;
std::string package_of_impl(const std::string& rel, const std::string& source) {
    auto segs = split(rel, '\\');
    if (!segs.empty() && to_lower_ascii(segs[0]).rfind("wxid_", 0) == 0) segs.erase(segs.begin());
    if (source=="chat_media"||source=="chat_video"||source=="cache"||source=="emoticon"||
        source=="appdata"||source=="business"||source=="unknown") return rel;
    if ((int)segs.size() > PKG_DEPTH) segs.resize(PKG_DEPTH);
    return join(segs, "\\");
}

// ---------------- SHA1（partial hash，对齐 hashlib.sha1 首尾 64KB）----------------
namespace sha1 {
    static uint32_t rotl(uint32_t v, int n){ return (v<<n)|(v>>(32-n)); }
    static std::string hash(const std::string& data) {
        uint32_t h[5]={0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0};
        std::string msg=data;
        uint64_t bitlen=(uint64_t)msg.size()*8;
        msg.push_back((char)0x80);
        while (msg.size()%64!=56) msg.push_back(0);
        for (int i=7;i>=0;--i) msg.push_back((char)((bitlen>>(i*8))&0xff));
        for (size_t off=0; off<msg.size(); off+=64) {
            uint32_t w[80];
            for (int i=0;i<16;++i){ const unsigned char* p=(const unsigned char*)msg.data()+off+i*4;
                w[i]=(uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3]; }
            for (int i=16;i<80;++i) w[i]=rotl(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
            uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
            for (int i=0;i<80;++i){
                uint32_t f,k;
                if(i<20){f=(b&c)|((~b)&d);k=0x5a827999;}
                else if(i<40){f=b^c^d;k=0x6ed9eba1;}
                else if(i<60){f=(b&c)|(b&d)|(c&d);k=0x8f1bbcdc;}
                else {f=b^c^d;k=0xca62c1d6;}
                uint32_t t=rotl(a,5)+f+e+k+w[i]; e=d; d=c; c=rotl(b,30); b=a; a=t;
            }
            h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;
        }
        static const char* hex="0123456789abcdef";
        std::string out; out.reserve(40);
        for (uint32_t v : h) for (int i=3;i>=0;--i) { out+=hex[(v>>(i*8+4))&0xf]; out+=hex[(v>>(i*8))&0xf]; }
        return out;
    }
}

std::string partial_hash_impl(const std::string& path, int64_t size) {
#ifdef _WIN32
    int n=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,nullptr,0);
    if(n<=0) return "";
    std::wstring w((size_t)n,L'\0');
    int k=MultiByteToWideChar(CP_UTF8,0,path.c_str(),-1,w.data(),n);
    w.resize((size_t)(k>0?k-1:0));
    std::ifstream f(std::filesystem::path(w), std::ios::binary);   // MinGW 没有 wstring 重载
#else
    std::ifstream f(path, std::ios::binary);
#endif
    if (!f) return "";
    std::string data;
    if (size <= 131072) {
        data.resize((size_t)size);
        f.read(data.data(), size);
        data.resize((size_t)f.gcount());
    } else {
        std::string head(65536,'\0'), tail(65536,'\0');
        f.read(head.data(), 65536); head.resize((size_t)f.gcount());
        f.clear(); f.seekg(-65536, std::ios::end);
        f.read(tail.data(), 65536); tail.resize((size_t)f.gcount());
        data = head + tail;
    }
    return sha1::hash(data);
}

// ---------------- zip 条目（miniz，内存模式绕开中文路径编码）----------------
#include "miniz.h"
void hub_index_zip_entries(Db& db, int64_t file_id, const std::string& abspath) {
    // 整包读入内存再交给 miniz，避免 Windows 下中文路径经窄字符 API 失真
    std::string buf;
#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, abspath.c_str(), -1, nullptr, 0);
    if (n <= 0) return;
    std::wstring wpath((size_t)n, L'\0');
    int wk=MultiByteToWideChar(CP_UTF8, 0, abspath.c_str(), -1, wpath.data(), n);
    wpath.resize((size_t)(wk>0?wk-1:0));
    std::ifstream f(std::filesystem::path(wpath), std::ios::binary);   // MinGW 没有 wstring 重载
#else
    std::ifstream f(abspath, std::ios::binary);
#endif
    if (!f) return;
    f.seekg(0, std::ios::end);
    std::streamoff len = f.tellg();
    if (len <= 0 || len > (std::streamoff)512*1024*1024) return;
    f.seekg(0, std::ios::beg);
    buf.resize((size_t)len);
    f.read(buf.data(), len);
    mz_zip_archive z; std::memset(&z, 0, sizeof(z));
    if (!mz_zip_reader_init_mem(&z, buf.data(), buf.size(), 0)) return;
    mz_uint cnt = mz_zip_reader_get_num_files(&z);
    if (cnt > 20000) cnt = 20000;
    db.run_params("DELETE FROM archive_entries WHERE file_id=?", {std::to_string(file_id)});
    for (mz_uint i = 0; i < cnt; ++i) {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&z, i, &st)) continue;
        std::string name = st.m_filename;
        std::string method = (st.m_method == 0) ? "stored" : "deflate";
        db.run_params("INSERT INTO archive_entries(file_id,name,usize,csize,method) VALUES(?,?,?,?,?)",
            {std::to_string(file_id), hq(name), std::to_string((int64_t)st.m_uncomp_size),
             std::to_string((int64_t)st.m_comp_size), method});
    }
    mz_zip_reader_end(&z);
}

// ---------------- 行转换 ----------------
HubFile hub_row(const QueryResult& q, size_t r) {
    HubFile f;
    f.id = q.get_int(r,"id"); f.root_id = q.get_int(r,"root_id");
    f.rel=q.get(r,"rel"); f.abspath=q.get(r,"abspath"); f.name=q.get(r,"name"); f.ext=q.get(r,"ext");
    f.size=q.get_int(r,"size"); f.mtime=q.get(r,"mtime"); f.mtime_ns=q.get_int(r,"mtime_ns");
    f.kind=q.get(r,"kind"); f.domain=q.get(r,"domain"); f.source=q.get(r,"source");
    f.phash=q.get(r,"phash"); f.fhash=q.get(r,"fhash");
    f.dup_group=q.get(r,"dup_group"); f.dup_keep=(int)q.get_int(r,"dup_keep"); f.dup_scope=q.get(r,"dup_scope");
    f.present=(int)q.get_int(r,"present",1); f.first_seen=q.get(r,"first_seen"); f.last_seen=q.get(r,"last_seen");
    f.note=q.get(r,"note"); f.origin=q.get(r,"origin","scan");
    f.confidence=0; { const std::string& s=q.get(r,"confidence"); if(!s.empty()) try{f.confidence=std::stod(s);}catch(...){} }
    f.verified=(int)q.get_int(r,"verified");
    return f;
}

Json hub_file_json(HubCtx& c, const HubFile& f) {
    Json j = Json::object();
    j["id"]=f.id; j["name"]=f.name; j["path"]=f.abspath; j["rel"]=f.rel;
    j["size"]=f.size; j["kind"]=f.kind; j["domain"]=f.domain; j["source"]=f.source;
    j["mtime"]=f.mtime; j["origin"]=f.origin; j["confidence"]=f.confidence; j["verified"]=f.verified;
    j["note"]=f.note;
    Json tags=Json::array();
    if (!f.tags.empty()) for (auto& t : f.tags) tags.push(t);
    else {
        auto q=c.db.query_params("SELECT group_concat(t.name,'/') x FROM file_tags ft JOIN tags t ON t.id=ft.tag_id WHERE ft.file_id=?",{std::to_string(f.id)});
        std::string s=q.size()?q.get(0,"x"):"";
        if(!s.empty()) for(auto& t:split(s,'/')) tags.push(t);
    }
    j["tags"]=tags;
    return j;
}

Json hub_get_card(HubCtx& c, const HubFile& f, int max_entries) {
    Json j = hub_file_json(c, f);
    j["dup_group"] = f.dup_group;
    Json ents = Json::array();
    auto q = c.db.query_params("SELECT name,usize,csize,method FROM archive_entries WHERE file_id=?", {std::to_string(f.id)});
    int n=0;
    for (size_t r=0;r<q.size() && n<max_entries;++r,++n) {
        Json e=Json::object();
        e["name"]=q.get(r,"name"); e["usize"]=q.get_int(r,"usize"); e["csize"]=q.get_int(r,"csize"); e["method"]=q.get(r,"method");
        ents.push(e);
    }
    j["archive_entries"]=ents;
    return j;
}

bool hub_resolve_ref(Db& db, const std::string& ref, HubFile* out) {
    QueryResult q;
    bool digits = !ref.empty();
    for (char ch : ref) if (!std::isdigit((unsigned char)ch)) { digits=false; break; }
    if (digits) {
        q = db.query_params("SELECT * FROM files WHERE id=?", {ref});
        if (q.size()) { *out=hub_row(q,0); return true; }
    }
    q = db.query_params("SELECT * FROM files WHERE name=? OR rel=? LIMIT 1", {hq(ref),hq(ref)});
    if (q.size()) { *out=hub_row(q,0); return true; }
    std::string like = "%"+ref+"%";
    q = db.query_params("SELECT * FROM files WHERE name LIKE ? OR rel LIKE ? LIMIT 1", {hq(like),hq(like)});
    if (q.size()) { *out=hub_row(q,0); return true; }
    return false;
}

void hub_qfmt(HubCtx& c, const std::vector<HubFile>& rows) {
    if (c.json) {
        Json j=Json::object(); j["ok"]=true; j["count"]=(int64_t)rows.size();
        Json arr=Json::array();
        for (auto& f : rows) arr.push(hub_file_json(c,f));
        j["files"]=arr;
        hub_out(j);
        return;
    }
    std::vector<std::vector<std::string>> data;
    for (auto& f : rows) {
        auto q=c.db.query_params("SELECT group_concat(t.name,'/') x FROM file_tags ft JOIN tags t ON t.id=ft.tag_id WHERE ft.file_id=?",{std::to_string(f.id)});
        std::string tagtxt=q.size()?q.get(0,"x"):"";
        std::string rel=f.rel.size()>65 ? f.rel.substr(0,64)+"…" : f.rel;
        std::string date=f.mtime.size()>=10?f.mtime.substr(0,10):f.mtime;
        data.push_back({std::to_string(f.id), hub_fmt_size((double)f.size), date,
                        f.kind.empty()?"-":f.kind, f.domain.empty()?"-":f.domain, rel, tagtxt});
    }
    hub_table({"id","大小","日期","类型","领域","路径","标签"}, data, {true,true,false,false,false,false,false});
}

// ---------------- FTS ----------------
void hub_reindex_fts(Db& db) {
    db.run("DELETE FROM search");
    auto rows = db.query("SELECT f.id, f.name, f.rel, COALESCE(f.note,'') note, "
        "COALESCE((SELECT group_concat(t.name,' ') FROM file_tags ft JOIN tags t ON t.id=ft.tag_id WHERE ft.file_id=f.id),'') tags, "
        "COALESCE((SELECT group_concat(a.name,' ') FROM archive_entries a WHERE a.file_id=f.id),'') members "
        "FROM files f WHERE f.present=1");
    for (size_t r=0;r<rows.size();++r) {
        std::string extra = rows.get(r,"note") + " " + rows.get(r,"tags") + " " + rows.get(r,"members");
        while(extra.size() && extra[0]==' ') extra.erase(extra.begin());
        db.run_params("INSERT INTO search(rowid,name,rel,extra) VALUES(?,?,?,?)",
            {rows.get(r,"id"), rows.get(r,"name"), rows.get(r,"rel"), hq(extra)});
    }
}

// ---------------- 重复检测 ----------------
int hub_detect_dups(Db& db) {
    db.run("UPDATE files SET dup_group=NULL, dup_keep=0, dup_scope=NULL, fhash=NULL WHERE present=1");
    auto groups = db.query("SELECT size, phash, COUNT(*) n, group_concat(id) ids FROM files "
        "WHERE present=1 AND size>0 AND phash IS NOT NULL GROUP BY size, phash HAVING n>1");
    int ndup=0;
    for (size_t g=0; g<groups.size(); ++g) {
        auto ids=split(groups.get(g,"ids"),',');
        if (ids.empty()) continue;
        std::string in;
        for(size_t i=0;i<ids.size();++i){ if(i)in+=","; in+=ids[i]; }
        auto rows=db.query("SELECT id,rel,source FROM files WHERE id IN ("+in+")");
        std::set<std::string> pkgs;
        for(size_t r=0;r<rows.size();++r) pkgs.insert(scope_key(rows.get(r,"rel"),rows.get(r,"source")));
        bool all_auto=true;
        for(size_t r=0;r<rows.size();++r){ const std::string& s=rows.get(r,"source");
            if(!(s=="cache"||s=="emoticon"||s=="chat_media"||s=="chat_video"||s=="appdata"||s=="business")) {all_auto=false;break;} }
        std::string scope = all_auto ? "auto" : (pkgs.size()>1 ? "cross" : "pkg");
        struct Cand{int64_t id;int score;size_t len;};
        std::vector<Cand> cs;
        for(size_t r=0;r<rows.size();++r){
            const std::string& s=rows.get(r,"source");
            int pen=3;
            if(s=="msg_file")pen=0; else if(s=="business"||s=="appdata"||s=="emoticon")pen=1;
            else if(s=="chat_video"||s=="chat_media"||s=="unknown")pen=2;
            if(rows.get(r,"rel").find("(1)")!=std::string::npos)pen++;
            if(to_lower_ascii(rows.get(r,"rel")).find("\\emoticon\\persist")!=std::string::npos)pen--;
            cs.push_back({rows.get_int(r,"id"),pen,rows.get(r,"rel").size()});
        }
        std::sort(cs.begin(),cs.end(),[](const Cand&a,const Cand&b){ if(a.score!=b.score)return a.score<b.score; return a.len<b.len; });
        int64_t keep=cs.empty()?0:cs[0].id;
        std::string ph=groups.get(g,"phash");
        std::string tag="dup:"+ph.substr(0,std::min<size_t>(8,ph.size()));
        for(size_t r=0;r<rows.size();++r){
            int64_t id=rows.get_int(r,"id");
            db.run_params("UPDATE files SET dup_group=?, dup_keep=?, dup_scope=? WHERE id=?",
                {hq(tag), id==keep?"1":"0", scope, std::to_string(id)});
            if(id!=keep && scope=="cross") ndup++;
        }
    }
    return ndup;
}

} // namespace prodb
