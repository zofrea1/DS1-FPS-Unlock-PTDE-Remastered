#include "patchwatch.h"

#include "fpsu_buildcfg.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <intrin.h>
#include <share.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#if FPSU_DIAGNOSTICS

namespace {

using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);

constexpr size_t kRunMax = 32;        // a longer changed run is kept as several
constexpr size_t kCaptureMax = 0x2000;  // bytes kept from before a write
constexpr ULONGLONG kStaleMs = 1000;  // a write whose protection is never put back is taken as done after this

struct Pending {
    DWORD thread = 0;
    uintptr_t addr = 0;
    uintptr_t caller = 0;
    ULONGLONG at = 0;
    std::vector<uint8_t> before;
};

// State of a run: 0 as this DLL last wrote it, 1 the bytes from before the first write back, 2 other bytes.
struct Run {
    uintptr_t addr = 0;
    uint32_t len = 0;
    uint8_t original[kRunMax] = {};
    uint8_t expected[kRunMax] = {};
    uint8_t seen[kRunMax] = {};
    uintptr_t first_caller = 0;
    uintptr_t last_caller = 0;
    ULONGLONG first_ms = 0;
    ULONGLONG last_ms = 0;
    int writes = 0;
    int state = 0;
    ULONGLONG state_ms = 0;
    int reverts = 0;
    ULONGLONG first_revert_ms = 0;
};

VirtualProtectFn g_real = nullptr;
uintptr_t g_image = 0, g_image_end = 0, g_self = 0, g_self_end = 0;
ULONGLONG g_t0 = 0;
CRITICAL_SECTION g_lock;
std::vector<Pending>* g_pending = nullptr;
std::vector<Run>* g_runs = nullptr;
std::wstring g_file;
volatile LONG g_checking = 0;

