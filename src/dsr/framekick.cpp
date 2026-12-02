#include "framekick.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstring>

namespace {

// movss [r14+8],xmm6 (the 30-second average) ; jb +5 ; mov byte ptr [r14+0Ch],1 (r14 = the frame rate meter at
// MoveMapStep+0x140): "the last 30 s averaged 15 FPS or less" (see framekick.h).
constexpr uint32_t kAverageStore = 0x1B619B;
constexpr uint8_t kAverageStoreCode[8] = {0xF3, 0x41, 0x0F, 0x11, 0x76, 0x08, 0x72, 0x05};
constexpr uint32_t kFlagSite = 0x1B61A3;
constexpr uint8_t kFlagWrite[5] = {0x41, 0xC6, 0x46, 0x0C, 0x01};
constexpr uint8_t kNop5[5] = {0x0F, 0x1F, 0x44, 0x00, 0x00};  // nop dword ptr [rax+rax*1+0]

uint8_t* image_rva(uint32_t rva) { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + rva; }

bool matches(const uint8_t* p, const uint8_t* expect, size_t n) {
    __try {
        return std::memcmp(p, expect, n) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool patch(uint8_t* p, const uint8_t* repl, size_t n) {
    DWORD old = 0;
    if (!VirtualProtect(p, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(p, repl, n);
    FlushInstructionCache(GetCurrentProcess(), p, n);
    DWORD ignored = 0;
    VirtualProtect(p, n, old, &ignored);
    return true;
}

}  // namespace

bool framekick_install(bool fix) {
    if (!fix) {
        LOG_INFO("FixFramerateKick: false (30 seconds averaging 15 FPS or less, a long pause too, end online play "
                 "and return to the title)");
        return true;
    }
    uint8_t* site = image_rva(kFlagSite);
    if (matches(site, kNop5, sizeof(kNop5))) {
        LOG_INFO("FixFramerateKick: the frame rate check (0x%08X) is already off", kFlagSite);
        return true;
    }
    if (!matches(image_rva(kAverageStore), kAverageStoreCode, sizeof(kAverageStoreCode)) ||
        !matches(site, kFlagWrite, sizeof(kFlagWrite)) || !patch(site, kNop5, sizeof(kNop5))) {
        LOG_ERROR("FixFramerateKick: the frame rate check (0x%08X) did not match this build; it stays on", kFlagSite);
        return false;
    }
    LOG_INFO("FixFramerateKick: a pause or a slow stretch no longer ends online play (\"Framerate is insufficient "
             "for Online play\" and the title screen); the game's 30-second frame rate check is off (0x%08X)",
             kFlagSite);
    return true;
}
