// probe_raw.cpp —— 对比第二种读法：自己按簇读 $MFT（Everything 的做法），不走 FSCTL_ENUM_USN_DATA
// 编译：g++ -std=c++20 -O2 probe_raw.cpp -o probe_raw.exe
// 用法：probe_raw.exe F [读取上限MB]
#include <windows.h>
#include <winioctl.h>
#include <cstdio>
#include <cstdlib>
#include <chrono>

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: probe_raw.exe <X> [maxMB]\n"); return 2; }
    std::wstring vol = L"\\\\.\\"; vol.push_back((wchar_t)argv[1][0]); vol.push_back(L':');
    long long maxMB = argc >= 3 ? std::atoll(argv[2]) : 512;

    HANDLE h = CreateFileW(vol.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { std::printf("open err=%lu\n", GetLastError()); return 1; }

    NTFS_VOLUME_DATA_BUFFER nv{};
    DWORD ret = 0;
    if (!DeviceIoControl(h, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &nv, sizeof(nv), &ret, nullptr)) {
        std::printf("FSCTL_GET_NTFS_VOLUME_DATA err=%lu\n", GetLastError());
        CloseHandle(h); return 1;
    }
    unsigned long long mft_off = (unsigned long long)nv.MftStartLcn.QuadPart * nv.BytesPerCluster;
    unsigned long long mft_len = (unsigned long long)nv.MftValidDataLength.QuadPart;
    std::printf("[ntfs] cluster=%lu MftStartLcn=%llu MFT offset=%.1fMB validLen=%.1fMB sectors=%lu\n",
                nv.BytesPerCluster, (unsigned long long)nv.MftStartLcn.QuadPart,
                mft_off / 1048576.0, mft_len / 1048576.0, nv.BytesPerSector);

    LARGE_INTEGER f0, t0, t1; QueryPerformanceFrequency(&f0);

    LARGE_INTEGER pos; pos.QuadPart = (LONGLONG)mft_off;
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) { std::printf("seek err=%lu\n", GetLastError()); return 1; }

    const DWORD CH = 8u << 20;
    static BYTE buf[8u << 20];
    unsigned long long total = 0, want = (unsigned long long)maxMB * 1048576ull;
    if (mft_len && want > mft_len) want = mft_len;
    QueryPerformanceCounter(&t0);
    while (total < want) {
        DWORD got = 0;
        if (!ReadFile(h, buf, CH, &got, nullptr) || got == 0) {
            std::printf("[read] stop err=%lu total=%.1fMB\n", GetLastError(), total / 1048576.0);
            break;
        }
        total += got;
    }
    QueryPerformanceCounter(&t1);
    double dt = (double)(t1.QuadPart - t0.QuadPart) / (double)f0.QuadPart;
    std::printf("[read] %.1fMB in %.2fs = %.1f MB/s\n", total / 1048576.0, dt, total / 1048576.0 / dt);
    if (mft_len) {
        std::printf("[est ] 整个 MFT %.1fMB -> %.1fs（按顺序读速率估算；单条记录约 1KB 需解析）\n",
                    mft_len / 1048576.0, mft_len / 1048576.0 / (total / 1048576.0 / dt));
    }
    CloseHandle(h);
    return 0;
}
