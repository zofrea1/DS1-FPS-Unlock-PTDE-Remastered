#include "exitcrash.h"

#include "log.h"
#include "saferead.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

// call 0x2A3970 in the physics manager's teardown 0x2A3450: the manager's collision filters released (see exitcrash.h).
constexpr uint32_t kCallSite = 0x2A3475;
constexpr uint8_t kCallCode[5] = {0xE8, 0xF6, 0x04, 0x00, 0x00};
// 0x2A3970: push rbx ; sub rsp,20h ; mov rdx,[rcx+38h] (the filter list) ; mov rbx,rcx ; mov rcx,[rcx+28h] (the
// world's holder, whose +8 is the hkpWorld: 0x2B01D0 sets the world's filter through it)
constexpr uint32_t kReleaseFilters = 0x2A3970;
constexpr uint8_t kReleaseHead[17] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x51,
                                      0x38, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x49, 0x28};
constexpr uint32_t kReleaseFilterLoad = 0x2A3993;  // mov rdx,[rbx+40h]: the constraint filter, out of the list
constexpr uint8_t kReleaseFilterCode[4] = {0x48, 0x8B, 0x53, 0x40};
constexpr uint32_t kHolderWorldLoad = 0x2B01D9;    // mov rcx,[rcx+8]: the holder's hkpWorld
constexpr uint8_t kHolderWorldCode[4] = {0x48, 0x8B, 0x49, 0x08};
constexpr uint32_t kWorldVtable = 0x145BA68;            // hkpWorld (no class derives from it)
constexpr uint32_t kFilterVtable = 0x145D350;           // hkpConstraintCollisionFilter (no class derives from it)
constexpr uint32_t kFilterListenerVtable = 0x145D400;   // its hkpConstraintListener, at +0x60
constexpr size_t kMgrHolder = 0x28;
constexpr size_t kMgrFilter = 0x40;
constexpr size_t kHolderWorld = 0x8;
constexpr size_t kFilterListener = 0x60;
constexpr size_t kWorldListeners = 0x1C8;       // hkArray<hkpConstraintListener*>: data
constexpr size_t kWorldListenerCount = 0x1D0;   // and size
constexpr int32_t kMaxListeners = 0x10000;

using ReleaseFiltersFn = void (*)(void*);
ReleaseFiltersFn g_release_filters = nullptr;
uint8_t* g_base = nullptr;

