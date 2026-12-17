// fill_above.exe [seconds]: waits for DarkSoulsRemastered.exe to start (up to SECONDS, default 120) and, as soon as it
// is there, reserves every free block from the end of its image to 2 GB above the image's start (MEM_RESERVE, no
// access, nothing committed). That is what PvP Overhaul's enlarged game memory can do to that space (issue #11), so the
// hooks' page search can be checked in the game without Overhaul. The reservations go when the game closes.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <thread>

namespace {

DWORD find_game() {
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    DWORD pid = 0;
    for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, L"DarkSoulsRemastered.exe") == 0) {
            pid = e.th32ProcessID;
            break;
        }
    }
    CloseHandle(snap);
    return pid;
}

}  // namespace

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? std::atoi(argv[1]) : 120;
    const auto t0 = std::chrono::steady_clock::now();
    DWORD pid = 0;
    while (!(pid = find_game())) {
        if (std::chrono::steady_clock::now() - t0 > std::chrono::seconds(seconds)) {
            std::printf("the game did not start\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    HANDLE p = OpenProcess(PROCESS_VM_OPERATION | PROCESS_QUERY_INFORMATION, FALSE, pid);
    if (!p) {
        std::printf("could not open pid %lu (%lu)\n", pid, GetLastError());
        return 1;
    }
    FILETIME created{}, exited{}, kernel{}, user{}, now{};
    GetProcessTimes(p, &created, &exited, &kernel, &user);
    // Remastered's image: 0x140000000, 0x319B000 bytes (fixed base, no relocations).
    constexpr uintptr_t kBase = 0x140000000ull, kEnd = kBase + 0x319B000ull, kGran = 0x10000;
    const uintptr_t hi = kBase + 0x7F000000ull + 0x4000000ull;
    uintptr_t at = (kEnd + kGran - 1) & ~(kGran - 1);
    size_t bytes = 0, blocks = 0, failed = 0;
    while (at < hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQueryEx(p, reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) break;
        const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t to = std::min(region_end, hi) & ~(kGran - 1);
            if (to > at) {
                if (VirtualAllocEx(p, reinterpret_cast<void*>(at), to - at, MEM_RESERVE, PAGE_NOACCESS)) {
                    bytes += to - at;
                    ++blocks;
                } else {
                    ++failed;
                }
            }
        }
        at = (region_end + kGran - 1) & ~(kGran - 1);
    }
    GetSystemTimeAsFileTime(&now);
    const auto since = [](const FILETIME& a, const FILETIME& b) {
        const auto ua = (static_cast<uint64_t>(a.dwHighDateTime) << 32) | a.dwLowDateTime;
        const auto ub = (static_cast<uint64_t>(b.dwHighDateTime) << 32) | b.dwLowDateTime;
        return static_cast<double>(ub - ua) / 10000.0;
    };
    std::printf("pid %lu: reserved %zu MB above the image in %zu block(s) (%zu failed), %.0f ms after the process "
                "started\n",
                pid, bytes >> 20, blocks, failed, since(created, now));
    CloseHandle(p);
    return 0;
}
