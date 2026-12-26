#include "ambient.h"

#include "fpsu_buildcfg.h"
#include "log.h"
#include "nearalloc.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>

namespace {

// movaps xmm1,xmm7 (the step) ; call 0x44AE00, in the sound update 0x449BB0 (rcx = the sound manager).
constexpr uint32_t kCallSite = 0x44A1D3;
constexpr uint8_t kCallCode[8] = {0x0F, 0x28, 0xCF, 0xE8, 0x28, 0x0C, 0x00, 0x00};  // from kCallSite - 3
// mov [rsp+10h],rbx ; mov [rsp+18h],rsi ; push rdi ; sub rsp,30h ; cmp byte ptr [rcx+1A1h],0
constexpr uint32_t kUpdateFn = 0x44AE00;
constexpr uint8_t kUpdateHead[22] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57,
                                     0x48, 0x83, 0xEC, 0x30, 0x80, 0xB9, 0xA1, 0x01, 0x00, 0x00, 0x00};
// push rbx ; sub rsp,20h ; mov eax,[the empty handle] ; mov rbx,rcx ; cmp [rcx],eax: is this handle's sound over
constexpr uint32_t kStoppedFn = 0x1003980;
constexpr uint8_t kStoppedHead[17] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x05, 0x7C,
                                      0x06, 0xD0, 0x00, 0x48, 0x8B, 0xD9, 0x39, 0x01};
constexpr uint32_t kEmptyHandle = 0x1D04008;  // int: the handle of no sound
constexpr uint32_t kSoundOff = 0x1C7A6F8;     // byte: the game runs without sound

constexpr size_t kOn = 0x1A4;
constexpr size_t kArea = 0x1A5;
constexpr size_t kBlock = 0x1A6;
constexpr size_t kCue = 0x1A8;
constexpr size_t kFadeVolume = 0x1E0;
constexpr size_t kId = 0x1E4;
constexpr size_t kFading = 0x1EC;
constexpr ULONGLONG kSilentMs = 500;

using UpdateFn = void(__fastcall*)(uint8_t* sound, float step);
using StoppedFn = bool(__fastcall*)(const void* handle);
UpdateFn g_update = nullptr;
StoppedFn g_stopped = nullptr;
std::atomic<int> g_fix{0};

// The game's thread's own.
ULONGLONG g_silent_since = 0;  // the current silence, 0 with none
ULONGLONG g_tried_at = 0;      // its last try to start the sound
int g_silent_id = 0;           // the sound it is about
bool g_counted = false;        // it lasted kSilentMs
bool g_trying = false;         // the id was taken back here and the game has not started the sound yet

// For `ambient`, copied under the lock after each update.
struct State {
    bool seen = false;
    bool on = false;
    int area = 0xFF;
    int block = 0xFF;
    int id = 0;
    int cue = 0;
    bool stopped = true;
    bool fading = false;
    float fade_volume = 0.0f;
    ULONGLONG silent_since = 0;
    int silences = 0;          // silent for kSilentMs while the area was asked for
    int restarted = 0;         // of those, how many the fix ended
    ULONGLONG longest_ms = 0;
    int same_area = 0;         // asked for again after a pause, the same id, nothing playing
    int empty_starts = 0;      // the game started a sound (the fix's tries not counted) and got the empty handle
};
std::mutex g_state_lock;
State g_state;

uint8_t* image_rva(uint32_t rva) { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + rva; }

template <typename T>
T at(const uint8_t* p, size_t offset) {
    T v;
    std::memcpy(&v, p + offset, sizeof(T));
    return v;
}