bool matches(const uint8_t* p, const uint8_t* expect, size_t n) {
    __try {
        return std::memcmp(p, expect, n) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// What the relay found: the filter taken out of the world's constraint listeners, nothing to take out (no world, no
// filter, or the filter not among them), the objects not what this build has there, or a fault reading them.
enum class Outcome { kTakenOut, kNone, kUnexpected, kFault };

// Read through safe_read (saferead.h): a fault would reach other modules' vectored handlers first.
Outcome take_filter_out(uint8_t* mgr) {
    const uintptr_t m = reinterpret_cast<uintptr_t>(mgr);
    uintptr_t holder = 0, filter = 0, world = 0;
    if (!safe_get(m + kMgrHolder, &holder) || !safe_get(m + kMgrFilter, &filter)) return Outcome::kFault;
    if (!holder || !filter) return Outcome::kNone;
    if (!safe_get(holder + kHolderWorld, &world)) return Outcome::kFault;
    if (!world) return Outcome::kNone;
    uintptr_t world_vtable = 0, filter_vtable = 0, listener_vtable = 0;
    if (!safe_get(world, &world_vtable) || !safe_get(filter, &filter_vtable) ||
        !safe_get(filter + kFilterListener, &listener_vtable)) {
        return Outcome::kFault;
    }
    if (world_vtable != reinterpret_cast<uintptr_t>(g_base + kWorldVtable) ||
        filter_vtable != reinterpret_cast<uintptr_t>(g_base + kFilterVtable) ||
        listener_vtable != reinterpret_cast<uintptr_t>(g_base + kFilterListenerVtable)) {
        return Outcome::kUnexpected;
    }
    uintptr_t list = 0;
    int32_t count = 0;
    if (!safe_get(world + kWorldListeners, &list) || !safe_get(world + kWorldListenerCount, &count)) return Outcome::kFault;
    if (!list || count <= 0) return Outcome::kNone;
    if (count > kMaxListeners) return Outcome::kUnexpected;
    const uintptr_t listener = filter + kFilterListener;
    for (int32_t i = 0; i < count; ++i) {
        uintptr_t entry = 0;
        if (!safe_get(list + sizeof(uintptr_t) * static_cast<size_t>(i), &entry)) return Outcome::kFault;
        if (entry == listener) {
            // as removeConstraintListener does; the world's callbacks skip empty entries
            return safe_set<uintptr_t>(list + sizeof(uintptr_t) * static_cast<size_t>(i), 0) ? Outcome::kTakenOut
                                                                                              : Outcome::kFault;
        }
    }
    return Outcome::kNone;
}

// In place of the game's call to 0x2A3970 (the game's thread, as it closes).
void release_filters_relay(void* mgr) {
    switch (take_filter_out(static_cast<uint8_t*>(mgr))) {
    case Outcome::kTakenOut:
        LOG_INFO("FixExitCrash: the game is closing; the physics world's constraint filter left the world's "
                 "listeners before it was freed");
        break;
    case Outcome::kNone:
        LOG_INFO("FixExitCrash: the game is closing; the physics world's constraint filter was not among the "
                 "world's listeners");
        break;
    case Outcome::kUnexpected:
        LOG_ERROR("FixExitCrash: the physics world or its constraint filter is not as expected; left as it is");
        break;
    case Outcome::kFault:
        LOG_ERROR("FixExitCrash: could not read the physics world's listeners; left as they are");
        break;
    }
    g_release_filters(mgr);
}

// A page within a rel32 call of SITE (above the image, as patches.cpp's alloc_near).
uint8_t* alloc_near(uint8_t* site) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uintptr_t gran = info.dwAllocationGranularity;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
    uintptr_t cursor =
        (reinterpret_cast<uintptr_t>(g_base) + nt->OptionalHeader.SizeOfImage + gran - 1) & ~(gran - 1);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(site) + 0x70000000ull;
    for (; cursor < limit; cursor += gran) {
        void* page = VirtualAlloc(reinterpret_cast<void*>(cursor), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (page) return static_cast<uint8_t*>(page);
    }
    return nullptr;
}

}  // namespace

bool exitcrash_install(bool fix) {
    if (!fix) {
        LOG_INFO("FixExitCrash: false (the game can crash as it closes: it frees the physics world's constraint "
                 "filter before the world, which still calls it)");
        return true;
    }
    g_base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    uint8_t* site = g_base + kCallSite;
    if (!matches(site, kCallCode, sizeof(kCallCode)) ||
        !matches(g_base + kReleaseFilters, kReleaseHead, sizeof(kReleaseHead)) ||
        !matches(g_base + kReleaseFilterLoad, kReleaseFilterCode, sizeof(kReleaseFilterCode)) ||
        !matches(g_base + kHolderWorldLoad, kHolderWorldCode, sizeof(kHolderWorldCode))) {
        LOG_ERROR("FixExitCrash: the physics teardown (0x%08X) did not match this build; the game closes as it does "
                  "without the mod",
                  kCallSite);
        return false;
    }
    uint8_t* page = alloc_near(site);
    if (!page) {
        LOG_ERROR("FixExitCrash: could not allocate the relay near the game (Win32=%lu)", GetLastError());
        return false;
    }
    g_release_filters = reinterpret_cast<ReleaseFiltersFn>(g_base + kReleaseFilters);
    // mov rax, release_filters_relay ; jmp rax (the manager stays in rcx; the game's call left its return address)
    page[0] = 0x48;
    page[1] = 0xB8;
    const uint64_t relay = reinterpret_cast<uint64_t>(&release_filters_relay);
    std::memcpy(page + 2, &relay, sizeof(relay));
    page[10] = 0xFF;
    page[11] = 0xE0;
    DWORD protect = 0;
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    DWORD old = 0;
    if (rel < INT32_MIN || rel > INT32_MAX || !VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect) ||
        !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("FixExitCrash: could not redirect the physics teardown's call (0x%08X)", kCallSite);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &rel32, sizeof(rel32));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    DWORD ignored = 0;
    VirtualProtect(site, 5, old, &ignored);
    LOG_INFO("FixExitCrash: when the game closes, the physics world's constraint filter leaves the world's listeners "
             "before it is freed (0x%08X)",
             kCallSite);
    return true;
}