bool writable(DWORD p) {
    return (p & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

ULONGLONG ms() {
    return GetTickCount64() - g_t0;
}

// No C++ objects here (__try).
bool copy_bytes(void* dst, const void* src, size_t n) {
    __try {
        std::memcpy(dst, src, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void hex(char* out, size_t cap, const uint8_t* b, size_t n) {
    size_t at = 0;
    for (size_t i = 0; i < n && at + 3 < cap; ++i) at += std::snprintf(out + at, cap - at, "%02x", b[i]);
    if (at < cap) out[at] = 0;
}

void who(char* out, size_t cap, uintptr_t caller) {
    if (caller >= g_self && caller < g_self_end) {
        std::snprintf(out, cap, "dll+%llX", static_cast<unsigned long long>(caller - g_self));
    } else if (caller >= g_image && caller < g_image_end) {
        std::snprintf(out, cap, "game+%llX", static_cast<unsigned long long>(caller - g_image));
    } else {
        std::snprintf(out, cap, "%llX", static_cast<unsigned long long>(caller));
    }
}

// Under g_lock. A pending write is done: every byte run that differs from before becomes (or updates) a run.
void finish(const Pending& p) {
    const size_t n = p.before.size();
    std::vector<uint8_t> now(n);
    if (!copy_bytes(now.data(), reinterpret_cast<const void*>(p.addr), n)) return;
    const ULONGLONG t = ms();
    size_t i = 0;
    while (i < n) {
        if (now[i] == p.before[i]) {
            ++i;
            continue;
        }
        const size_t s = i;
        while (i < n && now[i] != p.before[i] && i - s < kRunMax) ++i;
        const uintptr_t a = p.addr + s;
        const uint32_t len = static_cast<uint32_t>(i - s);
        Run* run = nullptr;
        for (Run& r : *g_runs) {
            if (r.addr == a && r.len == len) run = &r;
        }
        if (!run) {
            g_runs->push_back(Run{});
            run = &g_runs->back();
            run->addr = a;
            run->len = len;
            std::memcpy(run->original, &p.before[s], len);
            run->first_caller = p.caller;
            run->first_ms = t;
        }
        run->last_caller = p.caller;
        run->last_ms = t;
        ++run->writes;
    }
    // Every run inside the written range now expects what is there (a later write by this DLL, e.g. a setting
    // switched on the settings page, is not a revert).
    for (Run& r : *g_runs) {
        if (r.addr + r.len <= p.addr || r.addr >= p.addr + n) continue;
        if (copy_bytes(r.expected, reinterpret_cast<const void*>(r.addr), r.len)) {
            std::memcpy(r.seen, r.expected, r.len);
            r.state = 0;
        }
    }
}

// Under g_lock: finishes this thread's pending write at ADDR, if any. True when there was one (the call is the
// write's protection put back).
bool finish_at(uintptr_t addr, DWORD thread) {
    bool found = false;
    for (size_t k = 0; k < g_pending->size();) {
        Pending& p = (*g_pending)[k];
        if (p.addr == addr && p.thread == thread) {
            finish(p);
            g_pending->erase(g_pending->begin() + static_cast<std::ptrdiff_t>(k));
            found = true;
        } else {
            ++k;
        }
    }
    return found;
}

BOOL WINAPI hk_virtual_protect(LPVOID address, SIZE_T size, DWORD protect, PDWORD old) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(address);
    const uintptr_t caller = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const bool image = a >= g_image && a < g_image_end;
    const DWORD thread = GetCurrentThreadId();
    bool restore = false;
    if (image) {
        EnterCriticalSection(&g_lock);
        restore = finish_at(a, thread);
        LeaveCriticalSection(&g_lock);
    }
    const BOOL ok = g_real(address, size, protect, old);
    if (ok && image && !restore && writable(protect)) {
        Pending p;
        p.thread = thread;
        p.addr = a;
        p.caller = caller;
        p.at = GetTickCount64();
        size_t n = size < kCaptureMax ? size : kCaptureMax;
        if (a + n > g_image_end) n = g_image_end - a;
        p.before.resize(n);
        if (copy_bytes(p.before.data(), address, n)) {
            EnterCriticalSection(&g_lock);
            g_pending->push_back(std::move(p));
            LeaveCriticalSection(&g_lock);
        }
    }
    return ok;
}

const char* state_name(int s) {
    return s == 0 ? "as written" : s == 1 ? "ORIGINAL BACK" : "OTHER BYTES";
}

void write_file() {
    FILE* f = _wfsopen(g_file.c_str(), L"wb", _SH_DENYNO);  // readable while written, as _wfopen's
    if (!f) return;
    std::fprintf(f, "# PatchWatch at +%.1f s: rva len state since(s) reverts first_revert(s) first_write(s) writes "
                    "first_writer last_writer original expected now\n", ms() / 1000.0);
    for (const Run& r : *g_runs) {
        char o[80], e[80], n[80], w1[40], w2[40];
        hex(o, sizeof(o), r.original, r.len);
        hex(e, sizeof(e), r.expected, r.len);
        hex(n, sizeof(n), r.seen, r.len);
        who(w1, sizeof(w1), r.first_caller);
        who(w2, sizeof(w2), r.last_caller);
        std::fprintf(f, "%08llX %2u %-13s %8.1f %3d %8.1f %8.1f %3d %s %s %s %s %s\n",
                     static_cast<unsigned long long>(r.addr - g_image), r.len, state_name(r.state),
                     r.state_ms / 1000.0, r.reverts, r.first_revert_ms / 1000.0, r.first_ms / 1000.0, r.writes, w1,
                     w2, o, e, n);
    }
    std::fclose(f);
}

DWORD WINAPI checker(void*) {
    ULONGLONG next_file = 0;
    for (;;) {
        Sleep(250);
        EnterCriticalSection(&g_lock);
        const ULONGLONG now = GetTickCount64();
        for (size_t k = 0; k < g_pending->size();) {
            if (now - (*g_pending)[k].at > kStaleMs) {
                finish((*g_pending)[k]);
                g_pending->erase(g_pending->begin() + static_cast<std::ptrdiff_t>(k));
            } else {
                ++k;
            }
        }
        for (Run& r : *g_runs) {
            uint8_t cur[kRunMax];
            if (!copy_bytes(cur, reinterpret_cast<const void*>(r.addr), r.len)) continue;
            const int st = std::memcmp(cur, r.expected, r.len) == 0   ? 0
                           : std::memcmp(cur, r.original, r.len) == 0 ? 1
                                                                      : 2;
            const bool bytes_moved = std::memcmp(cur, r.seen, r.len) != 0;
            std::memcpy(r.seen, cur, r.len);
            if (st == r.state && !(st == 2 && bytes_moved)) continue;
            const int was = r.state;
            r.state = st;
            r.state_ms = ms();
            if (st != 0 && was == 0) {
                ++r.reverts;
                if (!r.first_revert_ms) r.first_revert_ms = r.state_ms;
            }
            char o[80], e[80], n[80], w[40];
            hex(o, sizeof(o), r.original, r.len);
            hex(e, sizeof(e), r.expected, r.len);
            hex(n, sizeof(n), cur, r.len);
            who(w, sizeof(w), r.first_caller);
            LOG_INFO("PatchWatch: +%.1f s: %llX (%u bytes, written by %s) %s -> %s: now %s (written %s, original %s)",
                     r.state_ms / 1000.0, static_cast<unsigned long long>(r.addr - g_image), r.len, w,
                     state_name(was), state_name(st), n, e, o);
        }
        if (now >= next_file) {
            write_file();
            next_file = now + 5000;
        }
        LeaveCriticalSection(&g_lock);
    }
}

}  // namespace

void patchwatch_record_start(void* self_module) {
    if (g_real) return;
    g_t0 = GetTickCount64();
    InitializeCriticalSection(&g_lock);
    g_pending = new std::vector<Pending>();
    g_runs = new std::vector<Run>();
    g_image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto* gnt = reinterpret_cast<IMAGE_NT_HEADERS*>(g_image + reinterpret_cast<IMAGE_DOS_HEADER*>(g_image)->e_lfanew);
    g_image_end = g_image + gnt->OptionalHeader.SizeOfImage;
    auto* base = static_cast<uint8_t*>(self_module);
    g_self = reinterpret_cast<uintptr_t>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    g_self_end = g_self + nt->OptionalHeader.SizeOfImage;
    // This DLL's own import of VirtualProtect (kernel32), pointed at the recorder.
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        if (!d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), "VirtualProtect") != 0) continue;
            void** slot = reinterpret_cast<void**>(&iat->u1.Function);
            g_real = reinterpret_cast<VirtualProtectFn>(*slot);
            DWORD old = 0;
            if (g_real(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot),
                                           reinterpret_cast<void*>(&hk_virtual_protect));
                g_real(slot, sizeof(void*), old, &old);
            }
            return;
        }
    }
}

