// mft_sqlite.cpp —— 对照组：把 MFT 索引**落进 SQLite**（而不是常驻内存/二进制快照）
//   量三件事：建库耗时、库文件大小、子树查询耗时（递归 CTE vs 预聚合 dir_stat）
// 编译：
//   gcc -O2 -w -DSQLITE_ENABLE_FTS5 -c ../vendor/sqlite3.c -o sqlite3.o
//   g++ -std=c++20 -O2 mft_sqlite.cpp sqlite3.o -o mft_sqlite.exe
// 用法：mft_sqlite.exe F out.db "<root>/game/FPSGame"
#include <windows.h>
#include <winioctl.h>
#include <sqlite3.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>

static double now_s() {
    static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
}
static void lower_ascii(std::string& s) { for (auto& c : s) if (c >= 'A' && c <= 'Z') c = char(c + 32); }
static std::string w2u8(const std::string& u16) {
    int n = MultiByteToWideChar(CP_UTF8, 0, "", 0, nullptr, 0);
    (void)n;
    std::wstring w((const wchar_t*)u16.data(), u16.size() / 2);
    int k = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)(k > 0 ? k : 0), '\0');
    if (k > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), k, nullptr, nullptr);
    return out;
}
static long long fsize(const char* p) {
    FILE* f = std::fopen(p, "rb"); if (!f) return -1;
    std::fseek(f, 0, SEEK_END); long long n = std::ftell(f); std::fclose(f); return n;
}
static void exec(sqlite3* db, const char* sql) {
    char* err = nullptr;
    if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
        std::printf("[sql] %s -> %s\n", sql, err ? err : "?");
        sqlite3_free(err);
    }
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 4) { std::printf("usage: mft_sqlite.exe <X> <out.db> <query-path>\n"); return 2; }
    std::wstring vol = L"\\\\.\\"; vol.push_back((wchar_t)argv[1][0]); vol.push_back(L':');
    HANDLE h = CreateFileW(vol.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("open err=%lu\n", GetLastError()); return 1; }
    USN_JOURNAL_DATA jd{}; DWORD ret = 0;
    DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr);

    // ---------- 1) 枚举 ----------
    double t0 = now_s();
    struct R { unsigned long long frn, parent; unsigned attr; std::string name; };
    std::vector<R> recs; recs.reserve(6000000);
    const size_t BUF = 8u << 20;
    std::vector<BYTE> buf(BUF);
    MFT_ENUM_DATA med{}; med.HighUsn = jd.NextUsn;
    for (;;) {
        DWORD got = 0;
        if (!DeviceIoControl(h, FSCTL_ENUM_USN_DATA, &med, sizeof(med), buf.data(), (DWORD)BUF, &got, nullptr)) break;
        if (got < sizeof(USN)) break;
        const BYTE* p = buf.data() + sizeof(USN); const BYTE* end = buf.data() + got;
        while (p + sizeof(USN_RECORD) <= end) {
            const auto* r = reinterpret_cast<const USN_RECORD*>(p);
            if (!r->RecordLength) break;
            if (r->MajorVersion == 2) {
                std::string u16((const char*)(p + r->FileNameOffset), r->FileNameLength);
                std::string nm = w2u8(u16); lower_ascii(nm);
                recs.push_back({r->FileReferenceNumber, r->ParentFileReferenceNumber,
                                (unsigned)(r->FileAttributes & 0xFF), std::move(nm)});
            }
            p += r->RecordLength;
        }
        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
    }
    double t_enum = now_s() - t0;

    // ---------- 2) 建 SQLite 库 ----------
    std::remove(argv[2]);
    sqlite3* db = nullptr;
    sqlite3_open(argv[2], &db);
    exec(db, "PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA cache_size=-131072;");
    exec(db, "CREATE TABLE rec(frn INTEGER PRIMARY KEY, parent INTEGER NOT NULL, name TEXT NOT NULL, attr INTEGER NOT NULL);");
    double t1 = now_s();
    exec(db, "BEGIN;");
    sqlite3_stmt* st = nullptr;
    sqlite3_prepare_v2(db, "INSERT INTO rec VALUES(?,?,?,?)", -1, &st, nullptr);
    for (const auto& r : recs) {
        sqlite3_bind_int64(st, 1, (sqlite3_int64)r.frn);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)r.parent);
        sqlite3_bind_text(st, 3, r.name.c_str(), (int)r.name.size(), SQLITE_TRANSIENT);
        sqlite3_bind_int(st, 4, (int)r.attr);
        sqlite3_step(st); sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    exec(db, "COMMIT;");
    double t_ins = now_s() - t1;
    double t2 = now_s();
    exec(db, "CREATE INDEX idx_parent_name ON rec(parent, name);");
    double t_idx = now_s() - t2;
    std::printf("[sqlite] records=%zu enum=%.1fs insert=%.1fs index=%.1fs  db=%.0fMB\n",
                recs.size(), t_enum, t_ins, t_idx, (double)fsize(argv[2]) / 1048576.0);

    // ---------- 3) 路径 → FRN（跟内存版同一套二分，只是查库） ----------
    auto child_frn = [&](unsigned long long parent, const std::string& nm) -> unsigned long long {
        sqlite3_stmt* q = nullptr;
        sqlite3_prepare_v2(db, "SELECT frn FROM rec WHERE parent=? AND name=? LIMIT 1", -1, &q, nullptr);
        sqlite3_bind_int64(q, 1, (sqlite3_int64)parent);
        sqlite3_bind_text(q, 2, nm.c_str(), (int)nm.size(), SQLITE_TRANSIENT);
        unsigned long long out = 0;
        if (sqlite3_step(q) == SQLITE_ROW) out = (unsigned long long)sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
        return out;
    };
    // 根：父不在表里的那个 parent
    unsigned long long root = 0;
    {
        sqlite3_stmt* q = nullptr;
        sqlite3_prepare_v2(db,
            "SELECT parent, count(*) c FROM rec WHERE parent NOT IN (SELECT frn FROM rec) "
            "GROUP BY parent ORDER BY c DESC LIMIT 1", -1, &q, nullptr);
        if (sqlite3_step(q) == SQLITE_ROW) root = (unsigned long long)sqlite3_column_int64(q, 0);
        sqlite3_finalize(q);
    }
    std::string qp = argv[3];
    for (auto& c : qp) if (c == '\\') c = '/';
    std::vector<std::string> parts; size_t i = 0;
    while (i < qp.size()) { size_t j = qp.find('/', i); if (j == std::string::npos) j = qp.size();
        if (j > i) parts.push_back(qp.substr(i, j - i)); i = j + 1; }
    if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') parts.erase(parts.begin());
    std::string probe_path = qp;
    unsigned long long cur = root; bool ok = true;
    for (auto& seg : parts) { lower_ascii(seg); cur = child_frn(cur, seg); if (!cur) { ok = false; break; } }
    std::printf("[sqlite] path=%s ok=%d frn=0x%llx\n", probe_path.c_str(), (int)ok, cur);

    if (ok) {
        // (a) 递归 CTE：现算子树
        double q0 = now_s();
        const char* cte =
            "WITH RECURSIVE sub(frn) AS ("
            "  SELECT ?1 UNION ALL SELECT r.frn FROM rec r JOIN sub s ON r.parent = s.frn)"
            "SELECT sum(CASE WHEN attr & 16 = 0 THEN 1 ELSE 0 END), "
            "       sum(CASE WHEN attr & 16 <> 0 THEN 1 ELSE 0 END) FROM sub JOIN rec USING(frn)";
        sqlite3_stmt* q = nullptr;
        sqlite3_prepare_v2(db, cte, -1, &q, nullptr);
        sqlite3_bind_int64(q, 1, (sqlite3_int64)cur);
        long long files = 0, dirs = 0;
        if (sqlite3_step(q) == SQLITE_ROW) { files = sqlite3_column_int64(q, 0); dirs = sqlite3_column_int64(q, 1); }
        sqlite3_finalize(q);
        std::printf("[cte   ] files=%lld dirs=%lld  %.0f ms\n", files, dirs, (now_s() - q0) * 1000.0);

        // (b) 预聚合：一次后序遍历累加子树计数，落成 dir_stat（查询 O(1)）
        double a0 = now_s();
        std::unordered_map<unsigned long long, std::vector<unsigned long long>> kids;
        std::unordered_map<unsigned long long, unsigned long long> own_files, own_dirs;
        for (const auto& r : recs) {
            if (r.attr & 0x10) { kids[r.parent].push_back(r.frn); own_dirs[r.parent]++; }
            else own_files[r.parent]++;
        }
        std::unordered_map<unsigned long long, unsigned long long> sub_files = own_files, sub_dirs = own_dirs;
        struct Frame { unsigned long long frn; size_t ci; };
        std::vector<Frame> fr{ {cur, 0} };
        unsigned long long dir_rows = 0;
        while (!fr.empty()) {
            Frame& f = fr.back();
            auto it = kids.find(f.frn);
            if (it != kids.end() && f.ci < it->second.size()) {
                unsigned long long ch = it->second[f.ci++];
                fr.push_back({ch, 0});
            } else {
                if (fr.size() > 1) {
                    unsigned long long parent = fr[fr.size() - 2].frn;
                    sub_files[parent] += sub_files[f.frn];
                    sub_dirs[parent]  += sub_dirs[f.frn];   // 子目录自身已在 own_dirs[parent] 里计过，别再 +1
                }
                ++dir_rows;
                fr.pop_back();
            }
        }
        exec(db, "CREATE TABLE dir_stat(frn INTEGER PRIMARY KEY, files INTEGER, dirs INTEGER);");
        exec(db, "BEGIN;");
        sqlite3_stmt* q2 = nullptr;
        sqlite3_prepare_v2(db, "INSERT INTO dir_stat VALUES(?,?,?)", -1, &q2, nullptr);
        for (Frame f : fr) (void)f;
        // 落库：遍历所有目录（只落有子项或有直属文件的）
        std::unordered_map<unsigned long long, char> all_dirs;
        for (const auto& r : recs) if (r.attr & 0x10) all_dirs[r.frn] = 1;
        for (auto& [d, _] : all_dirs) {
            sqlite3_bind_int64(q2, 1, (sqlite3_int64)d);
            sqlite3_bind_int64(q2, 2, (sqlite3_int64)(sub_files.count(d) ? sub_files[d] : 0));
            sqlite3_bind_int64(q2, 3, (sqlite3_int64)(sub_dirs.count(d) ? sub_dirs[d] : 0));
            sqlite3_step(q2); sqlite3_reset(q2);
        }
        sqlite3_finalize(q2);
        exec(db, "COMMIT;");
        double a1 = now_s();
        std::printf("[dir_stat] %zu 行累计+落库 %.0f ms  db=%.0fMB\n", all_dirs.size(),
                    (a1 - a0) * 1000.0, (double)fsize(argv[2]) / 1048576.0);

        // (c) 用预聚合表查同一路径
        double c0 = now_s();
        sqlite3_stmt* q3 = nullptr;
        sqlite3_prepare_v2(db, "SELECT files, dirs FROM dir_stat WHERE frn=?", -1, &q3, nullptr);
        sqlite3_bind_int64(q3, 1, (sqlite3_int64)cur);
        long long f2 = -1, d2 = -1;
        if (sqlite3_step(q3) == SQLITE_ROW) { f2 = sqlite3_column_int64(q3, 0); d2 = sqlite3_column_int64(q3, 1); }
        sqlite3_finalize(q3);
        std::printf("[dir_stat] files=%lld dirs=%lld  %.2f ms（查表）\n", f2, d2, (now_s() - c0) * 1000.0);
    }
    sqlite3_close(db);
    CloseHandle(h);
    return 0;
}
