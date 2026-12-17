#include "nearalloc.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

namespace {

// rel32 reaches 2 GB; 16 MB of that is left for the offsets within a page and the instructions' own lengths.
constexpr uintptr_t kReach = 0x7F000000ull;
constexpr uintptr_t kPage = 0x1000;

std::mutex g_lock;
uintptr_t g_lowest = 0;   // the lowest page given out (0: none yet)
uintptr_t g_highest = 0;  // the highest
bool g_told_below = false;
bool g_told_none = false;

uintptr_t granularity() {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwAllocationGranularity ? info.dwAllocationGranularity : 0x10000;
}

void image_range(uintptr_t& base, uintptr_t& end) {
    base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    end = base + nt->OptionalHeader.SizeOfImage;
}

// A page at AT (a multiple of the allocation granularity, never 0: that would mean "anywhere"), or null.
void* take(uintptr_t at) {
    return VirtualAlloc(reinterpret_cast<void*>(at), kPage, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
}

// The lowest free page at or above FROM whose end is at or below TOP.
void* search_up(uintptr_t from, uintptr_t top, uintptr_t gran) {
    uintptr_t at = (from + gran - 1) & ~(gran - 1);
    while (at >= gran && at + kPage <= top) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) return nullptr;
        const uintptr_t region = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = region + mbi.RegionSize;
        if (region_end <= at) return nullptr;
        if (mbi.State == MEM_FREE && at + kPage <= region_end) {
            if (void* page = take(at)) return page;
            at += gran;  // taken in the meantime
            continue;
        }
        at = (region_end + gran - 1) & ~(gran - 1);
    }
    return nullptr;
}

// The highest free page whose end is at or below FROM and whose start is at or above BOTTOM (at least one granule).
void* search_down(uintptr_t from, uintptr_t bottom, uintptr_t gran) {
    bottom = std::max(bottom, gran);
    if (from < bottom + kPage) return nullptr;
    uintptr_t at = (from - kPage) & ~(gran - 1);
    while (at >= bottom) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) return nullptr;
        const uintptr_t region = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = region + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t cand = std::min(at, region_end - kPage) & ~(gran - 1);
            if (cand >= region && cand >= bottom) {
                if (void* page = take(cand)) return page;
                if (cand < bottom + gran) return nullptr;
                at = cand - gran;  // taken in the meantime
                continue;
            }
        }
        if (region < bottom + kPage) return nullptr;
        at = (region - kPage) & ~(gran - 1);
    }
    return nullptr;
}

// The largest allocations within [LO, HI), for the log: "N MB at ADDRESS (kind)", the biggest first.
void describe(uintptr_t lo, uintptr_t hi, char* out, size_t size) {
    struct Block {
        uintptr_t base = 0;
        uintptr_t bytes = 0;
        DWORD type = 0;
    };
    std::vector<Block> blocks;
    uintptr_t free_bytes = 0;
    uintptr_t at = lo;
    while (at < hi) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi))) break;
        const uintptr_t region = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = region + mbi.RegionSize;
        if (region_end <= at) break;
        const uintptr_t part = std::min(region_end, hi) - std::max(region, lo);
        if (mbi.State == MEM_FREE) {
            free_bytes += part;
        } else {
            const auto base = reinterpret_cast<uintptr_t>(mbi.AllocationBase);
            if (blocks.empty() || blocks.back().base != base) blocks.push_back(Block{base, 0, mbi.Type});
            blocks.back().bytes += part;
        }
        at = region_end;
    }
    std::sort(blocks.begin(), blocks.end(), [](const Block& a, const Block& b) { return a.bytes > b.bytes; });
    int n = std::snprintf(out, size, "%llu MB free", static_cast<unsigned long long>(free_bytes >> 20));
    for (size_t i = 0; i < blocks.size() && i < 4 && n > 0 && static_cast<size_t>(n) < size; ++i) {
        const Block& b = blocks[i];
        if (b.bytes < (1u << 20)) break;
        const char* kind = b.type == MEM_IMAGE ? "a module" : b.type == MEM_MAPPED ? "a mapped file" : "private";
        n += std::snprintf(out + n, size - n, "%s %llu MB at %p (%s)", i ? "," : "; in use:",
                           static_cast<unsigned long long>(b.bytes >> 20), reinterpret_cast<void*>(b.base), kind);
    }
}

}  // namespace

void* alloc_near(const void* site) {
    std::lock_guard<std::mutex> lock(g_lock);
    const uintptr_t gran = granularity();
    uintptr_t base = 0, end = 0;
    image_range(base, end);
    // Everything the page must reach and be reached from: the image, SITE (inside it for every caller), and the pages
    // given out before.
    const auto s = reinterpret_cast<uintptr_t>(site);
    uintptr_t low = std::min(base, s), high = std::max(end, s + 1);
    if (g_lowest) {
        low = std::min(low, g_lowest);
        high = std::max(high, g_highest + kPage);
    }
    const uintptr_t top = low + kReach;                         // a page ends at or below this
    const uintptr_t bottom = high > kReach ? high - kReach : 0;  // and starts at or above this
    void* page = search_up(end, top, gran);
    if (!page) {
        page = search_down(base, bottom, gran);
        if (page && !g_told_below) {
            g_told_below = true;
            char above[512] = {};
            describe(end, top, above, sizeof(above));
            LOG_INFO("Memory near the game: the space above its code is in use (%s), so the hooks' pages are placed "
                     "below it, from %p",
                     above, page);
        }
    }
    if (!page) {
        if (!g_told_none) {
            g_told_none = true;
            char above[512] = {}, below[512] = {};
            describe(end, top, above, sizeof(above));
            describe(std::max(bottom, gran), base, below, sizeof(below));
            LOG_ERROR("Memory near the game: no free page within 2 GB of its code (%p to %p). Above it: %s. Below it: "
                      "%s",
                      reinterpret_cast<void*>(base), reinterpret_cast<void*>(end), above, below);
        }
        SetLastError(ERROR_NOT_ENOUGH_MEMORY);
        return nullptr;
    }
    const auto p = reinterpret_cast<uintptr_t>(page);
    if (!g_lowest || p < g_lowest) g_lowest = p;
    if (p > g_highest) g_highest = p;
    return page;
}
