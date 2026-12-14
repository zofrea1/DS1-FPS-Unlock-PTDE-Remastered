#include "acprobe.h"

#include "fpsu_buildcfg.h"
#include "log.h"
#include "saferead.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#if FPSU_DIAGNOSTICS

namespace {

// The status manager (its per-frame update 0x7F6510 is called with it from 0x77BFE0); +0x28 is the player status
// object, whose member flags are at +8 (AntiCheatFlags at member flags +0x200) and whose collected list is at +0x340.
constexpr uintptr_t kStatusManagerVar = 0x1C8B038;
constexpr uintptr_t kCollectCodes = 0x1520D0;  // (std::vector<uint32_t>* out)
constexpr uintptr_t kOnceA = 0x1C8B034;        // set once the first status update has reported 0xF1EB4
constexpr uintptr_t kOnceB = 0x1C8B035;        // the same for the other status builder (0x7F47A0)
constexpr uint32_t kTamperMark = 0x1770;
// What PvP Overhaul lets through (every other value makes it close the game): codes every game reports.
constexpr uint32_t kKnownCodes[] = {0x0,     0x37A,    0x3DE,    0xAF0,   0xE74, 0x29D6, 0x13C5E,
                                    0x1895C, 0x4C4EBA, 0xF1EB4, 1,       0x317, 0xA8F,  0x3E7};

struct GameVector {  // the game's std::vector<uint32_t>
    uint32_t* begin;
    uint32_t* end;
    uint32_t* cap;
};

uintptr_t image() { return reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)); }

bool known(uint32_t code) {
    for (uint32_t k : kKnownCodes) {
        if (k == code) return true;
    }
    return false;
}

// "n codes: a b c" with 0x1770 and unknown codes marked; reads the elements with safe reads.
std::string describe(const uint32_t* begin, const uint32_t* end, int* marks, int* unknown) {
    char buf[64];
    std::string out;
    const uintptr_t b = reinterpret_cast<uintptr_t>(begin), e = reinterpret_cast<uintptr_t>(end);
    if (!b || e < b || (e - b) % 4 != 0 || e - b > 4 * 256) {
        std::snprintf(buf, sizeof(buf), "none (begin %p, end %p)", static_cast<const void*>(begin),
                      static_cast<const void*>(end));
        return buf;
    }
    const size_t n = (e - b) / 4;
    std::snprintf(buf, sizeof(buf), "%zu code%s:", n, n == 1 ? "" : "s");
    out = buf;
    for (size_t i = 0; i < n; ++i) {
        uint32_t code = 0;
        if (!safe_get(b + 4 * i, &code)) {
            out += " (unreadable)";
            break;
        }
        const char* tag = "";
        if (code == kTamperMark) {
            tag = "(TAMPER MARK)";
            ++*marks;
        } else if (!known(code)) {
            tag = "(unknown)";
            ++*unknown;
        }
        std::snprintf(buf, sizeof(buf), " 0x%X%s", code, tag);
        out += buf;
    }
    return out;
}

