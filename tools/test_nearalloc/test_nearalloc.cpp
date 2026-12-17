// Tests src/dsr/nearalloc.cpp (the Remastered hooks' pages near the game's code) in a 64-bit process of its own, with
// this test's own image standing in for the game's. build.bat builds it; run `test_nearalloc.exe a`, then `b` (each
// case needs a fresh process: the allocator remembers the pages it gave out).
//   a: with the space above the image free, the page is where the old search put it (the first free block above the
//      image). Then everything within 2 GB above the image is reserved, as PvP Overhaul's enlarged game memory can
//      take it (issue #11): the old search finds nothing; the new one goes below the image, nearest first, and every
//      page it gives out reaches the whole image and every other page.
//   b: a first page 256 MB above the image, then the only free space is below the image, within reach of the image
//      but not of that first page: no page (and the memory goes into the log once). A hole within reach of both then
//      gets the next page.
#include "nearalloc.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <vector>

void log_write(const char* level, const char* fmt, ...) {
    std::printf("  [log %s] ", level);
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::puts("");
}

namespace {

constexpr uintptr_t kGran = 0x10000;
constexpr uintptr_t kReach = 0x7F000000ull;
int g_failures = 0;
uintptr_t g_base = 0, g_end = 0;

void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

void image_range() {
    g_base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    g_end = g_base + nt->OptionalHeader.SizeOfImage;
}

// The search as it was until the fix (patches.cpp, exitcrash.cpp, sfxexposure.cpp).
void* old_alloc_near(uint8_t* site) {
    uintptr_t cursor = (g_end + kGran - 1) & ~(kGran - 1);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(site) + 0x70000000ull;
    for (; cursor < limit; cursor += kGran) {
        void* page = VirtualAlloc(reinterpret_cast<void*>(cursor), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (page) return page;
    }
    return nullptr;
}

void reserve(uintptr_t from, uintptr_t to, size_t& bytes) {
    if (to <= from) return;
    if (VirtualAlloc(reinterpret_cast<void*>(from), to - from, MEM_RESERVE, PAGE_NOACCESS)) {
        bytes += to - from;
    } else {
        std::printf("  (could not reserve %p..%p: %lu)\n", reinterpret_cast<void*>(from), reinterpret_cast<void*>(to),
                    GetLastError());
    }
}

// Reserves every free block within [LO, HI) (so nothing else can be put there), except within [KEEP_LO, KEEP_HI).
size_t fill(uintptr_t lo, uintptr_t hi, uintptr_t keep_lo = 0, uintptr_t keep_hi = 0) {
    size_t bytes = 0;
    uintptr_t at = (lo + kGran - 1) & ~(kGran - 1);
    while (at < hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) break;
        const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t to = std::min(region_end, hi) & ~(kGran - 1);
            if (keep_hi > keep_lo) {
                reserve(at, std::min(to, keep_lo), bytes);
                reserve(std::max(at, keep_hi), to, bytes);
            } else {
                reserve(at, to, bytes);
            }
        }
        at = (region_end + kGran - 1) & ~(kGran - 1);
    }
    return bytes;
}

// The first block in [LO, HI) where a 4 KB page could be placed (0: none).
uintptr_t first_free(uintptr_t lo, uintptr_t hi) {
    uintptr_t at = (lo + kGran - 1) & ~(kGran - 1);
    while (at + 0x1000 <= hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) break;
        const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
        if (mbi.State == MEM_FREE && at + 0x1000 <= region_end) return at;
        at = (region_end + kGran - 1) & ~(kGran - 1);
    }
    return 0;
}

bool rel32_ok(uintptr_t from, uintptr_t to) {
    const auto d = static_cast<int64_t>(to) - static_cast<int64_t>(from);
    return d >= INT32_MIN && d <= INT32_MAX;
}

// The page reaches (both ways) the image's first and last bytes and each page in PAGES.
bool reaches(uintptr_t p, const std::vector<uintptr_t>& pages) {
    for (uintptr_t a : {p, p + 0xFFF}) {
        if (!rel32_ok(g_base, a) || !rel32_ok(a, g_base) || !rel32_ok(g_end - 1, a) || !rel32_ok(a, g_end - 1)) {
            return false;
        }
        for (uintptr_t q : pages) {
            if (!rel32_ok(q, a) || !rel32_ok(a, q) || !rel32_ok(q + 0xFFF, a) || !rel32_ok(a, q + 0xFFF)) return false;
        }
    }
    return true;
}

bool page_ok(void* p) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi))) return false;
    if (mbi.State != MEM_COMMIT || mbi.Protect != PAGE_READWRITE || mbi.AllocationBase != p) return false;
    static_cast<volatile uint8_t*>(p)[0] = 0xC3;  // writable
    return (reinterpret_cast<uintptr_t>(p) & (kGran - 1)) == 0;
}

