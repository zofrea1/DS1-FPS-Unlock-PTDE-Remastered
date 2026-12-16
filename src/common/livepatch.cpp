// Rewriting the game's code while it runs (livepatch.h).

#include "livepatch.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

#include <cstring>
#include <vector>

#include "log.h"

namespace {

struct Paused {
    HANDLE thread;
    bool inside;
};

uintptr_t ip_of(const CONTEXT& ctx) {
#ifdef _WIN64
    return static_cast<uintptr_t>(ctx.Rip);
#else
    return static_cast<uintptr_t>(ctx.Eip);
#endif
}

}  // namespace

bool live_patch(const LiveWrite* writes, int count, const char* what) {
    if (count <= 0) return true;
    // Writable first (outside the pause).
    std::vector<DWORD> old(static_cast<size_t>(count), 0);
    for (int i = 0; i < count; ++i) {
        if (!VirtualProtect(writes[i].at, writes[i].size, PAGE_EXECUTE_READWRITE, &old[i])) {
            LOG_ERROR("%s: could not make the game's code writable at %p (Win32=%lu)", what, writes[i].at,
                      GetLastError());
            for (int j = 0; j < i; ++j) {
                DWORD ignored = 0;
                VirtualProtect(writes[j].at, writes[j].size, old[j], &ignored);
            }
            return false;
        }
    }
    const DWORD self = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    bool done = false;
    int tries = 0;
    int busy_last = 0;
    for (; tries < 200 && !done; ++tries) {
        // The game's threads now (a thread started after the snapshot does not run the game's routines at once).
        std::vector<DWORD> ids;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te{};
            te.dwSize = sizeof(te);
            if (Thread32First(snap, &te)) {
                do {
                    if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) ids.push_back(te.th32ThreadID);
                } while (Thread32Next(snap, &te));
            }
            CloseHandle(snap);
        }
        std::vector<Paused> paused;
        paused.reserve(ids.size());
        // Nothing below allocates or locks until every thread is let go again.
        bool inside = false;
        for (DWORD id : ids) {
            HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
            if (!t) continue;
            if (SuspendThread(t) == static_cast<DWORD>(-1)) {
                CloseHandle(t);
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            bool in = false;
            if (GetThreadContext(t, &ctx)) {
                const uintptr_t ip = ip_of(ctx);
                for (int i = 0; i < count; ++i) {
                    const uintptr_t lo = reinterpret_cast<uintptr_t>(writes[i].at);
                    if (ip >= lo && ip < lo + writes[i].size) in = true;
                }
            }
            inside |= in;
            paused.push_back({t, in});
        }
        if (!inside) {
            for (int i = 0; i < count; ++i) std::memcpy(writes[i].at, writes[i].bytes, writes[i].size);
            done = true;
        }
        busy_last = 0;
        for (const Paused& p : paused) {
            busy_last += p.inside ? 1 : 0;
            ResumeThread(p.thread);
            CloseHandle(p.thread);
        }
        if (!done) Sleep(1);
    }
    for (int i = 0; i < count; ++i) {
        DWORD ignored = 0;
        VirtualProtect(writes[i].at, writes[i].size, old[i], &ignored);
        FlushInstructionCache(GetCurrentProcess(), writes[i].at, writes[i].size);
    }
    if (!done) {
        LOG_ERROR("%s: a thread of the game kept running the code to change (%d at the last of %d tries); unchanged",
                  what, busy_last, tries);
    }
    return done;
}