bool matches(const uint8_t* p, const uint8_t* expect, size_t n) {
    __try {
        return std::memcmp(p, expect, n) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// In place of the game's call to 0x44AE00.
void __fastcall ambient_update(uint8_t* sound, float step) {
    const bool was_on = sound[kOn] != 0;
    const int id_before = at<int>(sound, kId);
    g_update(sound, step);

    const int area = sound[kArea], block = sound[kBlock];
    const int wanted = (area * 100 + block) * 100000;
    const int id = at<int>(sound, kId);
    const bool on = sound[kOn] != 0 && area < 100 && block < 100;
    const bool stopped = g_stopped(sound + kCue);
    const bool silent = on && id == wanted && sound[kFading] == 0 && stopped && *image_rva(kSoundOff) == 0;
    const ULONGLONG now = GetTickCount64();

    std::unique_lock<std::mutex> lock(g_state_lock, std::defer_lock);
    if (FPSU_DIAGNOSTICS) {
        lock.lock();
        if (on && !was_on && id == wanted && id_before == id && stopped) ++g_state.same_area;
        if (id != id_before && id == wanted && !g_trying && at<int>(sound, kCue) == at<int>(image_rva(kEmptyHandle), 0)) {
            ++g_state.empty_starts;
        }
    }
    if (id != -1) g_trying = false;

    if (g_silent_since != 0 && (!on || wanted != g_silent_id)) g_silent_since = 0;  // left, or nothing asked for it
    if (silent && g_silent_since == 0) {
        g_silent_since = g_tried_at = now;
        g_silent_id = wanted;
        g_counted = false;
    } else if (g_silent_since != 0 && !stopped) {
        if (g_counted && g_tried_at != g_silent_since) {
            ++g_state.restarted;
            static int told = 0;
            if (++told <= 20) {
                LOG_INFO("FixAmbientSound: the ambient sound of m%02d_%02d was not playing and the game would have left "
                         "the area silent; it plays now (after %.1f s)", area, block, (now - g_silent_since) / 1000.0);
            }
        }
        g_silent_since = 0;
    }
    if (g_silent_since != 0 && now - g_silent_since >= kSilentMs) {
        if (!g_counted) ++g_state.silences;
        g_counted = true;
        if (now - g_silent_since > g_state.longest_ms) g_state.longest_ms = now - g_silent_since;
        if (silent && now - g_tried_at >= kSilentMs && g_fix.load(std::memory_order_relaxed) != 0) {
            const int none = -1;
            std::memcpy(sound + kId, &none, sizeof(none));
            g_tried_at = now;
            g_trying = true;
        }
    }

    if (FPSU_DIAGNOSTICS) {
        g_state.seen = true;
        g_state.on = sound[kOn] != 0;
        g_state.area = area;
        g_state.block = block;
        g_state.id = at<int>(sound, kId);
        g_state.cue = at<int>(sound, kCue);
        g_state.stopped = stopped;
        g_state.fading = sound[kFading] != 0;
        g_state.fade_volume = at<float>(sound, kFadeVolume);
        g_state.silent_since = g_silent_since;
    }
}

}  // namespace

bool ambient_install(bool fix) {
    g_fix.store(fix ? 1 : 0, std::memory_order_relaxed);
    if (!fix) {
        LOG_INFO("FixAmbientSound: false (an area whose ambient sound has stopped stays silent until another area or a "
                 "load from the title menu)");
        if (!FPSU_DIAGNOSTICS) return true;  // `ambientfix` can switch it on in a diagnostics build
    }
    if (g_update) return true;
    uint8_t* site = image_rva(kCallSite);
    if (!matches(site - 3, kCallCode, sizeof(kCallCode)) ||
        !matches(image_rva(kUpdateFn), kUpdateHead, sizeof(kUpdateHead)) ||
        !matches(image_rva(kStoppedFn), kStoppedHead, sizeof(kStoppedHead))) {
        LOG_ERROR("FixAmbientSound: the sound update (0x%08X) did not match this build; it is left alone", kCallSite);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("FixAmbientSound: could not allocate the relay near the game (Win32=%lu)", GetLastError());
        return false;
    }
    // mov rax, ambient_update ; jmp rax (the arguments stay in rcx and xmm1)
    page[0] = 0x48;
    page[1] = 0xB8;
    const uint64_t relay = reinterpret_cast<uint64_t>(&ambient_update);
    std::memcpy(page + 2, &relay, sizeof(relay));
    page[10] = 0xFF;
    page[11] = 0xE0;
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    DWORD protect = 0;
    DWORD old = 0;
    if (rel < INT32_MIN || rel > INT32_MAX || !VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect) ||
        !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("FixAmbientSound: could not redirect the sound update's call (0x%08X)", kCallSite);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    g_stopped = reinterpret_cast<StoppedFn>(image_rva(kStoppedFn));
    g_update = reinterpret_cast<UpdateFn>(image_rva(kUpdateFn));
    // The game may be in this code by now: the call's distance, on a 4-byte boundary, changes in one store.
    InterlockedExchange(reinterpret_cast<volatile LONG*>(site + 1), static_cast<LONG>(rel));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    DWORD ignored = 0;
    VirtualProtect(site, 5, old, &ignored);
    if (fix) {
        LOG_INFO("FixAmbientSound: an area whose ambient sound has stopped gets it back (0x%08X)", kCallSite);
    }
    return true;
}

bool ambient_command(const std::string& cmd) {
    if (!FPSU_DIAGNOSTICS) return false;
    if (cmd == "ambientfix 0" || cmd == "ambientfix 1") {
        g_fix.store(cmd.back() == '1' ? 1 : 0, std::memory_order_relaxed);
        LOG_INFO("[cmd] ambientfix %c (sound update %s)", cmd.back(), g_update ? "wrapped" : "NOT wrapped");
        return true;
    }
    if (cmd != "ambient") return false;
    State s;
    {
        std::lock_guard<std::mutex> lock(g_state_lock);
        s = g_state;
    }
    if (!s.seen) {
        LOG_INFO("[cmd] ambient: no sound update yet (%s)", g_update ? "wrapped" : "NOT wrapped");
        return true;
    }
    const char* what = !s.on ? "not asked for" : s.area >= 100 ? "no area" : s.fading ? "cross-fade"
                       : s.stopped ? "SILENT" : "playing";
    LOG_INFO("[cmd] ambient: m%02d_%02d %s, sound id %d, handle %08X %s, volume %.2f, silent for %.1f s, fix %d; "
             "silences %d (longest %.1f s), restarted %d; same area asked for again with nothing playing %d, "
             "started without a sound found %d",
             s.area, s.block, what, s.id, static_cast<unsigned>(s.cue), s.stopped ? "stopped" : "playing",
             s.fading ? 1.0f - s.fade_volume : 1.0f,
             s.silent_since ? (GetTickCount64() - s.silent_since) / 1000.0 : 0.0, g_fix.load(), s.silences,
             s.longest_ms / 1000.0, s.restarted, s.same_area, s.empty_starts);
    return true;
}
