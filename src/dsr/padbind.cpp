#include "padbind.h"

#include "fpsu_buildcfg.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>

namespace {

constexpr uint32_t kUpdateSlot = 0x12D3450 + 0x18;  // QInputMgrWindowsFantasy's method table, the update
constexpr uint32_t kUpdateFn = 0x1808D0;
constexpr uint8_t kUpdateCode[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9};
constexpr uint32_t kBindingMgr = 0x1CB5420;
constexpr uint32_t kInputMgr = 0x1CB5490;
constexpr size_t kDevices = 8;  // begin, end: pointers
constexpr size_t kLastType = 0x20;
constexpr size_t kDeviceType = 8;
constexpr size_t kDeviceConnected = 0xC;
constexpr size_t kDeviceSlot = 0x480;
constexpr int kTypeXInput = 3;
constexpr size_t kBindings = 8;  // begin, end: entries
constexpr size_t kBindingSize = 0x148;
constexpr size_t kBindingKind = 0x88;
constexpr int kKindXInput = 1;
constexpr int kSyncMethod = 0x60 / 8;  // 0xC96330

using UpdateFn = void(__fastcall*)(uint8_t* self, uint64_t a, uint64_t b, uint64_t c);
UpdateFn g_update = nullptr;
using SyncFn = void(__fastcall*)(uint8_t* self);
std::atomic<int> g_fix{0};
int g_tries = 0;     // syncs run since a slot last had its bindings or no slot was connected
int g_repaired = 0;  // times, for the log

uint8_t* image_rva(uint32_t rva) { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + rva; }

template <typename T>
T at(const uint8_t* p, size_t offset) {
    T v;
    std::memcpy(&v, p + offset, sizeof(T));
    return v;
}

// The first connected XInput slot, or -1.
int connected_slot(const uint8_t* mgr) {
    auto* const* d = at<uint8_t* const*>(mgr, kDevices);
    auto* const* end = at<uint8_t* const*>(mgr, kDevices + 8);
    for (; d && d < end; ++d) {
        if (*d && at<int>(*d, kDeviceType) == kTypeXInput && (*d)[kDeviceConnected]) return at<int>(*d, kDeviceSlot);
    }
    return -1;
}

// XInput entries in the binding manager's list, or -1 without a binding manager.
int xinput_bindings() {
    const uint8_t* mgr = at<const uint8_t*>(image_rva(kBindingMgr), 0);
    if (!mgr) return -1;
    const uint8_t* b = at<const uint8_t*>(mgr, kBindings);
    const uint8_t* end = at<const uint8_t*>(mgr, kBindings + 8);
    int n = 0;
    for (; b && b < end; b += kBindingSize) n += at<int>(b, kBindingKind) == kKindXInput;
    return n;
}

// On the game's thread, in place of the input update.
void __fastcall hk_update(uint8_t* self, uint64_t a, uint64_t b, uint64_t c) {
    g_update(self, a, b, c);
    if (g_fix.load(std::memory_order_relaxed) == 0) return;
    const int slot = connected_slot(self);
    if (slot < 0 || xinput_bindings() != 0) {
        g_tries = 0;
        return;
    }
    uint8_t* bindings = at<uint8_t*>(image_rva(kBindingMgr), 0);
    if (!bindings || g_tries >= 3) return;
    ++g_tries;
    reinterpret_cast<SyncFn>(at<void**>(bindings, 0)[kSyncMethod])(bindings);
    if (xinput_bindings() > 0) {
        if (++g_repaired <= 20) {
            LOG_INFO("FixController: controller %d is connected, but the game had set up no buttons for it (it was not "
                     "ready when the game looked); the game has set them up now", slot);
        }
    } else if (g_tries == 3) {
        LOG_ERROR("FixController: the game does not set up the buttons of controller %d", slot);
    }
}

}  // namespace

bool padbind_install(bool fix) {
    g_fix.store(fix ? 1 : 0, std::memory_order_relaxed);
    if (!fix) LOG_INFO("FixController: false (a controller the game first sees while it runs may do nothing)");
    if (!fix && !FPSU_DIAGNOSTICS) return true;  // `padfix` can switch it on in a diagnostics build
    if (g_update) return true;
    void** slot = reinterpret_cast<void**>(image_rva(kUpdateSlot));
    if (*slot != image_rva(kUpdateFn) || std::memcmp(*slot, kUpdateCode, sizeof(kUpdateCode)) != 0) {
        LOG_ERROR("FixController: the input update (table entry %p) did not match this build; it is left alone", *slot);
        return false;
    }
    g_update = reinterpret_cast<UpdateFn>(*slot);
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        LOG_ERROR("FixController: could not reach the input update's table entry (Win32=%lu)", GetLastError());
        g_update = nullptr;
        return false;
    }
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), reinterpret_cast<void*>(&hk_update));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old, &ignored);
    if (fix) {
        LOG_INFO("FixController: a connected controller without button bindings gets them (input update 0x%08X)",
                 kUpdateFn);
    }
    return true;
}

bool padbind_command(const std::string& cmd) {
    if (!FPSU_DIAGNOSTICS) return false;
    if (cmd == "padfix 0" || cmd == "padfix 1") {
        g_fix.store(cmd.back() == '1' ? 1 : 0, std::memory_order_relaxed);
        LOG_INFO("[cmd] padfix %c (input update %s)", cmd.back(), g_update ? "wrapped" : "NOT wrapped");
        return true;
    }
    if (cmd != "padbind") return false;
    const uint8_t* mgr = at<const uint8_t*>(image_rva(kInputMgr), 0);
    if (!mgr) {
        LOG_INFO("[cmd] padbind: no input manager yet");
        return true;
    }
    LOG_INFO("[cmd] padbind: connected XInput slot %d, XInput bindings %d, last used type %d, fix %d, repaired %d",
             connected_slot(mgr), xinput_bindings(), at<int>(mgr, kLastType), g_fix.load(), g_repaired);
    return true;
}
