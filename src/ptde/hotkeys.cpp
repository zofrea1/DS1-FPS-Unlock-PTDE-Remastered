#include "hotkeys.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstring>

namespace {

// jne +3 over "or ecx, 10h" (DISCL_NOWINKEY) in the keyboard's set-up (see hotkeys.h).
constexpr uint32_t kSite = 0x00644B42;
constexpr uint8_t kExpect[5] = {0x75, 0x03, 0x83, 0xC9, 0x10};
constexpr uint8_t kJmp = 0xEB;

}  // namespace

bool hotkeys_install(bool allow) {
    if (!allow) {
        LOG_INFO("AllowHotkeys: false (the game's keyboard keeps the Windows key, and other programs' hotkeys, from "
                 "working while it is in front)");
        return true;
    }
    auto* p = reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(kSite));
    bool match = false;
    __try {
        match = std::memcmp(p, kExpect, sizeof(kExpect)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        match = false;
    }
    DWORD old = 0;
    if (!match || !VirtualProtect(p, 1, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("AllowHotkeys: the game's keyboard set-up (0x%08X) did not match this build; the game keeps the "
                  "Windows key and other programs' hotkeys from working while it is in front", kSite);
        return false;
    }
    *p = kJmp;
    FlushInstructionCache(GetCurrentProcess(), p, 1);
    DWORD ignored = 0;
    VirtualProtect(p, 1, old, &ignored);
    LOG_INFO("AllowHotkeys: the game's keyboard no longer asks DirectInput to keep the Windows key from Windows "
             "(0x%08X): other programs' hotkeys and the Windows key work while the game is in front", kSite);
    return true;
}
