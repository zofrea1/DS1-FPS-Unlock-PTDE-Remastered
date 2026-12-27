#include "onlineguard.h"

#include "fpsu_buildcfg.h"
#include "log.h"
#include "saferead.h"
#include "savewait.h"
#include "settings.h"

#include "dearxan.h"

#include <intrin.h>
#include <wtsapi32.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <unordered_map>
#include <vector>

namespace onlineguard {

namespace {

using VirtualProtectFn = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD, PDWORD);

constexpr uintptr_t kPage = 0x1000;
constexpr size_t kCaptureMax = 0x10000;  // bytes kept from before a write (this DLL's writes are a few bytes)
constexpr ULONGLONG kStaleMs = 1000;     // a write whose protection is never put back is taken as done after this
constexpr DWORD kStepMs = 20;
constexpr DWORD kStandbyStepMs = 250;    // offline, before a Log In: only this DLL's writes are kept up to date
constexpr size_t kPagesPerStep = 96;     // about 10,600 pages: one pass in a little over 2 s
constexpr DWORD kConfirmMs = 400;        // a difference is looked at again after this before it counts
constexpr DWORD kCloseAfterMs = 20000;   // the game closes when the message is dismissed, or after this
constexpr DWORD kPrefetchWaitMs = 15000;

// Arxan's own bookkeeping inside the game's code section: with its checks switched off it still rewrites these while
// the game runs (the whole image is read-write-execute from its start-up on, so it needs no VirtualProtect). Measured
// 2026-12-14 over kills, area loads, a death, menus and idle time; no code runs at either.
struct Slot {
    uint32_t rva;
    uint32_t size;
};
constexpr Slot kArxanSlots[] = {
    {0x6EFDA6, 8},   // padding after the function that ends at 0x6EFDA5: a new 64-bit value every minute or so
    {0x125E953, 4},  // a dword in a stub, before 0x125E957 (mov [rdx+rax*8], rcx): 0 or 1
};

struct Region {
    uintptr_t start = 0;
    size_t size = 0;
    size_t file_offset = 0;
    char name[9] = {};
};

struct Pending {
    DWORD thread = 0;
    uintptr_t addr = 0;
    ULONGLONG at = 0;
    std::vector<uint8_t> before;
};

struct Range {
    uintptr_t start = 0;
    uintptr_t end = 0;
};

uintptr_t g_image = 0;
uintptr_t g_image_end = 0;
VirtualProtectFn g_real = nullptr;
CRITICAL_SECTION g_lock;
std::vector<Pending>* g_pending = nullptr;
std::vector<Range>* g_left_writable = nullptr;  // made writable by this DLL and never put back: its own from then on
std::unordered_map<uintptr_t, std::vector<uint8_t>>* g_expected = nullptr;  // page -> its bytes, where not the file's
std::vector<Region>* g_regions = nullptr;
const uint8_t* g_view = nullptr;
size_t g_view_size = 0;
size_t g_compared = 0;
HANDLE g_done = nullptr;
HANDLE g_prefetch = nullptr;
void (*g_early)() = nullptr;
bool g_report_only = false;
bool g_taken = false;
bool g_skipped = false;  // not taken for a launcher's or Seamless Co-op's own switch (g_line says which)
// Changes and a debugger close the game: from the start with StartOffline = false, from a Log In that passed the
// check with StartOffline = true (offline before it, anything goes).
std::atomic<bool> g_enforcing{false};
std::atomic<bool> g_aside{false};  // stood aside for this run (ChainDll loads another mod: stand_aside)
std::atomic<bool> g_login_checked{false};  // a Log In passed allow_login's check
std::atomic<int> g_outcome{static_cast<int>(Outcome::NotTaken)};
std::atomic<int> g_own_writes{0};
std::atomic<long long> g_own_bytes{0};
std::atomic<bool> g_tripped{false};
wchar_t g_ini_name[MAX_PATH] = L"DSR-FPS-Unlock.ini";
char g_line[1024] = "";
wchar_t g_text[2048] = L"";
wchar_t g_refusal[2048] = L"";

bool writable(DWORD p) {
    return (p & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
}

const Region* region_of(uintptr_t a) {
    for (const Region& r : *g_regions) {
        if (a >= r.start && a < r.start + r.size) return &r;
    }
    return nullptr;
}

uintptr_t page_of(const Region& r, uintptr_t a) {
    return r.start + ((a - r.start) & ~(kPage - 1));
}

size_t page_len(const Region& r, uintptr_t page) {
    const size_t left = r.start + r.size - page;
    return left < kPage ? left : kPage;
}

const uint8_t* file_bytes(const Region& r, uintptr_t a) {
    return g_view + r.file_offset + (a - r.start);
}

// Under g_lock: the reference for a page, its expected copy where it has one, else the file's bytes.
const uint8_t* reference(const Region& r, uintptr_t page) {
    const auto it = g_expected->find(page);
    return it != g_expected->end() ? it->second.data() : file_bytes(r, page);
}

// Under g_lock: the page's expected copy, made from the file's bytes the first time.
std::vector<uint8_t>& expected_page(const Region& r, uintptr_t page) {
    auto it = g_expected->find(page);
    if (it == g_expected->end()) {
        const uint8_t* from = file_bytes(r, page);
        it = g_expected->emplace(page, std::vector<uint8_t>(from, from + page_len(r, page))).first;
    }
    return it->second;
}

// Under g_lock: byte A is expected to hold V from now on.
void expect_byte(uintptr_t a, uint8_t v) {
    const Region* r = region_of(a);
    if (!r) return;
    const uintptr_t page = page_of(*r, a);
    expected_page(*r, page)[a - page] = v;
}

// Under g_lock: a write of this DLL is done; the bytes it changed are expected from now on.
void finish(const Pending& p) {
    const size_t n = p.before.size();
    std::vector<uint8_t> now(n);
    if (!safe_read(p.addr, now.data(), n)) return;
    int changed = 0;
    for (size_t i = 0; i < n; ++i) {
        if (now[i] == p.before[i]) continue;
        expect_byte(p.addr + i, now[i]);
        ++changed;
    }
    if (changed) {
        g_own_writes.fetch_add(1, std::memory_order_relaxed);
        g_own_bytes.fetch_add(changed, std::memory_order_relaxed);
    }
}

// Under g_lock: finishes this thread's pending write at ADDR. True when there was one (this call puts its protection
// back).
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

// This DLL's own VirtualProtect (its import, dearxan's calls included).
BOOL WINAPI hk_virtual_protect(LPVOID address, SIZE_T size, DWORD protect, PDWORD old) {
    const uintptr_t a = reinterpret_cast<uintptr_t>(address);
    const bool image = a < g_image_end && a + (size ? size : 1) > g_image;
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
        p.addr = a < g_image ? g_image : a;
        p.at = GetTickCount64();
        size_t n = size < kCaptureMax ? size : kCaptureMax;
        if (p.addr + n > g_image_end) n = g_image_end - p.addr;
        p.before.resize(n);
        if (n && safe_read(p.addr, p.before.data(), n)) {
            EnterCriticalSection(&g_lock);
            g_pending->push_back(std::move(p));
            LeaveCriticalSection(&g_lock);
        }
    }
    return ok;
}

// This DLL's import of VirtualProtect (kernel32) pointed at the recorder; the one already there is called on (PatchWatch's
// recorder in a diagnostics build).
bool hook_own_virtual_protect(HMODULE self) {
    auto* base = reinterpret_cast<uint8_t*>(self);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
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
            if (!g_real(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot),
                                       reinterpret_cast<void*>(&hk_virtual_protect));
            g_real(slot, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

// The executable on disk, mapped read-only, and the parts of the image compared with it: every section that is code or
// read-only data (.text, .rdata and Arxan's second .text in the 1.03.1 build), never a writable one.
bool map_reference(char* why, size_t cap) {
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const HANDLE f = CreateFileW(exe, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        std::snprintf(why, cap, "the game's executable could not be opened (Win32=%lu)", GetLastError());
        return false;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    const HANDLE m = CreateFileMappingW(f, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(f);
    if (!m) {
        std::snprintf(why, cap, "the game's executable could not be mapped (Win32=%lu)", GetLastError());
        return false;
    }
    g_view = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    CloseHandle(m);
    if (!g_view) {
        std::snprintf(why, cap, "the game's executable could not be read (Win32=%lu)", GetLastError());
        return false;
    }
    g_view_size = static_cast<size_t>(size.QuadPart);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_view);
    const auto* live = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        g_image + reinterpret_cast<const IMAGE_DOS_HEADER*>(g_image)->e_lfanew);
    if (g_view_size < 0x1000 || dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > g_view_size) {
        std::snprintf(why, cap, "the game's executable on disk is not a PE file");
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_view + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.TimeDateStamp != live->FileHeader.TimeDateStamp ||
        nt->OptionalHeader.SizeOfImage != live->OptionalHeader.SizeOfImage || nt->OptionalHeader.ImageBase != g_image) {
        std::snprintf(why, cap, "the executable on disk is not the one running (or the game was relocated)");
        return false;
    }
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (reinterpret_cast<const uint8_t*>(sec + 1) > g_view + g_view_size) break;
        const DWORD ch = sec->Characteristics;
        char name[9] = {};
        std::memcpy(name, sec->Name, 8);
        const bool code = (ch & IMAGE_SCN_MEM_EXECUTE) != 0;
        if ((ch & IMAGE_SCN_MEM_WRITE) || !(code || std::strcmp(name, ".rdata") == 0)) continue;
        const size_t n = sec->Misc.VirtualSize < sec->SizeOfRawData ? sec->Misc.VirtualSize : sec->SizeOfRawData;
        if (!n || static_cast<size_t>(sec->PointerToRawData) + n > g_view_size ||
            sec->VirtualAddress + n > live->OptionalHeader.SizeOfImage) {
            continue;
        }
        Region r;
        r.start = g_image + sec->VirtualAddress;
        r.size = n;
        r.file_offset = sec->PointerToRawData;
        std::memcpy(r.name, name, sizeof(r.name));
        g_regions->push_back(r);
        g_compared += n;
    }
    if (g_regions->empty()) {
        std::snprintf(why, cap, "no code section found in the executable");
        return false;
    }
    return true;
}

// Reads the reference in once, so the comparison at the entry point does not wait for the disk.
DWORD WINAPI prefetch(void*) {
    volatile uint8_t sum = 0;
    for (const Region& r : *g_regions) {
        for (size_t at = 0; at < r.size; at += kPage) sum = static_cast<uint8_t>(sum + g_view[r.file_offset + at]);
    }
    (void)sum;
    return 0;
}

// 0 equal, 1 different (FIRST set), -1 unreadable.
int compare(const uint8_t* live, const uint8_t* ref, size_t n, size_t* first) {
    __try {
        if (std::memcmp(live, ref, n) == 0) return 0;
        for (size_t i = 0; i < n; ++i) {
            if (live[i] != ref[i]) {
                *first = i;
                return 1;
            }
        }
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool pending_overlaps(uintptr_t a, size_t n) {
    for (const Pending& p : *g_pending) {
        if (p.addr < a + n && p.addr + p.before.size() > a) return true;
    }
    return false;
}

bool left_writable(uintptr_t a) {
    for (const Range& r : *g_left_writable) {
        if (a >= r.start && a < r.end) return true;
    }
    return false;
}

bool arxan_slot(uintptr_t a) {
    const uintptr_t rva = a - g_image;
    for (const Slot& s : kArxanSlots) {
        if (rva >= s.rva && rva < s.rva + s.size) return true;
    }
    return false;
}

// Under g_lock, at the entry point, before any of the game's code has run: what differs from the file then (Arxan's
// start-up; dearxan's writes are already expected, through the recorder) is the game as it starts.
void take_baseline(size_t* pages, size_t* bytes) {
    for (const Pending& p : *g_pending) finish(p);
    g_pending->clear();
    *pages = *bytes = 0;
    for (const Region& r : *g_regions) {
        for (uintptr_t page = r.start; page < r.start + r.size; page += kPage) {
            const size_t len = page_len(r, page);
            const uint8_t* ref = reference(r, page);
            size_t first = 0;
            if (compare(reinterpret_cast<const uint8_t*>(page), ref, len, &first) != 1) continue;
            std::vector<uint8_t>& e = expected_page(r, page);
            const auto* live = reinterpret_cast<const uint8_t*>(page);
            size_t n = 0;
            for (size_t i = first; i < len; ++i) {
                if (live[i] != e[i]) {
                    e[i] = live[i];
                    ++n;
                }
            }
            ++*pages;
            *bytes += n;
        }
    }
}

wchar_t g_title[] = L"DS1 FPS Unlock";

DWORD WINAPI message_box(void* text) {
    MessageBoxW(nullptr, static_cast<const wchar_t*>(text), g_title, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    return 0;
}

// The message shown by Windows for the session rather than by this process, without waiting: it stays up after the game
// is gone, so the game can close at once. False where that service is missing (Wine, Proton).
bool session_message(const wchar_t* text, DWORD icon) {
    DWORD response = 0;
    return WTSSendMessageW(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, g_title,
                           static_cast<DWORD>((wcslen(g_title) + 1) * sizeof(wchar_t)), const_cast<wchar_t*>(text),
                           static_cast<DWORD>((wcslen(text) + 1) * sizeof(wchar_t)),
                           MB_OK | icon | MB_TOPMOST | MB_SETFOREGROUND, 0, &response, FALSE) != FALSE;
}

// Not in the middle of a save (three seconds at most).
void end_game() {
    savewait::before_the_end();
    TerminateProcess(GetCurrentProcess(), 0x4F47);
}

// Something other than this DLL changed the game, or a debugger is attached: the game is closed (a GuardReportOnly run
// logs it and goes on).
void trip(const char* what_log, const wchar_t* what_text) {
    if (g_aside.load(std::memory_order_acquire)) return;
    if (g_report_only) {
        LOG_ERROR("Online guard (GuardReportOnly, the game stays open): %s", what_log);
        return;
    }
    if (g_tripped.exchange(true)) return;
    log_set_buffered(false);
    LOG_ERROR("Online guard: %s. The game is closed.", what_log);
    swprintf_s(g_text,
               L"The FPS Unlock closed the game.\n\n%ls\n\n"
               L"The FPS Unlock switches off the game's protection (Arxan), so that its own changes are not reported "
               L"online as tampering. In return it allows no other change to the game's code and no debugger while "
               L"the game is online.\n\n"
               L"A trainer or another mod that changes the game's code works offline, with StartOffline = true in %ls "
               L"(the title menu's Log In then keeps the game offline while its code is changed).",
               what_text, g_ini_name);
    if (session_message(g_text, MB_ICONERROR)) end_game();
    // Shown by this process instead: the game closes when it is dismissed, or after 20 s.
    wcscat_s(g_text, L"\n\nThe game closes when you press OK, or by itself in 20 seconds.");
    const HANDLE t = CreateThread(nullptr, 0, message_box, g_text, 0, nullptr);
    if (t) {
        WaitForSingleObject(t, kCloseAfterMs);
        CloseHandle(t);
    }
    end_game();
}

struct Suspect {
    uintptr_t addr = 0;
    int kind = 0;  // 1 changed bytes, 2 unreadable
};

// Under g_lock: one page. A difference this DLL explains (a write of its own still going on, or a range it left
// writable) is taken in; anything else is returned.
Suspect check_page(const Region& r, uintptr_t page) {
    const size_t len = page_len(r, page);
    if (pending_overlaps(page, len)) return {};
    const uint8_t* ref = reference(r, page);
    size_t first = 0;
    const int c = compare(reinterpret_cast<const uint8_t*>(page), ref, len, &first);
    if (c == 0) return {};
    if (c < 0) return {page, 2};
    const auto* live = reinterpret_cast<const uint8_t*>(page);
    for (size_t i = first; i < len; ++i) {
        if (live[i] == ref[i]) continue;
        if (left_writable(page + i) || arxan_slot(page + i)) {
            expect_byte(page + i, live[i]);
            ref = reference(r, page);
            continue;
        }
        return {page + i, 1};
    }
    return {};
}

void describe_change(uintptr_t a, char* log_line, size_t log_cap, wchar_t* text, size_t text_cap) {
    const Region* r = region_of(a);
    uint8_t live[8] = {}, ref[8] = {};
    size_t n = 0;
    if (r) {
        n = r->start + r->size - a;
        if (n > sizeof(live)) n = sizeof(live);
        safe_read(a, live, n);
        EnterCriticalSection(&g_lock);
        std::memcpy(ref, reference(*r, page_of(*r, a)) + (a - page_of(*r, a)), n);
        LeaveCriticalSection(&g_lock);
    }
    char was[32] = "", now[32] = "";
    for (size_t i = 0; i < n; ++i) {
        std::snprintf(was + 2 * i, 3, "%02x", ref[i]);
        std::snprintf(now + 2 * i, 3, "%02x", live[i]);
    }
    std::snprintf(log_line, log_cap, "something else changed the game's code at DarkSoulsRemastered.exe+0x%llX (%s): %s, "
                                     "expected %s",
                  static_cast<unsigned long long>(a - g_image), r ? r->name : "?", now, was);
    swprintf_s(text, text_cap, L"Something other than the FPS Unlock changed the game's code (at "
                               L"DarkSoulsRemastered.exe+0x%llX).",
               static_cast<unsigned long long>(a - g_image));
}

bool debugger_attached() {
    BOOL remote = FALSE;
    return IsDebuggerPresent() || (CheckRemoteDebuggerPresent(GetCurrentProcess(), &remote) && remote);
}

// Under g_lock: a write of this DLL whose protection was never put back is taken as done, and its range as its own
// from then on.
void retire_stale(ULONGLONG now) {
    for (size_t k = 0; k < g_pending->size();) {
        const Pending& p = (*g_pending)[k];
        if (now - p.at > kStaleMs) {
            finish(p);
            g_left_writable->push_back(Range{p.addr, p.addr + p.before.size()});
            g_pending->erase(g_pending->begin() + static_cast<std::ptrdiff_t>(k));
        } else {
            ++k;
        }
    }
}

DWORD WINAPI scanner(void*) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    size_t region = 0;
    uintptr_t page = (*g_regions)[0].start;
    ULONGLONG next_aside = 0;
    int debugger_seen = 0;
    bool said_debugger = false;
    for (;;) {
        const bool enforcing = g_enforcing.load(std::memory_order_acquire);
        Sleep(enforcing ? kStepMs : kStandbyStepMs);
        if (g_aside.load(std::memory_order_acquire)) return 0;  // stand_aside logged it
        const ULONGLONG now = GetTickCount64();
        if (now >= next_aside) {
            next_aside = now + 1000;
            if (GetModuleHandleW(L"ds1sc.dll")) {
                LOG_INFO("Online guard: Seamless Co-op (ds1sc.dll) is loaded and runs its own networking; the guard "
                         "stops");
                return 0;
            }
        }
        // A debugger: seen twice in a row (two steps apart).
        if (enforcing && debugger_attached()) {
            if (++debugger_seen >= 2 && !said_debugger) {
                said_debugger = g_report_only;
                trip("a debugger is attached to the game", L"A debugger is attached to the game.");
            }
        } else {
            debugger_seen = 0;
        }
        Suspect s;
        EnterCriticalSection(&g_lock);
        retire_stale(now);
        if (!enforcing) {
            // Offline before a Log In: nothing is compared (allow_login compares it all).
            LeaveCriticalSection(&g_lock);
            continue;
        }
        for (size_t k = 0; k < kPagesPerStep && !s.addr; ++k) {
            const Region& r = (*g_regions)[region];
            s = check_page(r, page);
            if (s.addr) break;
            page += kPage;
            if (page >= r.start + r.size) {
                region = (region + 1) % g_regions->size();
                page = (*g_regions)[region].start;
            }
        }
        LeaveCriticalSection(&g_lock);
        if (!s.addr) continue;
        // Looked at again a little later: still there and still not this DLL's, it counts.
        Sleep(kConfirmMs);
        const Region& r = (*g_regions)[region];
        EnterCriticalSection(&g_lock);
        const Suspect again = check_page(r, page);
        LeaveCriticalSection(&g_lock);
        if (!again.addr) continue;
        char line[256];
        wchar_t text[256];
        if (again.kind == 2) {
            std::snprintf(line, sizeof(line), "a page of the game's code at DarkSoulsRemastered.exe+0x%llX became "
                                              "unreadable",
                          static_cast<unsigned long long>(again.addr - g_image));
            swprintf_s(text, L"A page of the game's code became unreadable (at DarkSoulsRemastered.exe+0x%llX).",
                       static_cast<unsigned long long>(again.addr - g_image));
        } else {
            describe_change(again.addr, line, sizeof(line), text, sizeof(text) / sizeof(text[0]));
        }
        trip(line, text);
        // GuardReportOnly: the page as it is now becomes the expected one, so the same change is told once.
        EnterCriticalSection(&g_lock);
        if (again.kind == 1) {
            std::vector<uint8_t>& e = expected_page(r, page);
            safe_read(page, e.data(), e.size());
        }
        LeaveCriticalSection(&g_lock);
        page += kPage;
        if (page >= r.start + r.size) {
            region = (region + 1) % g_regions->size();
            page = (*g_regions)[region].start;
        }
    }
}

// dearxan's callback: the game's entry point, held until this returns; none of the game's code has run yet.
void __cdecl on_dearxan(const dearxan::detail::DearxanResult* res, void*) {
    int status = 0;
    bool detected = false;
    bool entry = false;
    char error[300] = "";
    if (res) {
        // Fields past the size dearxan reports are not read (its ABI rule).
        const size_t size = res->result_size;
        auto has = [size](size_t end) { return end <= size; };
        if (has(offsetof(dearxan::detail::DearxanResult, status) + sizeof(int))) status = res->status;
        if (status != dearxan::detail::DearxanSuccess &&
            has(offsetof(dearxan::detail::DearxanResult, error_msg_size) + sizeof(size_t)) && res->error_msg &&
            res->error_msg_size) {
            const size_t n = res->error_msg_size < sizeof(error) - 1 ? res->error_msg_size : sizeof(error) - 1;
            std::memcpy(error, res->error_msg, n);
            error[n] = 0;
        }
        if (has(offsetof(dearxan::detail::DearxanResult, is_arxan_detected) + 1)) detected = res->is_arxan_detected;
        if (has(offsetof(dearxan::detail::DearxanResult, is_executing_entrypoint) + 1)) {
            entry = res->is_executing_entrypoint;
        }
    }
    if (status != dearxan::detail::DearxanSuccess) {
        std::snprintf(g_line, sizeof(g_line), "dearxan could not switch Arxan off (status %d%s%s)", status,
                      error[0] ? ": " : "", error);
    } else if (!detected) {
        std::snprintf(g_line, sizeof(g_line), "dearxan found no Arxan in this executable");
    } else if (!entry) {
        // Started from DllMain, the callback comes at the entry point; else the game may already run and the state it
        // starts in is not known.
        std::snprintf(g_line, sizeof(g_line), "dearxan's callback did not come at the game's entry point");
    } else {
        if (g_prefetch) {
            WaitForSingleObject(g_prefetch, kPrefetchWaitMs);
            CloseHandle(g_prefetch);
            g_prefetch = nullptr;
        }
        size_t pages = 0, bytes = 0;
        const ULONGLONG t0 = GetTickCount64();
        EnterCriticalSection(&g_lock);
        take_baseline(&pages, &bytes);
        LeaveCriticalSection(&g_lock);
        const HANDLE t = CreateThread(nullptr, 0, scanner, nullptr, 0, nullptr);
        if (t) {
            CloseHandle(t);
            std::snprintf(g_line, sizeof(g_line),
                          "Arxan switched off by dearxan 0.5.8 at the game's entry point (%d writes, %lld bytes, through "
                          "this DLL); %zu more bytes on %zu pages differ from the executable then (taken as the game's "
                          "start-up); %.1f MB of code and read-only data in %zu sections compared with the executable "
                          "(baseline %llu ms); %s%s",
                          g_own_writes.load(), g_own_bytes.load(), bytes, pages, g_compared / 1048576.0,
                          g_regions->size(), GetTickCount64() - t0,
                          g_enforcing.load() ? "the guard watches from the start"
                                             : "offline the guard only keeps this DLL's writes, and the title menu's Log "
                                               "In compares the game's code first",
                          g_report_only ? "; GuardReportOnly: changes are logged, the game is not closed" : "");
            g_outcome.store(static_cast<int>(Outcome::On));
        } else {
            std::snprintf(g_line, sizeof(g_line), "the guard's thread could not be started (Win32=%lu)",
                          GetLastError());
        }
    }
    if (g_outcome.load() != static_cast<int>(Outcome::On)) g_outcome.store(static_cast<int>(Outcome::Failed));
    if (g_early) g_early();
    SetEvent(g_done);
}

// The program that started the game, when it is a launcher that brings its own Arxan switch: Seamless Co-op's
// (ds1sc_launcher.exe: CreateProcess suspended, then ds1sc.dll by a remote LoadLibraryA, after this DLL's DllMain) or
// ModEngine 2's, which can load ds1sc.dll too. Its name, or nullptr.
const wchar_t* started_by_launcher() {
    struct BasicInfo {
        LONG exit_status;
        void* peb;
        ULONG_PTR affinity;
        LONG priority;
        ULONG_PTR pid;
        ULONG_PTR parent_pid;
    };
    using QueryFn = LONG(NTAPI*)(HANDLE, ULONG, void*, ULONG, ULONG*);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto query = ntdll ? reinterpret_cast<QueryFn>(GetProcAddress(ntdll, "NtQueryInformationProcess")) : nullptr;
    BasicInfo info{};
    ULONG got = 0;
    if (!query || query(GetCurrentProcess(), 0 /* ProcessBasicInformation */, &info, sizeof(info), &got) < 0) {
        return nullptr;
    }
    const HANDLE parent =
        OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(info.parent_pid));
    if (!parent) return nullptr;
    wchar_t path[MAX_PATH] = {};
    DWORD n = MAX_PATH;
    const BOOL ok = QueryFullProcessImageNameW(parent, 0, path, &n);
    CloseHandle(parent);
    if (!ok) return nullptr;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    static const wchar_t* const kLaunchers[] = {L"ds1sc_launcher.exe", L"modengine2_launcher.exe"};
    for (const wchar_t* launcher : kLaunchers) {
        if (_wcsicmp(name, launcher) == 0) return launcher;
    }
    return nullptr;
}

// Under g_lock: the whole of the compared image, page by page; the first difference this DLL does not explain.
Suspect check_all() {
    for (const Region& r : *g_regions) {
        for (uintptr_t page = r.start; page < r.start + r.size; page += kPage) {
            const Suspect s = check_page(r, page);
            if (s.addr) return s;
        }
    }
    return {};
}

DWORD WINAPI refusal_box(void* text) {
    MessageBoxW(nullptr, static_cast<const wchar_t*>(text), g_title,
                MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    free(text);
    return 0;
}

// A Log In kept offline: logged, and the game's own message box on a thread of its own (the game goes on, offline).
void refuse_login(const char* what_log, const wchar_t* what_text) {
    LOG_INFO("Online guard: Log In kept offline: %s", what_log);
    swprintf_s(g_refusal,
               L"The game stays offline.\n\n%ls\n\n"
               L"The FPS Unlock switches off the game's protection (Arxan), so that its own changes are not reported "
               L"online as tampering, and lets the game go online only while nothing else has changed the game's code "
               L"and no debugger is attached.\n\n"
               L"To play online, close the tool or mod that changed the game and start the game again.",
               what_text);
    wchar_t* text = _wcsdup(g_refusal);
    if (!text) return;
    const HANDLE t = CreateThread(nullptr, 0, refusal_box, text, 0, nullptr);
    if (t) {
        CloseHandle(t);
    } else {
        free(text);
    }
}

}  // namespace

void stand_aside(const char* why) {
    if (!g_taken || g_aside.exchange(true, std::memory_order_acq_rel)) return;
    LOG_INFO("Online guard: stands aside for this run: %s. Nothing is compared and the game is not closed; Log In goes "
             "online as the game's own, with the game's protection still off",
             why);
}

void enforce_now(const char* why) {
    if (static_cast<Outcome>(g_outcome.load()) != Outcome::On || g_enforcing.exchange(true)) return;
    LOG_INFO("Online guard: watching from now on, offline too: %s", why);
}

bool allow_login() {
    if (static_cast<Outcome>(g_outcome.load()) != Outcome::On) return false;
    if (g_aside.load(std::memory_order_acquire)) return true;  // the protection is off; nothing else is asked
    // The step runs on every update while the login goes on: checked once, the guard watches from then on. Also when it
    // already watched (GuardOffline, enforce_now): its background pass may not have reached a change yet.
    if (g_login_checked.load(std::memory_order_acquire)) return true;
    if (debugger_attached()) {
        refuse_login("a debugger is attached to the game", L"A debugger is attached to the game.");
        return false;
    }
    // Two passes when the first finds something, as the scanner looks twice before a difference counts.
    const ULONGLONG t0 = GetTickCount64();
    EnterCriticalSection(&g_lock);
    retire_stale(t0);
    Suspect s = check_all();
    LeaveCriticalSection(&g_lock);
    if (s.addr) {
        Sleep(kConfirmMs);
        EnterCriticalSection(&g_lock);
        retire_stale(GetTickCount64());
        s = check_all();
        LeaveCriticalSection(&g_lock);
    }
    if (s.addr && g_aside.load(std::memory_order_acquire)) return true;  // stood aside while this check ran
    if (s.addr) {
        char line[256];
        wchar_t text[256];
        if (s.kind == 2) {
            std::snprintf(line, sizeof(line), "a page of the game's code at DarkSoulsRemastered.exe+0x%llX is unreadable",
                          static_cast<unsigned long long>(s.addr - g_image));
            swprintf_s(text, L"A page of the game's code is unreadable (at DarkSoulsRemastered.exe+0x%llX).",
                       static_cast<unsigned long long>(s.addr - g_image));
        } else {
            describe_change(s.addr, line, sizeof(line), text, sizeof(text) / sizeof(text[0]));
        }
        refuse_login(line, text);
        return false;
    }
    g_enforcing.store(true, std::memory_order_release);
    g_login_checked.store(true, std::memory_order_release);
    LOG_INFO("Online guard: Log In: the game's code is as the game started it and this DLL changed it (%.1f MB "
             "compared in %llu ms); the game goes online, and from now on any other change to the game's code or a "
             "debugger closes it",
             g_compared / 1048576.0, GetTickCount64() - t0);
    return true;
}

bool attach(HMODULE self, const wchar_t* dll_path, void (*early)()) {
    // Seamless Co-op's launcher (or ModEngine 2's): ds1sc.dll switches Arxan off itself and runs its own networking.
    if (const wchar_t* launcher = started_by_launcher()) {
        std::snprintf(g_line, sizeof(g_line), "the game was started by %ls, which switches the game's protection off "
                                              "its own way; not taken",
                      launcher);
        g_skipped = true;
        return false;
    }
    if (GetModuleHandleW(L"ds1sc.dll")) {
        std::snprintf(g_line, sizeof(g_line), "Seamless Co-op (ds1sc.dll) is already loaded; not taken");
        g_skipped = true;
        return false;
    }
    // PvP Overhaul (dllmain.cpp's check, repeated here: DllMain cannot log yet).
    wchar_t dir[MAX_PATH];
    lstrcpynW(dir, dll_path, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (!slash) return false;
    slash[1] = 0;
    wchar_t dll[MAX_PATH], ini[MAX_PATH];
    if (swprintf_s(dll, L"%sd3d11.dll", dir) < 0 || swprintf_s(ini, L"%sd3d11_mod.ini", dir) < 0) return false;
    if (GetFileAttributesW(dll) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    wchar_t ini_path[MAX_PATH];
    settings_ini_path(dll_path, ini_path, MAX_PATH);
    if (const wchar_t* name = wcsrchr(ini_path, L'\\')) lstrcpynW(g_ini_name, name + 1, MAX_PATH);
    g_taken = true;
    g_enforcing.store(!settings_start_offline_wanted(dll_path) || settings_guard_offline_wanted(dll_path));
    g_report_only = settings_guard_report_only_wanted(dll_path);
    g_early = early;
    g_image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
        g_image + reinterpret_cast<const IMAGE_DOS_HEADER*>(g_image)->e_lfanew);
    g_image_end = g_image + nt->OptionalHeader.SizeOfImage;
    InitializeCriticalSection(&g_lock);
    g_pending = new std::vector<Pending>();
    g_left_writable = new std::vector<Range>();
    g_expected = new std::unordered_map<uintptr_t, std::vector<uint8_t>>();
    g_regions = new std::vector<Region>();
    g_done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_done) {
        // Nothing started: the worker keeps the run offline.
        std::snprintf(g_line, sizeof(g_line), "no event for the start-up order (Win32=%lu)", GetLastError());
        g_outcome.store(static_cast<int>(Outcome::Failed));
        return false;
    }
    if (!map_reference(g_line, sizeof(g_line))) {
        g_outcome.store(static_cast<int>(Outcome::Failed));
        SetEvent(g_done);
        return false;
    }
    if (!hook_own_virtual_protect(self)) {
        std::snprintf(g_line, sizeof(g_line), "this DLL's writes to the game could not be recorded (no VirtualProtect "
                                              "import)");
        g_outcome.store(static_cast<int>(Outcome::Failed));
        SetEvent(g_done);
        return false;
    }
    g_prefetch = CreateThread(nullptr, 0, prefetch, nullptr, 0, nullptr);
    dearxan::detail::dearxan_neuter_arxan(&on_dearxan, nullptr);
    return true;
}

Outcome wait() {
    if (!g_taken) {
        if (g_skipped) LOG_INFO("Online guard: %s", g_line);
        return Outcome::NotTaken;
    }
    if (!g_done) {
        LOG_ERROR("Online guard: %s", g_line);
        return Outcome::Failed;
    }
    // The callback comes at the game's entry point, right after the DLLs' DllMain; a minute is far more than it takes.
    if (WaitForSingleObject(g_done, 60000) != WAIT_OBJECT_0) {
        LOG_ERROR("Online guard: dearxan's callback has not come after a minute");
        return Outcome::Failed;
    }
    const auto outcome = static_cast<Outcome>(g_outcome.load());
    if (outcome == Outcome::On) {
        LOG_INFO("Online guard: %s", g_line);
    } else {
        LOG_ERROR("Online guard: %s", g_line);
    }
    return outcome;
}

}  // namespace onlineguard