void case_a() {
    auto* site = reinterpret_cast<uint8_t*>(g_base + 0x1000);
    void* old_page = old_alloc_near(site);
    check(old_page != nullptr, "a: the old search finds a page above the image (nothing filled)");
    VirtualFree(old_page, 0, MEM_RELEASE);
    void* first = alloc_near(site);
    check(first == old_page, "a: the new search puts the first page where the old one did");
    check(page_ok(first), "a: a 4 KB read/write page, alone in its block");
    std::printf("  image %p..%p, first page %p\n", reinterpret_cast<void*>(g_base), reinterpret_cast<void*>(g_end),
                first);

    const size_t filled = fill(g_end, g_base + kReach + 0x4000000);
    std::printf("  reserved %zu MB above the image\n", filled >> 20);
    auto t0 = std::chrono::steady_clock::now();
    void* old_full = old_alloc_near(site);
    const DWORD old_error = GetLastError();
    auto t1 = std::chrono::steady_clock::now();
    check(old_full == nullptr && old_error == ERROR_INVALID_ADDRESS,
          "a: with the space above taken, the old search finds nothing, Win32=487 (as in the report)");
    std::printf("  old search: %.1f ms\n", std::chrono::duration<double, std::milli>(t1 - t0).count());

    std::vector<uintptr_t> pages{reinterpret_cast<uintptr_t>(first)};
    t0 = std::chrono::steady_clock::now();
    void* below = alloc_near(site);
    t1 = std::chrono::steady_clock::now();
    std::printf("  new search: %.3f ms -> %p\n", std::chrono::duration<double, std::milli>(t1 - t0).count(), below);
    check(below && reinterpret_cast<uintptr_t>(below) < g_base, "a: the next page is below the image");
    check(page_ok(below), "a: a 4 KB read/write page, alone in its block");
    check(below && reaches(reinterpret_cast<uintptr_t>(below), pages), "a: it reaches the image and the first page");
    check(below && first_free(reinterpret_cast<uintptr_t>(below) + kGran, g_base) == 0,
          "a: it is the free block nearest below the image");
    pages.push_back(reinterpret_cast<uintptr_t>(below));

    bool all = true;
    for (int i = 0; i < 200 && all; ++i) {
        void* p = alloc_near(site);
        const auto a = reinterpret_cast<uintptr_t>(p);
        if (!p || !page_ok(p) || !reaches(a, pages) || std::find(pages.begin(), pages.end(), a) != pages.end()) {
            std::printf("  page %d: %p not right\n", i, p);
            all = false;
        }
        pages.push_back(a);
    }
    check(all, "a: 200 more pages, each its own, each reaching the image and every page before it");
    check(VirtualFree(reinterpret_cast<void*>(pages.back()), 0, MEM_RELEASE) != 0,
          "a: a page is given back with VirtualFree(page, 0, MEM_RELEASE)");
}

void case_b() {
    auto* site = reinterpret_cast<uint8_t*>(g_end - 0x1000);
    const uintptr_t start = (g_end + kGran - 1) & ~(kGran - 1);
    fill(start, start + 0x10000000);  // the first 256 MB above the image
    void* first = alloc_near(site);
    const auto p1 = reinterpret_cast<uintptr_t>(first);
    check(first && p1 >= start + 0x10000000, "b: the first page is above the 256 MB taken");
    std::printf("  image %p..%p, first page %p\n", reinterpret_cast<void*>(g_base), reinterpret_cast<void*>(g_end),
                first);
    fill(start, g_base + kReach + 0x4000000);
    // Below the image, free only within [g_end - kReach + 64 MB, +64 MB): the image reaches it, the first page does not.
    const uintptr_t hole_a = (g_end - kReach + 0x4000000) & ~(kGran - 1);
    check(hole_a + 0x4000000 <= p1 + 0x1000 - kReach, "b: (the hole is out of the first page's reach)");
    fill(g_end - kReach - 0x4000000, g_base, hole_a, hole_a + 0x4000000);
    check(first_free(hole_a, hole_a + 0x4000000) == hole_a, "b: (the hole is free)");
    void* none = alloc_near(site);
    check(none == nullptr && GetLastError() == ERROR_NOT_ENOUGH_MEMORY,
          "b: no page where the image reaches but the first page does not (ERROR_NOT_ENOUGH_MEMORY)");
    // Give back the reservation that holds an address within reach of both (64 MB inside the first page's reach).
    const uintptr_t hole_b = (p1 + 0x1000 - kReach + 0x4000000 + kGran - 1) & ~(kGran - 1);
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQuery(reinterpret_cast<void*>(hole_b), &mbi, sizeof(mbi));
    const bool released = mbi.State == MEM_FREE || VirtualFree(mbi.AllocationBase, 0, MEM_RELEASE);
    check(released, "b: (a reservation within reach of both given back)");
    void* second = alloc_near(site);
    const auto p2 = reinterpret_cast<uintptr_t>(second);
    std::printf("  second page %p\n", second);
    check(second && p2 < g_base && reaches(p2, {p1}), "b: the next page goes there, reaching the image and the first");
}

}  // namespace

int main(int argc, char** argv) {
    image_range();
    const char mode = argc > 1 ? argv[1][0] : 'a';
    if (mode == 'b') {
        case_b();
    } else {
        case_a();
    }
    std::printf("case %c: %d failure(s)\n", mode == 'b' ? 'b' : 'a', g_failures);
    return g_failures ? 1 : 0;
}
