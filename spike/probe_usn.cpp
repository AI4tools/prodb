// probe_usn.cpp —— 可行性探针：能不能在**当前权限**下直接读 NTFS MFT/USN
//   1) 打开卷句柄 \\.\X: （GENERIC_READ 才够 FSCTL_ENUM_USN_DATA）
//   2) FSCTL_QUERY_USN_JOURNAL
//   3) FSCTL_ENUM_USN_DATA 全量枚举，统计记录数/字节/耗时（这就是 Everything 的"读 MFT"）
// 编译：g++ -std=c++20 -O2 probe_usn.cpp -o probe_usn.exe
// 用法：probe_usn.exe F: [--limit-records N]
#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <string>
#include <vector>

static double secs(LARGE_INTEGER a, LARGE_INTEGER b, LARGE_INTEGER f) {
    return (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: probe_usn.exe <X:> [--limit-records N]\n"); return 2; }
    // 参数可以是 "F" 或 "F:"，统一成 \.\F:
    std::wstring vol = L"\\\\.\\";
    vol.push_back((wchar_t)argv[1][0]);
    vol.push_back(L':');
    long long limit = argc >= 4 ? std::atoll(argv[3]) : 0;

    // 1) 卷句柄：先试 GENERIC_READ
    HANDLE h = CreateFileW(vol.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        std::printf("[open] GENERIC_READ 失败，GetLastError=%lu\n", GetLastError());
        h = CreateFileW(vol.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                        nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::printf("[open] 0-access 也失败，GetLastError=%lu —— 这条路走不通\n", GetLastError());
            return 1;
        }
        std::printf("[open] 用 0-access 打开（只能做部分查询，FSCTL_ENUM_USN_DATA 大概会被拒）\n");
    } else {
        std::printf("[open] GENERIC_READ 打开成功 —— 具备读 MFT 的权限\n");
    }

    // 2) 查询 USN 日志
    USN_JOURNAL_DATA jd{};
    DWORD ret = 0;
    if (DeviceIoControl(h, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &ret, nullptr)) {
        std::printf("[usn ] JournalID=0x%llx NextUsn=0x%llx FirstUsn=0x%llx MaxSize=%.1fMB\n",
                    (unsigned long long)jd.UsnJournalID, (unsigned long long)jd.NextUsn,
                    (unsigned long long)jd.FirstUsn,
                    (double)jd.MaximumSize / 1048576.0);
    } else {
        std::printf("[usn ] FSCTL_QUERY_USN_JOURNAL 失败 err=%lu\n", GetLastError());
    }

    // 3) 全量枚举 MFT（Everything 的主循环）
    const size_t BUF = 4u << 20;
    std::vector<BYTE> buf(BUF);
    MFT_ENUM_DATA med{};
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = jd.NextUsn;

    LARGE_INTEGER f0, t0, t1;
    QueryPerformanceFrequency(&f0);
    QueryPerformanceCounter(&t0);

    unsigned long long recs = 0, bytes = 0, total_bytes = 0;
    int batches = 0, shown = 0;
    for (;;) {
        DWORD got = 0;
        if (!DeviceIoControl(h, FSCTL_ENUM_USN_DATA, &med, sizeof(med),
                             buf.data(), (DWORD)BUF, &got, nullptr)) {
            DWORD e = GetLastError();
            if (e != ERROR_HANDLE_EOF)
                std::printf("[enum] 停止 err=%lu（records=%llu）\n", e, recs);
            break;
        }
        if (got < sizeof(USN)) break;
        const BYTE* p = buf.data() + sizeof(USN);
        const BYTE* end = buf.data() + got;
        bytes += got;
        while (p + sizeof(USN_RECORD) <= end) {
            const auto* r = reinterpret_cast<const USN_RECORD*>(p);
            if (r->RecordLength == 0) break;
            if (r->MajorVersion == 2) {
                ++recs;
                total_bytes += r->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? 0 : 0;
                if (shown < 5) {
                    std::wstring name((const wchar_t*)(p + r->FileNameOffset), r->FileNameLength / 2);
                    std::printf("[sample] FRN=%llu parent=%llu attr=0x%x  %ls\n",
                                (unsigned long long)r->FileReferenceNumber,
                                (unsigned long long)r->ParentFileReferenceNumber,
                                r->FileAttributes, name.c_str());
                    ++shown;
                }
                if (limit && (long long)recs >= limit) { ++batches; goto done; }
            }
            p += r->RecordLength;
        }
        med.StartFileReferenceNumber = *reinterpret_cast<const DWORDLONG*>(buf.data());
        ++batches;
    }
done:
    QueryPerformanceCounter(&t1);
    double dt = secs(t0, t1, f0);
    std::printf("[enum] records=%llu batches=%d bytes=%.1fMB 耗时=%.2fs 速率=%.0f rec/s (%.1f MB/s)\n",
                recs, batches, (double)bytes / 1048576.0, dt,
                dt > 0 ? recs / dt : 0.0, dt > 0 ? (double)bytes / 1048576.0 / dt : 0.0);
    CloseHandle(h);
    return 0;
}