void patchwatch_start(const std::wstring& dir) {
    if (!g_real) {
        LOG_ERROR("PatchWatch: the recorder is not in (VirtualProtect not imported?)");
        return;
    }
    if (InterlockedExchange(&g_checking, 1)) return;
    g_file = dir + L"fpsu-patchwatch.txt";
    HANDLE t = CreateThread(nullptr, 0, checker, nullptr, 0, nullptr);
    if (t) CloseHandle(t);
    LOG_INFO("PatchWatch: on (dll at %llX, game %llX..%llX); changes go to the log, the list to fpsu-patchwatch.txt",
             static_cast<unsigned long long>(g_self), static_cast<unsigned long long>(g_image),
             static_cast<unsigned long long>(g_image_end));
}

bool patchwatch_command(const std::string& cmd) {
    if (cmd != "pw") return false;
    if (!g_real || !g_checking) {
        LOG_INFO("[cmd] pw: PatchWatch is off");
        return true;
    }
    EnterCriticalSection(&g_lock);
    int counts[3] = {};
    for (const Run& r : *g_runs) ++counts[r.state];
    LOG_INFO("[cmd] pw +%.1f s: %zu runs: %d as written, %d original back, %d other bytes", ms() / 1000.0,
             g_runs->size(), counts[0], counts[1], counts[2]);
    for (const Run& r : *g_runs) {
        if (r.state == 0 && r.reverts == 0) continue;
        char w[40];
        who(w, sizeof(w), r.first_caller);
        LOG_INFO("[cmd] pw   %llX (%u, %s): %s since +%.1f s, %d reverts, first at +%.1f s",
                 static_cast<unsigned long long>(r.addr - g_image), r.len, w, state_name(r.state),
                 r.state_ms / 1000.0, r.reverts, r.first_revert_ms / 1000.0);
    }
    write_file();
    LeaveCriticalSection(&g_lock);
    return true;
}

#else

void patchwatch_record_start(void*) {}
void patchwatch_start(const std::wstring&) {}
bool patchwatch_command(const std::string&) {
    return false;
}

#endif  // FPSU_DIAGNOSTICS
