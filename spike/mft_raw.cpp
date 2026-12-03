// mft_raw.cpp —— 验证 raw $MFT 解析：记录数、总大小、按路径查文件大小
// 编译：g++ -std=c++20 -O2 mft_raw.cpp ../src/vol_mft.cpp -o mft_raw.exe
// 用法：mft_raw.exe F [--limit MB] [--query "<root>/build"] [--top 10]
#include "vol_mft.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

using namespace projdb;

static std::string fold(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
    return s;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc < 2) { std::printf("usage: mft_raw.exe <X> [--limit MB] [--query path] [--top N]\n"); return 2; }
    uint64_t limit = 0;
    std::string query;
    int top = 0;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--limit") && i + 1 < argc) limit = std::strtoull(argv[++i], nullptr, 10) << 20;
        if (!std::strcmp(argv[i], "--query") && i + 1 < argc) query = argv[++i];
        if (!std::strcmp(argv[i], "--top") && i + 1 < argc) top = std::atoi(argv[++i]);
    }

    std::vector<MftRec> recs;
    MftStats st;
    if (!mft_scan(argv[1], &recs, &st, limit, true)) return 1;

    // frn -> 记录下标（records 不再假定有序）
    std::unordered_map<uint64_t, uint32_t> by_frn;
    by_frn.reserve(recs.size() * 2);
    for (uint32_t i = 0; i < recs.size(); ++i) by_frn[recs[i].frn] = i;

    if (top > 0) {
        std::vector<const MftRec*> big;
        big.reserve(recs.size());
        for (const auto& r : recs) if (r.size) big.push_back(&r);
        std::partial_sort(big.begin(), big.begin() + std::min<size_t>(top, big.size()), big.end(),
                          [](const MftRec* a, const MftRec* b) { return a->size > b->size; });
        std::printf("--- 最大 %d 个文件 ---\n", (int)std::min<size_t>(top, big.size()));
        for (size_t k = 0; k < (size_t)top && k < big.size(); ++k)
            std::printf("%12.1f MB  %s\n", (double)big[k]->size / 1048576.0, big[k]->name.c_str());
    }

    if (!query.empty()) {
        // 逐级按名字找
        std::string p = query;
        for (auto& c : p) if (c == '\\') c = '/';
        std::vector<std::string> parts;
        size_t i = 0;
        while (i < p.size()) {
            size_t j = p.find('/', i);
            if (j == std::string::npos) j = p.size();
            if (j > i) parts.push_back(p.substr(i, j - i));
            i = j + 1;
        }
        if (!parts.empty() && parts[0].size() == 2 && parts[0][1] == ':') parts.erase(parts.begin());

        // 根：父不在表里的那条（同 build 的做法）
        uint64_t root = 0;
        std::unordered_map<uint64_t, int> miss;
        for (const auto& r : recs) if (!by_frn.count(r.parent)) ++miss[r.parent];
        int best = 0;
        for (auto& kv : miss) if (kv.second > best) { best = kv.second; root = kv.first; }

        uint64_t cur = root;
        bool ok = true;
        for (auto& seg : parts) {
            uint64_t nxt = 0;
            for (const auto& r : recs) if (r.parent == cur && fold(r.name) == fold(seg)) { nxt = r.frn; break; }
            if (!nxt) { ok = false; break; }
            cur = nxt;
        }
        uint64_t files = 0, dirs = 0, bytes = 0;
        if (ok) {
            std::vector<uint64_t> stack{cur};
            std::unordered_map<uint64_t, std::vector<uint32_t>> kids;
            for (uint32_t k = 0; k < recs.size(); ++k) kids[recs[k].parent].push_back(k);
            while (!stack.empty()) {
                uint64_t d = stack.back(); stack.pop_back();
                auto it = kids.find(d);
                if (it == kids.end()) continue;
                for (uint32_t k : it->second) {
                    const MftRec& r = recs[k];
                    if (r.attr & 0x10) { ++dirs; stack.push_back(r.frn); }
                    else { ++files; bytes += r.size; }
                }
            }
        }
        std::printf("--- %s : ok=%d files=%llu dirs=%llu bytes=%.2f MB ---\n",
                    query.c_str(), (int)ok, (unsigned long long)files, (unsigned long long)dirs,
                    (double)bytes / 1048576.0);
    }
    return 0;
}