// The protection's code list, asked the way the status update asks it, into a fresh list each time (its buffer comes
// from the game's allocator and is left to it: a few bytes per command).
bool collect(GameVector* out) {
    __try {
        reinterpret_cast<void(__fastcall*)(GameVector*)>(image() + kCollectCodes)(out);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void acflags() {
    const uintptr_t base = image();
    int marks = 0, unknown = 0;
    GameVector* fresh = new GameVector{};
    const bool asked = collect(fresh);
    const std::string asked_text = asked ? describe(fresh->begin, fresh->end, &marks, &unknown) : "the call faulted";
    const uintptr_t manager = safe_value<uintptr_t>(base + kStatusManagerVar);
    const uintptr_t status = manager ? safe_value<uintptr_t>(manager + 0x28) : 0;
    std::string kept = "no status object", sent = "no status object";
    int kept_marks = 0, kept_unknown = 0;
    if (status) {
        GameVector list{}, member{};
        safe_get(status + 0x340, &list);
        safe_get(status + 8 + 0x200, &member);
        kept = describe(list.begin, list.end, &kept_marks, &kept_unknown);
        sent = describe(member.begin, member.end, &kept_marks, &kept_unknown);
    }
    LOG_INFO("[cmd] acflags: protection's list now: %s | status object %p: collected list %s; AntiCheatFlags member %s | "
             "first-report bytes %u %u | %s (thread %lu)",
             asked_text.c_str(), reinterpret_cast<void*>(status), kept.c_str(), sent.c_str(),
             safe_value<uint8_t>(base + kOnceA), safe_value<uint8_t>(base + kOnceB),
             marks + kept_marks ? "TAMPER MARK PRESENT" : (unknown + kept_unknown ? "no tamper mark; unknown codes" : "no tamper mark"),
             GetCurrentThreadId());
}

// ---------------------------------------------------------------- acold
uint8_t* stub_page_near(uintptr_t target) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t delta = gran; delta < 0x70000000; delta += gran) {
        for (int dir = -1; dir <= 1; dir += 2) {
            const uintptr_t at = ((target + dir * static_cast<intptr_t>(delta)) / gran) * gran;
            void* p = VirtualAlloc(reinterpret_cast<void*>(at), 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (p) return static_cast<uint8_t*>(p);
        }
    }
    return nullptr;
}

bool rel32(const uint8_t* from_next, const uint8_t* to, int32_t* out) {
    const intptr_t d = reinterpret_cast<intptr_t>(to) - reinterpret_cast<intptr_t>(from_next);
    if (d < INT32_MIN || d > INT32_MAX) return false;
    *out = static_cast<int32_t>(d);
    return true;
}

bool write_code(uint8_t* site, const uint8_t* bytes, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(site, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(site, bytes, n);
    FlushInstructionCache(GetCurrentProcess(), site, n);
    VirtualProtect(site, n, old, &old);
    return true;
}

void acold() {
    static bool done = false;
    if (done) {
        LOG_INFO("[cmd] acold: already in");
        return;
    }
    const uintptr_t base = image();
    uint8_t* stamina = reinterpret_cast<uint8_t*>(base + 0x31FD7F);
    uint8_t* cams[2] = {reinterpret_cast<uint8_t*>(base + 0x23518C), reinterpret_cast<uint8_t*>(base + 0x23527A)};
    const uint8_t* follow = reinterpret_cast<const uint8_t*>(base + 0x236C60);
    static const uint8_t kStore[7] = {0x44, 0x89, 0xAE, 0xF0, 0x01, 0x00, 0x00};  // mov [rsi+1F0h], r13d
    uint8_t now[7] = {};
    if (!safe_read(stamina, now, sizeof(now)) || std::memcmp(now, kStore, sizeof(kStore)) != 0) {
        LOG_INFO("[cmd] acold: the stamina store at 0x31FD7F is not the original (%02X %02X %02X); nothing written",
                 now[0], now[1], now[2]);
        return;
    }
    for (uint8_t* c : cams) {
        uint8_t call[5] = {};
        int32_t d = 0;
        if (!safe_read(c, call, 5) || call[0] != 0xE8 || (std::memcpy(&d, call + 1, 4), c + 5 + d != follow)) {
            LOG_INFO("[cmd] acold: the follow camera call at %p is not the original; nothing written", static_cast<void*>(c));
            return;
        }
    }
    uint8_t* page = stub_page_near(base + 0x300000);
    if (!page) {
        LOG_INFO("[cmd] acold: no stub page near the image");
        return;
    }
    // Stub 1 (+0): the original store, then back. Stub 2 (+0x20): on to the follow camera update (its entry, where
    // FixCamera's detour is when that is on).
    std::memcpy(page, kStore, sizeof(kStore));
    page[7] = 0xC3;
    static const uint8_t kJmpAbs[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};  // jmp [rip+0]
    std::memcpy(page + 0x20, kJmpAbs, sizeof(kJmpAbs));
    const uint64_t to = reinterpret_cast<uint64_t>(follow);
    std::memcpy(page + 0x26, &to, sizeof(to));
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_INFO("[cmd] acold: the stub page could not be made executable (%lu)", GetLastError());
        return;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x40);
    int32_t d = 0;
    uint8_t call_store[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90};  // as 3.2.0: call stub; nop; nop
    if (!rel32(stamina + 5, page, &d)) {
        LOG_INFO("[cmd] acold: the stub page is out of reach");
        return;
    }
    std::memcpy(call_store + 1, &d, 4);
    bool ok = write_code(stamina, call_store, sizeof(call_store));
    for (uint8_t* c : cams) {
        uint8_t call[5] = {0xE8, 0, 0, 0, 0};
        ok = ok && rel32(c + 5, page + 0x20, &d);
        std::memcpy(call + 1, &d, 4);
        ok = ok && write_code(c, call, sizeof(call));
    }
    done = ok;
    LOG_INFO("[cmd] acold: 3.2.0's three patches %s (stamina store 0x31FD7F, follow camera calls 0x23518C 0x23527A; "
             "stubs at %p do what the original code did)",
             ok ? "written" : "NOT all written", static_cast<void*>(page));
}

// acpad N [x]: N more blocks above the image, each 4 KB committed in its own 64 KB granule at the next free one, the
// way the hooks' stub pages are placed (patches.cpp alloc_near); with x they are made executable (read/execute) after a
// ret is written in, as most hooks do, with w read/write/execute (FixGhosts' page). Nothing points at them.
void acpad(int n, char kind) {
    const bool exec = kind == 'x' || kind == 'w';
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    const uintptr_t base = image();
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    uintptr_t cursor = (base + nt->OptionalHeader.SizeOfImage + gran - 1) & ~(gran - 1);
    int made = 0;
    uintptr_t first = 0, last = 0;
    for (; made < n && cursor < base + 0x70000000ull; cursor += gran) {
        auto* page = static_cast<uint8_t*>(
            VirtualAlloc(reinterpret_cast<void*>(cursor), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!page) continue;
        page[0] = 0xC3;
        DWORD old = 0;
        if (exec) VirtualProtect(page, 0x1000, kind == 'w' ? PAGE_EXECUTE_READWRITE : PAGE_EXECUTE_READ, &old);
        if (!first) first = cursor;
        last = cursor;
        ++made;
    }
    LOG_INFO("[cmd] acpad: %d blocks (%s) from %p to %p", made,
             kind == 'w' ? "read/write/execute" : exec ? "executable" : "read/write",
             reinterpret_cast<void*>(first), reinterpret_cast<void*>(last));
}

// acrestore MASK: FixGhosts' sites whose bit is set get the game's own bytes back (bit 0 playback counter, 1 its
// reload, 2 network counter, 3 recorder counter, 4 its reload, 5 network reload, 6 replay turn, 7 remote turn,
// 8 replay move), to find which of them the check reacts to. Meant for the title, before the code runs in the world
// (FixGhosts up to 3.6.0 patched these sites; it now leaves them alone). Like acold and acpad it is not held to the
// game's frame (only acflags is), so it also runs during the logos, when no frame comes.
void acrestore(unsigned mask) {
    struct Site {
        uintptr_t rva;
        uint8_t size;
        uint8_t bytes[10];
    };
    static const Site kSites[9] = {
        {0x39AA6A, 6, {0xFF, 0x8B, 0x78, 0x02, 0x00, 0x00}},
        {0x39AA7C, 10, {0xC7, 0x83, 0x78, 0x02, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00}},
        {0x3976FE, 6, {0xFF, 0x89, 0x38, 0x02, 0x00, 0x00}},
        {0x397739, 6, {0xFF, 0x8E, 0x44, 0x03, 0x00, 0x00}},
        {0x3978CE, 10, {0xC7, 0x86, 0x44, 0x03, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00}},
        {0x397AB9, 10, {0xC7, 0x86, 0x38, 0x02, 0x00, 0x00, 0x0A, 0x00, 0x00, 0x00}},
        {0x39AB77, 7, {0x0F, 0x28, 0x83, 0x60, 0x02, 0x00, 0x00}},
        {0x39580B, 7, {0x0F, 0x28, 0x87, 0xB0, 0x02, 0x00, 0x00}},
        {0x39AED0, 8, {0x0F, 0x28, 0x02, 0x66, 0x0F, 0x7F, 0x41, 0x70}},
    };
    std::string done;
    for (int i = 0; i < 9; ++i) {
        if (!(mask & (1u << i))) continue;
        uint8_t* site = reinterpret_cast<uint8_t*>(image() + kSites[i].rva);
        const bool ok = write_code(site, kSites[i].bytes, kSites[i].size);
        char one[32];
        std::snprintf(one, sizeof(one), " %X%s", static_cast<unsigned>(kSites[i].rva), ok ? "" : "(failed)");
        done += one;
    }
    LOG_INFO("[cmd] acrestore 0x%X: the game's bytes back at%s", mask, done.empty() ? " none" : done.c_str());
}

}  // namespace

bool acprobe_is_command(const std::string& line) {
    return line == "acflags" || line == "acold" || line.rfind("acpad ", 0) == 0 || line.rfind("acrestore ", 0) == 0;
}

bool acprobe_command(const std::string& line) {
    if (line == "acflags") {
        acflags();
        return true;
    }
    if (line == "acold") {
        acold();
        return true;
    }
    unsigned mask = 0;
    if (std::sscanf(line.c_str(), "acrestore %x", &mask) == 1) {
        acrestore(mask);
        return true;
    }
    int n = 0;
    char x = 0;
    const int got = std::sscanf(line.c_str(), "acpad %d %c", &n, &x);
    if (got >= 1 && n > 0 && n <= 4096) {
        acpad(n, got == 2 ? x : 0);
        return true;
    }
    return false;
}

#else

bool acprobe_is_command(const std::string&) { return false; }
bool acprobe_command(const std::string&) { return false; }

#endif
