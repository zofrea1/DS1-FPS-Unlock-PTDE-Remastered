#include "playedtime.h"

#include "playedclock.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstring>

namespace {

// fn 0xC02F50(float seconds): eax = the frame's whole milliseconds, ecx = GameDataMan, whose +68h is the time played.
constexpr uint32_t kSite = 0x00C02F7D;  // mov eax, [esp+4] ; add [ecx+68h], eax
constexpr size_t kSiteSize = 7;

void __cdecl played_add(float seconds, uint8_t* game_data) {
    static double left = 0.0;
    *reinterpret_cast<uint32_t*>(game_data + 0x68) += played_ms(static_cast<double>(seconds) * 1000.0, 30.0, left);
}

// At the site [esp+10h] is the frame's seconds. The game loads eax, xmm0 and xmm1 anew after it.
__declspec(naked) void played_stub() {
    __asm {
        push ecx
        push edx
        push ecx
        push dword ptr [esp + 1Ch]
        call played_add
        add esp, 8
        pop edx
        pop ecx
        push 0C02F84h  // mov eax, [ecx+68h]
        ret
    }
}

}  // namespace

bool playedtime_install() {
    static const uint8_t kExpect[10] = {0x8B, 0x44, 0x24, 0x04, 0x01, 0x41, 0x68, 0x8B, 0x41, 0x68};
    auto* site = reinterpret_cast<uint8_t*>(kSite);
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("The time played at %08X does not match this build. Not patching.", kSite);
        return false;
    }
    uint8_t patch[kSiteSize];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&played_stub) - (kSite + 5));
    std::memcpy(patch + 1, &rel, 4);
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not patch the time played (Win32=%lu)", GetLastError());
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(patch), old, &ignored);
    LOG_INFO("The time played runs as at 30 FPS (site %08X)", kSite);
    return true;
}
