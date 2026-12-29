#include "patches.h"

#include "diag.h"
#include "saferead.h"
#include "loadwatch.h"
#include "log.h"
#include "profile.h"
#include "effectlife.h"
#include "eventwait.h"
#include "extension.h"
#include "footik.h"
#include "exitcrash.h"
#include "framekick.h"
#include "padbind.h"
#include "playedclock.h"
#include "ambient.h"
#include "netsample.h"
#include "onlineguard.h"
#include "remote.h"
#include "evenstep.h"
#include "ladder.h"
#include "nearalloc.h"
#include "sfxexposure.h"
#include "fpsu_buildcfg.h"
#include "rollhistory.h"
#include "state.h"
#include "stickflick.h"
#include "trace.h"
#include "turnhistory.h"
#include "v100game.h"
#include "fpsu_version.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <intrin.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <new>
#include <string>

#pragma comment(lib, "user32.lib")

// Below, with StartOffline.
const char* soul_counter_unreported();

namespace {

using QpcFn = BOOL(WINAPI*)(LARGE_INTEGER*);
using SimFn = void (*)(void*, float);
using FxFn = void (*)(void*, float);
using RemoFn = void (*)(void*, float, void*);
using MenuFn = uint8_t (*)(void*, int);
using InputFn = void (*)(void*, void*, void*, void*, float);
using LookupFn = void* (*)(void*, int);
using MenuStepFn = void (*)(void*, float, void*);

QpcFn g_qpc = nullptr;
SimFn g_sim = nullptr;
FxFn g_fx = nullptr;
RemoFn g_remo = nullptr;
MenuFn g_menu = nullptr;
MenuStepFn g_common_menu = nullptr;
MenuStepFn g_ingame_menu = nullptr;
MenuStepFn g_title_menu = nullptr;
InputFn g_press = nullptr;
InputFn g_press_alt = nullptr;
InputFn g_repeat = nullptr;
InputFn g_repeat_alt = nullptr;
LookupFn g_press_lookup = nullptr;
LookupFn g_press_alt_lookup = nullptr;
LookupFn g_repeat_lookup = nullptr;
LookupFn g_repeat_alt_lookup = nullptr;

void** g_qpc_iat = nullptr;
void** g_sim_slot = nullptr;
void** g_fx_slot = nullptr;
void** g_remo_slot = nullptr;
void** g_press_slot = nullptr;
void** g_press_alt_slot = nullptr;
void** g_repeat_slot = nullptr;
void** g_repeat_alt_slot = nullptr;
void** g_common_menu_slot = nullptr;
void** g_ingame_menu_slot = nullptr;
void** g_title_menu_slot = nullptr;

// The frame loop's own frame measurement returns here (see hook_qpc_pacer).
constexpr uint32_t kPacerMeasureReturn = 0xCE35C2;
// Frame pacer clock (see hook_qpc_pacer): our anchor in real counts and the game's anchor it belongs to.
int64_t g_pacer_anchor = 0;
int64_t g_pacer_game_anchor = -1;
// The pacer's clock reads g_pacer_value + (counter - g_pacer_anchor) * TargetFPS / 60: g_pacer_value is what it read at
// g_pacer_anchor, when it started or the cap last changed (FPS Unlock Settings changes it while the game runs), so it
// goes on from where it was at the new rate instead of jumping to where the new rate would have put it since the start
// (a lower cap jumped it back by every frame the higher one had run ahead, and the game waited that long).
int64_t g_pacer_value = 0;
int64_t g_pacer_target = 0;
int64_t g_qpc_freq = 0;
std::atomic<uint64_t> g_pacer_on_time{0};
void* g_qpc_thunk = nullptr;
std::atomic<int> g_sim_logged{0};
std::atomic<int> g_fx_logged{0};
std::atomic<int> g_remo_logged{0};
std::atomic<int> g_menu_step_logged{0};
std::atomic<int> g_pacer_logged{0};
std::atomic<int> g_repeat_logged{0};
std::atomic<int> g_havok_state{0};
std::atomic<int> g_menu_state{0};
std::atomic<int> g_net_state{0};
ULONGLONG g_install_ms = 0;
void* g_havok_relay = nullptr;
void* g_net_relay = nullptr;
void* g_menu_trampoline = nullptr;

constexpr int kMaxActions = 256;
constexpr int kMaxSources = 128;
constexpr int kMaxConsumers = 4096;

struct PulseSource {
    void* detector = nullptr;
    uint8_t kind = 0;
    uint32_t bits[kMaxActions / 32]{};
};

struct QueryConsumer {
    void* menu = nullptr;
    int64_t generation = 0;
};

PulseSource g_sources[kMaxSources];
QueryConsumer g_consumers[kMaxConsumers];
std::atomic<int64_t> g_action_generation[kMaxActions];
std::atomic<int64_t> g_action_ms[kMaxActions];
std::atomic<int64_t> g_pulse_generation{0};
std::atomic<int64_t> g_pulse_batch_ms{0};
std::atomic<int> g_pulse_lock{0};
std::atomic<int> g_consumer_lock{0};

void spin_lock(std::atomic<int>& lock) {
    while (lock.exchange(1, std::memory_order_acquire) != 0) {
        Sleep(0);
    }
}

void spin_unlock(std::atomic<int>& lock) {
    lock.store(0, std::memory_order_release);
}

bool executable(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT ||
        (info.Protect & PAGE_GUARD) != 0) {
        return false;
    }
    const DWORD protect = info.Protect & 0xFF;
    return protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
           protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
}

bool patch_pointer(void** slot, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), value);
    FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old, &ignored);
    return true;
}

// The step handed to the game for the frame in flight (see advance_frame_dt): the measured
// frame time, or 1/TargetFPS when VariableFrameTime is off.
float current_step() {
    return g_frame_dt.load(std::memory_order_relaxed);
}

float scaled_frame(float frame_time) {
    return frame_time * 60.0f * current_step();
}

// The retail scheduler hands every displayed frame a 1/60 step, including the
// dormant 140 Hz flipper. Callers that already pass 1/TargetFPS are left alone.
float correct_repeat_time(float frame_time) {
    if (g_scheduler_active.load(std::memory_order_acquire) == 0) {
        return frame_time;
    }
    const float step = current_step();
    const float native_dt = std::fabs(frame_time - (1.0f / 60.0f));
    const float target_dt = std::fabs(frame_time - step);
    const float corrected = native_dt < target_dt ? frame_time * 60.0f * step : frame_time;
    if (g_repeat_logged.exchange(1) == 0) {
        LOG_INFO("Input repeat step: incoming=%.9f corrected=%.9f", frame_time, corrected);
    }
    return corrected;
}

bool pacer_call_matches(uint32_t return_rva, void** qpc_iat) {
    uint8_t* ret = image_rva(return_rva);
    const uint8_t* call = ret - 6;
    if (call[0] != 0xFF || call[1] != 0x15) {
        LOG_ERROR("Pacer call before RVA 0x%X is %02X %02X", return_rva, call[0], call[1]);
        return false;
    }
    int32_t displacement = 0;
    std::memcpy(&displacement, call + 2, sizeof(displacement));
    auto** actual = reinterpret_cast<void**>(ret + displacement);
    if (actual != qpc_iat) {
        LOG_ERROR("Pacer call before RVA 0x%X uses a different QueryPerformanceCounter import",
                  return_rva);
        return false;
    }
    return true;
}

bool validate_static_sites() {
    g_qpc_iat = reinterpret_cast<void**>(image_rva(kBuild.qpc_iat));
    if (!*g_qpc_iat || !executable(*g_qpc_iat) ||
        !pacer_call_matches(kBuild.pacer_first_return, g_qpc_iat) ||
        !pacer_call_matches(kBuild.pacer_loop_return, g_qpc_iat) ||
        !pacer_call_matches(kPacerMeasureReturn, g_qpc_iat)) {
        LOG_ERROR("Frame pacer import does not match this build");
        return false;
    }

    struct Slot {
        const char* name;
        uint32_t slot;
        uint32_t fn;
    };
    const Slot slots[] = {
        {"simulation", kBuild.sim_vtable, kBuild.sim_fn},
        {"fx", kBuild.fx_vtable, kBuild.fx_fn},
        {"press", kBuild.press_vtable, kBuild.press_fn},
        {"press-alt", kBuild.press_alt_vtable, kBuild.press_alt_fn},
        {"repeat", kBuild.repeat_vtable, kBuild.repeat_fn},
        {"repeat-alt", kBuild.repeat_alt_vtable, kBuild.repeat_alt_fn},
        {"common-menu", kBuild.common_menu_vtable, kBuild.common_menu_fn},
        {"ingame-menu", kBuild.ingame_menu_vtable, kBuild.ingame_menu_fn},
        {"title-menu", kBuild.title_menu_vtable, kBuild.title_menu_fn},
    };
    for (const Slot& slot : slots) {
        void* value = *reinterpret_cast<void**>(image_rva(slot.slot));
        void* expected = image_rva(slot.fn);
        if (value != expected) {
            LOG_ERROR("%s vtable is %p, expected %p", slot.name, value, expected);
            return false;
        }
    }
    return true;
}

// The frame loop (0xCE3550, rdi = frame loop object) paces the game in frames of 1/[object+0x60] s (60):
// it measures frames = (qpc - [object+0x678]) * [object+0x60] / frequency (QueryPerformanceCounter call that
// returns to 0xCE35C2), compares them with the next frame number [object+0x690], and when it is early it waits
// in 0xCE3450 (calls returning to 0xCE3478 and 0xCE34AE) until the frames reach that number. When it is one to
// three frames late it drops the next frame to catch up (and counts no frame); later than that it starts
// counting from the present frame.
//
// Every one of those three calls gets the same clock, running at TargetFPS/60 of real time from the moment the
// pacer is first seen (so it continues the real time the game counted until then), and re-anchored if the game
// re-anchors. The measured frames and the wait then agree at any TargetFPS: the earlier version scaled only the
// wait, which worked above 60 but below 60 kept handing the loop a frame number ahead of its own clock, each
// wait twice as long as the last (MaxFPS 30 fell to a fraction of a frame per second). A frame that is only one
// to three frames late is reported on time: the game takes no frame out of the picture and does not wait, and
// the measured frame time keeps the game in real time. Dropping frames to catch up is meant for the original
// fixed step and made a frame rate held below the cap (or capped outside the game) hitch.
constexpr uint32_t kLoopRate = 0x60;      // uint32: frames per second the loop counts in (60)
constexpr uint32_t kLoopAnchor = 0x678;   // int64: counter value of frame 0
constexpr uint32_t kLoopNext = 0x690;     // uint32: next frame number
constexpr int64_t kCatchUpFrames = 12;    // 3 x the largest frame divisor (4)

// The loading screen's state, FrpgMenuMan [0x1C88D98] +800h (its accessors 0x71B600 and 0x71B640);
// FrpgMenuDlgNowLoading's update moves it on.
constexpr uint32_t kMenuManVar = 0x1C88D98;
constexpr uint32_t kMenuLoadingScreen = 0x800;

void load_step(int64_t real);

// Once a frame, from the frame loop's own measurement: whether a loading screen is up (FasterLoads), and the step the
// timers get while the world stands still behind it.
void loads_frame(int64_t real) {
    static LoadWatch watch;
    const uintptr_t menus = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(image_rva(kMenuManVar)));
    const int state = menus ? safe_value<int>(menus + kMenuLoadingScreen) : 0;
    watch.frame(state);
    load_step(state >= 1 && state <= 3 ? real : 0);
}

int64_t g_frame_due = 0;  // the frame being begun: its place on the cap's schedule, 0 with none

BOOL hook_qpc_pacer(LARGE_INTEGER* counter, uint8_t* loop) {
    const BOOL ok = g_qpc(counter);
    if (!ok || !counter || g_scheduler_active.load(std::memory_order_acquire) == 0) {
        return ok;
    }
    const void* caller = _ReturnAddress();
    const bool measure = caller == image_rva(kPacerMeasureReturn);
    if (!measure && caller != image_rva(kBuild.pacer_first_return) &&
        caller != image_rva(kBuild.pacer_loop_return)) {
        return ok;
    }
    int64_t game_anchor = 0;
    uint32_t rate = 0, next = 0;
    __try {
        game_anchor = *reinterpret_cast<const int64_t*>(loop + kLoopAnchor);
        rate = *reinterpret_cast<const uint32_t*>(loop + kLoopRate);
        next = *reinterpret_cast<const uint32_t*>(loop + kLoopNext);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return ok;
    }
    const int64_t real = counter->QuadPart;
    if (game_anchor == 0 || rate == 0 || real < game_anchor) {
        return ok;
    }
    if (g_qpc_freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_qpc_freq = f.QuadPart;
    }
    if (game_anchor != g_pacer_game_anchor) {
        if (g_pacer_game_anchor != -1) {
            LOG_INFO("Frame pacer: the game counts frames from a new start; the clock follows");
        }
        g_pacer_game_anchor = game_anchor;
        g_pacer_anchor = real;
        g_pacer_value = real;
    }
    if (measure) {
        loads_frame(real);
    }
    const int64_t cap = g_target_fps.load(std::memory_order_relaxed);
    const int64_t target = g_load_fast.load(std::memory_order_relaxed) && cap < kLoadFps ? kLoadFps : cap;
    if (target != g_pacer_target) {
        if (g_pacer_target != 0) {
            g_pacer_value += (real - g_pacer_anchor) * g_pacer_target / 60;
            g_pacer_anchor = real;
        }
        g_pacer_target = target;
    }
    static int64_t last_cap = cap;
    if (cap != last_cap) {
        LOG_INFO("Frame pacer: cap %lld -> %lld FPS", static_cast<long long>(last_cap), static_cast<long long>(cap));
        last_cap = cap;
    }
    int64_t value = g_pacer_value + (real - g_pacer_anchor) * target / 60;
    if (measure && g_qpc_freq > 0) {
        const int64_t frames = (value - game_anchor) * static_cast<int64_t>(rate) / g_qpc_freq;
        const int64_t late = frames - static_cast<int64_t>(next);
        if (late > 0 && late <= kCatchUpFrames) {
            // On time: exactly frame `next`.
            value = game_anchor + (static_cast<int64_t>(next) * g_qpc_freq + rate - 1) / rate;
            g_pacer_on_time.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (measure) {
        // When frame `next` is due by the real clock, where the loop's wait ends (evenstep.h).
        const int64_t due = game_anchor + (static_cast<int64_t>(next) * g_qpc_freq + rate - 1) / rate;
        g_frame_due = target == cap && rate == 60 ? g_pacer_anchor + (due - g_pacer_value) * 60 / target : 0;
    }
    counter->QuadPart = value;
    if (g_pacer_logged.exchange(1) == 0) {
        LOG_INFO("Frame pacer active at %u FPS", static_cast<unsigned>(target));
    }
    return ok;
}

// The import slot points at a thunk that hands the caller's rdi (the frame loop object at the pacer's calls)
// to the hook in rdx, which QueryPerformanceCounter does not use: mov rdx, rdi ; jmp [rip] ; dq hook.
void* make_qpc_thunk() {
    auto* code = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!code) {
        return nullptr;
    }
    const uint8_t head[] = {0x48, 0x89, 0xFA, 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    std::memcpy(code, head, sizeof(head));
    const uint64_t target = reinterpret_cast<uint64_t>(&hook_qpc_pacer);
    std::memcpy(code + sizeof(head), &target, sizeof(target));
    DWORD old = 0;
    VirtualProtect(code, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 0x1000);
    return code;
}

// Constants the game reads every frame, recomputed from the frame time by apply_frame_step().
float* g_havok_cell = nullptr;     // Havok step scale (RW page, read by the relay)
float* g_net_cell = nullptr;       // the network manager's step scale (see patch_network_timers)
float* g_decay_cave = nullptr;     // airborne momentum damp per frame
float* g_grav_cave = nullptr;      // slide gravity per frame
float* g_friction_cave = nullptr;  // slide friction per frame
// FixGhosts (patch_ghosts): this frame's whole 60 FPS frames (the replay and recorder counters' ticks, the rest carried
// to the next frame) and frame time * 60 (the turn and step of replays and other players).
bool g_ghost_on = false;
double g_ghost_tick_rest = 0.0;
std::atomic<int> g_ghost_ticks{1};
std::atomic<float> g_ghost_scale{1.0f};
constexpr int kGhostMaxTicks = 30;  // a guard only: the frame time is already held to 1/8 s (advance_frame_dt)
float* g_frame_cells = nullptr;    // frame constants page (see patch_frame_constants)
float* g_foot_cells = nullptr;     // foot IK per-frame values (see patch_foot_ik and FootCell)
float* g_bullet_cells = nullptr;   // ground-crawling bullet values (see patch_bullets and BulletCell)
int32_t* g_sway_cell = nullptr;      // native frames crossed this frame, less one (see patch_sfx_sway)
void write_sway_cell(float dt);

// Layout of the bullet cells, read by the patched code.
enum BulletCell : int {
    kBulletKeep = 0,   // speed kept at each landing: 0.97 per frame of the chosen rate, over this frame's time
    kBulletDecay = 1,  // ground factor kept per update: 0.4 per frame of the chosen rate, over this frame's time
    kBulletLand = 2,   // ground factor a landing stores: 0.4 ^ (1 - frames of the chosen rate in this frame)
};

// The rate the bullet fixes reproduce: the original game's 30 FPS with BulletPtdeSpeed, Remastered's 60 without.
double bullet_rate() {
    return g_bullet_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
}

void write_bullet_cells(float dt) {
    double n = static_cast<double>(dt) * bullet_rate();
    n = n < 0.01 ? 0.01 : (n > 10.0 ? 10.0 : n);
    g_bullet_cells[kBulletKeep] = static_cast<float>(std::pow(0.97, n));
    g_bullet_cells[kBulletDecay] = static_cast<float>(std::pow(0.4, n));
    g_bullet_cells[kBulletLand] = static_cast<float>(std::pow(0.4, 1.0 - n));
}

// Layout of the foot IK cells, read by the patched code.
enum FootCell : int {
    kFootPelvisGain = 0,  // the pelvis's 0.2 a frame over this frame's time
    kFootDecayN = 1,      // exponent for the pelvis decay [chr+0x364] (frames of the tuned rate in this step)
    kFootOnOff = 2,       // the solver's on/off gain 0.2 over this frame's time
    kFootRotation = 3,    // the solver's foot rotation gain 0.2 (Havok 2015) over this frame's time
};

// Layout of the frame constants page. The vector comes first so that it is 16-byte aligned (movaps).
enum FrameCell : int {
    kCellInvDtVec = 0,  // 4 x (1 / frame time), for the sound velocity (60 x 4 at 60 FPS)
    kCellDt = 4,        // frame time (1/60 at 60 FPS)
    kCellInvDt = 5,     // 1 / frame time (60 at 60 FPS)
    kCellEase = 6,      // a 1/60 per-frame ease over this frame: 1 - (1 - 1/60) ^ (frame time * 60)
    kCellGlowDiv = 8,   // the item glow's divisor: 60 of the original's frames of 1/30 s, 2 / frame time
    kCellRagdollGain = 7,  // the ragdoll driver's push per update: 3600 * frame time (60 at 60 FPS), 1 / dt below
};

void write_frame_cells(float dt) {
    const float inv = 1.0f / dt;
    for (int i = 0; i < 4; ++i) {
        g_frame_cells[kCellInvDtVec + i] = inv;
    }
    g_frame_cells[kCellDt] = dt;
    g_frame_cells[kCellInvDt] = inv;
    g_frame_cells[kCellGlowDiv] = 2.0f * inv;
    g_frame_cells[kCellEase] = static_cast<float>(1.0 - std::pow(1.0 - 1.0 / 60.0, static_cast<double>(dt) * 60.0));
    g_frame_cells[kCellRagdollGain] = 3600.0f * dt < inv ? 3600.0f * dt : inv;
}

constexpr float kMinStep = 1.0f / 2000.0f;
constexpr float kMaxStep = kMaxFrameStep;

EvenStep g_even;
int64_t g_dt_freq = 0;
std::atomic<int> g_dt_logged{0};

// Computes the step for this frame. With VariableFrameTime on it is the wall-clock time
// since the previous simulation step, clamped so a hitch (loading, alt-tab) becomes one slow
// frame instead of a physics explosion; off, it is the fixed 1/TargetFPS of the original
// design. Called once per frame from the simulation hook.
float advance_frame_dt() {
    const float nominal = 1.0f / static_cast<float>(g_target_fps.load(std::memory_order_relaxed));
    float dt = nominal;
    if (g_variable_dt.load(std::memory_order_relaxed) != 0) {
        if (g_dt_freq == 0) {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            g_dt_freq = freq.QuadPart;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        const int64_t due = g_even_steps.load(std::memory_order_relaxed) != 0 ? g_frame_due : 0;
        g_frame_due = 0;
        const float sample = g_even.step(now.QuadPart, due, g_dt_freq, static_cast<int>(g_target_fps.load(std::memory_order_relaxed)));
        (g_even.exact() ? g_frames_even : g_frames_uneven).fetch_add(1, std::memory_order_relaxed);
        if (sample > 0) dt = sample < kMinStep ? kMinStep : (sample > kMaxStep ? kMaxStep : sample);
    }
    g_frame_dt.store(dt, std::memory_order_relaxed);
    if (g_dt_logged.fetch_add(1) == 120) {
        LOG_INFO("Frame step after 120 frames: %.3f ms (%s)", dt * 1000.0f,
                 g_variable_dt.load(std::memory_order_relaxed) != 0 ? "measured" : "fixed");
    }
    return dt;
}

// Airborne momentum damp over a frame of dt (see patch_decay): Remastered's 0.975 per 1/60 s, or the
// original game's 0.95 per 1/30 s with AirDampingPtde.
float air_damp_factor(double dt) {
    if (g_air_damping_ptde.load(std::memory_order_relaxed) != 0) {
        return static_cast<float>(std::exp(std::log(0.95) * dt * 30.0));
    }
    return static_cast<float>(std::exp(std::log(0.975) * dt * 60.0));
}

// Slide friction over a frame of dt (see patch_slide): 0.65 per 1/60 s as Remastered applies it, or per
// 1/30 s as the original game did with SlideFrictionPtde.
float slide_friction_factor(double dt) {
    const double rate = g_slide_ptde.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    return static_cast<float>(std::exp(std::log(0.65) * dt * rate));
}

// Foot IK: Remastered applies the original game's per-frame pelvis and on/off gains 60 times a second;
// FootIkPtdeSpeed applies them per 1/30 s as the original game did. The foot rotation smoothing is Havok
// 2015's own (the original game's Havok has none) and stays at Remastered's rate.
void write_foot_cells(float dt) {
    const double rate = g_foot_ik_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    const auto clamp_n = [](double n) { return n < 0.01 ? 0.01 : (n > 10.0 ? 10.0 : n); };
    const double n = clamp_n(static_cast<double>(dt) * rate);
    const double n_rotation = clamp_n(static_cast<double>(dt) * 60.0);
    const float gain = static_cast<float>(1.0 - std::pow(0.8, n));
    g_foot_cells[kFootPelvisGain] = gain;
    g_foot_cells[kFootDecayN] = static_cast<float>(n);
    g_foot_cells[kFootOnOff] = gain;
    g_foot_cells[kFootRotation] = static_cast<float>(1.0 - std::pow(0.8, n_rotation));
}

// Pushes the frame time into every cave the game reads.
void apply_frame_step(float dt) {
    const double scale = static_cast<double>(dt) * 60.0;
    if (g_havok_cell) {
        *g_havok_cell = static_cast<float>(scale);
    }
    if (g_net_cell) {
        *g_net_cell = static_cast<float>(scale);
    }
    if (g_decay_cave) {
        *g_decay_cave = air_damp_factor(dt);
    }
    if (g_grav_cave) {
        *g_grav_cave = static_cast<float>(0.5 * scale);
    }
    if (g_friction_cave) {
        *g_friction_cave = slide_friction_factor(dt);
    }
    if (g_ghost_on) {
        // A thousandth of a frame's tolerance: a frame a hair short of 1/60 s still counts as one, not as none and
        // then two.
        g_ghost_tick_rest += scale;
        int ticks = static_cast<int>(g_ghost_tick_rest + 1e-3);
        if (ticks < 0) ticks = 0;
        if (ticks > kGhostMaxTicks) {
            ticks = kGhostMaxTicks;
            g_ghost_tick_rest = 0.0;
        } else {
            g_ghost_tick_rest -= ticks;
        }
        g_ghost_ticks.store(ticks, std::memory_order_relaxed);
        g_ghost_scale.store(static_cast<float>(scale), std::memory_order_relaxed);
    }
    if (g_frame_cells) {
        write_frame_cells(dt);
    }
    if (g_foot_cells) {
        write_foot_cells(dt);
    }
    if (g_bullet_cells) {
        write_bullet_cells(dt);
    }
    if (g_sway_cell) {
        write_sway_cell(dt);
    }
}

// Behind a loading screen the simulation stands still, and with it the step above, while the game's frames go on: what
// counts by that step there (the network timers, FixNetworkTimers) kept the last frame's from before the load, whatever
// the frames took. Such a frame gets its own measured time. REAL is the counter at this frame, 0 with no loading screen.
// The first simulated frame after it has no step from before to be measured by and takes the cap's.
#if FPSU_DIAGNOSTICS
std::atomic<int> g_step_log{0};  // the next simulated frames' steps go to the log (after a loading screen)
#endif
void load_step(int64_t real) {
    static int64_t last = 0;
    static uint64_t sims = 0;
    const uint64_t n = g_sim_count.load(std::memory_order_relaxed);
#if FPSU_DIAGNOSTICS
    static double stood = 0.0, counted = 0.0;
    static int frames = 0;
    if (real != 0 && last != 0 && n == sims && g_qpc_freq != 0) {
        stood += static_cast<double>(real - last) / static_cast<double>(g_qpc_freq);
        counted += g_net_cell ? *g_net_cell / 60.0 : 0.0;  // the step the last frame's network timers had
        ++frames;
    }
    if (real == 0 && frames) {
        LOG_INFO("Loading screen: the world stood still for %.3f s in %d frames; the network timers' steps add up to %.3f s",
                 stood, frames, counted);
        stood = counted = 0.0;
        frames = 0;
        g_step_log = 3;
    }
#endif
    if (real != 0 && last != 0 && n == sims && g_qpc_freq != 0) {
        const float sample = static_cast<float>(static_cast<double>(real - last) / static_cast<double>(g_qpc_freq));
        const float dt = sample < kMinStep ? kMinStep : (sample > kMaxStep ? kMaxStep : sample);
        g_frame_dt.store(dt, std::memory_order_relaxed);
        apply_frame_step(dt);
        g_even = EvenStep{};
    }
    last = real;
    sims = n;
}

// A call that hands its callee a fixed 1/60 in xmm1 is pointed at a relay next to the image instead:
// mulss xmm1, [cell] ; jmp <the original target>. The cell, in its own read/write page, holds the scale
// (frame time * 60) and follows the frame time (apply_frame_step). Returns the relay, or null with nothing
// changed. .text writes during the first seconds of startup are rejected, so callers run from the
// simulation thread (try_delayed_patches).
void* relay_scaled_call(uint32_t call_rva, uint32_t target_rva, const char* what, float** cell_out) {
    auto* site = image_rva(call_rva);
    if (site[0] != 0xE8) {
        LOG_ERROR("%s call opcode is %02X", what, site[0]);
        return nullptr;
    }
    int32_t original_disp = 0;
    std::memcpy(&original_disp, site + 1, sizeof(original_disp));
    uint8_t* target = site + 5 + original_disp;
    if (target != image_rva(target_rva)) {
        LOG_ERROR("%s call target is %p", what, target);
        return nullptr;
    }
    void* relay = alloc_near(site);
    if (!relay) {
        LOG_ERROR("Could not allocate the %s relay (Win32=%lu)", what, GetLastError());
        return nullptr;
    }

    // The scale lives in its own read/write page so it can follow the frame time.
    auto* cell = static_cast<float*>(alloc_near(site));
    if (!cell) {
        VirtualFree(relay, 0, MEM_RELEASE);
        LOG_ERROR("Could not allocate the %s scale cell (Win32=%lu)", what, GetLastError());
        return nullptr;
    }
    *cell = current_step() * 60.0f;
    uint8_t code[13] = {
        0xF3, 0x0F, 0x59, 0x0D, 0x00, 0x00, 0x00, 0x00,  // mulss xmm1, [rip+disp] (the scale cell)
        0xE9, 0x00, 0x00, 0x00, 0x00,                    // jmp target
    };
    const intptr_t cell_disp = reinterpret_cast<uint8_t*>(cell) - (static_cast<uint8_t*>(relay) + 8);
    const intptr_t jump = target - (static_cast<uint8_t*>(relay) + 13);
    if (jump < INT32_MIN || jump > INT32_MAX || cell_disp < INT32_MIN || cell_disp > INT32_MAX) {
        VirtualFree(cell, 0, MEM_RELEASE);
        VirtualFree(relay, 0, MEM_RELEASE);
        LOG_ERROR("%s target or scale cell is out of range of the relay", what);
        return nullptr;
    }
    const auto cell_rel = static_cast<int32_t>(cell_disp);
    const auto rel = static_cast<int32_t>(jump);
    std::memcpy(code + 4, &cell_rel, sizeof(cell_rel));
    std::memcpy(code + 9, &rel, sizeof(rel));
    std::memcpy(relay, code, sizeof(code));
    DWORD protect = 0;
    if (!VirtualProtect(relay, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(cell, 0, MEM_RELEASE);
        VirtualFree(relay, 0, MEM_RELEASE);
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), relay, sizeof(code));

    const intptr_t disp = static_cast<uint8_t*>(relay) - (site + 5);
    if (disp < INT32_MIN || disp > INT32_MAX) {
        VirtualFree(cell, 0, MEM_RELEASE);
        VirtualFree(relay, 0, MEM_RELEASE);
        return nullptr;
    }
    const auto rel_disp = static_cast<int32_t>(disp);
    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(cell, 0, MEM_RELEASE);
        VirtualFree(relay, 0, MEM_RELEASE);
        return nullptr;
    }
    std::memcpy(site + 1, &rel_disp, sizeof(rel_disp));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    DWORD ignored = 0;
    VirtualProtect(site, 5, old, &ignored);
    *cell_out = cell;
    return relay;
}

// Havok is stepped from a separate call with a fixed 1/60 in xmm1. The call
// target is an Arxan stub, so the scale is applied in a nearby relay and the
// stub is entered with the adjusted register.
bool patch_havok() {
    float* cell = nullptr;
    g_havok_relay = relay_scaled_call(kBuild.havok_call, kBuild.havok_fn, "Havok", &cell);
    if (!g_havok_relay) {
        return false;
    }
    g_havok_cell = cell;
    LOG_INFO("Havok step scaled by %.6f (follows the frame time)", *cell);
    return true;
}

uint8_t hook_menu(void* menu, int action) {
    const uint8_t active = g_menu(menu, action);
    if (active && g_input_log.load(std::memory_order_relaxed) != 0 && ((action >= 0x50 && action <= 0x54) || action == 0x70)) {
        static std::atomic<int> raw_lines{0};
        if (raw_lines.fetch_add(1) < 6000) {
            LOG_INFO("[input] raw action=0x%02X menu=%p", action, menu);
        }
    }
    if (!active || !menu || action < 0 || action >= kMaxActions ||
        g_scheduler_active.load(std::memory_order_acquire) == 0) {
        return active;
    }
    const int64_t generation = g_action_generation[action].load(std::memory_order_relaxed);
    const uint64_t pulse_ms = static_cast<uint64_t>(g_action_ms[action].load(std::memory_order_relaxed));
    const uint64_t now = GetTickCount64();
    if (generation == 0 || now - pulse_ms > 250) {
        return active;
    }

    const size_t hash =
        ((reinterpret_cast<uintptr_t>(menu) >> 4) * 0x9E3779B1u) & (kMaxConsumers - 1);
    QueryConsumer* consumer = nullptr;
    spin_lock(g_consumer_lock);
    for (size_t probe = 0; probe < kMaxConsumers; ++probe) {
        QueryConsumer* candidate = &g_consumers[(hash + probe) & (kMaxConsumers - 1)];
        if (!candidate->menu || candidate->menu == menu) {
            consumer = candidate;
            if (!candidate->menu) {
                candidate->menu = menu;
            }
            break;
        }
    }
    if (!consumer) {
        consumer = &g_consumers[hash];
        consumer->menu = menu;
        consumer->generation = 0;
    }
    const bool suppress = consumer->generation == generation;
    if (!suppress) {
        consumer->generation = generation;
    }
    spin_unlock(g_consumer_lock);
    if (g_input_log.load(std::memory_order_relaxed) != 0 && ((action >= 0x50 && action <= 0x54) || action == 0x70)) {
        LOG_INFO("[input] query action=0x%02X %s", action, suppress ? "suppressed" : "delivered");
    }
    if (suppress) {
        g_menu_suppressed.fetch_add(1, std::memory_order_relaxed);
    }
    return suppress ? 0 : active;
}

bool patch_menu() {
    if (g_menu_filter.load(std::memory_order_relaxed) == 0) {
        LOG_INFO("Menu input filter disabled by MenuInputFilter=false");
        return true;
    }
    auto* target = image_rva(kBuild.menu_query);
    static const uint8_t kPrologue[15] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
                                           0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
    if (std::memcmp(target, kPrologue, sizeof(kPrologue)) != 0) {
        LOG_ERROR("Menu query prologue changed");
        return false;
    }
    g_menu_trampoline = VirtualAlloc(nullptr, 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!g_menu_trampoline) {
        return false;
    }
    auto* trampoline = static_cast<uint8_t*>(g_menu_trampoline);
    std::memcpy(trampoline, target, sizeof(kPrologue));
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0};
    void* resume = target + sizeof(kPrologue);
    std::memcpy(back + 6, &resume, sizeof(resume));
    std::memcpy(trampoline + sizeof(kPrologue), back, sizeof(back));
    DWORD protect = 0;
    if (!VirtualProtect(trampoline, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        g_menu_trampoline = nullptr;
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), trampoline, sizeof(kPrologue) + sizeof(back));
    g_menu = reinterpret_cast<MenuFn>(trampoline);

    uint8_t detour[15] = {0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x90};
    void* hook = reinterpret_cast<void*>(hook_menu);
    std::memcpy(detour + 6, &hook, sizeof(hook));
    DWORD old = 0;
    if (!VirtualProtect(target, sizeof(detour), PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(trampoline, 0, MEM_RELEASE);
        g_menu_trampoline = nullptr;
        g_menu = reinterpret_cast<MenuFn>(target);
        return false;
    }
    std::memcpy(target, detour, sizeof(detour));
    FlushInstructionCache(GetCurrentProcess(), target, sizeof(detour));
    DWORD ignored = 0;
    VirtualProtect(target, sizeof(detour), old, &ignored);
    LOG_INFO("Menu input filter active");
    return true;
}

// Grazing a wall, or just sprinting at a high frame rate, used to slam the
// character into a slow run. The check is length(position delta this frame) * 60 < 1,
// and 60 is the retail rate, so a 240 FPS step is four times more likely to fail it.
// The same test at any rate is length * (1 / frame_time) < 1. The 0.8 slowdown and
// 1.2 recovery are per frame, so they are raised to frame_time * 60.
constexpr uint32_t kSpeedMul = 0x379B9B;
constexpr uint32_t kSpeedDecay = 0x379BB9;
constexpr uint32_t kSpeedRecover = 0x379BEC;

float* g_speed_cave = nullptr;
int64_t g_speed_last_qpc = 0;
int64_t g_speed_qpc_freq = 0;
std::atomic<int> g_speed_state{0};
std::atomic<int> g_speed_logged{0};

bool write_disp32(uint8_t* disp, uint8_t* next_ip, const void* target) {
    const intptr_t rel = static_cast<const uint8_t*>(target) - next_ip;
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    const auto value = static_cast<int32_t>(rel);
    DWORD old = 0;
    if (!VirtualProtect(disp, 4, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    std::memcpy(disp, &value, sizeof(value));
    DWORD ignored = 0;
    VirtualProtect(disp, 4, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), disp, 4);
    return true;
}

// `mulss xmmN, dword ptr [rip + disp32]` whose operand is `expected`; `modrm` picks the register
// (0x05 = xmm0, 0x0D = xmm1).
bool rip_mulss_is(const uint8_t* insn, float expected, uint8_t modrm = 0x05) {
    if (insn[0] != 0xF3 || insn[1] != 0x0F || insn[2] != 0x59 || insn[3] != modrm) {
        return false;
    }
    int32_t disp = 0;
    std::memcpy(&disp, insn + 4, sizeof(disp));
    const auto* constant = reinterpret_cast<const float*>(insn + 8 + disp);
    return std::fabs(*constant - expected) < 0.0001f;
}

// HUD gauges (health, stamina, boss and enemy bars). FrpgMenuDlgObjGauge::update moves the
// displayed value toward the real one once per frame, by half the gap while the gap is over 2 and
// by 1.0 otherwise. It has no time step, so at 240 FPS the Estus fill ran four times too fast.
// The 1.0 (movss xmm1,[rip+d]) and 0.5 (mulss xmm1,[rip+d]) loads are retargeted to a pair of
// floats rewritten every frame: 1.0 * n and 1 - 0.5^n, with n = frame time * 60.
constexpr uint32_t kGaugeMin = 0x6664B7;
constexpr uint32_t kGaugeK = 0x6664D6;
float* g_gauge_cave = nullptr;
std::atomic<int> g_gauge_state{0};

// HUD gauge follower (fn 0x6692B0, this in rcx, FrpgMenuDlgObjSmoothGauge). The element's displayed
// value ([+0x60], a fraction of the bar) moves toward its target ([+0x40]) by a fixed step per call:
// [+0x70] when rising, [+0x68] when falling ([+0x6C] for the second value, [+0x64] toward [+0x44]);
// a gap smaller than the step snaps. The player's health bar and its trailing ghost fill through
// this, so an Estus heal was over in a few frames at a high frame rate. The three steps are
// multiplied by frame time * 60 for the duration of each call and put back afterwards.
//
// The step is also the game's threshold: a change no bigger than one step is shown at once, and a
// bigger one marks the gauge as moving ([+0x74]), holds the displayed value for the gauge's delay
// ([+0x80], counted in real time by its update, 0x668EB0) and only then lets it go ([+0x75]): the
// follower moves a value, up or down, only while [+0x75] is set (0x66936F, 0x66934B). Before that
// the step is only the threshold. The held value is the yellow part of the stamina bar after a roll
// or an attack (fall step 0.012, delay 1.5 s); a health bar waits for its own delay before an
// Estus fill rises. A sprint takes one point every 0.1 s, less than 0.012 of a bar of 84 points or
// more, so it never left a yellow part. A scaled step made the threshold smaller too: at a high
// frame rate each sprint point started the hold, and the yellow part grew for 1.5 s, was wiped away
// and came back. So a step is scaled only when the gauge may move ([+0x75]) and the gap is bigger
// than the step: the threshold stays the original one and only the movement follows the frame time.
constexpr uint32_t kGaugeFollowRva = 0x6692B0;
using GaugeFollowFn = void (*)(void* gauge);
GaugeFollowFn g_gauge_follow = nullptr;
std::atomic<int> g_gauge_follow_state{0};

float gauge_step(float step, float gap, bool go, float n) {
    return go && gap > step ? step * n : step;
}

// Frames per second the HUD bars' per-frame steps are meant for: Remastered applies the original game's
// steps 60 times a second, the original game 30 times (HudPtdeSpeed).
float hud_rate() {
    return g_hud_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0f : 60.0f;
}

void hook_gauge_follow(void* gauge) {
    // The follower's step sizes in Remastered (rise 0.048 / 0.038, from the logged values) are the
    // original game's (its HUD sets the same 0.048 and 0.038), so at 60 FPS the bars move twice as
    // fast as in Prepare to Die Edition. n = frame time * 60 keeps Remastered's speed; HudPtdeSpeed
    // uses frame time * 30, the original game's.
    const float rate = hud_rate();
    float n = g_frame_dt.load(std::memory_order_relaxed) * rate;
    if (n < 0.02f) {
        n = 0.02f;
    }
    if (n > kMaxFrameStep * rate) {
        n = kMaxFrameStep * rate;
    }
    auto* steps = static_cast<uint8_t*>(gauge);
    float* fall1 = reinterpret_cast<float*>(steps + 0x68);
    float* fall2 = reinterpret_cast<float*>(steps + 0x6C);
    float* rise = reinterpret_cast<float*>(steps + 0x70);
    const float saved1 = *fall1;
    const float saved2 = *fall2;
    const float saved3 = *rise;
    {
        // Log the first few distinct sets of step sizes, to compare with the original game's (the
        // health bar there rises by 0.048 of the bar per frame, as in Remastered).
        static std::atomic<int> logged{0};
        static float last[3] = {-1.0f, -1.0f, -1.0f};
        if (logged.load(std::memory_order_relaxed) < 8 && (saved1 != last[0] || saved2 != last[1] || saved3 != last[2]) &&
            (saved1 > 0.0f || saved2 > 0.0f || saved3 > 0.0f)) {
            logged.fetch_add(1, std::memory_order_relaxed);
            last[0] = saved1;
            last[1] = saved2;
            last[2] = saved3;
            LOG_INFO("Gauge follower steps: fall %.5f / %.5f, rise %.5f (scaled by %.3f)", saved1, saved2, saved3, n);
        }
    }
    const auto value = [steps](int off) { return *reinterpret_cast<const float*>(steps + off); };
    const bool go = steps[0x75] != 0;  // the follower may move the values
    const float gap = std::fabs(value(0x60) - value(0x40));
    *fall1 = gauge_step(saved1, gap, go, n);
    *fall2 = gauge_step(saved2, std::fabs(value(0x64) - value(0x44)), go, n);
    *rise = gauge_step(saved3, gap, go, n);
    float before[2] = {0.0f, 0.0f};
    const bool trace = g_input_log.load(std::memory_order_relaxed) != 0;
    if (trace) {
        before[0] = *reinterpret_cast<float*>(steps + 0x60);
        before[1] = *reinterpret_cast<float*>(steps + 0x64);
    }
    g_gauge_follow(gauge);
    if (trace) {
        static std::atomic<int> lines{0};
        const float after0 = *reinterpret_cast<float*>(steps + 0x60);
        const float after1 = *reinterpret_cast<float*>(steps + 0x64);
        if ((std::fabs(after0 - before[0]) > 0.001f || std::fabs(after1 - before[1]) > 0.001f) &&
            lines.fetch_add(1, std::memory_order_relaxed) < 6000) {
            LOG_INFO("[gauge] obj=%p value %.4f -> %.4f, second %.4f -> %.4f (target %.4f / %.4f)", gauge, before[0], after0,
                     before[1], after1, *reinterpret_cast<float*>(steps + 0x40), *reinterpret_cast<float*>(steps + 0x44));
        }
    }
    *fall1 = saved1;
    *fall2 = saved2;
    *rise = saved3;
}

bool patch_gauge_follow() {
    static const uint8_t kExpect[9] = {0x48, 0x83, 0xEC, 0x18, 0xF3, 0x0F, 0x10, 0x59, 0x68};
    uint8_t* site = image_rva(kGaugeFollowRva);
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("HUD gauge follower does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the gauge follower stub (Win32=%lu)", GetLastError());
        return false;
    }
    // page+0: jmp [rip+0] ; hook      page+16: the stolen bytes, then jmp [rip+0] ; site+9
    const uint64_t hook = reinterpret_cast<uint64_t>(&hook_gauge_follow);
    const uint64_t resume = reinterpret_cast<uint64_t>(site + sizeof(kExpect));
    page[0] = 0xFF;
    page[1] = 0x25;
    std::memset(page + 2, 0, 4);
    std::memcpy(page + 6, &hook, 8);
    std::memcpy(page + 16, site, sizeof(kExpect));
    page[16 + 9] = 0xFF;
    page[16 + 10] = 0x25;
    std::memset(page + 16 + 11, 0, 4);
    std::memcpy(page + 16 + 15, &resume, 8);
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("Could not make the gauge follower stub executable (Win32=%lu)", GetLastError());
        return false;
    }
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("Gauge follower stub is out of range");
        return false;
    }
    if (!VirtualProtect(site, sizeof(kExpect), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the gauge follower (Win32=%lu)", GetLastError());
        return false;
    }
    g_gauge_follow = reinterpret_cast<GaugeFollowFn>(page + 16);
    site[0] = 0xE9;
    const int32_t value = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &value, 4);
    std::memset(site + 5, 0x90, sizeof(kExpect) - 5);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kExpect));
    FlushInstructionCache(GetCurrentProcess(), page, 64);
    VirtualProtect(site, sizeof(kExpect), old, &old);
    LOG_INFO("HUD gauge fill follows the frame time (health bar animation, %s speed)",
             g_hud_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered");
    return true;
}

// Diagnostic (InputLog): FrpgMenuDlgObjGauge::update (fn 0x666470, this in rcx) moves a bar's
// displayed value ([+0x50]) toward its target ([+0x4C]). Logging every change of the pair shows how
// each bar built on it (stamina among them) moves over time.
constexpr uint32_t kObjGaugeRva = 0x666470;
using ObjGaugeFn = void (*)(void* gauge);
ObjGaugeFn g_objgauge = nullptr;
std::atomic<int> g_objgauge_state{0};

void hook_objgauge(void* gauge) {
    auto* bytes = static_cast<uint8_t*>(gauge);
    const float target_before = *reinterpret_cast<float*>(bytes + 0x4C);
    const float value_before = *reinterpret_cast<float*>(bytes + 0x50);
    g_objgauge(gauge);
    static std::atomic<int> lines{0};
    const float target = *reinterpret_cast<float*>(bytes + 0x4C);
    const float value = *reinterpret_cast<float*>(bytes + 0x50);
    if ((target != target_before || std::fabs(value - value_before) > 0.0005f) &&
        lines.fetch_add(1, std::memory_order_relaxed) < 12000) {
        LOG_INFO("[bar] obj=%p target %.2f -> %.2f value %.2f -> %.2f", gauge, target_before, target, value_before, value);
    }
}

bool patch_objgauge_log() {
    static const uint8_t kExpect[6] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x30};
    uint8_t* site = image_rva(kObjGaugeRva);
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("Bar update does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        return false;
    }
    const uint64_t hook = reinterpret_cast<uint64_t>(&hook_objgauge);
    const uint64_t resume = reinterpret_cast<uint64_t>(site + sizeof(kExpect));
    page[0] = 0xFF;
    page[1] = 0x25;
    std::memset(page + 2, 0, 4);
    std::memcpy(page + 6, &hook, 8);
    std::memcpy(page + 16, site, sizeof(kExpect));
    page[16 + 6] = 0xFF;
    page[16 + 7] = 0x25;
    std::memset(page + 16 + 8, 0, 4);
    std::memcpy(page + 16 + 12, &resume, 8);
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        return false;
    }
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        return false;
    }
    if (!VirtualProtect(site, sizeof(kExpect), PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    g_objgauge = reinterpret_cast<ObjGaugeFn>(page + 16);
    site[0] = 0xE9;
    const int32_t value = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &value, 4);
    site[5] = 0x90;
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kExpect));
    FlushInstructionCache(GetCurrentProcess(), page, 64);
    VirtualProtect(site, sizeof(kExpect), old, &old);
    LOG_INFO("Bar log: [bar] lines for every gauge bar value change");
    return true;
}

// Sprint stamina drain. The character update (fn 0x31FCA0; rcx = character, xmm1 = step) keeps a
// timer at [chr+0x1F0]: while the character is spending stamina it adds the frame time ([chr+0x458], kept at
// [chr+0x160]), and when the sum reaches the interval (0.1 s) it takes one tick off the stamina and then SETS THE
// TIMER TO ZERO. The leftover of the last frame is thrown away, so the real interval is 0.1 s rounded up to a whole
// number of frames: 115 ms at 61 FPS (8.7 ticks a second), 108 ms at 120, 104 ms at 240 and exactly 100 ms at 60.
// Up to 3.2.0 the store that zeroes the timer (0x31FD7F) was a call that subtracted the interval instead, but that
// function is one Remastered's protection (Arxan) checks: it put the store back about 20 seconds into play and the
// fix stopped (found 2026-12-01). Now the update is wrapped where it is called (its three callers: a call at
// 0x357258, a tail jump at 0x34A5E9 and the vtable slot 0x131E0A0) and nothing inside it changes: after the update,
// a timer that went from T to zero while T + step reached the interval was a tick, and it is set to
// T + step - interval, what the old call left there. A timer that was exactly zero before the update (only a step
// of 0.1 s or more could tick it) is left as the game left it. The same drain, 10 ticks a second at any frame rate.
constexpr uint32_t kStaminaUpdate = 0x31FCA0;
constexpr uint32_t kTickCompareRva = 0x31FD6B;      // comiss xmm0, [rip + interval]
constexpr uint32_t kTickResetRva = 0x31FD7F;        // mov [rsi + 0x1F0], r13d (checked, not changed)
constexpr uint32_t kStaminaUpdateCall = 0x357258;    // call 0x31FCA0
constexpr uint32_t kStaminaUpdateJump = 0x34A5E9;    // jmp 0x31FCA0 (a tail call)
constexpr uint32_t kStaminaUpdateSlot = 0x131E0A0;   // vtable slot holding 0x31FCA0
constexpr uint32_t kStaminaTimer = 0x1F0;
constexpr uint32_t kStaminaStep = 0x160;
std::atomic<int> g_stamina_tick_state{0};

using ChrUpdateFn = void (*)(void*, float);
ChrUpdateFn g_chr_update = nullptr;
float g_stamina_interval = 0.1f;
std::atomic<long> g_stamina_carried{0};

bool chr_float(void* chr, uint32_t offset, float* out) {
    __try {
        *out = *reinterpret_cast<volatile float*>(static_cast<uint8_t*>(chr) + offset);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void chr_set_float(void* chr, uint32_t offset, float value) {
    __try {
        *reinterpret_cast<volatile float*>(static_cast<uint8_t*>(chr) + offset) = value;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

void hook_chr_update(void* chr, float step) {
    float before = 0.0f;
    const bool have = chr && chr_float(chr, kStaminaTimer, &before);
    g_chr_update(chr, step);
    if (!have || before == 0.0f || g_fix_stamina_tick.load(std::memory_order_relaxed) == 0) {
        return;
    }
    float after = 0.0f, used = 0.0f;
    if (!chr_float(chr, kStaminaTimer, &after) || after != 0.0f || !chr_float(chr, kStaminaStep, &used)) {
        return;
    }
    const float sum = used + before;  // the game's addss: step + timer
    if (sum >= g_stamina_interval) {
        chr_set_float(chr, kStaminaTimer, sum - g_stamina_interval);
        g_stamina_carried.fetch_add(1, std::memory_order_relaxed);
    }
}

long stamina_ticks_carried() {
    return g_stamina_carried.load(std::memory_order_relaxed);
}

bool patch_stamina_tick() {
    static const uint8_t kReset[7] = {0x44, 0x89, 0xAE, 0xF0, 0x01, 0x00, 0x00};
    uint8_t* compare = image_rva(kTickCompareRva);
    uint8_t* reset = image_rva(kTickResetRva);
    uint8_t* call = image_rva(kStaminaUpdateCall);
    uint8_t* jump = image_rva(kStaminaUpdateJump);
    auto** slot = reinterpret_cast<void**>(image_rva(kStaminaUpdateSlot));
    uint8_t* update = image_rva(kStaminaUpdate);
    auto lands_on = [&](const uint8_t* site, uint8_t op) {
        int32_t disp = 0;
        std::memcpy(&disp, site + 1, sizeof(disp));
        return site[0] == op && site + 5 + disp == update;
    };
    if (compare[0] != 0x0F || compare[1] != 0x2F || compare[2] != 0x05 || std::memcmp(reset, kReset, sizeof(kReset)) != 0 ||
        !lands_on(call, 0xE8) || !lands_on(jump, 0xE9) || *slot != update) {
        LOG_ERROR("Sprint stamina tick does not match this build");
        return false;
    }
    int32_t disp = 0;
    std::memcpy(&disp, compare + 3, sizeof(disp));
    const auto* interval = reinterpret_cast<const float*>(compare + 7 + disp);
    if (!(*interval >= 0.05f && *interval <= 0.5f)) {
        LOG_ERROR("Sprint stamina tick interval is %.4f, not what was expected", *interval);
        return false;
    }
    g_stamina_interval = *interval;
    auto* page = static_cast<uint8_t*>(alloc_near(call));
    if (!page) {
        LOG_ERROR("Could not allocate the stamina tick stub (Win32=%lu)", GetLastError());
        return false;
    }
    // jmp [rip+0] ; the address of hook_chr_update (the two code sites reach it through this, the slot directly)
    const uint8_t far_jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
    void* hook = reinterpret_cast<void*>(hook_chr_update);
    std::memcpy(page, far_jump, sizeof(far_jump));
    std::memcpy(page + sizeof(far_jump), &hook, sizeof(hook));
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("Could not make the stamina tick stub executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 16);
    g_chr_update = reinterpret_cast<ChrUpdateFn>(update);
    if (!write_disp32(call + 1, call + 5, page) || !write_disp32(jump + 1, jump + 5, page) ||
        !patch_pointer(slot, hook)) {
        LOG_ERROR("Could not route the character update through the stamina tick hook");
        return false;
    }
    LOG_INFO("Sprint stamina drain keeps the leftover of each tick (interval %.3f s; the character update's three "
             "callers)", *interval);
    return true;
}

bool rip_xmm1_load_is(const uint8_t* insn, uint8_t op, float expected) {
    if (insn[0] != 0xF3 || insn[1] != 0x0F || insn[2] != op || insn[3] != 0x0D) {
        return false;
    }
    int32_t disp = 0;
    std::memcpy(&disp, insn + 4, sizeof(disp));
    const auto* constant = reinterpret_cast<const float*>(insn + 8 + disp);
    return std::fabs(*constant - expected) < 0.0001f;
}

void write_gauge_factors(float dt) {
    if (!g_gauge_cave) {
        return;
    }
    // The 0.5 and 1.0 per frame are the original game's too (0xC89AC3 / 0xC89A90 there), so this bar also
    // moves at Remastered's doubled speed unless HudPtdeSpeed applies them per 1/30 s.
    float n = dt * hud_rate();
    if (n < 0.02f) {
        n = 0.02f;
    }
    if (n > 10.0f) {
        n = 10.0f;
    }
    g_gauge_cave[0] = n;
    g_gauge_cave[1] = 1.0f - std::pow(0.5f, n);
}

bool patch_gauge() {
    auto* min_step = image_rva(kGaugeMin);
    auto* factor = image_rva(kGaugeK);
    if (!rip_xmm1_load_is(min_step, 0x10, 1.0f) || !rip_xmm1_load_is(factor, 0x59, 0.5f)) {
        LOG_ERROR("HUD gauge update does not match this build");
        return false;
    }
    void* page = alloc_near(min_step);
    if (!page) {
        LOG_ERROR("Could not allocate the HUD gauge constants (Win32=%lu)", GetLastError());
        return false;
    }
    auto* cave = static_cast<float*>(page);
    cave[0] = 1.0f;
    cave[1] = 0.5f;
    if (!write_disp32(min_step + 4, min_step + 8, cave) || !write_disp32(factor + 4, factor + 8, cave + 1)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not retarget the HUD gauge constants");
        return false;
    }
    g_gauge_cave = cave;
    LOG_INFO("HUD gauge fill follows the frame time (Estus, stamina and boss bars, %s speed)",
             g_hud_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered");
    return true;
}

// Loading screen swirl. FrpgMenuDlgNowLoading::update (0x6FEC50) adds one to two counters
// ([rdi+0x208], [rdi+0x20C]) every time it is drawn; both wrap at 100 and turn the bonfire swirl,
// so it spun at the frame rate. The three instructions that do it (18 bytes) become a call to a
// stub that adds the number of 1/30 s steps that really elapsed instead.
constexpr uint32_t kSwirlSite = 0x6FED0A;

std::atomic<uint32_t> g_swirl_total{0};

uint32_t swirl_steps() {
    static int64_t freq = 0;
    static int64_t last = 0;
    static double carry = 0.0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    if (last == 0) {
        last = now.QuadPart;
        return 1;
    }
    double elapsed = static_cast<double>(now.QuadPart - last) / static_cast<double>(freq);
    last = now.QuadPart;
    if (elapsed > 0.25) {
        elapsed = 1.0 / 30.0;
    }
    carry += elapsed * 30.0;
    const uint32_t whole = static_cast<uint32_t>(carry);
    carry -= whole;
    g_swirl_total.fetch_add(whole, std::memory_order_relaxed);
    return whole;
}

std::atomic<int> g_swirl_state{0};

bool patch_swirl() {
    static const uint8_t kOriginal[18] = {0xFF, 0x87, 0x08, 0x02, 0x00, 0x00, 0x8B, 0x8F, 0x08,
                                          0x02, 0x00, 0x00, 0xFF, 0x87, 0x0C, 0x02, 0x00, 0x00};
    uint8_t* site = image_rva(kSwirlSite);
    if (std::memcmp(site, kOriginal, sizeof(kOriginal)) != 0) {
        LOG_ERROR("Loading screen swirl does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the loading swirl stub (Win32=%lu)", GetLastError());
        return false;
    }
    size_t n = 0;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) {
            page[n++] = b;
        }
    };
    emit({0x48, 0x83, 0xEC, 0x28});  // sub rsp, 28h
    emit({0x48, 0xB8});              // mov rax, swirl_steps
    const uint64_t func = reinterpret_cast<uint64_t>(&swirl_steps);
    std::memcpy(page + n, &func, 8);
    n += 8;
    emit({0xFF, 0xD0});                                  // call rax
    emit({0x48, 0x83, 0xC4, 0x28});                      // add rsp, 28h
    emit({0x01, 0x87, 0x08, 0x02, 0x00, 0x00});          // add [rdi+208h], eax
    emit({0x01, 0x87, 0x0C, 0x02, 0x00, 0x00});          // add [rdi+20Ch], eax
    emit({0x8B, 0x8F, 0x08, 0x02, 0x00, 0x00});          // mov ecx, [rdi+208h]
    emit({0xC3});                                        // ret
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("Loading swirl stub is out of range");
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("Could not make the loading swirl stub executable (Win32=%lu)", GetLastError());
        return false;
    }
    if (!VirtualProtect(site, sizeof(kOriginal), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the loading swirl (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, n);
    site[0] = 0xE8;
    const int32_t value = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &value, 4);
    std::memset(site + 5, 0x90, sizeof(kOriginal) - 5);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kOriginal));
    VirtualProtect(site, sizeof(kOriginal), old, &old);
    LOG_INFO("Loading screen swirl follows real time");
    return true;
}

// Exactly the retail test and rates at every frame rate: stuck below 1 unit per second, 0.8 per
// 1/60 s while stuck, 1.2 per 1/60 s while moving. (Earlier builds gave the test 20% of slack and a
// recovery base of 1.5 at 90 FPS and above; that made a character that had grazed a small step
// able to climb it after a few seconds of jitter, which retail does not.)
// Remastered kept the original game's 0.8 and 1.2 per frame, so it slows down and recovers twice as fast
// as the original; GrazePtde applies them per 1/30 s as the original did. The test itself is the same in
// both games.
void write_speed_factors(float dt) {
    const float target = static_cast<float>(g_target_fps.load(std::memory_order_relaxed));
    const float leniency = 1.0f;
    const float recover_base = 1.2f;
    const float rate = g_graze_ptde.load(std::memory_order_relaxed) != 0 ? 30.0f : 60.0f;
    if (dt < 1.0f / 480.0f) {
        dt = 1.0f / 480.0f;
    }
    if (dt > kMaxStep) {
        dt = 1.0f / target;
    }
    g_speed_cave[0] = (1.0f / dt) * leniency;
    g_speed_cave[1] = std::exp(std::log(0.8f) * dt * rate);
    g_speed_cave[2] = std::exp(std::log(recover_base) * dt * rate);
}

float sample_frame_dt(bool* measured) {
    if (g_speed_qpc_freq == 0) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        g_speed_qpc_freq = freq.QuadPart;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const float nominal = 1.0f / static_cast<float>(g_target_fps.load(std::memory_order_relaxed));
    float dt = nominal;
    *measured = false;
    if (g_speed_last_qpc != 0 && g_speed_qpc_freq != 0) {
        const float sample = static_cast<float>(static_cast<double>(now.QuadPart - g_speed_last_qpc) /
                                                 static_cast<double>(g_speed_qpc_freq));
        if (sample >= 1.0f / 480.0f && sample <= kMaxStep) {
            dt = sample;
            *measured = true;
        }
    }
    g_speed_last_qpc = now.QuadPart;
    return dt;
}

void update_speed_factors() {
    if (!g_speed_cave) {
        return;
    }
    bool measured = false;
    const float dt = sample_frame_dt(&measured);
    write_speed_factors(dt);
    if (measured && g_speed_logged.exchange(1) == 0) {
        LOG_INFO("Sprint graze using frame time %.3f ms, scale %.3f, decay %.4f, recover %.4f", dt * 1000.0f,
                 g_speed_cave[0], g_speed_cave[1], g_speed_cave[2]);
    }
}

bool patch_speed() {
    auto* mul = image_rva(kSpeedMul);
    auto* decay = image_rva(kSpeedDecay);
    auto* recover = image_rva(kSpeedRecover);
    if (!rip_mulss_is(mul, 60.0f) || !rip_mulss_is(decay, 0.8f) || !rip_mulss_is(recover, 1.2f)) {
        LOG_ERROR("Sprint graze check does not match this build");
        return false;
    }
    void* page = alloc_near(mul);
    if (!page) {
        LOG_ERROR("Could not allocate sprint constants (Win32=%lu)", GetLastError());
        return false;
    }
    g_speed_cave = static_cast<float*>(page);
    write_speed_factors(1.0f / static_cast<float>(g_target_fps.load(std::memory_order_relaxed)));
    if (!write_disp32(mul + 4, mul + 8, g_speed_cave) ||
        !write_disp32(decay + 4, decay + 8, g_speed_cave + 1) ||
        !write_disp32(recover + 4, recover + 8, g_speed_cave + 2)) {
        g_speed_cave = nullptr;
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not retarget the sprint graze multiplies");
        return false;
    }
    LOG_INFO("Sprint graze check retargeted (vanilla multiplier 60, decay 0.8, recover 1.2, per 1/%d s)",
             g_graze_ptde.load(std::memory_order_relaxed) != 0 ? 30 : 60);
    return true;
}

// Airborne momentum: fn 0x2bbe40 damps body velocity by 0.975 per FRAME,
// loaded from [body+0xf0] at 0x2bc24b. Retail only ran at sixty frames a
// second, so 0.975 per frame was 0.975 per 1/60 s of wall time. At TargetFPS
// the same per-frame factor decays that much faster per wall second - four
// times faster at 240 - which drains walk-off momentum and the back half of
// a jump before it can play out. Point the load at a cave float holding
// 0.975 ^ (60 / TargetFPS): exactly 0.975 at 60 FPS, and the factor raised
// to TargetFPS equals 0.975 raised to 60 per second, so the wall-time decay
// matches retail at any target.
// The original game damps by 0.95 per 1/30 s (its own constant, 0x11E8388) where
// Remastered's character constructor puts 0.975 in [body+0xf0]. After a second the
// original keeps 0.95^30 = 0.215 of the speed and Remastered 0.975^60 = 0.219, so the
// original's momentum fades about 2% faster. AirDampingPtde uses the original's value
// (see air_damp_factor).
constexpr uint32_t kDecaySite = 0x2BC24B;

std::atomic<int> g_decay_state{0};

bool patch_decay() {
    auto* site = image_rva(kDecaySite);
    // movss xmm3, dword ptr [rbx + 0xf0] (f3 0f 10 9b f0 00 00 00), preceded
    // by xorps xmm1, xmm1 and followed by movaps xmm2, xmm5.
    static constexpr uint8_t kExpected[] = {0xF3, 0x0F, 0x10, 0x9B, 0xF0, 0x00, 0x00, 0x00};
    if (site[-3] != 0x0F || site[-2] != 0x57 || site[-1] != 0xC9 ||
        std::memcmp(site, kExpected, sizeof(kExpected)) != 0 || site[8] != 0x0F || site[9] != 0x28 ||
        site[10] != 0xD5) {
        LOG_ERROR("Velocity damp load does not match this build");
        return false;
    }
    void* page = alloc_near(site);
    if (!page) {
        LOG_ERROR("Could not allocate the damp constant (Win32=%lu)", GetLastError());
        return false;
    }
    auto* factor = static_cast<float*>(page);
    *factor = air_damp_factor(current_step());

    // Same length both ways: [rbx + disp32] becomes [rip + disp32] by
    // changing only the ModRM byte (mod=00, reg=xmm3, rm=101), then the
    // displacement is retargeted at the cave.
    DWORD old = 0;
    if (!VirtualProtect(site + 3, 1, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not unprotect the velocity damp load (Win32=%lu)", GetLastError());
        return false;
    }
    site[3] = 0x1D;
    DWORD ignored = 0;
    VirtualProtect(site + 3, 1, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), site + 3, 1);
    if (!write_disp32(site + 4, site + 8, factor)) {
        site[3] = 0x9B;
        FlushInstructionCache(GetCurrentProcess(), site + 3, 1);
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not retarget the velocity damp load");
        return false;
    }
    g_decay_cave = factor;
    LOG_INFO("Velocity damp retargeted (per-frame factor %.6f instead of 0.975, follows the frame time, %s)", *factor,
             g_air_damping_ptde.load(std::memory_order_relaxed) != 0 ? "original game's 0.95 per 1/30 s"
                                                                     : "Remastered's 0.975 per 1/60 s");
    return true;
}

// Ground slide: the same controller step (fn 0x2bbe40) keeps a slide velocity in
// [body+0x120] that is fed into the velocity handed to the physics proxy.
//  * While the body touches a slope, 0x2BBF5F adds a tangential gravity term of
//    0.5 (u/s) per FRAME (it is projected off the contact normal, so it is zero
//    on flat floor and non-zero on slopes, lips and curves).
//  * While it is not touching, 0x2BC094 multiplies the slide velocity by 0.65
//    per FRAME.
// Neither uses dt, so at TargetFPS they run TargetFPS/60 times too often: slopes
// and lips build downward speed several times faster (the character "snaps" off
// them), and leftover slide speed dies several times faster once airborne.
// Point both loads at cave floats holding the same amounts per 1/60 s:
// 0.5 * 60/TargetFPS and 0.65 ^ (60/TargetFPS).
// The original game adds 1.0 per 1/30 s (the same gravity per second) but also
// multiplies by 0.65 per 1/30 s, so Remastered stops leftover slide speed twice as
// fast. It also zeroes the slide speed below 0.07 u/s (squared 0.005, loaded at
// 0x2BC0CA) where the original zeroes it below 0.1 (squared 0.01). SlideFrictionPtde
// uses the original's friction rate and stop speed.
constexpr uint32_t kSlideGravSite = 0x2BBF5F;
constexpr uint32_t kSlideFrictionSite = 0x2BC094;
constexpr uint32_t kSlideStopSite = 0x2BC0CA;  // movss xmm0, [rip+disp] (0.005), compared with the squared speed

std::atomic<int> g_slide_state{0};

// `movss xmmN, dword ptr [rip + disp32]` (F3 0F 10 modrm, mod=00 rm=101) whose
// current value is `expected`; retargets the load at a cave float.
bool retarget_movss_const(uint32_t rva, float expected, float replacement, const char* what, float** cave_out) {
    auto* site = image_rva(rva);
    if (site[0] != 0xF3 || site[1] != 0x0F || site[2] != 0x10 || (site[3] & 0xC7) != 0x05) {
        LOG_ERROR("%s load at 0x%08X does not match this build", what, rva);
        return false;
    }
    int32_t disp = 0;
    std::memcpy(&disp, site + 4, sizeof(disp));
    const auto* constant = reinterpret_cast<const float*>(site + 8 + disp);
    if (std::fabs(*constant - expected) > 0.0001f) {
        LOG_ERROR("%s constant at 0x%08X is %.6f, expected %.6f", what, rva, *constant, expected);
        return false;
    }
    void* page = alloc_near(site);
    if (!page) {
        LOG_ERROR("Could not allocate the %s constant (Win32=%lu)", what, GetLastError());
        return false;
    }
    *static_cast<float*>(page) = replacement;
    if (!write_disp32(site + 4, site + 8, page)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not retarget the %s load", what);
        return false;
    }
    if (cave_out) {
        *cave_out = static_cast<float*>(page);
    }
    return true;
}

bool patch_slide() {
    const double scale = 60.0 * static_cast<double>(current_step());
    const float grav = static_cast<float>(0.5 * scale);
    const float friction = slide_friction_factor(current_step());
    float* grav_cave = nullptr;
    float* friction_cave = nullptr;
    if (!retarget_movss_const(kSlideGravSite, 0.5f, grav, "slide gravity", &grav_cave) ||
        !retarget_movss_const(kSlideFrictionSite, 0.65f, friction, "slide friction", &friction_cave)) {
        return false;
    }
    g_grav_cave = grav_cave;
    g_friction_cave = friction_cave;
    const bool ptde = g_slide_ptde.load(std::memory_order_relaxed) != 0;
    LOG_INFO("Ground slide retargeted (gravity %.5f per frame instead of 0.5, friction %.5f instead of 0.65, %s)", grav,
             friction, ptde ? "original game's friction rate" : "Remastered's friction rate");
    if (ptde) {
        if (retarget_movss_const(kSlideStopSite, 0.005f, 0.01f, "slide stop speed", nullptr)) {
            LOG_INFO("Slide stop speed is the original game's 0.1 u/s");
        } else {
            LOG_ERROR("Slide stop speed stays at Remastered's 0.07 u/s");
        }
    }
    return true;
}

struct CaveEmitter {
    uint8_t* buf;
    size_t len = 0;

    void put(const void* p, size_t n) {
        std::memcpy(buf + len, p, n);
        len += n;
    }
    void b(uint8_t v) {
        put(&v, 1);
    }
    void d(uint32_t v) {
        put(&v, 4);
    }
    void q(uint64_t v) {
        put(&v, 8);
    }
    size_t imm32() {
        const size_t at = len;
        d(0);
        return at;
    }
    size_t imm64() {
        const size_t at = len;
        q(0);
        return at;
    }
    void fix32(size_t at, const void* target) {
        const auto rel = static_cast<int32_t>(static_cast<const uint8_t*>(target) - (buf + at + 4));
        std::memcpy(buf + at, &rel, sizeof(rel));
    }
    void fix64(size_t at, uint64_t value) {
        std::memcpy(buf + at, &value, sizeof(value));
    }
};

// Bullets (the same code as Prepare to Die Edition's, see the PTDE fixes for the trace that found it).
//  * A ground-crawling bullet (BulletParam FollowType 4, the undead dragon's acid) "lands" about three times a
//    frame while it slides (fn at 0x425xxx). Each landing turns its velocity along the surface and multiplies the
//    speed by (0.5 + 0.5 * cos(turn)) * 0.97, the 0.97 from the bullet manager (+0xAC, set by its constructor at
//    0x4294FC), down to the bullet's minimum speed. Per frame, so at a high frame rate the acid lost its speed
//    sooner and stopped short (a player standing where it reached at 30 FPS was not hit at 120). The landing also
//    sets the ground factor [bullet+0x50] to 1, and the velocity update (0x426596) multiplies it by 0.4 every
//    frame and takes gravity times (1 - factor). Remastered applies all of it per 1/60 s, the original game per
//    1/30 s: Remastered's acid loses its slide speed twice as fast. The 0.97 load becomes a load of 0.97 per frame
//    of the chosen rate over this frame's time, the 0.4 likewise, and the landing stores 0.4 ^ (1 - n) so the
//    update after a landing still leaves 0.4. At the chosen rate nothing changes.
//  * A bullet emitter that fires repeatedly while its animation event lasts (fn 0x420FD0, BulletParam
//    shootInterval) counts [+0x300] down by the frame time and fires on the frame after it reaches 0, then sets it
//    back to shootInterval, so volleys come every (frames to count down + 1) frames: the dragon's 0.01 s acid stream
//    fires every 0.025 s at 120 FPS, 0.033 s at 60 and 0.0667 s in the original game. After a volley
//    the countdown is now the chosen rate's period less 1.5 frames, so the next volley comes on the frame nearest
//    that period at any frame rate.
constexpr uint32_t kBulletKeepRva = 0x4254C3;     // movss xmm0, [rax + 0xAC]
constexpr uint32_t kBulletLandRva = 0x425550;     // mov dword ptr [rdi + 0x50], 1.0
constexpr uint32_t kBulletDecayRva = 0x426596;    // mulss xmm1, [rip + 0.4]
constexpr uint32_t kBulletEmitterRva = 0x421047;  // comiss xmm6, xmm0 ; movss [rbx + 0x300], xmm0
std::atomic<int> g_bullet_state{0};

// Called from the emitter stub with shootInterval; returns the countdown to store after a volley.
float bullet_countdown(float interval) {
    if (!g_fix_timers.load(std::memory_order_relaxed) || !(interval > 0.0f) || interval > 600.0f) {
        return interval;
    }
    // The game's own count at the chosen rate: subtract one frame (in float, as the game does) until the
    // countdown is not above 0; the volley is the frame after.
    const double rate = bullet_rate();
    const float step = static_cast<float>(1.0 / rate);
    float t = interval;
    int frames = 0;
    while (t > 0.0f && frames < 40000) {
        t -= step;
        ++frames;
    }
    const double period = (frames + 1) / rate;
    const double count = period - 1.5 * static_cast<double>(g_frame_dt.load(std::memory_order_relaxed));
    return static_cast<float>(count > 0.0 ? count : 0.0);
}

bool patch_bullets() {
    const bool slide = g_fix_damping.load(std::memory_order_relaxed) != 0;
    const bool volleys = g_fix_timers.load(std::memory_order_relaxed) != 0;
    if (!slide && !volleys) {
        return true;
    }
    uint8_t* keep = image_rva(kBulletKeepRva);
    uint8_t* land = image_rva(kBulletLandRva);
    uint8_t* decay = image_rva(kBulletDecayRva);
    uint8_t* emitter = image_rva(kBulletEmitterRva);
    static constexpr uint8_t kKeep[] = {0xF3, 0x0F, 0x10, 0x80, 0xAC, 0x00, 0x00, 0x00};
    static constexpr uint8_t kLand[] = {0xC7, 0x47, 0x50, 0x00, 0x00, 0x80, 0x3F};
    static constexpr uint8_t kEmitter[] = {0x0F, 0x2F, 0xF0, 0xF3, 0x0F, 0x11, 0x83, 0x00, 0x03, 0x00, 0x00};
    const bool decay_ok = decay[0] == 0xF3 && decay[1] == 0x0F && decay[2] == 0x59 && decay[3] == 0x0D &&
                          rip_mulss_is(decay, 0.4f, 0x0D);
    if (std::memcmp(keep, kKeep, sizeof(kKeep)) != 0 || std::memcmp(land, kLand, sizeof(kLand)) != 0 || !decay_ok ||
        std::memcmp(emitter, kEmitter, sizeof(kEmitter)) != 0) {
        LOG_ERROR("Bullet landing / emitter code does not match this build. Not patched.");
        return false;
    }
    auto* cells = static_cast<float*>(alloc_near(keep));
    auto* code = static_cast<uint8_t*>(alloc_near(keep));
    if (!cells || !code) {
        LOG_ERROR("Could not allocate the bullet caves (Win32=%lu)", GetLastError());
        return false;
    }
    g_bullet_cells = cells;
    write_bullet_cells(current_step());

    // Stubs, entered by `call`. The landing store: push rax ; mov eax, [rip + land cell] ; mov [rdi + 0x50], eax ;
    // pop rax ; ret (no flags change).
    CaveEmitter e{code};
    const size_t land_stub = e.len;
    e.b(0x50);
    e.b(0x8B);
    e.b(0x05);
    const size_t land_cell = e.imm32();
    e.b(0x89);
    e.b(0x47);
    e.b(0x50);
    e.b(0x58);
    e.b(0xC3);
    e.fix32(land_cell, &cells[kBulletLand]);
    // The emitter: the countdown from bullet_countdown(shootInterval), then the replaced comiss for the jb after.
    // Inside the stub rsp is 8 off 16, so 0x38 restores the alignment for the call (0x20 shadow + a save slot).
    const size_t emit_stub = e.len;
    const uint8_t kEmitStub1[] = {0x48, 0x83, 0xEC, 0x38,               // sub rsp, 38h
                                  0xF3, 0x0F, 0x11, 0x44, 0x24, 0x20,   // movss [rsp+20h], xmm0
                                  0x48, 0xB8};                          // mov rax, imm64
    e.put(kEmitStub1, sizeof(kEmitStub1));
    const size_t fn = e.imm64();
    const uint8_t kEmitStub2[] = {0xFF, 0xD0,                                      // call rax
                                  0xF3, 0x0F, 0x11, 0x83, 0x00, 0x03, 0x00, 0x00,  // movss [rbx+300h], xmm0
                                  0xF3, 0x0F, 0x10, 0x44, 0x24, 0x20,              // movss xmm0, [rsp+20h]
                                  0x48, 0x83, 0xC4, 0x38,                          // add rsp, 38h
                                  0x0F, 0x2F, 0xF0,                                // comiss xmm6, xmm0
                                  0xC3};                                           // ret
    e.put(kEmitStub2, sizeof(kEmitStub2));
    e.fix64(fn, reinterpret_cast<uint64_t>(&bullet_countdown));
    DWORD old = 0;
    if (!VirtualProtect(code, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("Could not make the bullet stubs executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), code, e.len);

    const auto call_to = [](uint8_t* site, size_t size, const void* target) {
        const intptr_t rel = reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(site + 5);
        if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) return false;
        DWORD prot = 0;
        if (!VirtualProtect(site, size, PAGE_EXECUTE_READWRITE, &prot)) return false;
        site[0] = 0xE8;
        const int32_t value = static_cast<int32_t>(rel);
        std::memcpy(site + 1, &value, 4);
        for (size_t i = 5; i < size; ++i) site[i] = 0x90;
        FlushInstructionCache(GetCurrentProcess(), site, size);
        VirtualProtect(site, size, prot, &prot);
        return true;
    };

    bool ok = true;
    if (slide) {
        // [rax + disp32] -> [rip + disp32]: only the ModRM byte (mod 00, reg xmm0, rm 101), then the displacement.
        DWORD prot = 0;
        if (VirtualProtect(keep + 3, 1, PAGE_EXECUTE_READWRITE, &prot)) {
            keep[3] = 0x05;
            VirtualProtect(keep + 3, 1, prot, &prot);
            FlushInstructionCache(GetCurrentProcess(), keep + 3, 1);
            ok = write_disp32(keep + 4, keep + 8, &cells[kBulletKeep]) && ok;
        } else {
            ok = false;
        }
        ok = write_disp32(decay + 4, decay + 8, &cells[kBulletDecay]) && ok;
        ok = call_to(land, sizeof(kLand), code + land_stub) && ok;
    }
    if (volleys) {
        ok = call_to(emitter, sizeof(kEmitter), code + emit_stub) && ok;
    }
    LOG_INFO("Bullets: %s%s%s at %s (landing keep %.4f, ground decay %.4f a frame now)", slide ? "acid slide" : "",
             slide && volleys ? " and " : "", volleys ? "volley schedule" : "",
             g_bullet_ptde_speed.load(std::memory_order_relaxed) != 0 ? "the original game's rate (per 1/30 s)"
                                                                      : "Remastered's rate (per 1/60 s)",
             cells[kBulletKeep], cells[kBulletDecay]);
    return ok;
}

// Ground snap ("step down"). Every frame the physics body is lifted by the step
// height [phys+0xE4] (0.31), moved, then snapped back down onto ground within
// reach (fn 0x2BCB00, applied by setPosition at 0x2BC7E9). Reach below the lifted
// position is [phys+0xE4] + [phys+0x228]; [phys+0x228] (0.4) is the most the body
// can be pulled down in ONE FRAME.
//
// That 0.4 plays two roles that only coincide at 60 FPS:
//  * a geometric step-down height (walking off a 0.2 tread must be caught in one
//    frame at any frame rate), and
//  * a rate limit: a surface that drops away faster than 0.4 per frame (24 u/s)
//    lets the character leave the ground. At TargetFPS the same surface drops
//    1/N as much per frame, so the character stays glued to a curved lip and
//    rides it down at up to 0.4/dt - the drop boost at every walk-off.
//
// Scaling the field by 60/TargetFPS fixed the boost but broke role one: steps
// were no longer caught in a frame and the player fell for a few frames. Retail's
// actual rule is "the snap may pull the body down at most 0.4 over one 1/60 s
// frame". Emulate exactly that: keep a short history of each frame's pull and give
// the next frame a reach of (0.4 * tolerance - pull over the last k-1 frames),
// capped at the retail 0.4, where k = frames per 1/60 s (4 at 240 FPS, 1 at 60/61).
// A fresh step-down has no recent pull, so it gets the full retail reach; a lip
// that has already used up its budget over the last 1/60 s is released, at
// retail's rate.
//
// The pull is the part of the snap below the body's moved position: the snap minus
// the lift (the lift only puts back what was added before the move). The body's own
// movement down a slope is not a pull. Up to 1.7.0 the whole descent of the frame
// was counted, so on a slide, which carries the body down the slope with its own
// speed, the slide used up the reach. The reach fell to its floor, the small gap a
// sideways or downhill step opens on the slope was then out of reach, and the
// character was let go: airborne, its speed clamped to 6 u/s horizontally and the
// slide speed braked (no slide sound either), so a steered slide crawled down.
// The sliding window is slightly stricter than retail's frame-grid-aligned one, so
// a small tolerance keeps borderline slopes attached the way they are at 61 FPS.
//
// The field is written once by a setter that does not run every frame, so it is
// managed from the snap-apply cave, which runs every frame with real dt: the
// original ("base") value is remembered per physics object and the scaled or full
// value is written back for the next frame's ground check.
//
// The original game has the same 0.4 per frame at 30 FPS, so it lets go of a surface
// that drops away faster than 0.4 per 1/30 s (12 u/s) where Remastered holds on up to
// 24 u/s. StepDownPtde uses the original's window (frames per 1/30 s).
//
// Step height: Remastered's character constructor (0x2276FBD, an immediate) puts 0.31
// in [phys+0xE4]; the original game's puts 0.30 in its twin. With StepHeightPtde the
// cave replaces a 0.31 it finds with 0.30, after the frame's lift and snap, so every
// later frame lifts and snaps by 0.30. Writing the field leaves the constructor's code
// untouched.
//
// In fn 0x2BC650 the position the body is moved from stays at [rsp+0x30] until the
// snap is applied: [body+0x10] plus the lift, or [body+0x10] itself when the lift
// was skipped (0x2BC870, the only call that gets it in between, only reads it). The
// cave passes its height along so the ladder-exit cap knows exactly whether the lift
// happened.
constexpr uint32_t kSnapApplySite = 0x2BC7E9;
constexpr uint32_t kReachOffset = 0x228;
constexpr uint32_t kStepHeightOffset = 0xE4;
constexpr float kStepHeight = 0.31f;      // Remastered
constexpr float kStepHeightPtde = 0.30f;  // the original game

std::atomic<int> g_step_down_state{0};
std::atomic<long> g_wall_rise{0};  // frames whose rise up a wall was put back (ground_snap_step)

// The step height bodies get from the constructor with the current settings.
float default_step_height() {
    return g_step_height_ptde.load(std::memory_order_relaxed) != 0 ? kStepHeightPtde : kStepHeight;
}

// Frames of the retail step-down rule: per 1/60 s frame (Remastered) or per 1/30 s frame (StepDownPtde).
float step_down_rate() {
    return g_step_down_ptde.load(std::memory_order_relaxed) != 0 ? 30.0f : 60.0f;
}

// Recent frames kept per body: one retail frame is 34 frames at 1000 FPS with StepDownPtde, and the
// history leaves room for frames shorter than the MaxFPS one. Up to 1.7.0 it held 8 frames, so above
// about 255 FPS with StepDownPtde (510 without) the window covered less than a retail frame and the
// snap could pull the body down faster than the retail rate.
constexpr unsigned kDropFrames = 64;

// A body's record, all but the slot's owner (GroundState::phys), so that a slot taken over can start from a fresh
// record as PTDE's does (s = GroundState()): the atomic owner makes GroundState itself unassignable.
struct GroundFields {
    float base = 0.0f;
    float written = -1.0f;
    float drop[kDropFrames] = {};     // the snap's pull per recent frame (>= 0), newest at (head - 1)
    float drop_dt[kDropFrames] = {};  // that frame's time
    unsigned head = 0;
    ULONGLONG last_ms = 0;
    // The retail clock (step-down mode 1; see ground_frame_begin).
    float clock = 0.0f;         // time since the body's last retail frame boundary
    float since_tick = 0.0f;    // the snap's pull since then
    bool tick = false;          // the frame being moved closes a retail frame
    bool doomed = false;        // the retail frame under way ends in the air: hold level until its boundary
    bool holding = false;       // the frame being moved is held level
    bool radius_on = false;     // the frame being moved casts its sphere from radius_reach
    float hold_reach = 0.0f;    // the reach (and sphere) of the held frames
    float radius_reach = 0.0f;
    float start[3] = {};        // the body's position before the frame's move
    bool found = false;         // the last ground test ahead found ground: at found_at (x, z), height found_y
    bool landing = false;       // the frame being moved lands at found_y
    float found_at[2] = {};
    float found_y = 0.0f;
    float found_normal[4] = {};  // ... with this ground normal ([body+0x190]) and steep-slope flag ([body+0x33])
    uint8_t found_steep = 0;
    bool clocked = false;       // the velocity wrapper already advanced the clock for the frame being moved
    bool opened = true;         // the frame before closed a retail frame: this one opens the next
    // The landing carry, the jump's retail frame and the held velocity's two chains (see velocity_call).
    bool air = false;           // the frame being moved started with a carried velocity (in the air, in a jump)
    float air_v[2] = {};        // ... this fast over the ground (x, z)
    bool carry = false;         // landed before the retail frame's end: the frames up to the boundary keep carry_v
    float carry_v[2] = {};
    bool held = false;          // [body+0x1F3] at the frame before (its rise starts a retail frame)
    bool vel_seen = false;      // the velocity wrapper ran for the frame being moved, and found its velocity
    bool vel_carried = false;   // ... a carried one (the flags are the game's at that point, not after it)
    bool frame_open = false;    // the frame being moved opens a retail frame
    float frame_v[4] = {};      // the velocity that frame was given (the retail frame's)
    float end_v[2][4] = {};     // the velocity at the end of the last retail frame [0] and of the one before [1]
    unsigned ends = 0;          // retail frames ended since the slot was taken
    bool air_open = false;      // the body was in the air ([+0x1F0]) when its retail frame opened
};
struct GroundState : GroundFields {
    std::atomic<const void*> phys{nullptr};
};
constexpr size_t kGroundSlots = 512;
GroundState g_ground[kGroundSlots];
// 1 the retail clock (the default), 2 the rule of 1.8.0 to 3.1.0 (whole frames, tolerance 1.2), 3 the exact sliding
// window alone (2 and 3 for comparisons, through the diagnostics build's `stepdown N`).
std::atomic<int> g_step_down_mode{1};
std::atomic<int> g_step_wrapped{0};  // the controller's wrapper calls ground_frame_begin / ground_frame_end
std::atomic<long> g_clock_lookaheads{0}, g_clock_dooms{0}, g_clock_held{0};
// The landing carry and its companions: on with the retail clock; off for comparisons (`landcarry 0`).
std::atomic<int> g_land_carry{1};
std::atomic<long> g_carry_landings{0}, g_carry_frames{0}, g_carry_jumps{0}, g_carry_air_deferred{0};

GroundState* ground_slot(const void* phys, ULONGLONG now) {
    const size_t start = ((reinterpret_cast<uintptr_t>(phys) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 64; ++n) {
        GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        const void* cur = s.phys.load(std::memory_order_acquire);
        if (cur == phys) {
            return &s;
        }
        // Claim a free slot, or one whose object has not updated for a minute.
        if (!cur || now - s.last_ms > 60000) {
            const void* expected = cur;
            if (s.phys.compare_exchange_strong(expected, phys)) {
                // A fresh record: up to 3.1.1-step2 only the ledge clock was reset here, and a slot taken over from
                // a body idle for a minute kept that body's landing carry, held flag and velocity chains.
                static_cast<GroundFields&>(s) = GroundFields();
                s.last_ms = now;
                return &s;
            }
        }
    }
    return nullptr;
}

GroundState* ground_find(const void* phys) {
    const size_t start = ((reinterpret_cast<uintptr_t>(phys) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 64; ++n) {
        GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        const void* cur = s.phys.load(std::memory_order_acquire);
        if (cur == phys) {
            return &s;
        }
        if (!cur) {
            break;
        }
    }
    return nullptr;
}

// The reach for a frame DT long that follows the recorded ones: the retail reach minus the snap's pull over the
// retail frame that ends with that frame, less the frame itself. The window is exact: the oldest frame that falls
// partly inside it counts by the part inside, so the limit is the retail one (0.4 per 1/30 s with StepDownPtde:
// 12 m/s) at any frame rate. 1.8.0 to 3.1.0 counted whole frames, to the nearest, with a tolerance of 1.2 (mode 2):
// 14.4 m/s at 60, 120 and 240 FPS, 16 at 100, 17.3 at 72.
float reach_allowed(const GroundState* state, float dt) {
    float recent = 0.0f;
    float tolerance = 1.0f;
    const float frame = 1.0f / step_down_rate();
    if (g_step_down_mode.load(std::memory_order_relaxed) == 2) {
        tolerance = 1.2f;
        if (dt > 0.0f) {
            const float span = frame - 0.5f * dt;
            float covered = 0.0f;
            for (unsigned i = 0; i < kDropFrames; ++i) {
                const unsigned at = (state->head - 1 - i) % kDropFrames;
                covered += state->drop_dt[at];
                if (covered > span) {
                    break;
                }
                recent += state->drop[at];
            }
        }
    } else if (dt > 0.0f) {
        const float window = frame - dt;
        float covered = 0.0f;
        for (unsigned i = 0; i < kDropFrames && covered < window; ++i) {
            const unsigned at = (state->head - 1 - i) % kDropFrames;
            const float d = state->drop_dt[at];
            if (!(d > 0.0f)) {
                continue;  // a frame a redone window replaced, or none yet
            }
            recent += covered + d <= window ? state->drop[at] : state->drop[at] * ((window - covered) / d);
            covered += d;
        }
    }
    float allowed = state->base * tolerance - recent;
    if (allowed > state->base) {
        allowed = state->base;
    }
    const float floor_reach = state->base * 0.05f;
    if (allowed < floor_reach) {
        allowed = floor_reach;
    }
    return allowed;
}

// Ladder exit: the same snap is applied unbalanced (lift skipped) at the bottom of
// a ladder slide, pulling the body down 0.31 per FRAME through the collision
// floor until it reaches a lower one (2+ units at 240 FPS). Where 0x1F4 is set and
// the lift was skipped this frame, cap the snap at one retail frame's worth (the
// step height) per episode, spread over frames by 60*dt (30*dt with StepDownPtde,
// one original 1/30 s frame).
//
// Whether the lift happened is read from the lifted position itself (see
// patch_ground_snap), not from the height change over the frame: that change also
// holds the frame's move, and a ladder slide (5 units/s) moves 0.17 a frame at 30
// FPS, enough to look like a skipped lift. The snap was then cut on every frame of
// the slide while the lift still happened, and the character rose instead of
// sliding down. PTDE records the lift exactly in the same way.
//
// Only a put-back is capped, never a snap onto ground. The ground test (0x2BCB00) writes minus the step height to
// +0xC4 only when it finds no ground; when it finds some it writes the way down to it, and whether it did is stored at
// +0x32 by the move function (0x2BC650) before it applies the snap. A flagged frame that found ground keeps the game's
// snap and ends the episode, as a lifted frame does. The game skips the lift on its own wherever its stair probe
// (0x2BD420) answers no height, as on steep ground; PTDE's twin of this rule had no flag test and cut those snaps on
// every steep slope (Ash Lake's hollow branch to the Great Magic Barrier stopped the climb, user report 2026-11-28).
// Here the flag kept this rule off that branch (measured 2026-11-28: +0x1F4 clear on every frame of ten climbs at
// 60/120/240 FPS, nearly all of them unlifted with ground found), and both games now cap put-backs only. The
// harness's `snapcap 1` puts the flag-only rule back (comparisons).
std::atomic<int> g_snap_cap_found{0};

struct SnapEpisode {
    const void* phys = nullptr;
    float applied = 0.0f;
    ULONGLONG last_ms = 0;
};
SnapEpisode g_snap_episodes[8];

// Last snap decision per body, for the trace (see ground_snap_debug).
struct SnapDebug {
    const void* phys = nullptr;
    float factor = 1.0f;
    int lifted = 0;
};
SnapDebug g_snap_debug[64];

float ladder_snap_factor(const void* phys, float dt, bool lifted) {
    const ULONGLONG now = GetTickCount64();
    SnapEpisode* slot = nullptr;
    SnapEpisode* stale = &g_snap_episodes[0];
    for (auto& s : g_snap_episodes) {
        if (s.phys == phys) {
            slot = &s;
            break;
        }
        if (s.last_ms < stale->last_ms) {
            stale = &s;
        }
    }
    if (!slot) {
        slot = stale;
        slot->phys = phys;
        slot->applied = 0.0f;
    }
    if (lifted) {  // balanced frame: the next unbalanced run is a new episode
        slot->applied = 0.0f;
        slot->last_ms = now;
        return 1.0f;
    }
    if (now - slot->last_ms > 250) {
        slot->applied = 0.0f;
    }
    slot->last_ms = now;
    const float step = default_step_height();
    const float cap = step;
    float factor = dt * step_down_rate();
    if (factor > 1.0f) {
        factor = 1.0f;
    }
    const float remaining = cap - slot->applied;
    if (remaining <= 0.0f) {
        return 0.0f;
    }
    if (step * factor > remaining) {
        factor = remaining / step;
    }
    slot->applied += step * factor;
    return factor;
}

// FixStepUp's redone window (step_up_call): the body's last frames are moved again as one retail frame from where the
// window started, with the step info's time set to the whole window. That snap ends one frame of the window's length
// that replaces the body's `replaced` last frames: they stop counting for the reach, and the wall-rise rule still
// judges by the real frame time (`frame_dt`).
// Kept per body, not per thread (release builds have no TLS): a body is moved by one thread at a time, so its slot is
// claimed for the one call and freed after it.
constexpr size_t kStepRedoSlots = 64;
std::atomic<const void*> g_step_redo_phys[kStepRedoSlots];
float g_step_redo_frame_dt[kStepRedoSlots];
unsigned g_step_redo_replaced[kStepRedoSlots];

size_t step_redo_slot(const void* phys) {
    return ((reinterpret_cast<uintptr_t>(phys) >> 4) * 2654435761u) & (kStepRedoSlots - 1);
}

// Called by the snap-apply cave once per physics update, right before the snap is
// added to the proxy position. `snap` is the vertical offset about to be applied;
// `lifted_y` is the height the body was moved from (the lifted position, or the
// frame-start position when the lift was skipped).
void ground_snap_step(const void* phys, float dt, float proxy_y, float start_y, float* snap, float lifted_y) {
    auto* bytes = static_cast<const uint8_t*>(phys);
    const ULONGLONG now = GetTickCount64();

    // StepHeightPtde: this frame was lifted and is snapped with the height it started with; the next one
    // uses the original game's. Only the constructor's own value is replaced.
    if (g_step_height_ptde.load(std::memory_order_relaxed) != 0) {
        auto* height = reinterpret_cast<float*>(const_cast<uint8_t*>(bytes) + kStepHeightOffset);
        if (*height == kStepHeight) {
            *height = kStepHeightPtde;
        }
    }
    if (g_fix_step_down.load(std::memory_order_relaxed) == 0) {
        return;  // the cave is installed for the step height only
    }

    // An exact copy of the start height when the lift was skipped; 0.31 (or 0.8) above it otherwise.
    const bool lifted = lifted_y - start_y > 0.01f;
    float factor = 1.0f;
    if (bytes[0x1F4] != 0) {
        const bool found = bytes[0x32] != 0;  // this frame's ground test found ground (stored before the snap)
        const bool put_back = !found || g_snap_cap_found.load(std::memory_order_relaxed) != 0;
        factor = ladder_snap_factor(phys, dt, lifted || !put_back);
        *snap *= factor;
    }
    SnapDebug& debug = g_snap_debug[(reinterpret_cast<uintptr_t>(phys) >> 4) & 63];
    debug.phys = phys;
    debug.factor = factor;
    debug.lifted = lifted ? 1 : 0;

    GroundState* state = ground_slot(phys, now);
    if (!state) {
        return;
    }
    // Pull this frame: how far below the moved, unlifted position the snap puts the body.
    // The lift is exact (lifted_y is the position the body was moved from).
    const float lift = lifted ? lifted_y - start_y : 0.0f;
    // A snap at or above the lifted height: the ground probe started inside a wall beside the body and reported
    // "ground" at its start, so the frame's lift was not put back and the body rose a step. Above the retail rate
    // (60 FPS, 30 with StepDownPtde) such a frame puts the lift back, as if no ground was found: the Lower Undead
    // Burg's door-ambush thief was carried up 0.31 m a frame by its door's wall, 1 m at 30 FPS but 12-16 m at 120
    // (the PTDE twin in src/ptde/snap.cpp has the measurements). Real ground below leaves the snap between -lift and 0.
    const size_t redo_slot = step_redo_slot(phys);
    const bool redo = g_step_redo_phys[redo_slot].load(std::memory_order_acquire) == phys;
    const float frame_dt = redo ? g_step_redo_frame_dt[redo_slot] : dt;
    if (lifted && lift > 0.0f && *snap > 0.0005f && frame_dt > 0.0f && frame_dt * step_down_rate() < 0.999f) {
        *snap = -lift;
        g_wall_rise.fetch_add(1, std::memory_order_relaxed);
    }
    // A held frame (the retail clock): the retail body stays at its height until its frame ends.
    if (state->holding && lifted && lift > 0.0f) {
        *snap = -lift;
        g_clock_held.fetch_add(1, std::memory_order_relaxed);
    }
    // A boundary frame that lands on the ground the test ahead found.
    if (state->landing && lifted && lift > 0.0f) {
        const float want = state->found_y - proxy_y;
        if (want <= -lift && want > -lift - 1.0f) {
            *snap = want;
            g_clock_held.fetch_add(1, std::memory_order_relaxed);
        }
    }
    const float pull = -*snap - lift;
    if (redo) {
        for (unsigned i = 0; i < g_step_redo_replaced[redo_slot] && i < kDropFrames; ++i) {
            const unsigned at = (state->head - 1 - i) % kDropFrames;
            state->drop[at] = 0.0f;
            state->drop_dt[at] = 0.0f;
        }
    }
    state->last_ms = now;
    state->drop[state->head % kDropFrames] = pull > 0.0f ? pull : 0.0f;
    state->drop_dt[state->head % kDropFrames] = dt;
    state->head++;

    if (pull > 0.0f) {
        state->since_tick += pull;
    }
    // The reach for a next frame as long as this one. With the controller's wrapper in place it is written again
    // before that frame's move, from the frame's own time step (ground_frame_begin).
    if (g_step_wrapped.load(std::memory_order_relaxed) != 0 && g_step_down_mode.load(std::memory_order_relaxed) == 1) {
        return;
    }
    auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(bytes) + kReachOffset);
    const float current = *reach;
    if (current != state->written) {
        state->base = current;  // the game (re)wrote it: that is the retail value
    }
    if (!(state->base > 0.0f) || state->base > 4.0f) {
        return;
    }
    state->written = reach_allowed(state, dt);
    *reach = state->written;
}

// The retail clock (the PTDE twin, src/ptde/snap.cpp, has the measurements). A rate limit alone still lets a body
// follow the ground on every frame, and that is not what the retail frame rate does at an edge: the cast sphere
// (radius 0.32) rounds every edge into a lip it can ride down, and the retail game samples that lip once per frame,
// so the body is dragged down only as far as its last sample on the lip and is in the air at the next, one whole
// frame's move further out, at the height of that last sample. A body that checks every frame rides the lip to its
// end first (off the Firelink nest in PTDE: dragged down 0.17 m at a walk, 0.075 m at a run at 30 FPS, 0.31 and
// 0.17 m at 120). So each body keeps the retail frame boundaries (1/30 s with StepDownPtde, 1/60 s without), and at
// each boundary the game's own ground test (fn 0x2BCB00, on a copy of the body) is asked where the next boundary's
// move will put it, one retail frame ahead along this frame's movement:
//   * ground within reach there: the frames up to that boundary follow the ground with the retail reach, counted
//     from the height at the last boundary;
//   * none: the retail body would stay at this height for the whole frame and be in the air at its end. The frames
//     up to the boundary are held level (the snap only puts the lift back) and stay on the ground: their cast
//     sphere and reach are made large enough to keep touching the ground left behind. The boundary's frame then
//     runs the game's own test from that height.
// The boundary's frame itself ends a little off the point the test was asked about and casts from where the frames
// in between left it, lower than the retail body would be. Where that makes it miss the last of a lip the test
// found, it lands on the test's ground: its cast is the held frames' large one and the snap puts it at the height
// found.
// The sphere's radius does not follow a reduced reach (a stub at the radius's load, 0x2BCB74).
constexpr uint32_t kGroundSnapFn = 0x2BCB00;     // (body, float dt, const float* moved lifted position) -> on ground
constexpr uint32_t kRadiusSite = 0x2BCB74;       // movss xmm9,[rcx+0x228] (the cast sphere's radius = it * 0.8)
using GroundSnapFn = bool (*)(uint8_t* body, float dt, const float* pos);

float reference_frame() {
    return 1.0f / step_down_rate();
}

// Called by the radius stub with the body the game's ground test is running for.
constexpr uint32_t kCopyMark = 0x53554452;  // a ground_ahead copy: its cast sphere's reach follows the mark
constexpr size_t kCopyMarkAt = 0x3F0;

float ground_radius_reach(const uint8_t* body) {
    // A copy ground_ahead made lives on this thread's stack, a little above this frame.
    const uintptr_t here = reinterpret_cast<uintptr_t>(&body);
    const uintptr_t at = reinterpret_cast<uintptr_t>(body);
    if (at > here && at - here < 0x10000) {
        uint32_t mark = 0;
        std::memcpy(&mark, body + kCopyMarkAt, sizeof(mark));
        if (mark == kCopyMark) {
            float reach = 0.4f;
            std::memcpy(&reach, body + kCopyMarkAt + 4, sizeof(reach));
            return reach;
        }
    }
    const GroundState* st = ground_find(body);
    if (st && st->radius_on) {
        return st->radius_reach;
    }
    float own = 0.4f;
    std::memcpy(&own, body + kReachOffset, sizeof(own));
    return own;
}

bool ground_copy(uint8_t* copy, const uint8_t* body, size_t size) {
    __try {
        std::memcpy(copy, body, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The game's own ground test for BODY at the lifted position P, on a copy of the body: true when it would stand
// on ground there (within the retail reach BASE). A copy that cannot be made counts as ground.
// REACH is the reach the test allows, RADIUS_REACH the reach its cast sphere is made from (the retail one).
bool ground_ahead(const uint8_t* body, float dt, const float* p, float reach, float radius_reach,
                  float* ground_y = nullptr, float* normal = nullptr, uint8_t* steep = nullptr) {
    alignas(16) uint8_t copy[0x400];
    alignas(16) float at[4] = {p[0], p[1], p[2], 1.0f};
    std::memset(copy, 0, sizeof(copy));
    if (!ground_copy(copy, body, 0x2A0)) {
        return true;
    }
    std::memcpy(copy + kReachOffset, &reach, sizeof(reach));
    std::memcpy(copy + kCopyMarkAt, &kCopyMark, sizeof(kCopyMark));
    std::memcpy(copy + kCopyMarkAt + 4, &radius_reach, sizeof(radius_reach));
    copy[0x1F1] = 0;
    reinterpret_cast<GroundSnapFn>(image_rva(kGroundSnapFn))(copy, dt, at);
    if (copy[0x1F1] == 1 && ground_y) {
        float snap = 0.0f;
        std::memcpy(&snap, copy + 0xC4, sizeof(snap));
        *ground_y = p[1] + snap;
    }
    if (copy[0x1F1] == 1 && normal) {
        std::memcpy(normal, copy + 0x190, sizeof(float) * 4);
    }
    if (copy[0x1F1] == 1 && steep) {
        *steep = copy[0x33];
    }
    return copy[0x1F1] == 1;
}

// Advances a body's retail clock by one frame DT long: `tick` says whether that frame closes a retail frame.
void clock_advance(GroundState* st, float dt) {
    const float frame = reference_frame();
    if (!(dt < frame * 0.999f)) {
        st->clock = 0.0f;
        st->tick = true;
        return;
    }
    st->clock += dt;
    st->tick = st->clock >= frame - 0.5f * dt;
    if (st->tick) {
        st->clock -= frame;
        if (st->clock > dt || st->clock < -dt) {
            st->clock = 0.0f;
        }
    }
}

// The fall that follows a ledge is a retail one too (the PTDE twin has the measurements). The velocity function
// (fn 0x2BBE40, (body, out, movement, step info), called once per body at 0x2BB297 before its move) works in whole
// frames: on the ground the body's downward speed is one frame of gravity, and that is the speed a fall starts
// with; in the air it adds a frame of gravity and damps the horizontal speed, then moves the whole frame with the
// result. With the clock a body's velocity is worked out as at the retail rate: gravity, air damping, slope
// gravity and slide friction act once per retail frame, in the frame that opens it, with that frame's amounts, and
// the frames up to the boundary keep that velocity; on the ground the downward speed is the retail frame's on
// every frame. The slope gravity, friction and damping are caves every body reads, so the call is serialized.
//
// Jumps and landings are retail frames too (3.2.0; measured in PTDE, whose snap.cpp has the numbers):
//   * The landing carry. The game decides that a body has landed after the frame's move: a falling or jumping
//     body moves the whole frame at the speed it carries, sliding along the ground once it touches, and then
//     stands. A body that lands before its retail frame's end keeps the speed over the ground it landed with for
//     the frames up to the boundary.
//   * A jump starts a retail frame: the frame before the one its flag ([+0x1F3]) comes on in is the frame's
//     first (the animation starts there, one frame ahead of its events).
//   * A jump's held velocity is two frames old: out of the air the function takes [+0xD0] and adds gravity, and
//     [+0xD0] is set afterwards to the velocity the body has now (the frame before's). Two chains take turns.
//     They are kept per retail frame: a retail frame's frames all move with the velocity its first frame was
//     given, and that frame is given the velocity from the end of the retail frame before the last.
//   * In the air from a retail frame's start: the character's update makes [+0x1F0] from what the last move
//     found, one frame after it, so the retail frame that loses the ground still moves whole as it began.
constexpr uint32_t kVelocityCall = 0x2BB297;
constexpr uint32_t kVelocityFn = 0x2BBE40;
using VelocityFn = void (*)(uint8_t* body, float* out, void* movement, uint8_t* info);
VelocityFn g_velocity_fn = nullptr;
std::atomic_flag g_velocity_lock = ATOMIC_FLAG_INIT;
std::atomic<int> g_velocity_state{0};

// The local player's physics body ([[[WorldChrMan] + 0x68] + 0x68] + 0x28), or nullptr.
const uint8_t* local_player_body() {
    const uintptr_t world = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(image_rva(0x1C77E50)));
    if (!world) return nullptr;
    const uintptr_t chr = safe_value<uintptr_t>(world + 0x68);
    if (!chr) return nullptr;
    const uintptr_t ctrl = safe_value<uintptr_t>(chr + 0x68);
    if (!ctrl) return nullptr;
    return reinterpret_cast<const uint8_t*>(safe_value<uintptr_t>(ctrl + 0x28));
}

// The velocity rules (the retail frame's gravity, the air and the jump on the retail clock, the held velocity's
// chains, the landing carry) are for the local player's body; every other body works its velocity out as the game
// does, each frame for itself, and keeps the ledge rules. The chains replace the velocity the game keeps at [+0xD0],
// which it takes as the body's velocity while [+0x1F3] is set: for a jump, and also for a character another game
// moves. In Prepare to Die Edition's co-op that froze every enemy in place (the chains held a standing copy's zero
// and fed it back each frame; 2026-11-28); Remastered's own online play has such characters too. 2 (`npcvel`): every
// body as before (comparisons).
std::atomic<int> g_other_bodies{0};

void velocity_call(uint8_t* body, float* out, void* movement, uint8_t* info) {
    float dt = 0.0f;
    if (info) {
        std::memcpy(&dt, info + 8, sizeof(dt));
    }
    const float frame = reference_frame();
    GroundState* st = nullptr;
    if (body && info && g_fix_step_down.load(std::memory_order_relaxed) != 0 &&
        g_step_down_mode.load(std::memory_order_relaxed) == 1 &&
        g_step_wrapped.load(std::memory_order_relaxed) != 0 && dt > 0.0f && dt < frame * 0.999f) {
        st = ground_slot(body, GetTickCount64());
    }
    if (st && g_other_bodies.load(std::memory_order_relaxed) != 2 && body != local_player_body()) {
        st->vel_seen = false;
        st->carry = false;
        st->air = false;
        st = nullptr;
    }
    if (!st) {
        g_velocity_fn(body, out, movement, info);
        return;
    }
    const bool carry_on = g_land_carry.load(std::memory_order_relaxed) != 0;
    if (carry_on && !st->opened && body[0x1F0] == 1 && !st->air_open) {
        body[0x1F0] = 0;  // not in the air before its retail frame's end
        g_carry_air_deferred.fetch_add(1, std::memory_order_relaxed);
    }
    if (st->opened) {
        st->air_open = body[0x1F0] == 1;
    }
    // A velocity the function carries over from the last frame (in the air [+0x1F0], in a jump or a held fall
    // [+0x1F3], [+0x6D] without ground under it) adds a retail frame of gravity once per retail frame. One it
    // builds anew every frame (on the ground) gets that frame of gravity every time, as at the retail rate.
    const bool carried = body[0x1F0] == 1 || body[0x1F3] != 0 || (body[0x6D] != 0 && body[0x32] == 0);
    st->vel_seen = true;
    st->vel_carried = carried;
    const bool held = body[0x1F3] != 0;
    if (carry_on && held && !st->held && body[0x1F1] == 1 && !st->doomed && !st->carry) {
        // A jump starts a retail frame, and the frame before this one was its first. (Only from the ground and
        // out of a held frame: a body an edge is letting go of keeps the clock its release goes by.)
        st->clock = dt;
        st->opened = false;
        st->since_tick = 0.0f;
        st->found = false;
        g_carry_jumps.fetch_add(1, std::memory_order_relaxed);
    }
    st->held = held;
    const bool opens = st->opened;
    clock_advance(st, dt);
    st->clocked = true;
    st->opened = st->tick;
    st->frame_open = opens;
    if (carry_on && carried && body[0x1F0] != 1 && body[0x1F4] == 0 && body[0x1F2] == 0 && st->ends >= 2) {
        // A held velocity out of the air: the retail frame's own on its later frames, the one from the end of
        // the retail frame before the last on its first.
        std::memcpy(body + 0xD0, opens ? st->end_v[1] : st->frame_v, sizeof(st->frame_v));
    }
    const float gravity_time = carried ? (opens ? frame : 0.0f) : frame;
    float scale = 1.0f;
    std::memcpy(&scale, body + 0x1E4, sizeof(scale));
    const float scaled = scale * (gravity_time / dt);
    while (g_velocity_lock.test_and_set(std::memory_order_acquire)) {
        _mm_pause();
    }
    const float frame_dt = g_frame_dt.load(std::memory_order_relaxed);
    if (g_decay_cave) {
        *g_decay_cave = opens ? air_damp_factor(frame) : 1.0f;
    }
    if (g_grav_cave) {
        *g_grav_cave = opens ? static_cast<float>(0.5 * 60.0 * frame) : 0.0f;
    }
    if (g_friction_cave) {
        *g_friction_cave = opens ? slide_friction_factor(frame) : 1.0f;
    }
    std::memcpy(body + 0x1E4, &scaled, sizeof(scaled));
    g_velocity_fn(body, out, movement, info);
    std::memcpy(body + 0x1E4, &scale, sizeof(scale));
    if (g_decay_cave) {
        *g_decay_cave = air_damp_factor(frame_dt);
    }
    if (g_grav_cave) {
        *g_grav_cave = static_cast<float>(0.5 * 60.0 * frame_dt);
    }
    if (g_friction_cave) {
        *g_friction_cave = slide_friction_factor(frame_dt);
    }
    g_velocity_lock.clear(std::memory_order_release);
}

bool patch_velocity_call() {
    auto* site = image_rva(kVelocityCall);
    int32_t disp = 0;
    std::memcpy(&disp, site + 1, sizeof(disp));
    if (site[0] != 0xE8 || site + 5 + disp != image_rva(kVelocityFn)) {
        LOG_ERROR("FixStepDown: the call at %p does not go to the velocity function: falls keep the frame's own "
                  "time step", site);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        return false;
    }
    g_velocity_fn = reinterpret_cast<VelocityFn>(image_rva(kVelocityFn));
    page[0] = 0x48;  // mov rax, velocity_call ; jmp rax (the arguments stay in rcx, rdx, r8, r9)
    page[1] = 0xB8;
    const uint64_t fn = reinterpret_cast<uint64_t>(&velocity_call);
    std::memcpy(page + 2, &fn, sizeof(fn));
    page[10] = 0xFF;
    page[11] = 0xE0;
    DWORD protect = 0;
    const intptr_t rel = page - (site + 5);
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect) || rel < INT32_MIN || rel > INT32_MAX ||
        !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(site + 1, &rel32, sizeof(rel32));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    DWORD ignored = 0;
    VirtualProtect(site, 5, old, &ignored);
    LOG_INFO("FixStepDown: a fall starts and runs as at %d FPS (gravity, air damping, slope gravity and slide "
             "friction act once per frame of that rate)",
             static_cast<int>(step_down_rate()));
    return true;
}

void ground_frame_begin(uint8_t* body, float dt, const float* pos) {
    g_step_wrapped.store(1, std::memory_order_relaxed);
    if (g_fix_step_down.load(std::memory_order_relaxed) == 0 || !(dt > 0.0f)) {
        return;
    }
    GroundState* st = ground_slot(body, GetTickCount64());
    if (!st) {
        return;
    }
    st->holding = false;
    st->landing = false;
    st->radius_on = false;
    auto* reach = reinterpret_cast<float*>(body + kReachOffset);
    if (*reach != st->written) {
        st->base = *reach;  // the game (re)wrote it: that is the retail value
    }
    if (!(st->base > 0.0f) || st->base > 4.0f) {
        return;
    }
    if (g_step_down_mode.load(std::memory_order_relaxed) != 1) {
        st->written = reach_allowed(st, dt);
        *reach = st->written;
        return;
    }
    if (pos) {
        std::memcpy(st->start, pos, sizeof(st->start));
    }
    const float frame = reference_frame();
    if (!st->clocked) {
        clock_advance(st, dt);
        st->opened = st->tick;
    }
    st->clocked = false;
    if (!(dt < frame * 0.999f)) {
        // The retail rate or below: every frame is a retail frame.
        st->since_tick = 0.0f;
        st->doomed = false;
        st->carry = false;
        st->air = false;
        st->written = st->base;
        *reach = st->written;
        return;
    }
    if (g_other_bodies.load(std::memory_order_relaxed) != 2 && body != local_player_body()) {
        // Not the local player's body: no landing carry (see velocity_call).
        st->carry = false;
        st->air = false;
        st->vel_seen = false;
    } else {
        // The landing carry: the speed over the ground this frame moves with (the velocity function has set it).
        const bool carry_on = g_land_carry.load(std::memory_order_relaxed) != 0;
        uint8_t* proxy = *reinterpret_cast<uint8_t* const*>(body + 0x38);
        const bool carried = st->vel_seen
                                 ? st->vel_carried
                                 : body[0x1F0] == 1 || body[0x1F3] != 0 || (body[0x6D] != 0 && body[0x32] == 0);
        if (st->vel_seen && st->frame_open && proxy) {
            std::memcpy(st->frame_v, proxy + 0x60, sizeof(st->frame_v));
        }
        st->vel_seen = false;
        if (st->carry) {
            if (!carry_on || carried || body[0x1F8] != 0 || !proxy) {
                st->carry = false;  // in the air again, or on a ladder: the game's own speed
            } else {
                std::memcpy(proxy + 0x60, &st->carry_v[0], sizeof(float));
                std::memcpy(proxy + 0x68, &st->carry_v[1], sizeof(float));
                g_carry_frames.fetch_add(1, std::memory_order_relaxed);
                if (st->tick) {
                    st->carry = false;  // the retail frame's last
                }
            }
        }
        st->air = carry_on && carried && proxy && body[0x1F8] == 0;
        if (st->air) {
            std::memcpy(&st->air_v[0], proxy + 0x60, sizeof(float));
            std::memcpy(&st->air_v[1], proxy + 0x68, sizeof(float));
        }
    }
    float use;
    bool large = false;
    if (!st->tick && st->doomed) {
        use = st->hold_reach;
        st->holding = true;
        large = true;
    } else {
        // The retail reach from the height at the last boundary.
        use = st->base - st->since_tick;
        const float floor_reach = st->base * 0.05f;
        if (use < floor_reach) {
            use = floor_reach;
        }
        if (st->tick && st->found && pos) {
            // Will this frame end at the point the test ahead was asked about, and miss the ground found there?
            const uint8_t* proxy = *reinterpret_cast<const uint8_t* const*>(body + 0x38);
            float v[3] = {0.0f, 0.0f, 0.0f}, step = 0.0f;
            if (proxy) {
                std::memcpy(v, proxy + 0x60, sizeof(v));  // the speed set for this frame
            }
            std::memcpy(&step, body + (body[0x6C] ? 0xE8 : kStepHeightOffset), sizeof(step));
            const float end[3] = {pos[0] + v[0] * dt, pos[1] + step, pos[2] + v[2] * dt};
            const float dx = end[0] - st->found_at[0], dz = end[2] - st->found_at[1];
            const float speed = std::sqrt(v[0] * v[0] + v[2] * v[2]);
            // Asked a little further along and lower than the frame should end: at the very end of a lip the
            // frame's own cast and this one can differ by millimetres, and landing where it was not needed costs
            // nothing (the height is the retail body's either way).
            const float along = speed > 0.01f ? 0.015f / speed : 0.0f;
            const float probe[3] = {end[0] + v[0] * along, end[1] - 0.01f, end[2] + v[2] * along};
            if (proxy && step > 0.0f && step < 2.0f && dx * dx + dz * dz < 0.06f * 0.06f &&
                st->found_y < pos[1] + 0.001f && !ground_ahead(body, dt, probe, use, st->base)) {
                float hold = (0.8f * st->base + speed * frame + 0.05f) / 0.8f;
                if (hold > 4.0f) {
                    hold = 4.0f;
                }
                st->hold_reach = hold;
                use = hold;
                large = true;
                st->landing = true;
            }
        }
    }
    if (st->tick) {
        st->found = false;  // used, or out of date
    }
    st->radius_reach = large ? st->hold_reach : st->base;
    st->radius_on = true;
    st->written = use;
    *reach = use;
}

void ground_frame_end(const uint8_t* body, float dt, const float* pos) {
    if (g_fix_step_down.load(std::memory_order_relaxed) == 0) {
        return;
    }
    GroundState* st = ground_find(body);
    if (!st) {
        return;
    }
    const bool managed = st->radius_on;
    const bool landed = st->landing;
    st->radius_on = false;
    st->holding = false;
    st->landing = false;
    if (landed && body[0x1F1] == 1) {
        // Landed on the test's ground: the ground it stands on is the test's too (the frame's own large sphere
        // touched the lip at another angle, and the next retail frame's slope gravity goes by these).
        auto* b = const_cast<uint8_t*>(body);
        std::memcpy(b + 0x190, st->found_normal, sizeof(st->found_normal));
        b[0x33] = st->found_steep;
    }
    if (!managed || g_step_down_mode.load(std::memory_order_relaxed) != 1) {
        return;
    }
    const bool grounded = body[0x1F1] == 1;
    if (st->air) {
        // Landed in this frame, before its retail frame's end: the frames up to the boundary keep its speed.
        // ([+0x32]: the ground test took the ground under it as the body's. [+0x1F0] still says "in the air"
        // here: the character's update takes it back on the next frame.)
        st->air = false;
        if (grounded && !st->tick && body[0x32] != 0 && body[0x1F3] == 0 && body[0x1F8] == 0) {
            st->carry = true;
            st->carry_v[0] = st->air_v[0];
            st->carry_v[1] = st->air_v[1];
            g_carry_landings.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (st->tick) {
        // The velocity the retail frame ends with (after its move), for the held velocity two frames on.
        const uint8_t* proxy = *reinterpret_cast<const uint8_t* const*>(body + 0x38);
        if (proxy) {
            std::memcpy(st->end_v[1], st->end_v[0], sizeof(st->end_v[0]));
            std::memcpy(st->end_v[0], proxy + 0x60, sizeof(st->end_v[0]));
            if (st->ends < 2) {
                ++st->ends;
            }
        }
    }
    if (!st->tick) {
        if (!grounded) {
            st->doomed = false;  // it left the ground on its own
        }
        return;
    }
    st->since_tick = 0.0f;
    st->doomed = false;
    if (!grounded || !pos || body[0x1F8] != 0) {
        return;
    }
    // Where the next boundary's move puts the lifted body: this frame's movement, kept up for the rest of the
    // retail frame.
    const float vx = (pos[0] - st->start[0]) / dt, vz = (pos[2] - st->start[2]) / dt;
    const float speed = std::sqrt(vx * vx + vz * vz);
    if (!(speed > 0.3f) || !(speed < 60.0f)) {
        return;
    }
    float step = 0.0f;
    std::memcpy(&step, body + (body[0x6C] ? 0xE8 : kStepHeightOffset), sizeof(step));
    if (!(step > 0.0f) || step > 2.0f) {
        return;
    }
    const float frame = reference_frame();
    const float ahead = frame - st->clock;
    const float p[3] = {pos[0] + vx * ahead, pos[1] + step, pos[2] + vz * ahead};
    g_clock_lookaheads.fetch_add(1, std::memory_order_relaxed);
    float ground_y = 0.0f;
    if (ground_ahead(body, dt, p, st->base, st->base, &ground_y, st->found_normal, &st->found_steep)) {
        st->found = true;
        st->found_at[0] = p[0];
        st->found_at[1] = p[2];
        st->found_y = ground_y;
    } else {
        st->doomed = true;
        // Sphere radius (0.8 of the reach) = the retail one plus the retail frame's move and a margin.
        float hold = (0.8f * st->base + speed * frame + 0.05f) / 0.8f;
        if (hold > 4.0f) {
            hold = 4.0f;
        }
        st->hold_reach = hold;
        g_clock_dooms.fetch_add(1, std::memory_order_relaxed);
    }
}

// Before a redone window: a retail frame always has the full reach (no earlier frame falls inside it).
void ground_redo_reach(const void* phys) {
    if (g_fix_step_down.load(std::memory_order_relaxed) == 0) {
        return;
    }
    GroundState* state = ground_slot(phys, GetTickCount64());
    if (!state) {
        return;
    }
    auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(phys)) + kReachOffset);
    if (state->written >= 0.0f && *reach == state->written && state->base > 0.0f && state->base <= 4.0f) {
        *reach = state->base;
        state->written = state->base;
    }
}

// The radius stub: the cast sphere of a body the retail clock manages is made from its retail reach (or a held
// frame's), not from a reach the fix reduced. The flags are kept (a compare before this load is used after it), and
// so is every register the game holds a value in here.
bool patch_ground_radius() {
    auto* site = image_rva(kRadiusSite);
    static constexpr uint8_t kExpected[9] = {0xF3, 0x44, 0x0F, 0x10, 0x89, 0x28, 0x02, 0x00, 0x00};
    if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        return false;
    }
    CaveEmitter e{page};
    e.b(0x9C);                                                                    // pushfq
    for (uint8_t b : {0x50, 0x51, 0x52}) e.b(b);                                  // push rax, rcx, rdx
    for (uint8_t b : {0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53}) e.b(b);    // push r8, r9, r10, r11
    for (uint8_t b : {0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00}) e.b(b);          // sub rsp,0x80 (16-aligned here)
    for (uint8_t i = 0; i < 6; ++i) {                                             // movups [rsp+0x20+16*i],xmm<i>
        for (uint8_t b : {0x0F, 0x11}) e.b(b);
        e.b(static_cast<uint8_t>(0x44 | (i << 3)));
        e.b(0x24);
        e.b(static_cast<uint8_t>(0x20 + 16 * i));
    }
    e.b(0x48); e.b(0xB8);                                                         // mov rax, ground_radius_reach
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&ground_radius_reach));
    e.b(0xFF); e.b(0xD0);                                                         // call rax (rcx = the body)
    for (uint8_t b : {0xF3, 0x44, 0x0F, 0x10, 0xC8}) e.b(b);                      // movss xmm9,xmm0
    for (uint8_t i = 0; i < 6; ++i) {                                             // movups xmm<i>,[rsp+0x20+16*i]
        for (uint8_t b : {0x0F, 0x10}) e.b(b);
        e.b(static_cast<uint8_t>(0x44 | (i << 3)));
        e.b(0x24);
        e.b(static_cast<uint8_t>(0x20 + 16 * i));
    }
    for (uint8_t b : {0x48, 0x81, 0xC4, 0x80, 0x00, 0x00, 0x00}) e.b(b);          // add rsp,0x80
    for (uint8_t b : {0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58}) e.b(b);    // pop r11, r10, r9, r8
    for (uint8_t b : {0x5A, 0x59, 0x58}) e.b(b);                                  // pop rdx, rcx, rax
    e.b(0x9D);                                                                    // popfq
    e.b(0xE9);                                                                    // jmp back
    const size_t jb = e.imm32();
    e.fix32(jb, site + 9);
    DWORD protect = 0;
    if (e.len > 0x100 || !VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const intptr_t rel = page - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    uint8_t patch[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(patch), old, &ignored);
    return true;
}

bool patch_ground_snap() {
    auto* site = image_rva(kSnapApplySite);
    // movss xmm1, [rbx+0xC4] followed by xorps xmm3, xmm3
    static constexpr uint8_t kExpected[11] = {0xF3, 0x0F, 0x10, 0x8B, 0xC4, 0x00, 0x00, 0x00,
                                              0x0F, 0x57, 0xDB};
    if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        LOG_ERROR("Snap apply site does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the snap cave (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x8B, 0xC4, 0x00, 0x00, 0x00}) e.b(b);   // movss xmm1,[rbx+0xC4]
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x40}) e.b(b);                            // sub rsp,0x40 (16-aligned here)
    for (uint8_t b : {0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x30}) e.b(b);                // movss [rsp+0x30],xmm1 (snap)
    for (uint8_t b : {0x48, 0x89, 0xD9}) e.b(b);                                  // mov rcx,rbx           (phys)
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x4F, 0x08}) e.b(b);                      // movss xmm1,[rdi+8]    (dt)
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x54, 0x24, 0x64}) e.b(b);                // movss xmm2,[rsp+0x64] (proxy y, was rsp+0x24)
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x5B, 0x14}) e.b(b);                      // movss xmm3,[rbx+0x14] (frame-start y)
    for (uint8_t b : {0x48, 0x8D, 0x44, 0x24, 0x30}) e.b(b);                      // lea rax,[rsp+0x30]
    for (uint8_t b : {0x48, 0x89, 0x44, 0x24, 0x20}) e.b(b);                      // mov [rsp+0x20],rax    (5th arg: &snap)
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x44, 0x24, 0x74}) e.b(b);                // movss xmm0,[rsp+0x74] (lifted y, was rsp+0x34)
    for (uint8_t b : {0xF3, 0x0F, 0x11, 0x44, 0x24, 0x28}) e.b(b);                // movss [rsp+0x28],xmm0 (6th arg)
    e.b(0x48); e.b(0xB8);                                                         // mov rax, ground_snap_step
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&ground_snap_step));
    e.b(0xFF); e.b(0xD0);                                                         // call rax
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x4C, 0x24, 0x30}) e.b(b);                // movss xmm1,[rsp+0x30] (snap, maybe scaled)
    for (uint8_t b : {0x48, 0x83, 0xC4, 0x40}) e.b(b);                            // add rsp,0x40
    e.b(0xE9);                                                                    // jmp back
    const size_t jb = e.imm32();
    e.fix32(jb, site + 8);
    if (e.len > 0x100) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Snap cave did not fit");
        return false;
    }
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not protect the snap cave (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);

    const intptr_t rel = page - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    uint8_t patch[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not unprotect the snap apply site (Win32=%lu)", GetLastError());
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(patch), old, &ignored);
    if (g_fix_step_down.load(std::memory_order_relaxed) != 0) {
        LOG_INFO("Ground snap managed per frame (chained-descent reach scaling, ladder-exit cap, per 1/%d s)",
                 static_cast<int>(step_down_rate()));
        if (!patch_ground_radius()) {
            LOG_ERROR("Ground probe radius site does not match this build: the step-down rule stays the exact "
                      "sliding window");
            g_step_down_mode.store(3, std::memory_order_relaxed);
        }
    }
    if (g_step_height_ptde.load(std::memory_order_relaxed) != 0) {
        LOG_INFO("Step height %.2f (the original game's) instead of %.2f", kStepHeightPtde, kStepHeight);
    }
    return true;
}

// FixStepUp: lips a little higher than the step height climbed as at the reference frame rate (the original
// game's 30 FPS with StepHeightPtde, Remastered's 60 otherwise). The PTDE twin (src/ptde/stepup.cpp) has the
// measurements: a lip above the step is climbed by creeping up its edge, and how far one frame's move gets decides
// it, so shorter frames climbed nothing (the Great Hollow's Chloranthy Ring hollow could not be left at 120 FPS).
// A body that is pushing but hardly moving (over the last reference frame it covered under 30% of the distance its
// speed asked for) is moved as at the reference rate: its frames still run one by one, but at the end of each
// reference frame's worth of time they are moved again as one, from where they started, with the whole time as the
// step: the controller's lift-move-snap (fn 0x2BC650, (body, step info, out), called once per body at 0x2BC5AD) runs
// with [info+8] (and its inverse at +0xC) set to the window's time, after the body ([body+0x10]) and its proxy
// (setPosition 0x140A79AE0) are put back at the window's start. A window whose move covers half its distance or more
// frees the body again. Only on the ground at the end of the last frame ([body+0x1B4], its time in the air, is 0) and
// not on a ladder ([body+0x1F8]); the speed is the one set for the frame ([proxy+0x60], written just before by
// 0x140A79B20). The step-down reach (ground_snap_step) counts the redone move as one retail frame.
constexpr uint32_t kLiftMoveSnapCall = 0x2BC5AD;
constexpr uint32_t kLiftMoveSnap = 0x2BC650;
constexpr uint32_t kProxySetPosition = 0xA79AE0;  // (proxy, &vec4)
constexpr uint32_t kProxyGetPosition = 0xA79AC0;  // [[proxy+0x80]+0x30]+0x30
using LiftMoveSnapFn = void (*)(uint8_t* body, uint8_t* info, void* out);
using ProxySetPositionFn = void (*)(void* proxy, const float* pos);
LiftMoveSnapFn g_lift_move_snap = nullptr;
ProxySetPositionFn g_proxy_set_position = nullptr;
std::atomic<int> g_step_up_state{0};
std::atomic<long> g_step_up_redone{0};
std::atomic<long> g_step_up_entered{0};

constexpr unsigned kStepHist = 64;
struct StepWin {
    std::atomic<const uint8_t*> body{nullptr};
    ULONGLONG last_ms = 0;
    bool blocked = false;
    alignas(16) float anchor[4] = {};  // body position at the start of the window
    float acc = 0.0f;                  // time since the window started
    unsigned frames = 0;               // frames done in the window (not counting the one that closes it)
    float end[3] = {};                 // where the last frame left the body
    float want[kStepHist] = {}, got[kStepHist] = {}, step[kStepHist] = {};
    unsigned head = 0;
};
constexpr size_t kStepSlots = 512;
StepWin g_step_win[kStepSlots];

StepWin* step_win_slot(const uint8_t* body, ULONGLONG now, bool create) {
    const size_t start = ((reinterpret_cast<uintptr_t>(body) >> 4) * 2654435761u) & (kStepSlots - 1);
    for (size_t n = 0; n < 64; ++n) {
        StepWin& w = g_step_win[(start + n) & (kStepSlots - 1)];
        const uint8_t* cur = w.body.load(std::memory_order_acquire);
        if (cur == body) {
            return &w;
        }
        if (create && (!cur || now - w.last_ms > 60000)) {
            const uint8_t* expected = cur;
            if (w.body.compare_exchange_strong(expected, body)) {
                w.blocked = false;
                w.acc = 0.0f;
                w.frames = 0;
                w.head = 0;
                std::memset(w.step, 0, sizeof(w.step));
                std::memcpy(w.end, body + 0x10, sizeof(w.end));
                w.last_ms = now;
                return &w;
            }
        }
    }
    return nullptr;
}

const float* proxy_position(const uint8_t* proxy) {
    const uint8_t* a = *reinterpret_cast<const uint8_t* const*>(proxy + 0x80);
    if (!a) {
        return nullptr;
    }
    const uint8_t* b = *reinterpret_cast<const uint8_t* const*>(a + 0x30);
    return b ? reinterpret_cast<const float*>(b + 0x30) : nullptr;
}

float step_dist_xz(const float* a, const float* b) {
    const float dx = a[0] - b[0], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dz * dz);
}

void step_up_inner(uint8_t* body, uint8_t* info, void* out);

// Diagnostics (the harness's `tp`): the body is put at a position, proxy included, by its own update for a few frames.
std::atomic<const uint8_t*> g_tp_body{nullptr};
std::atomic<int> g_tp_frames{0};
alignas(16) float g_tp_pos[4] = {0.0f, 0.0f, 0.0f, 1.0f};

// After the harness's `tp`: the action prompt ("Rest at bonfire"). A talk object cancels its prompt itself on the frame
// the player leaves its range, and a teleport out of range in one frame skips that (PTDE the same; a player cannot do
// it), so the prompt stayed. Cancelled as Prepare to Co-op does after the Death Knell's warp (knell.cpp): the action
// manager [0x1C7B658] as the game's inlined cancel at 0x4E0642 (+0x34 a qword -1, +0x3C 0, +0x40 a qword -1, +0x48 0),
// and MenuMan's prompt [0x1C88D98] as 0x71BC20 (+0x828 text, +0x834 state, -1). Anything in range registers again on
// the next frame.
static bool harness_clear_prompt() {
    if (!g_image) return false;
    __try {
        uint8_t* mgr = *reinterpret_cast<uint8_t* const*>(image_rva(0x1C7B658));
        if (mgr) {
            *reinterpret_cast<int64_t*>(mgr + 0x34) = -1;
            *reinterpret_cast<int32_t*>(mgr + 0x3C) = 0;
            *reinterpret_cast<int64_t*>(mgr + 0x40) = -1;
            *reinterpret_cast<int32_t*>(mgr + 0x48) = 0;
        }
        uint8_t* mm = *reinterpret_cast<uint8_t* const*>(image_rva(0x1C88D98));
        if (mm) {
            *reinterpret_cast<int32_t*>(mm + 0x834) = -1;
            *reinterpret_cast<int32_t*>(mm + 0x828) = -1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// The controller's lift-move-snap for one body's frame, wrapped: FixStepDown's reach for the frame from its own
// time step and the retail clock around it (ground_frame_begin / ground_frame_end), FixStepUp's window inside.
void step_up_call(uint8_t* body, uint8_t* info, void* out) {
    if (!body || !info) {
        g_lift_move_snap(body, info, out);
        return;
    }
    float dt = 0.0f;
    std::memcpy(&dt, info + 8, sizeof(dt));
    auto* proxy = *reinterpret_cast<uint8_t* const*>(body + 0x38);
    if (g_tp_frames.load(std::memory_order_relaxed) > 0 && g_tp_body.load(std::memory_order_relaxed) == body) {
        const int left = g_tp_frames.fetch_sub(1, std::memory_order_relaxed) - 1;
        std::memcpy(body + 0x10, g_tp_pos, sizeof(float) * 3);
        std::memcpy(body + 0x20, g_tp_pos, sizeof(float) * 3);
        if (proxy && g_proxy_set_position) {
            g_proxy_set_position(proxy, g_tp_pos);
        }
        // The teleport's last frame: the player is at the new place, so the prompt of the place left goes.
        if (left == 0) {
            LOG_INFO("[cmd] tp: action prompt %s", harness_clear_prompt() ? "cleared" : "not cleared (fault)");
        }
    }
    ground_frame_begin(body, dt, proxy ? proxy_position(proxy) : nullptr);
    step_up_inner(body, info, out);
    ground_frame_end(body, dt, proxy ? proxy_position(proxy) : nullptr);
}

void step_up_inner(uint8_t* body, uint8_t* info, void* out) {
    if (g_fix_step_up.load(std::memory_order_relaxed) == 0) {
        g_lift_move_snap(body, info, out);
        return;
    }
    const float reference = g_step_height_ptde.load(std::memory_order_relaxed) != 0 ? 1.0f / 30.0f : 1.0f / 60.0f;
    float dt = 0.0f, air = 1.0f;
    std::memcpy(&dt, info + 8, sizeof(dt));
    std::memcpy(&air, body + 0x1B4, sizeof(air));
    auto* proxy = *reinterpret_cast<uint8_t* const*>(body + 0x38);
    float speed = -1.0f;
    if (proxy) {
        float v[3];
        std::memcpy(v, proxy + 0x60, sizeof(v));
        speed = std::sqrt(v[0] * v[0] + v[2] * v[2]);
    }
    const ULONGLONG now = GetTickCount64();
    const bool eligible = dt > 0.0f && dt < reference * 0.999f && body[0x1F8] == 0 && air <= 0.0f && proxy &&
                          speed >= 0.0f && speed < 50.0f;
    StepWin* w = step_win_slot(body, now, eligible);
    if (!eligible || !w) {
        if (w) {
            w->blocked = false;
            w->head = 0;
            std::memset(w->step, 0, sizeof(w->step));
        }
        g_lift_move_snap(body, info, out);
        return;
    }
    alignas(16) float start[4];
    std::memcpy(start, body + 0x10, sizeof(start));
    // Not seen for a while, or moved since its last frame (a teleport, a warp): start over.
    if (now - w->last_ms > 200 || step_dist_xz(start, w->end) > 0.5f || std::fabs(start[1] - w->end[1]) > 1.0f) {
        w->blocked = false;
        w->head = 0;
        std::memset(w->step, 0, sizeof(w->step));
    }
    w->last_ms = now;

    const size_t redo_slot = step_redo_slot(body);
    const void* redo_free = nullptr;
    if (w->blocked && w->acc + dt >= reference - 0.25f * dt &&
        g_step_redo_phys[redo_slot].compare_exchange_strong(redo_free, body, std::memory_order_acq_rel)) {
        const float window = w->acc + dt;
        std::memcpy(body + 0x10, w->anchor, sizeof(float) * 3);
        g_proxy_set_position(proxy, w->anchor);
        auto* f = reinterpret_cast<float*>(info);
        const float saved_dt = f[2], saved_inv = f[3];
        f[2] = window;
        f[3] = 1.0f / window;
        ground_redo_reach(body);
        g_step_redo_frame_dt[redo_slot] = dt;
        g_step_redo_replaced[redo_slot] = w->frames;
        g_lift_move_snap(body, info, out);
        g_step_redo_phys[redo_slot].store(nullptr, std::memory_order_release);
        f[2] = saved_dt;
        f[3] = saved_inv;
        g_step_up_redone.fetch_add(1, std::memory_order_relaxed);
        if (const float* p = proxy_position(proxy)) {
            std::memcpy(w->end, p, sizeof(w->end));
        }
        if (!(speed > 0.05f) || step_dist_xz(w->anchor, w->end) >= 0.5f * speed * window) {
            w->blocked = false;
        }
        std::memcpy(w->anchor, w->end, sizeof(w->end));
        w->anchor[3] = start[3];
        w->acc = 0.0f;
        w->frames = 0;
        w->head = 0;
        std::memset(w->step, 0, sizeof(w->step));
        return;
    }

    g_lift_move_snap(body, info, out);
    if (const float* p = proxy_position(proxy)) {
        std::memcpy(w->end, p, sizeof(w->end));
    }
    if (w->blocked) {
        w->acc += dt;
        ++w->frames;
        return;
    }
    const unsigned at = w->head++ % kStepHist;
    w->want[at] = speed * dt;
    w->got[at] = step_dist_xz(start, w->end);
    w->step[at] = dt;
    float want = 0.0f, got = 0.0f, span = 0.0f;
    for (unsigned i = 0; i < kStepHist && span < reference * 0.95f; ++i) {
        const unsigned j = (w->head - 1 - i) % kStepHist;
        if (!(w->step[j] > 0.0f)) {
            break;
        }
        want += w->want[j];
        got += w->got[j];
        span += w->step[j];
    }
    if (span >= reference * 0.95f && want > 0.6f * reference && got < 0.3f * want) {
        w->blocked = true;
        g_step_up_entered.fetch_add(1, std::memory_order_relaxed);
        std::memcpy(w->anchor, w->end, sizeof(w->end));
        w->anchor[3] = start[3];
        w->acc = 0.0f;
        w->frames = 0;
    }
}

// Whether the function at FN calls TARGET (rel32) within its first LEN bytes: the build check for the functions the
// window relies on.
bool calls_within(const uint8_t* fn, size_t len, const uint8_t* target) {
    for (size_t i = 0; i + 5 <= len; ++i) {
        if (fn[i] != 0xE8) {
            continue;
        }
        int32_t rel = 0;
        std::memcpy(&rel, fn + i + 1, sizeof(rel));
        if (fn + i + 5 + rel == target) {
            return true;
        }
    }
    return false;
}

bool patch_step_up() {
    auto* site = image_rva(kLiftMoveSnapCall);
    if (site[0] != 0xE8) {
        LOG_ERROR("FixStepUp: the lift-move-snap call opcode is %02X", site[0]);
        return false;
    }
    int32_t disp = 0;
    std::memcpy(&disp, site + 1, sizeof(disp));
    if (site + 5 + disp != image_rva(kLiftMoveSnap)) {
        LOG_ERROR("FixStepUp: the call at %p does not go to the lift-move-snap", site);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("FixStepUp: could not allocate the relay (Win32=%lu)", GetLastError());
        return false;
    }
    if (!calls_within(image_rva(kLiftMoveSnap), 0x300, image_rva(kProxySetPosition)) ||
        !calls_within(image_rva(kLiftMoveSnap), 0x300, image_rva(kProxyGetPosition))) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("FixStepUp: the lift-move-snap does not call the proxy's setPosition/getPosition in this build");
        return false;
    }
    g_lift_move_snap = reinterpret_cast<LiftMoveSnapFn>(image_rva(kLiftMoveSnap));
    g_proxy_set_position = reinterpret_cast<ProxySetPositionFn>(image_rva(kProxySetPosition));
    // mov rax, step_up_call ; jmp rax (the arguments stay in rcx, rdx, r8)
    page[0] = 0x48;
    page[1] = 0xB8;
    const uint64_t fn = reinterpret_cast<uint64_t>(&step_up_call);
    std::memcpy(page + 2, &fn, sizeof(fn));
    page[10] = 0xFF;
    page[11] = 0xE0;
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("FixStepUp: could not protect the relay (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const intptr_t rel = page - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        VirtualFree(page, 0, MEM_RELEASE);
        return false;
    }
    const auto rel32 = static_cast<int32_t>(rel);
    DWORD old = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("FixStepUp: could not unprotect the call (Win32=%lu)", GetLastError());
        return false;
    }
    std::memcpy(site + 1, &rel32, sizeof(rel32));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    DWORD ignored = 0;
    VirtualProtect(site, 5, old, &ignored);
    if (g_fix_step_up.load(std::memory_order_relaxed) != 0) {
        LOG_INFO("FixStepUp: a character pushing against something without moving is moved as at %d FPS (every "
                 "frame of that rate its frames are moved again as one), so lips a little above the step height are "
                 "climbed as at that rate",
                 g_step_height_ptde.load(std::memory_order_relaxed) != 0 ? 30 : 60);
    }
    if (g_fix_step_down.load(std::memory_order_relaxed) != 0) {
        LOG_INFO("FixStepDown: ledges are left as at %d FPS (each character keeps that rate's frame boundaries; the "
                 "game's ground test is asked one such frame ahead, and the frames in between follow its answer)",
                 static_cast<int>(step_down_rate()));
    }
    return true;
}

// Jump take-off. A running jump does not leave the ground: for its first frames ([body+0x1F2] set) the body
// follows the jump's root motion, then ([body+0x1F3]) the controller (fn 0x2BBE40) keeps that speed.
// The held velocity is two slots that swap every frame. 0x2BC290 outputs [body+0xD0]. At 0x2BC329 that slot
// is replaced with the physics velocity at [[body+0x38]+0x60], which the next frame then outputs. The jump
// therefore alternates between the last two root-motion velocities of the take-off. Y is the gravity chain
// (the half-strength fall at every frame rate), so only X and Z are touched.
// At 30 FPS the take-off is three frames and one of them can carry no root motion. When that frame is one of
// the last two, the slots alternate between stopped and full speed, the jump covers about half the distance,
// and the graze check (fn 0x379B10) sees every other frame stopped. At 60 FPS the take-off is six frames and
// the last two already match.
// The stopped slot is often the physics velocity, not the output: raising the output alone leaves it in the
// chain and it comes back next frame. While 0x1F3 is set, both slots get the faster horizontal velocity.
// The free-mode path also reaches this load (0x6D set and 0x32 clear) with 0x1F3 clear, and that is left alone.
constexpr uint32_t kJumpHoldSite = 0x2BC290;  // movaps xmm3, [rbx+0D0h] (7 bytes)
std::atomic<int> g_jump_state{0};

// rbx = body, rsi = step info; `out` gets the controller's output for this frame.
void jump_hold_velocity(uint8_t* body, const float* /*step*/, float* out) {
    const auto* prev = reinterpret_cast<const float*>(body + 0xD0);
    for (int i = 0; i < 4; ++i) {
        out[i] = prev[i];
    }
    if (body[0x1F3] == 0) {
        return;
    }
    auto* world = *reinterpret_cast<uint8_t**>(body + 0x38);
    if (!world) {
        return;
    }
    // Saved over D0 at 0x2BC329, so this is the other link of the chain.
    auto* vel = reinterpret_cast<float*>(world + 0x60);
    const float prev_h = prev[0] * prev[0] + prev[2] * prev[2];
    const float vel_h = vel[0] * vel[0] + vel[2] * vel[2];
    if (vel_h > prev_h) {
        out[0] = vel[0];
        out[2] = vel[2];
    } else if (prev_h > vel_h) {
        vel[0] = prev[0];
        vel[2] = prev[2];
    }
}

bool patch_jump() {
    auto* site = image_rva(kJumpHoldSite);
    static constexpr uint8_t kExpected[7] = {0x0F, 0x28, 0x9B, 0xD0, 0x00, 0x00, 0x00};
    // followed by movaps [rbp-29h], xmm3
    static constexpr uint8_t kNext[4] = {0x0F, 0x29, 0x5D, 0xD7};
    if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0 || std::memcmp(site + 7, kNext, sizeof(kNext)) != 0) {
        LOG_ERROR("Jump hold-velocity load does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the jump stub (Win32=%lu)", GetLastError());
        return false;
    }
    // Every general register the stub touches is free here (the code after it reloads them), and xmm3 is
    // the value the replaced load produces. rsp is 16-aligned at the site, 8 after the call.
    CaveEmitter e{page};
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x38}) e.b(b);        // sub rsp, 38h (shadow space + a 16-aligned slot)
    for (uint8_t b : {0x48, 0x89, 0xD9}) e.b(b);              // mov rcx, rbx  (body)
    for (uint8_t b : {0x48, 0x89, 0xF2}) e.b(b);              // mov rdx, rsi  (step info)
    for (uint8_t b : {0x4C, 0x8D, 0x44, 0x24, 0x20}) e.b(b);  // lea r8, [rsp+20h]
    e.b(0x48); e.b(0xB8);                                     // mov rax, jump_hold_velocity
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&jump_hold_velocity));
    e.b(0xFF); e.b(0xD0);                                     // call rax
    for (uint8_t b : {0x0F, 0x28, 0x5C, 0x24, 0x20}) e.b(b);  // movaps xmm3, [rsp+20h]
    for (uint8_t b : {0x48, 0x83, 0xC4, 0x38}) e.b(b);        // add rsp, 38h
    e.b(0xC3);                                                // ret
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the jump stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    uint8_t patch[7] = {0xE8, 0, 0, 0, 0, 0x90, 0x90};
    const intptr_t rel = page - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        return false;
    }
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &rel32, sizeof(rel32));
    DWORD old = 0;
    if (!VirtualProtect(site, sizeof(patch), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the jump hold-velocity load (Win32=%lu)", GetLastError());
        return false;
    }
    std::memcpy(site, patch, sizeof(patch));
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(patch));
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(patch), old, &ignored);
    LOG_INFO("Jump take-off holds the full take-off speed (both held-velocity slots)");
    return true;
}

// Move-control dispatch: two call paths load a hardcoded 1/60 into xmm1 right
// before the action functions run, so anything they scale by dt (ladder slide
// speed, for one) moves 4x too far per frame at 240 FPS. In both places the real
// frame time is already sitting in xmm6 (saved from the incoming xmm1), so the
// 8-byte `movss xmm1, [rip+disp]` becomes `movaps xmm1, xmm6` plus NOPs.
constexpr uint32_t kMoveDtSites[] = {0x379D94, 0x379DF2};

std::atomic<int> g_move_dt_state{0};

bool patch_move_dt() {
    if (g_fix_move_dt.load(std::memory_order_relaxed) == 0) {
        LOG_INFO("Move-control dt fix disabled by FixMoveDt=false");
        return true;
    }
    for (uint32_t rva : kMoveDtSites) {
        auto* site = image_rva(rva);
        if (site[0] != 0xF3 || site[1] != 0x0F || site[2] != 0x10 || site[3] != 0x0D) {
            LOG_ERROR("Move-control dt load at 0x%08X does not match this build", rva);
            return false;
        }
        int32_t disp = 0;
        std::memcpy(&disp, site + 4, sizeof(disp));
        const auto* constant = reinterpret_cast<const float*>(site + 8 + disp);
        if (std::fabs(*constant - 1.0f / 60.0f) > 0.000001f) {
            LOG_ERROR("Move-control dt load at 0x%08X is not 1/60", rva);
            return false;
        }
    }
    static constexpr uint8_t kPatch[8] = {0x0F, 0x10, 0xCE, 0x90, 0x90, 0x90, 0x90, 0x90};
    for (uint32_t rva : kMoveDtSites) {
        auto* site = image_rva(rva);
        DWORD old = 0;
        if (!VirtualProtect(site, sizeof(kPatch), PAGE_EXECUTE_READWRITE, &old)) {
            LOG_ERROR("Could not unprotect the move-control dt load (Win32=%lu)", GetLastError());
            return false;
        }
        std::memcpy(site, kPatch, sizeof(kPatch));
        FlushInstructionCache(GetCurrentProcess(), site, sizeof(kPatch));
        DWORD ignored = 0;
        VirtualProtect(site, sizeof(kPatch), old, &ignored);
    }
    LOG_INFO("Move-control dispatch now uses the real frame time (2 sites)");
    return true;
}

// Movement tracer, only installed when the INI asks for Trace=1.
//
// ChrIns::Update(chr, dt) runs once per displayed frame with the real (already
// scaled) dt, so anything inside it that assumes sixty steps a second shows up
// as a per-frame error at a high target FPS. The cave logs the character,
// move-control and physics state immediately before and after the original
// call: the difference between a pre row and the previous post row is what the
// physics step did, and the difference between a pre row and its own post row
// is what the update itself did. Three call sites are retargeted at the cave.
constexpr uint32_t kChrUpdate = 0x320AE0;
constexpr uint32_t kChrUpdateSites[] = {0x36FBBD, 0x36FD49, 0x36FF2A};

std::atomic<int> g_trace_state{0};

bool build_trace_cave(uint8_t* page, const void* update_fn) {
    CaveEmitter e{page};
    e.b(0x50);        // push rax
    e.b(0x51);        // push rcx
    e.b(0x52);        // push rdx
    e.b(0x41); e.b(0x50);   // push r8
    e.b(0x41); e.b(0x51);   // push r9
    e.b(0x41); e.b(0x52);   // push r10
    e.b(0x41); e.b(0x53);   // push r11
    e.b(0x48); e.b(0x81); e.b(0xEC); e.d(0xC0);                  // sub rsp, 0xC0
    e.b(0x48); e.b(0x89); e.b(0x8C); e.b(0x24); e.d(0xB0);       // mov [rsp+0xB0], rcx   (chr)
    e.b(0x48); e.b(0x8B); e.b(0x84); e.b(0x24); e.d(0xF8);       // mov rax, [rsp+0xF8]   (return address)
    e.b(0x48); e.b(0x83); e.b(0xE8); e.b(0x05);                  // sub rax, 5            (call site)
    e.b(0x48); e.b(0x89); e.b(0x84); e.b(0x24); e.d(0xB8);       // mov [rsp+0xB8], rax
    for (int n = 0; n < 8; ++n) {                                // movdqu [rsp+0x30+n*0x10], xmmN
        e.b(0xF3); e.b(0x0F); e.b(0x7F);
        e.b(static_cast<uint8_t>(0x84 | (n << 3))); e.b(0x24);
        e.d(static_cast<uint32_t>(0x30 + n * 0x10));
    }
    // trace_log(chr, dt, site, 0). MSVC maps parameters positionally: arg3
    // (site) lands in r8 and arg4 (phase) in r9, not rdx/r8.
    e.b(0x48); e.b(0x8B); e.b(0x8C); e.b(0x24); e.d(0xB0);       // mov rcx, [rsp+0xB0]
    e.b(0xF3); e.b(0x0F); e.b(0x10); e.b(0x4C); e.b(0x24); e.b(0x40);  // movss xmm1, [rsp+0x40]
    e.b(0x4C); e.b(0x8B); e.b(0x84); e.b(0x24); e.d(0xB8);       // mov r8, [rsp+0xB8]
    e.b(0x45); e.b(0x31); e.b(0xC9);                              // xor r9d, r9d
    e.b(0x48); e.b(0xB8); const size_t fn_pre = e.imm64();        // mov rax, trace_log
    e.b(0xFF); e.b(0xD0);                                         // call rax
    // ChrIns::Update(chr, dt)
    e.b(0x48); e.b(0x8B); e.b(0x8C); e.b(0x24); e.d(0xB0);
    e.b(0xF3); e.b(0x0F); e.b(0x10); e.b(0x4C); e.b(0x24); e.b(0x40);
    e.b(0xE8); const size_t call_update = e.imm32();               // call ChrIns::Update
    // trace_log(chr, dt, site, 1)
    e.b(0x48); e.b(0x8B); e.b(0x8C); e.b(0x24); e.d(0xB0);
    e.b(0xF3); e.b(0x0F); e.b(0x10); e.b(0x4C); e.b(0x24); e.b(0x40);
    e.b(0x4C); e.b(0x8B); e.b(0x84); e.b(0x24); e.d(0xB8);   // mov r8, [rsp+0xB8]
    e.b(0x41); e.b(0xB9); e.d(1);                              // mov r9d, 1
    e.b(0x48); e.b(0xB8); const size_t fn_post = e.imm64();
    e.b(0xFF); e.b(0xD0);
    for (int n = 0; n < 8; ++n) {                                  // movdqu xmmN, [rsp+0x30+n*0x10]
        e.b(0xF3); e.b(0x0F); e.b(0x6F);
        e.b(static_cast<uint8_t>(0x84 | (n << 3))); e.b(0x24);
        e.d(static_cast<uint32_t>(0x30 + n * 0x10));
    }
    e.b(0x48); e.b(0x81); e.b(0xC4); e.d(0xC0);                    // add rsp, 0xC0
    e.b(0x41); e.b(0x5B); e.b(0x41); e.b(0x5A);                    // pop r11, r10
    e.b(0x41); e.b(0x59); e.b(0x41); e.b(0x58);                    // pop r9, r8
    e.b(0x5A); e.b(0x59); e.b(0x58);                               // pop rdx, rcx, rax
    e.b(0xC3);                                                     // ret
    if (e.len > 0xF00) {
        return false;
    }
    e.fix32(call_update, update_fn);
    e.fix64(fn_pre, reinterpret_cast<uint64_t>(&trace_log));
    e.fix64(fn_post, reinterpret_cast<uint64_t>(&trace_log));
    return true;
}

bool patch_trace() {
    auto* update = image_rva(kChrUpdate);
    if (std::memcmp(update, "\x48\x89\x5C\x24\x18", 5) != 0) {
        LOG_ERROR("ChrIns::Update prologue does not match this build");
        return false;
    }
    for (uint32_t rva : kChrUpdateSites) {
        auto* site = image_rva(rva);
        if (site[0] != 0xE8) {
            LOG_ERROR("Chr update call at 0x%08X has opcode %02X", rva, site[0]);
            return false;
        }
        int32_t disp = 0;
        std::memcpy(&disp, site + 1, sizeof(disp));
        if (site + 5 + disp != update) {
            LOG_ERROR("Chr update call at 0x%08X has an unexpected target", rva);
            return false;
        }
    }
    uint8_t* page = static_cast<uint8_t*>(alloc_near(image_rva(kChrUpdateSites[0])));
    if (!page) {
        LOG_ERROR("Could not allocate the movement trace cave (Win32=%lu)", GetLastError());
        return false;
    }
    if (!build_trace_cave(page, update)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Movement trace cave did not fit");
        return false;
    }
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not protect the movement trace cave (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    for (uint32_t rva : kChrUpdateSites) {
        auto* site = image_rva(rva);
        if (!write_disp32(site + 1, site + 5, page)) {
            LOG_ERROR("Could not retarget the Chr update call at 0x%08X", rva);
            return false;
        }
    }
    LOG_INFO("Movement trace active (3 ChrIns::Update call sites)");
    return true;
}

// Lock-on camera. ChrFollowCam::Update (0x236C60; rcx = camera, xmm1 = step, r8 = character) smooths
// the camera toward its target with blend weights applied once per frame: [camera+0x23C] for the
// yaw/pitch state (0.3 for the player's camera) and [camera+0x1BC] for the camera distance (0.4); the
// remaining weights are handled by patch_camera_gains. At a higher frame rate the same per-frame weights finish
// a pan in a fraction of the time, so switching targets snaps. The weights are replaced before
// every update by the equivalent for this frame's step: k applied n = step * 60 times is
// 1 - (1 - k)^n. The update's entry jumps to a hook that does this and forwards (see patch_camera).
constexpr uint32_t kFollowUpdate = 0x236C60;
constexpr uint32_t kFollowCallSites[] = {0x23518C, 0x23527A};
constexpr uint32_t kFollowFields[] = {0x23C, 0x1BC};

using FollowFn = void (*)(void*, float, void*, void*);
FollowFn g_follow = nullptr;
std::atomic<int> g_camera_state{0};

struct FollowField {
    float original = 0.0f;
    float written = -1.0f;
};
struct FollowCamera {
    void* object = nullptr;
    FollowField field[2];
    bool logged = false;
};
FollowCamera g_follow_cameras[4];

FollowCamera* follow_slot(void* object) {
    FollowCamera* free_slot = nullptr;
    for (auto& c : g_follow_cameras) {
        if (c.object == object) {
            return &c;
        }
        if (!c.object && !free_slot) {
            free_slot = &c;
        }
    }
    if (!free_slot) {
        free_slot = &g_follow_cameras[0];
    }
    *free_slot = FollowCamera();
    free_slot->object = object;
    return free_slot;
}

float scaled_weight(float original, double n) {
    if (!(original > 0.0f) || original >= 1.0f) {
        return original;
    }
    if (original <= 0.5f) {
        return static_cast<float>(1.0 - std::pow(1.0 - static_cast<double>(original), n));
    }
    return static_cast<float>(std::pow(static_cast<double>(original), n));
}

bool follow_read(void* object, uint32_t offset, float* out) {
    __try {
        *out = *reinterpret_cast<volatile float*>(static_cast<uint8_t*>(object) + offset);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool follow_write(void* object, uint32_t offset, float value) {
    __try {
        *reinterpret_cast<volatile float*>(static_cast<uint8_t*>(object) + offset) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void scale_follow_camera(void* object, float step) {
    if (!object) {
        return;
    }
    // n = how many "frames" of the tuned rate this step covers. Remastered keeps the weights it
    // inherited from the 30 FPS game, so at its native 60 FPS the pan is twice as fast as the
    // original; CameraPtdeSpeed evaluates them at 30 frames a second instead.
    const double tuned_rate = g_camera_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    double n = static_cast<double>(step) * tuned_rate;
    if (n < 0.02) {
        n = 0.02;
    }
    if (n > 10.0) {
        n = 10.0;
    }
    FollowCamera* cam = follow_slot(object);
    for (int i = 0; i < 2; ++i) {
        float value = 0.0f;
        if (!follow_read(object, kFollowFields[i], &value)) {
            return;
        }
        FollowField& f = cam->field[i];
        if (value != f.written) {
            f.original = value;  // the game (re)wrote it: that is the 60 FPS value
        }
        const float target = scaled_weight(f.original, n);
        f.written = target;
        follow_write(object, kFollowFields[i], target);
    }
    if (!cam->logged) {
        cam->logged = true;
        LOG_INFO("Follow camera %p: blend weights +0x23C=%.4f +0x1BC=%.4f (retail values)", object,
                 cam->field[0].original, cam->field[1].original);
    }
}

// Set up by patch_camera_gains (in its stub page): n for the redirected weights, and the distance weight.
float* g_cam_gain_n = nullptr;
float* g_cam_dist_k = nullptr;

// The follow camera's state after its last update, for the trace (see camera_trace).
CameraTrace g_cam_trace;
std::atomic<int> g_cam_trace_valid{0};

bool copy_camera_trace(const uint8_t* cam, float step, CameraTrace* out) {
    __try {
        out->step = step;
        out->weight = *reinterpret_cast<const volatile float*>(cam + 0x23C);
        out->boost = *reinterpret_cast<const volatile float*>(cam + 0x130);
        out->boost_hold = *reinterpret_cast<const volatile float*>(cam + 0x134);
        out->yaw = *reinterpret_cast<const volatile float*>(cam + 0x140);
        out->pitch = *reinterpret_cast<const volatile float*>(cam + 0x144);
        for (int i = 0; i < 3; ++i) {
            out->pos[i] = *reinterpret_cast<const volatile float*>(cam + 0x100 + 4 * i);
            out->target[i] = *reinterpret_cast<const volatile float*>(cam + 0x250 + 4 * i);
        }
        out->locked = *reinterpret_cast<const volatile uint8_t*>(cam + 0x260);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Diagnostics (harness `camrec SECONDS NAME`): the follow camera after each update, to fpsu-camrec-NAME.csv next to
// the DLL (PTDE's columns, then cx,cy,cz; Remastered's yaw weight is +0x23C). fx..fz and px..pz are +0x30 and +0x40
// as in PTDE, where they are the camera matrix's forward row and position; here the forward row's heading gave the
// same recentre timing as PTDE's (2026-11-30), and +0x40 read a point beside the player at Firelink. cx..cz are
// +0x100, the point copy_camera_trace (CameraTrace::pos) calls the camera position; which of the two is the eye is
// not settled (Grok review 58c9269b), so both are written.
struct CamRow {
    double t;
    float dt, yaw, pitch, ref, timer, target, boost, hold, settle, fwd[3], pos[3], cam[3];
    uint8_t locked, request, recentring;
};
CamRow* g_camrec = nullptr;
long g_camrec_n = 0;
long g_camrec_cap = 0;
std::atomic<double> g_camrec_until{0.0};
std::wstring g_camrec_path;
std::mutex g_camrec_mu;

double camrec_now() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

void camrec_flush() {
    FILE* f = _wfopen(g_camrec_path.c_str(), L"w");
    if (f) {
        std::fprintf(f, "t,dt,yaw,pitch,ref,timer,target,boost,hold,settle,fx,fy,fz,px,py,pz,locked,request,recentring,"
                        "cx,cy,cz\n");
        const double t0 = g_camrec_n ? g_camrec[0].t : 0.0;
        for (long i = 0; i < g_camrec_n; ++i) {
            const CamRow& r = g_camrec[i];
            std::fprintf(f, "%.5f,%.5f,%.5f,%.5f,%.5f,%.4f,%.5f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.3f,%.3f,%.3f,%u,%u,%u,"
                            "%.3f,%.3f,%.3f\n",
                         r.t - t0, r.dt, r.yaw, r.pitch, r.ref, r.timer, r.target, r.boost, r.hold, r.settle, r.fwd[0],
                         r.fwd[1], r.fwd[2], r.pos[0], r.pos[1], r.pos[2], r.locked, r.request, r.recentring, r.cam[0],
                         r.cam[1], r.cam[2]);
        }
        std::fclose(f);
    }
    LOG_INFO("[cmd] camrec: %ld updates written", g_camrec_n);
    g_camrec_until.store(0.0);
}

bool camrec_copy(const uint8_t* c, float step, CamRow* r) {
    __try {
        auto f = [c](uint32_t o) { return *reinterpret_cast<const volatile float*>(c + o); };
        r->dt = step;
        r->yaw = f(0x140);
        r->pitch = f(0x144);
        r->ref = f(0x150);
        r->timer = f(0x264);
        r->target = f(0x26C);
        r->boost = f(0x130);
        r->hold = f(0x134);
        r->settle = f(0x1A0);
        for (int k = 0; k < 3; ++k) {
            r->fwd[k] = f(0x30 + 4 * k);
            r->pos[k] = f(0x40 + 4 * k);
            r->cam[k] = f(0x100 + 4 * k);
        }
        r->locked = c[0x260];
        r->request = c[0x262];
        r->recentring = c[0x263];
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void camrec_row(void* camera, float step) {
    if (g_camrec_until.load(std::memory_order_relaxed) == 0.0 || !camera) return;
    std::lock_guard<std::mutex> lock(g_camrec_mu);
    const double t = camrec_now();
    if (t > g_camrec_until.load() || g_camrec_n >= g_camrec_cap) {
        camrec_flush();
        return;
    }
    CamRow& r = g_camrec[g_camrec_n];
    r.t = t;
    if (camrec_copy(static_cast<const uint8_t*>(camera), step, &r)) ++g_camrec_n;
}

void hook_follow(void* camera, float step, void* chr, void* extra) {
    if (g_cam_gain_n && g_cam_dist_k) {
        const double rate = g_camera_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
        double n = static_cast<double>(step) * rate;
        n = n < 0.02 ? 0.02 : (n > 10.0 ? 10.0 : n);
        *g_cam_gain_n = static_cast<float>(n);
        *g_cam_dist_k = static_cast<float>(1.0 - std::pow(0.9, n));
    }
    scale_follow_camera(camera, step);
    g_follow(camera, step, chr, extra);
    camrec_row(camera, step);
    if (trace_active() && camera) {
        g_cam_trace.chr = chr;
        g_cam_trace_valid.store(copy_camera_trace(static_cast<const uint8_t*>(camera), step, &g_cam_trace) ? 1 : 0,
                                std::memory_order_relaxed);
    }
}

bool patch_camera() {
    if (g_fix_camera.load(std::memory_order_relaxed) == 0) {
        LOG_INFO("Lock-on camera fix disabled by FixCamera=false");
        return true;
    }
    for (uint32_t rva : kFollowCallSites) {
        auto* site = image_rva(rva);
        int32_t disp = 0;
        std::memcpy(&disp, site + 1, sizeof(disp));
        if (site[0] != 0xE8 || site + 5 + disp != image_rva(kFollowUpdate)) {
            LOG_ERROR("Follow camera call at 0x%08X does not match this build", rva);
            return false;
        }
    }
    // The two calls sit in the camera manager's update, which Remastered's protection (Arxan) checks: it put the
    // original calls back about half a minute into play, and the fix stopped (found 2026-12-01). The update itself
    // is not checked (patch_camera_gains' sites inside it stay), and these are its only callers, so its first
    // instructions jump to hook_follow instead, and hook_follow calls a copy of them that jumps back.
    auto* entry = image_rva(kFollowUpdate);
    static const uint8_t kPrologue[6] = {0x40, 0x55, 0x53, 0x56, 0x41, 0x54};  // push rbp, rbx, rsi, r12
    if (std::memcmp(entry, kPrologue, sizeof(kPrologue)) != 0 || (reinterpret_cast<uintptr_t>(entry) & 7) != 0) {
        LOG_ERROR("Follow camera update at 0x%08X does not start as expected", kFollowUpdate);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(entry));
    if (!page) {
        LOG_ERROR("Could not allocate the follow camera stub (Win32=%lu)", GetLastError());
        return false;
    }
    // page + 0: jmp [rip+0] ; the address of hook_follow
    // page + 16: the update's first instructions ; jmp [rip+0] ; the address after them (g_follow)
    const uint8_t jump[6] = {0xFF, 0x25, 0, 0, 0, 0};
    void* target = reinterpret_cast<void*>(hook_follow);
    std::memcpy(page, jump, sizeof(jump));
    std::memcpy(page + sizeof(jump), &target, sizeof(target));
    std::memcpy(page + 16, kPrologue, sizeof(kPrologue));
    std::memcpy(page + 16 + sizeof(kPrologue), jump, sizeof(jump));
    void* resume = entry + sizeof(kPrologue);
    std::memcpy(page + 16 + sizeof(kPrologue) + sizeof(jump), &resume, sizeof(resume));
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        VirtualFree(page, 0, MEM_RELEASE);
        LOG_ERROR("Could not protect the follow camera stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 64);
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(entry + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("Follow camera stub is out of range");
        return false;
    }
    g_follow = reinterpret_cast<FollowFn>(page + 16);
    // jmp page ; nop, then the two bytes that were there, as one aligned 8-byte store (the update may be running).
    uint8_t head[8];
    std::memcpy(head, entry, sizeof(head));
    head[0] = 0xE9;
    const int32_t value = static_cast<int32_t>(rel);
    std::memcpy(head + 1, &value, sizeof(value));
    head[5] = 0x90;
    LONG64 word = 0;
    std::memcpy(&word, head, sizeof(word));
    DWORD old = 0;
    if (!VirtualProtect(entry, sizeof(head), PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the follow camera update (Win32=%lu)", GetLastError());
        return false;
    }
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(entry), word);
    FlushInstructionCache(GetCurrentProcess(), entry, sizeof(head));
    VirtualProtect(entry, sizeof(head), old, &old);
    LOG_INFO("Lock-on camera smoothing follows the frame time (the follow camera update's entry)");
    return true;
}

// Ghost replays (bloodstains, wandering ghosts), the recorder that produces them and other players' turning count in
// frames. Remastered doubled the original game's frame counts for 60 FPS:
//  * Playback: ReplayManipulator::Update (fn 0x39AA10, vtable slot 0x132FC98; rcx = manipulator, xmm1 = dt, r8 =
//    character) steps to the next recorded sample every 20 frames ([+0x278] counts down while dt > 0 and is reloaded
//    with 20; the update does nothing without replay data, [+0x270] with its sample count at +0x78): one sample per
//    1/3 s at 60 FPS, so at 120 FPS ghosts ran twice as fast.
//  * Recording: the player's PadManipulator recorder (fn 0x3976E0, slot 0x132F240; rcx = manipulator, rdx =
//    character, no dt) takes a replay sample every 20 frames ([+0x344], counted only while the character's slot
//    +0x130 answers true) and a network sample every 10 frames ([+0x238], always counted; netsample.h). At a high
//    frame rate the recorded data is too dense, so it plays back slowly for other players.
//  * Turning: each replay sample stores a twentieth of the turn to the next recorded facing (+0x260, sample loader
//    0x39AC60) and each network sample of another player a tenth of theirs (NetworkManipulator +0x2B0); the update
//    hands that amount to the character as this frame's turn (+0x20) every frame (0x39AB86; NetworkManipulator::Update
//    0x3953F0, slot 0x132ECF0, at 0x395819, on every call). Above 60 FPS ghosts and other players turned too far
//    between samples and snapped back.
//  * Moving: each replay sample also stores a twentieth of the way to the next recorded point (+0x250). Every frame
//    the update hands that step to its move function (slot 0x132FD98 = 0x39AED0), which keeps a copy at +0x70 and
//    turns the step into a stick direction and a walk or run speed (|step| * 60 against 2.5 m/s). The character
//    controller (0x379682, 0x379770) then moves the body straight by +0x70: a fixed distance per FRAME. Above 60 FPS a
//    ghost covered the segment in its first twenty frames, stopped (the update zeroes the step once the point is
//    reached) and waited for the next sample, so it moved in jerks while its walk or run animation played smoothly.
// The game's code in those functions is left as it is: Remastered's protection checks it and, for a changed byte,
// adds cheat code 0x2332 to the player status it sends to the server (measured with the diagnostics' acflags,
// acprobe.h; up to 3.6.0 FixGhosts patched nine instructions there). The four slots get wrappers that change the
// manipulator's data around the game's own update instead:
//  * the counters count whole 1/60 s ticks of real time: before the update, a counter it is about to take one off gets
//    1 - ticks added (ticks: this frame's whole 60 FPS frames, the rest carried to the next frame); after it, a counter
//    the game reloaded keeps what went past zero (at least 1: a sample a frame at most), and one it did not count down
//    gets its value back. At exactly 60 FPS this is the retail behaviour;
//  * the turn handed over (+0x20) is scaled by dt * 60 after the update (nothing in it reads +0x20 again);
//  * after the move function, the copy (+0x70) is scaled by dt * 60 when it was handed the stored step (+0x250): the
//    far-behind catch-up warp is left as it is, and the stick direction and speed still come from the unscaled step
//    (the move function reads only its argument for them). Other players' characters already move by velocity * dt.
constexpr uint32_t kReplayUpdateFn = 0x39AA10, kReplayUpdateSlot = 0x132FC98;
constexpr uint32_t kReplayMoveFn = 0x39AED0, kReplayMoveSlot = 0x132FD98;
constexpr uint32_t kPadRecordFn = 0x3976E0, kPadRecordSlot = 0x132F240;
constexpr uint32_t kNetUpdateFn = 0x3953F0, kNetUpdateSlot = 0x132ECF0;
// The game's instructions behind the fields above: checked at start-up, never written.
constexpr uint32_t kGhostPlayDec = 0x39AA6A;     // dec dword ptr [rbx+278h]
constexpr uint32_t kGhostPlayReload = 0x39AA7C;  // mov dword ptr [rbx+278h], 14h
constexpr uint32_t kGhostNetDec = 0x3976FE;      // dec dword ptr [rcx+238h]
constexpr uint32_t kGhostRecDec = 0x397739;      // dec dword ptr [rsi+344h]
constexpr uint32_t kGhostRecReload = 0x3978CE;   // mov dword ptr [rsi+344h], 14h
constexpr uint32_t kGhostNetReload = 0x397AB9;   // mov dword ptr [rsi+238h], 0Ah (the value: netsample.h)
constexpr uint32_t kGhostReplayTurn = 0x39AB77;  // movaps xmm0, [rbx+260h] (stored to [rbx+20h] at 0x39AB86)
constexpr uint32_t kGhostRemoteTurn = 0x39580B;  // movaps xmm0, [rdi+2B0h] (stored to [rdi+20h] at 0x395819)
constexpr uint32_t kGhostReplayMove = 0x39AED0;  // movaps xmm0, [rdx] ; movdqa [rcx+70h], xmm0
std::atomic<int> g_ghost_state{0};

bool write_code(uint8_t* site, const uint8_t* bytes, size_t size) {
    DWORD old = 0;
    if (!VirtualProtect(site, size, PAGE_EXECUTE_READWRITE, &old)) {
        return false;
    }
    std::memcpy(site, bytes, size);
    FlushInstructionCache(GetCurrentProcess(), site, size);
    DWORD ignored = 0;
    VirtualProtect(site, size, old, &ignored);
    return true;
}

// The player's network sample (netsample.h, D6): the reload's one writer. Every write of the reload's value is made
// under g_net_lock, so netsample_floor reads it whole (it crosses a cache line).
constexpr int kNetGameRate = 6;               // the game's own: 10 frames at 60 FPS
SRWLOCK g_net_lock = SRWLOCK_INIT;
std::atomic<int> g_net_written{0};            // the rate the reload holds through netsample_set_rate
std::atomic<int> g_net_real_time{0};          // FixGhosts' recorder wrapper counts the counter in real time
bool g_net_bad_told = false;

// Under g_net_lock: the reload's code is the game's `mov dword ptr [rsi+238h], imm32`.
bool net_reload_known(const uint8_t* site) {
    static const uint8_t kHead[6] = {0xC7, 0x86, 0x38, 0x02, 0x00, 0x00};  // mov dword ptr [rsi+238h], imm32
    return std::memcmp(site, kHead, sizeof(kHead)) == 0;
}

// Under g_net_lock. The reload's value for `rate`, in 60 FPS frames. False when the instruction is not the game's.
bool net_write_reload_locked(int rate) {
    uint8_t* site = image_rva(kGhostNetReload);
    if (!net_reload_known(site)) {
        if (!g_net_bad_told) {
            g_net_bad_told = true;
            LOG_ERROR("The player's network sample reload (0x%08X) is not the game's (left as it is)", kGhostNetReload);
        }
        return false;
    }
    if (rate < kNetGameRate) rate = kNetGameRate;
    int32_t value = static_cast<int32_t>(std::lround(60.0 / rate));
    if (value < 1) value = 1;
    int32_t old = 0;
    std::memcpy(&old, site + 6, sizeof(old));
    if (old != value && !write_code(site + 6, reinterpret_cast<const uint8_t*>(&value), sizeof(value))) return false;
    g_net_written.store(rate);
    return true;
}

// A counter the game counts down by one a call (and reloads with `mov` once it is at 0 or below), made to count this
// frame's whole 60 FPS frames instead (see the notes above).
struct Countdown {
    int32_t* counter = nullptr;
    int32_t before = 0;  // its value before the adjustment
    int32_t from = 0;    // the value the game counts down from
};

void countdown_begin(Countdown& c, int32_t* counter, int ticks) {
    c.counter = counter;
    c.before = *counter;
    c.from = c.before + 1 - ticks;
    *counter = c.from;
}

// After the game's update. MAY_SKIP: the game may not have counted it down this call; it is then as we left it and
// gets its value back. A counter counted down and not reloaded is left as the game left it (a reload is never
// mistaken for either: it comes only at 0 or below and writes 1 or more). A reload keeps the ticks of this frame after
// the one it came due at, at least 1: a counter that was already at 0 or below (a new manipulator's first call) came
// due at the frame's first tick, as the game reloads it at its first count-down. True when it reloaded.
bool countdown_end(const Countdown& c, bool may_skip) {
    const int32_t now = *c.counter;
    if (may_skip && now == c.from) {
        *c.counter = c.before;
        return false;
    }
    const int32_t left = c.from - 1;
    if (now == left || left > 0) return false;
    const int32_t overdue = c.before > 0 ? 0 : 1 - c.before;
    const int32_t carried = now + left + overdue;
    *c.counter = carried > 0 ? carried : 1;
    return true;
}

void scale_vec4(uint8_t* at, float k) {
    auto* v = reinterpret_cast<float*>(at);
    for (int i = 0; i < 4; ++i) v[i] *= k;
}

using ManipUpdateFn = void (*)(void* self, float dt, void* chr);
using ManipMoveFn = void (*)(void* self, const void* step);
using PadRecordFn = void (*)(void* self, void* chr);
// The functions the slots held (the game's, or another module's wrapper), set before a slot is replaced.
void* g_replay_update = nullptr;
void* g_replay_move = nullptr;
void* g_pad_record = nullptr;
void* g_net_update = nullptr;
std::atomic<long> g_ghost_samples[3] = {};  // diagnostics: replay samples played, recorded, network samples taken

void hook_replay_update(void* self, float dt, void* chr) {
    auto* m = static_cast<uint8_t*>(self);
    // The update's own way out: no replay data, or no samples in it (nothing counted, no turn handed over).
    const uint8_t* data = *reinterpret_cast<uint8_t* const*>(m + 0x270);
    const bool runs = data && *reinterpret_cast<const int32_t*>(data + 0x78) > 0;
    const bool counts = runs && dt > 0.0f;
    Countdown c;
    if (counts) {
        countdown_begin(c, reinterpret_cast<int32_t*>(m + 0x278), g_ghost_ticks.load(std::memory_order_relaxed));
    }
    reinterpret_cast<ManipUpdateFn>(g_replay_update)(self, dt, chr);
    if (counts && countdown_end(c, false)) g_ghost_samples[0].fetch_add(1, std::memory_order_relaxed);
    if (runs) scale_vec4(m + 0x20, g_ghost_scale.load(std::memory_order_relaxed));
}

void hook_replay_move(void* self, const void* step) {
    reinterpret_cast<ManipMoveFn>(g_replay_move)(self, step);
    auto* m = static_cast<uint8_t*>(self);
    if (step == m + 0x250) scale_vec4(m + 0x70, g_ghost_scale.load(std::memory_order_relaxed));
}

void hook_pad_record(void* self, void* chr) {
    auto* m = static_cast<uint8_t*>(self);
    const int ticks = g_ghost_ticks.load(std::memory_order_relaxed);
    Countdown net, rec;
    countdown_begin(net, reinterpret_cast<int32_t*>(m + 0x238), ticks);
    countdown_begin(rec, reinterpret_cast<int32_t*>(m + 0x344), ticks);
    reinterpret_cast<PadRecordFn>(g_pad_record)(self, chr);
    if (countdown_end(rec, true)) g_ghost_samples[1].fetch_add(1, std::memory_order_relaxed);
    if (countdown_end(net, false)) g_ghost_samples[2].fetch_add(1, std::memory_order_relaxed);
}

void hook_net_update(void* self, float dt, void* chr) {
    reinterpret_cast<ManipUpdateFn>(g_net_update)(self, dt, chr);
    scale_vec4(static_cast<uint8_t*>(self) + 0x20, g_ghost_scale.load(std::memory_order_relaxed));
}

void module_name_of(const void* address, char* out, size_t size);
bool executable_code(const void* address);

// A vtable slot's wrapper: the slot's present function (the game's, or another module's wrapper, then called in
// turn) is kept in ORIGINAL first.
bool take_slot(uint32_t slot_rva, uint32_t fn_rva, void* hook, void** original, const char* what) {
    void** slot = reinterpret_cast<void**>(image_rva(slot_rva));
    void* const in_slot = *slot;
    const bool chained = in_slot != image_rva(fn_rva);
    if (chained && !executable_code(in_slot)) {
        LOG_ERROR("FixGhosts: the %s slot 0x%08X holds neither the game's function nor code (%p)", what, slot_rva,
                  in_slot);
        return false;
    }
    *original = in_slot;
    if (!patch_pointer(slot, hook)) {
        *original = nullptr;
        LOG_ERROR("FixGhosts: could not replace the %s slot 0x%08X (Win32=%lu)", what, slot_rva, GetLastError());
        return false;
    }
    if (chained) {
        char other[MAX_PATH] = {};
        module_name_of(in_slot, other, sizeof(other));
        LOG_INFO("FixGhosts: the %s slot was already replaced by %s; ours runs in front of it and calls it", what,
                 other);
    }
    return true;
}

void give_slot_back(uint32_t slot_rva, void* original) {
    void** slot = reinterpret_cast<void**>(image_rva(slot_rva));
    if (original && *slot != original) patch_pointer(slot, original);
}

bool patch_ghosts() {
    static const uint8_t kPlayDec[6] = {0xFF, 0x8B, 0x78, 0x02, 0x00, 0x00};
    static const uint8_t kPlayReload[10] = {0xC7, 0x83, 0x78, 0x02, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00};
    static const uint8_t kNetDec[6] = {0xFF, 0x89, 0x38, 0x02, 0x00, 0x00};
    static const uint8_t kRecDec[6] = {0xFF, 0x8E, 0x44, 0x03, 0x00, 0x00};
    static const uint8_t kRecReload[10] = {0xC7, 0x86, 0x44, 0x03, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00};
    static const uint8_t kNetReload[6] = {0xC7, 0x86, 0x38, 0x02, 0x00, 0x00};  // any value: netsample_set_rate
    // The turn's load, the call setup and the store to +0x20 (0x39AB77..0x39AB8B, 0x39580B..0x39581E).
    static const uint8_t kReplayTurn[20] = {0x0F, 0x28, 0x83, 0x60, 0x02, 0x00, 0x00, 0x48, 0x8D, 0x54,
                                            0x24, 0x20, 0x48, 0x8B, 0xCF, 0x66, 0x0F, 0x7F, 0x43, 0x20};
    static const uint8_t kRemoteTurn[19] = {0x0F, 0x28, 0x87, 0xB0, 0x02, 0x00, 0x00, 0x48, 0x8D, 0x55,
                                            0xB7, 0x49, 0x8B, 0xCF, 0x66, 0x0F, 0x7F, 0x47, 0x20};
    static const uint8_t kReplayMove[8] = {0x0F, 0x28, 0x02, 0x66, 0x0F, 0x7F, 0x41, 0x70};
    static const uint8_t kSampleCount[4] = {0x8B, 0x41, 0x78, 0xC3};  // 0x413890: mov eax, [rcx+78h] ; ret
    struct Check {
        uint32_t rva;
        const uint8_t* bytes;
        size_t size;
    };
    const Check checks[] = {{kGhostPlayDec, kPlayDec, sizeof(kPlayDec)},
                            {kGhostPlayReload, kPlayReload, sizeof(kPlayReload)},
                            {kGhostNetDec, kNetDec, sizeof(kNetDec)},
                            {kGhostRecDec, kRecDec, sizeof(kRecDec)},
                            {kGhostRecReload, kRecReload, sizeof(kRecReload)},
                            {kGhostNetReload, kNetReload, sizeof(kNetReload)},
                            {kGhostReplayTurn, kReplayTurn, sizeof(kReplayTurn)},
                            {kGhostRemoteTurn, kRemoteTurn, sizeof(kRemoteTurn)},
                            {kGhostReplayMove, kReplayMove, sizeof(kReplayMove)},
                            {0x413890, kSampleCount, sizeof(kSampleCount)}};
    for (const Check& c : checks) {
        if (std::memcmp(image_rva(c.rva), c.bytes, c.size) != 0) {
            LOG_ERROR("Ghost replay code at 0x%08X does not match this build", c.rva);
            return false;
        }
    }
    g_ghost_tick_rest = 0.0;
    g_ghost_ticks.store(1, std::memory_order_relaxed);
    g_ghost_scale.store(1.0f, std::memory_order_relaxed);
    g_ghost_on = true;
    const bool ok = take_slot(kReplayUpdateSlot, kReplayUpdateFn, reinterpret_cast<void*>(&hook_replay_update),
                              &g_replay_update, "ghost replay update") &&
                    take_slot(kReplayMoveSlot, kReplayMoveFn, reinterpret_cast<void*>(&hook_replay_move),
                              &g_replay_move, "ghost replay move") &&
                    take_slot(kPadRecordSlot, kPadRecordFn, reinterpret_cast<void*>(&hook_pad_record), &g_pad_record,
                              "replay recorder") &&
                    take_slot(kNetUpdateSlot, kNetUpdateFn, reinterpret_cast<void*>(&hook_net_update), &g_net_update,
                              "other players' update");
    if (!ok) {
        give_slot_back(kPadRecordSlot, g_pad_record);
        give_slot_back(kReplayMoveSlot, g_replay_move);
        give_slot_back(kReplayUpdateSlot, g_replay_update);
        g_ghost_on = false;
        LOG_ERROR("Could not hook the ghost replay counters");
        return false;
    }
    g_net_real_time.store(1);
    LOG_INFO("Ghost replays and the replay recorder follow real time (sample every 1/3 s, network sample every 1/6 s); "
             "ghosts move evenly between samples; ghosts and other players turn at the original speed (the "
             "manipulators' slots 0x%08X 0x%08X 0x%08X 0x%08X; their code is left as it is)",
             kReplayUpdateSlot, kReplayMoveSlot, kPadRecordSlot, kNetUpdateSlot);
    return true;
}

// Graze probe (Trace only). The sprint graze check (fn 0x379B10, rcx = move control; reached by a tail
// jump from 0x320870, so the return address on the stack is that function's caller) is entered through a
// stub that records each call per move control for the trace: caller, thread, the speed it is about to
// test and the multiplier [mc+0x1B8] it starts from.
constexpr uint32_t kGrazeEntry = 0x379B10;  // push rbx; sub rsp,20h; mov rax,[rcx+10h]; mov rbx,rcx (13 bytes)
struct GrazeSlot {
    std::atomic<const void*> mc{nullptr};
    GrazeTrace data;
};
GrazeSlot g_graze_slots[64];

void graze_probe(const uint8_t* mc, const uint8_t* ret) {
    GrazeSlot& slot = g_graze_slots[(reinterpret_cast<uintptr_t>(mc) >> 4) & 63];
    if (slot.mc.load(std::memory_order_relaxed) != mc) {
        slot.mc.store(mc, std::memory_order_relaxed);
        slot.data = GrazeTrace();
    }
    GrazeTrace& d = slot.data;
    const unsigned i = d.calls < 2 ? d.calls : 1;
    ++d.calls;
    if (d.calls > 2) {
        return;  // keep the first two
    }
    d.caller[i] = static_cast<unsigned>(ret - g_image);
    d.thread[i] = GetCurrentThreadId();
    __try {
        const uint8_t* phys = *reinterpret_cast<uint8_t* const*>(mc + 0x28);
        const float* cur = reinterpret_cast<const float*>(phys + 0x10);
        const float* prev = reinterpret_cast<const float*>(phys + 0x20);
        const float dx = cur[0] - prev[0], dy = cur[1] - prev[1], dz = cur[2] - prev[2];
        const float dt = g_frame_dt.load(std::memory_order_relaxed);
        d.speed[i] = std::sqrt(dx * dx + dy * dy + dz * dz) / (dt > 0.0f ? dt : 1.0f);
        d.mul[i] = *reinterpret_cast<const float*>(mc + 0x1B8);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        d.speed[i] = -2.0f;
    }
}

bool patch_graze_probe() {
    auto* entry = image_rva(kGrazeEntry);
    static constexpr uint8_t kPrologue[13] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48,
                                              0x8B, 0x41, 0x10, 0x48, 0x8B, 0xD9};
    if (std::memcmp(entry, kPrologue, sizeof(kPrologue)) != 0) {
        LOG_ERROR("Graze check prologue does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(entry));
    if (!page) {
        LOG_ERROR("Could not allocate the graze probe stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    // rsp is 8 mod 16 here; push rcx + 20h of shadow space keeps the call aligned.
    for (uint8_t b : {0x51}) e.b(b);                                   // push rcx
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x20}) e.b(b);                 // sub rsp, 20h
    for (uint8_t b : {0x48, 0x8B, 0x54, 0x24, 0x28}) e.b(b);           // mov rdx, [rsp+28h] (return address)
    e.b(0x48); e.b(0xB8);                                              // mov rax, graze_probe
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&graze_probe));
    e.b(0xFF); e.b(0xD0);                                              // call rax
    for (uint8_t b : {0x48, 0x83, 0xC4, 0x20}) e.b(b);                 // add rsp, 20h
    e.b(0x59);                                                         // pop rcx
    for (uint8_t b : kPrologue) e.b(b);                                // the original prologue
    e.b(0xE9);                                                         // jmp back
    const size_t back = e.imm32();
    e.fix32(back, entry + sizeof(kPrologue));
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the graze probe stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    uint8_t patch[13];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const auto rel = static_cast<int32_t>(page - (entry + 5));
    std::memcpy(patch + 1, &rel, 4);
    if (!write_code(entry, patch, sizeof(patch))) {
        LOG_ERROR("Could not patch the graze check entry");
        return false;
    }
    LOG_INFO("Graze probe active (trace columns gz_*)");
    return true;
}

// Lock-on body turn. With a target locked, TurnAnim and WalkAnim_Twist turn the Upper_Root,
// Lower_Root, Spine, Spine1 and Head bones toward it through bone rotation controllers. Each
// controller's update (fn 0x4425D0; rcx = controller, rdx = out, xmm2 = dt, r9 = pose) moves its
// current angle [+0x24] toward the target [+0x20] by the blend weight [+0x30] once per frame, with no
// frame time (0.6 for the roots while turning, 0.2 head, 0.1 spine: the original game's 30 FPS
// values, kept unchanged, so retail Remastered already turns twice as fast as the original). For the
// duration of each update the weight is replaced by the one that does the same over this frame's
// time: 1 - (1 - w) ^ (dt * 60), or dt * 30 with LockOnPtdeSpeed.
constexpr uint32_t kBoneUpdateRva = 0x4425D0;
using BoneUpdateFn = void* (*)(void* controller, void* out, float dt, void* pose);
BoneUpdateFn g_bone_update = nullptr;
std::atomic<int> g_turn_state{0};

void* hook_bone_update(void* controller, void* out, float dt, void* pose) {
    auto* gain = reinterpret_cast<float*>(static_cast<uint8_t*>(controller) + 0x30);
    const float saved = *gain;
    if (!(saved > 0.0f) || saved >= 1.0f) {
        return g_bone_update(controller, out, dt, pose);
    }
    float step = dt;
    if (!(step > 0.0f) || step > 0.25f) {
        step = current_step();
    }
    const double rate = g_camera_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    double n = static_cast<double>(step) * rate;
    if (n < 0.01) {
        n = 0.01;
    }
    if (n > 8.0) {
        n = 8.0;
    }
    *gain = static_cast<float>(1.0 - std::pow(1.0 - static_cast<double>(saved), n));
    void* result = g_bone_update(controller, out, dt, pose);
    *gain = saved;
    return result;
}

bool patch_turn() {
    // mov r11,rsp ; push rbp ; push rbx ; push rsi ; push r14 ; lea rbp,[r11-68h] ; sub rsp,148h
    static const uint8_t kExpect[19] = {0x4C, 0x8B, 0xDC, 0x55, 0x53, 0x56, 0x41, 0x56, 0x49, 0x8D,
                                        0x6B, 0x98, 0x48, 0x81, 0xEC, 0x48, 0x01, 0x00, 0x00};
    uint8_t* site = image_rva(kBoneUpdateRva);
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("Bone rotation controller update does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the bone update stub (Win32=%lu)", GetLastError());
        return false;
    }
    // page+0: jmp [rip+0] ; hook      page+16: the stolen bytes, then jmp [rip+0] ; site+19
    const uint64_t hook = reinterpret_cast<uint64_t>(&hook_bone_update);
    const uint64_t resume = reinterpret_cast<uint64_t>(site + sizeof(kExpect));
    page[0] = 0xFF;
    page[1] = 0x25;
    std::memset(page + 2, 0, 4);
    std::memcpy(page + 6, &hook, 8);
    std::memcpy(page + 16, site, sizeof(kExpect));
    uint8_t* back = page + 16 + sizeof(kExpect);
    back[0] = 0xFF;
    back[1] = 0x25;
    std::memset(back + 2, 0, 4);
    std::memcpy(back + 6, &resume, 8);
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("Could not make the bone update stub executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 64);
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("Bone update stub is out of range");
        return false;
    }
    g_bone_update = reinterpret_cast<BoneUpdateFn>(page + 16);
    uint8_t jump[sizeof(kExpect)];
    std::memset(jump, 0x90, sizeof(jump));
    jump[0] = 0xE9;
    const auto value = static_cast<int32_t>(rel);
    std::memcpy(jump + 1, &value, 4);
    if (!write_code(site, jump, sizeof(jump))) {
        LOG_ERROR("Could not patch the bone rotation controller update");
        return false;
    }
    LOG_INFO("Lock-on body turn (bone rotation blend) follows the frame time (%s speed)",
             g_camera_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered 60 FPS");
    return true;
}

// Besides the two weights above, ChrFollowCam::Update blends several more values toward a target by
// a weight once per frame, read from the camera (rsi) at the point of use (the same values as the
// original game, which ran them at 30 FPS):
//   [+0x1C0] / [+0x1C4]  look-at point toward its target while locked on (0.4 / 0.3)
//   [+0x1A4] / [+0x1B0]  the same with no lock-on (0.1 / 0.03; +0x1A4 itself eases toward +0x1A8)
//   [+0x190]             pivot following the character (0.1; eases toward +0x194)
//   [+0x1A0]             yaw settling back to the reference yaw (0.3): not a weight but the share of the gap it
//                        keeps, yaw = ref + (yaw - ref) * [+0x1A0] (0x238A42). A kept share k over n frames is
//                        k^n; up to 3.2.0 it got 1 - (1 - k)^n like the weights, the same at n = 1 and far less
//                        kept above it (at 240 FPS 0.09 a frame instead of 0.74), so the settle ran several times
//                        faster than the game's own. PTDE has the same (src/ptde/camera.cpp, kept_thunk).
//   [+0x238]             automatic turn toward the walking direction (0.06)
//   [+0x288]             stick input smoothing
//   [+0x320]             camera parameter changes: distance, height, look-at offset, FOV (0.05)
// and the constant 0.1 loaded at 0x236F10 eases the camera distance [+0x184] toward [+0x188].
// None use the frame time, so a lock-on pan (yaw/pitch weight AND look-at weights) still finished
// early with only the first two scaled. Each load is redirected through a stub that computes
// 1 - (1 - w)^n with the x87 unit (no general or vector register other than the destination
// changes) and then performs the original instruction on that value.
//   [+0x130]             boost of the look-at weights: the camera position follows its target by
//                        w + (1 - w) * [+0x130] a frame (0x239931). Turning the camera with the stick or
//                        mouse sets it to 1; it holds for [+0x1D8] (2 s) and then fades out over [+0x1DC]
//                        (1 s), in real time, also after locking on. With only w scaled, the boost was
//                        applied whole every frame, so for those seconds the camera followed several
//                        times faster than it should above 60 FPS. Scaled the same way, the combined
//                        weight is exactly 1 - ((1 - w)(1 - [+0x130]))^n.
constexpr uint32_t kCamGainSites[] = {0x2396B7, 0x2396C1, 0x2396D5, 0x2396DF, 0x237708, 0x238A42, 0x238894, 0x238982,
                                      0x238316, 0x238341, 0x236DF3, 0x236E1C, 0x236E41, 0x236E89, 0x236EEA, 0x239943};
constexpr uint32_t kCamDistSite = 0x236F10;  // mulss xmm1, dword ptr [rip+disp] (0.1)
constexpr uint32_t kCamKeptShare = 0x1A0;    // the yaw settle: a kept share of the gap, scaled as k^n

// Decodes `F3 [REX] 0F 10|59 modrm(10 reg 110) disp32` (movss/mulss xmmN, [rsi+disp32]).
bool decode_cam_gain_load(const uint8_t* p, size_t* size, uint8_t* op, int* reg, uint32_t* disp) {
    size_t i = 0;
    if (p[i++] != 0xF3) {
        return false;
    }
    int rex_r = 0;
    if (p[i] == 0x44) {
        rex_r = 8;
        ++i;
    }
    if (p[i++] != 0x0F) {
        return false;
    }
    *op = p[i++];
    if (*op != 0x10 && *op != 0x59) {
        return false;
    }
    const uint8_t modrm = p[i++];
    if ((modrm & 0xC7) != 0x86) {  // mod = 10, rm = 110 (rsi)
        return false;
    }
    *reg = ((modrm >> 3) & 7) + rex_r;
    std::memcpy(disp, p + i, 4);
    i += 4;
    *size = i;
    return true;
}

bool patch_camera_gains() {
    struct Site {
        uint8_t* at;
        size_t size;
        uint8_t op;
        int reg;
        uint32_t disp;
    };
    Site sites[sizeof(kCamGainSites) / sizeof(kCamGainSites[0])];
    size_t count = 0;
    for (uint32_t rva : kCamGainSites) {
        Site s{};
        s.at = image_rva(rva);
        if (!decode_cam_gain_load(s.at, &s.size, &s.op, &s.reg, &s.disp) || s.disp < 0x130 || s.disp > 0x330) {
            LOG_ERROR("Camera gain load at 0x%08X does not match this build", rva);
            return false;
        }
        sites[count++] = s;
    }
    uint8_t* dist = image_rva(kCamDistSite);  // mulss xmm1 (modrm 0x0D)
    if (!rip_mulss_is(dist, 0.1f, 0x0D)) {
        LOG_ERROR("Camera distance smoothing at 0x%08X does not match this build", kCamDistSite);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(sites[0].at));
    if (!page) {
        LOG_ERROR("Could not allocate the camera gain stubs (Win32=%lu)", GetLastError());
        return false;
    }
    auto* n_slot = reinterpret_cast<float*>(page + 0xF00);
    auto* value_slot = reinterpret_cast<float*>(page + 0xF04);
    auto* dist_slot = reinterpret_cast<float*>(page + 0xF08);
    *n_slot = 1.0f;
    *dist_slot = 0.1f;
    uint8_t* stubs[sizeof(kCamGainSites) / sizeof(kCamGainSites[0])] = {};
    uint8_t* p = page;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) {
            *p++ = b;
        }
    };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };
    auto emit_rel = [&](const void* target) {  // rel32 to `target`, measured from the end of this field
        emit32(static_cast<uint32_t>(static_cast<const uint8_t*>(target) - (p + 4)));
    };
    for (size_t k = 0; k < count; ++k) {
        const Site& s = sites[k];
        stubs[k] = p;
        emit({0x9C});                                        // pushfq
        emit({0x83, 0xBE});                                  // cmp dword ptr [rsi+disp], 0
        emit32(s.disp);
        emit({0x00});
        emit({0x7E, 0x00});                                  // jle raw (patched below)
        uint8_t* jle = p - 1;
        emit({0x81, 0xBE});                                  // cmp dword ptr [rsi+disp], 1.0f
        emit32(s.disp);
        emit32(0x3F800000);
        emit({0x7D, 0x00});                                  // jge raw (patched below)
        uint8_t* jge = p - 1;
        const bool kept = s.disp == kCamKeptShare;           // k^n instead of 1 - (1 - w)^n
        emit({0xD9, 0x05});                                  // fld dword ptr [n]
        emit_rel(n_slot);
        if (kept) {
            emit({0xD9, 0x86});                              // fld dword ptr [rsi+disp]    k, n
            emit32(s.disp);
        } else {
            emit({0xD9, 0xE8});                              // fld1
            emit({0xD8, 0xA6});                              // fsub dword ptr [rsi+disp]   1 - w, n
            emit32(s.disp);
        }
        emit({0xD9, 0xF1});                                  // fyl2x                      y = n log2(1 - w) (or k)
        emit({0xD9, 0xC0});                                  // fld st(0)
        emit({0xD9, 0xFC});                                  // frndint                    i, y
        emit({0xD9, 0xC9});                                  // fxch st(1)                 y, i
        emit({0xD8, 0xE1});                                  // fsub st(0), st(1)          f, i
        emit({0xD9, 0xF0});                                  // f2xm1
        emit({0xD9, 0xE8});                                  // fld1
        emit({0xDE, 0xC1});                                  // faddp st(1), st(0)         2^f, i
        emit({0xD9, 0xFD});                                  // fscale                     2^y, i
        emit({0xDD, 0xD9});                                  // fstp st(1)                 (1 - w)^n (or k^n)
        if (!kept) {
            emit({0xD9, 0xE0});                              // fchs
            emit({0xD9, 0xE8});                              // fld1
            emit({0xDE, 0xC1});                              // faddp st(1), st(0)         1 - (1 - w)^n
        }
        emit({0xD9, 0x1D});                                  // fstp dword ptr [value]
        emit_rel(value_slot);
        emit({0x9D});                                        // popfq
        emit({0xF3});                                        // op xmmN, dword ptr [value]
        if (s.reg >= 8) {
            emit({0x44});
        }
        emit({0x0F, s.op, static_cast<uint8_t>(0x05 | ((s.reg & 7) << 3))});
        emit_rel(value_slot);
        emit({0xE9});                                        // jmp back
        emit_rel(s.at + s.size);
        uint8_t* raw = p;
        *jle = static_cast<uint8_t>(raw - (jle + 1));
        *jge = static_cast<uint8_t>(raw - (jge + 1));
        emit({0x9D});                                        // raw: popfq, the original instruction, jmp back
        std::memcpy(p, s.at, s.size);
        p += s.size;
        emit({0xE9});
        emit_rel(s.at + s.size);
    }
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not make the camera gain stubs executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    for (size_t k = 0; k < count; ++k) {
        const Site& s = sites[k];
        uint8_t jump[16];
        std::memset(jump, 0x90, sizeof(jump));
        jump[0] = 0xE9;
        const auto rel = static_cast<int32_t>(stubs[k] - (s.at + 5));
        std::memcpy(jump + 1, &rel, 4);
        if (!write_code(s.at, jump, s.size)) {
            LOG_ERROR("Could not patch the camera gain load at %p", s.at);
            return false;
        }
    }
    g_cam_dist_k = dist_slot;
    g_cam_gain_n = n_slot;
    if (!write_disp32(dist + 4, dist + 8, dist_slot)) {
        LOG_ERROR("Could not retarget the camera distance smoothing");
        return false;
    }
    LOG_INFO("Follow camera: %u more blend weights follow the frame time (look-at, pivot, yaw settle, auto turn, "
             "stick, parameter changes, distance, look-at boost after turning the camera)",
             static_cast<unsigned>(count) + 1);
    return true;
}

// Constants that stand for one 60 FPS frame, loaded straight from .rdata by code that runs once per
// frame. Remastered changed them from the original game's 30 FPS values (1/30 -> 1/60, 30 -> 60), which
// is how they were found, but nothing scales them with the frame time. Each load's rip-relative operand
// is retargeted at a cell in a page next to the image that apply_frame_step rewrites every frame:
//   timers (FixTimers)
//     ChrWepEnchantSlot (vtable slot 4, 0x3C3260): weapon buff glow fades in and out by 1/60 a frame
//     ragdoll blend-in (0x2B5030): [+0x180] rises by 1/60 a frame to 1.0 (one second at 60 FPS)
//     load queue (0x59E300): [+0x13C] counts down by 1/60 a frame
//     ObjShineTreasureSlot (vtable slot 4, 0x31AC30): item glow fades by [+0x28] / 60 a frame. The original game has the
//     same 60 (0xE85380), two seconds at its 30 FPS; Remastered kept it and took one. Here it is the original's two
//   smoothing (FixSmoothing)
//     ChrFollowCam::Update: the pivot [+0x190] eases toward [+0x194] and [+0x1A4] toward [+0x1A8] by
//     1/60 of the gap a frame (the original game used 1/30 at 30 FPS)
//   velocities (FixVelocity)
//     ragdoll driver (0x2B5FD0): the root body gets an impulse of mass * 60 * (pose - position) every update
//     (the motion's applyLinearImpulse, call [rax+0B0h]: it ADDS 60 * the gap to the velocity). At 60 FPS that is
//     3600 * the gap per second; 1.3.0 to 2.0.0 used 1 / frame time and 2.1.0 kept 60 per update, 4 times that at
//     240 FPS, so bodies loading in were pulled to their pose instead of dropping and characters touching them were
//     flung. The cell is 3600 * frame time (60 at 60 FPS), and 1 / frame time below 60 FPS, where more would pass
//     the pose (PTDE: src/ptde/fixes.cpp)
//     3D sound sources (0x3C6E70, 0x3C7520): velocity = (position - last frame's position) * 60, which
//     FMOD uses for the Doppler shift
// At exactly 60 FPS every cell but the item glow's equals the game's own constant.
struct FrameConstSite {
    uint32_t rva;
    uint8_t prefix[4];  // opcode bytes before the disp32
    uint8_t prefix_len;
    uint8_t length;     // instruction length (the disp32 is relative to its end)
    float original;     // the value the game's operand points at
    int cell;
    int group;          // 0 timers, 1 smoothing, 2 velocity
};
constexpr float k60 = 60.0f;
constexpr float k1_60 = 1.0f / 60.0f;
constexpr FrameConstSite kFrameConstSites[] = {
    {0x3C3337, {0xF3, 0x0F, 0x58, 0x05}, 4, 8, k1_60, kCellDt, 0},     // addss xmm0, [1/60]  enchant fade in
    {0x3C3357, {0xF3, 0x0F, 0x5C, 0x05}, 4, 8, k1_60, kCellDt, 0},     // subss xmm0, [1/60]  enchant fade out
    {0x2B515D, {0xF3, 0x0F, 0x58, 0x05}, 4, 8, k1_60, kCellDt, 0},     // addss xmm0, [1/60]  ragdoll blend-in
    {0x59E64F, {0xF3, 0x0F, 0x5C, 0x0D}, 4, 8, k1_60, kCellDt, 0},     // subss xmm1, [1/60]  load queue countdown
    {0x31AC81, {0xF3, 0x0F, 0x5E, 0x05}, 4, 8, k60, kCellGlowDiv, 0},  // divss xmm0, [60]    treasure glow fade in
    {0x31AE07, {0xF3, 0x0F, 0x5E, 0x05}, 4, 8, k60, kCellGlowDiv, 0},  // divss xmm0, [60]    treasure glow fade out
    {0x239641, {0xF3, 0x0F, 0x59, 0x0D}, 4, 8, k1_60, kCellEase, 1},   // mulss xmm1, [1/60]  camera pivot ease
    {0x239669, {0xF3, 0x0F, 0x59, 0x0D}, 4, 8, k1_60, kCellEase, 1},   // mulss xmm1, [1/60]  camera look-at ease
    {0x2B60D6, {0xF3, 0x0F, 0x59, 0x05}, 4, 8, k60, kCellRagdollGain, 2},  // mulss xmm0, [60]  ragdoll driver
    {0x3C7067, {0x0F, 0x28, 0x05}, 3, 7, k60, kCellInvDtVec, 2},       // movaps xmm0, [60 x4] sound velocity
    {0x3C76F5, {0x0F, 0x28, 0x05}, 3, 7, k60, kCellInvDtVec, 2},       // movaps xmm0, [60 x4] sound velocity
};
std::atomic<int> g_frame_const_state{0};

bool patch_frame_constants() {
    const bool group_on[3] = {g_fix_timers.load(std::memory_order_relaxed) != 0,
                              g_fix_smoothing.load(std::memory_order_relaxed) != 0,
                              g_fix_velocity.load(std::memory_order_relaxed) != 0};
    if (!group_on[0] && !group_on[1] && !group_on[2]) {
        LOG_INFO("Frame constants left alone (FixTimers, FixSmoothing and FixVelocity are false)");
        return true;
    }
    // Check every site first, so the build either gets all of a group or none of it.
    for (const FrameConstSite& s : kFrameConstSites) {
        const uint8_t* site = image_rva(s.rva);
        if (std::memcmp(site, s.prefix, s.prefix_len) != 0) {
            LOG_ERROR("Frame constant load at 0x%08X does not match this build", s.rva);
            return false;
        }
        int32_t disp = 0;
        std::memcpy(&disp, site + s.prefix_len, sizeof(disp));
        const auto* value = reinterpret_cast<const float*>(site + s.length + disp);
        const int lanes = s.cell == kCellInvDtVec ? 4 : 1;
        for (int i = 0; i < lanes; ++i) {
            if (std::fabs(value[i] - s.original) > s.original * 1e-5f) {
                LOG_ERROR("Frame constant at 0x%08X reads %.6f, expected %.6f", s.rva, value[i], s.original);
                return false;
            }
        }
    }
    auto* page = static_cast<float*>(alloc_near(image_rva(kFrameConstSites[0].rva)));
    if (!page) {
        LOG_ERROR("Could not allocate the frame constants page (Win32=%lu)", GetLastError());
        return false;
    }
    g_frame_cells = page;
    write_frame_cells(current_step());
    int done = 0;
    for (const FrameConstSite& s : kFrameConstSites) {
        if (!group_on[s.group]) {
            continue;
        }
        uint8_t* site = image_rva(s.rva);
        if (!write_disp32(site + s.prefix_len, site + s.length, page + s.cell)) {
            LOG_ERROR("Could not retarget the frame constant at 0x%08X", s.rva);
            return false;
        }
        ++done;
    }
    LOG_INFO("Frame constants follow the frame time: %d loads (timers=%d smoothing=%d velocity=%d)", done,
             group_on[0], group_on[1], group_on[2]);
    return true;
}

// Script garbage collection (FixScriptMemory). The enemy AI (AiLuaMan) and a second script state run
// on Lua 5.0 with the collector's own trigger switched off: FromSoft's luaC_checkGC needs a non-zero
// GCthreshold, lua_open leaves it at 0 and a collection never raises it. The game instead collects
// each state in full on a countdown driven by the simulation step:
//   fn 0x5AD550 (AiLuaMan): [+0x10] -= step; at 0 it is reset to 0.5 s and the AI state is collected
//   fn 0x4AEF30 (the other state): [+0x80] -= step; at 0 it is reset to 1 s and that state is collected
// Retail always stepped 1/60, so that was every 30 and 60 frames, and the scripts make their garbage
// every frame (the AI runs from the character update). At 360 FPS a 0.5 s countdown let six times as
// much garbage pile up between collections. In a crowded area the AI's script heap filled, an
// allocation in lua_newuserdata failed, and the memory error, which nothing catches, made the game
// call exit(1). The v1.6.0 crash reports show that exit as a pure virtual call in a worker thread:
// the exit had already destroyed the static heaps that thread was still using.
// Each countdown now takes at least 1/60 a frame: a collection at least every 30 / 60 frames as in
// retail, and still every 0.5 / 1 s of real time below 60 FPS.
struct ScriptGcSite {
    uint32_t rva;            // movss xmm2, [rcx + timer] ; xorps xmm0, xmm0 ; subss xmm2, xmm1
    uint8_t code[15];
    uint8_t length;          // bytes replaced (the three instructions)
    uint8_t load_length;     // the movss
    const char* what;
};
constexpr ScriptGcSite kScriptGcSites[] = {
    {0x5AD550, {0xF3, 0x0F, 0x10, 0x51, 0x10, 0x0F, 0x57, 0xC0, 0xF3, 0x0F, 0x5C, 0xD1}, 12, 5, "AI scripts, 0.5 s"},
    {0x4AEF34, {0xF3, 0x0F, 0x10, 0x91, 0x80, 0x00, 0x00, 0x00, 0x0F, 0x57, 0xC0, 0xF3, 0x0F, 0x5C, 0xD1}, 15, 8,
     "other scripts, 1 s"},
};
std::atomic<int> g_script_gc_state{0};

bool patch_script_gc() {
    for (const ScriptGcSite& s : kScriptGcSites) {
        if (std::memcmp(image_rva(s.rva), s.code, s.length) != 0) {
            LOG_ERROR("Script collection countdown at 0x%08X does not match this build", s.rva);
            return false;
        }
    }
    auto* page = static_cast<uint8_t*>(alloc_near(image_rva(kScriptGcSites[0].rva)));
    if (!page) {
        LOG_ERROR("Could not allocate the script collection stubs (Win32=%lu)", GetLastError());
        return false;
    }
    auto* min_step = reinterpret_cast<float*>(page + 0x800);
    *min_step = 1.0f / 60.0f;
    uint8_t* stubs[2] = {};
    size_t offset = 0;
    for (size_t i = 0; i < 2; ++i) {
        const ScriptGcSite& s = kScriptGcSites[i];
        uint8_t* site = image_rva(s.rva);
        CaveEmitter e{page + offset};
        e.put(site, s.load_length);                    // movss xmm2, [rcx + timer]
        for (uint8_t b : {0xF3, 0x0F, 0x10, 0x05}) e.b(b);  // movss xmm0, [rip + min_step]
        const size_t step = e.imm32();
        e.fix32(step, min_step);
        for (uint8_t b : {0xF3, 0x0F, 0x5F, 0xC1}) e.b(b);  // maxss xmm0, xmm1
        for (uint8_t b : {0xF3, 0x0F, 0x5C, 0xD0}) e.b(b);  // subss xmm2, xmm0
        for (uint8_t b : {0x0F, 0x57, 0xC0}) e.b(b);        // xorps xmm0, xmm0
        e.b(0xE9);                                          // jmp back (comiss xmm0, xmm2)
        const size_t back = e.imm32();
        e.fix32(back, site + s.length);
        stubs[i] = page + offset;
        offset += (e.len + 15) & ~size_t{15};
    }
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the script collection stubs (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    for (size_t i = 0; i < 2; ++i) {
        const ScriptGcSite& s = kScriptGcSites[i];
        uint8_t* site = image_rva(s.rva);
        uint8_t patch[15];
        std::memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE9;
        const auto rel = static_cast<int32_t>(stubs[i] - (site + 5));
        std::memcpy(patch + 1, &rel, 4);
        if (!write_code(site, patch, s.length)) {
            LOG_ERROR("Could not patch the script collection countdown at 0x%08X", s.rva);
            return false;
        }
    }
    LOG_INFO("Script garbage collection runs at least every 30 / 60 frames, as at 60 FPS (%s; %s)",
             kScriptGcSites[0].what, kScriptGcSites[1].what);
    return true;
}

// Script memory for the heartbeat line: the bytes each Lua state has allocated (global_State nblocks),
// lowest and highest seen since the last heartbeat. The low is close to the live data after a
// collection, the high to what piles up before one. Sampled once per simulation step.
//   AiLuaMan = [[0x1C82508] + 0x17E8], the other state's manager = [[0x1C7B1B0] + 8];
//   DLLua = [manager + 8], lua_State = [DLLua + 0x30], global_State = [L + 0x20], nblocks = [G + 0x3C].
constexpr uint32_t kAiLuaManGlobal = 0x1C82508;
constexpr uint32_t kOtherLuaGlobal = 0x1C7B1B0;
struct ScriptMemory {
    std::atomic<uint32_t> low{UINT32_MAX};
    std::atomic<uint32_t> high{0};
};
ScriptMemory g_ai_script_memory;
ScriptMemory g_other_script_memory;

uint8_t* script_state(uint32_t global_rva, size_t manager_offset) {
    const uintptr_t root = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(image_rva(global_rva)));
    if (!root) {
        return nullptr;
    }
    const uintptr_t manager = safe_value<uintptr_t>(root + manager_offset);
    if (!manager) {
        return nullptr;
    }
    const uintptr_t lua = safe_value<uintptr_t>(manager + 8);
    return lua ? reinterpret_cast<uint8_t*>(safe_value<uintptr_t>(lua + 0x30)) : nullptr;
}

bool script_bytes(const uint8_t* state, uint32_t* bytes) {
    if (!state) {
        return false;
    }
    const uintptr_t global = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(state) + 0x20);
    return global && safe_get(global + 0x3C, bytes);
}

void sample_script(ScriptMemory& m, uint32_t global_rva, size_t manager_offset) {
    uint32_t bytes = 0;
    if (!script_bytes(script_state(global_rva, manager_offset), &bytes)) {
        return;
    }
    if (bytes < m.low.load(std::memory_order_relaxed)) {
        m.low.store(bytes, std::memory_order_relaxed);
    }
    if (bytes > m.high.load(std::memory_order_relaxed)) {
        m.high.store(bytes, std::memory_order_relaxed);
    }
}

void sample_script_memory() {
    sample_script(g_ai_script_memory, kAiLuaManGlobal, 0x17E8);
    sample_script(g_other_script_memory, kOtherLuaGlobal, 8);
}

// "AI 3.10-4.20" (MB, low-high since the last call), or "-" when nothing was sampled.
void take_script_memory(ScriptMemory& m, char* out, size_t size) {
    const uint32_t low = m.low.exchange(UINT32_MAX, std::memory_order_relaxed);
    const uint32_t high = m.high.exchange(0, std::memory_order_relaxed);
    if (low == UINT32_MAX) {
        std::snprintf(out, size, "-");
        return;
    }
    std::snprintf(out, size, "%.2f-%.2f", low / 1048576.0, high / 1048576.0);
}

// Diagnostic: a script error that nothing catches. Lua 5.0's luaD_throw (fn 0xDD28B0) calls the panic
// function and then exit(1) when the state has no error handler ([L + 0x90] = 0), and the game closes
// with no message of its own (see patch_script_gc). The 7 bytes at the start of that path
// (mov rax, [rcx + 20h] ; call [rax + 40h]) go to a stub that logs the error first and then runs them.
constexpr uint32_t kLuaPanicPath = 0xDD28DC;
std::atomic<int> g_script_panic_state{0};

void log_script_panic(uint8_t* state, int code) {
    static const char* const kCodes[] = {"no error", "runtime error", "file error", "syntax error", "out of memory",
                                         "error in the error handler"};
    const char* kind = code >= 0 && code <= 5 ? kCodes[code] : "unknown error";
    const char* which = state == script_state(kAiLuaManGlobal, 0x17E8)
                            ? "the AI scripts"
                            : (state == script_state(kOtherLuaGlobal, 8) ? "the other script state" : "a script state");
    uint32_t bytes = 0;
    const bool have_bytes = script_bytes(state, &bytes);
    char message[160] = {};
    if (code == 1) {
        // A runtime error leaves its message on top of the stack: TObject {int tt; Value} at L->top - 16,
        // a string (tt 4) is a TString with the length at +0x10 and the characters at +0x18.
        const uintptr_t top = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(state) + 0x10);
        if (top && safe_value<int>(top - 0x10) == 4) {
            const uintptr_t text = safe_value<uintptr_t>(top - 0x08);
            const size_t length = text ? safe_value<size_t>(text + 0x10) : 0;
            const size_t n = length < sizeof(message) - 1 ? length : sizeof(message) - 1;
            if (n && safe_read(text + 0x18, message, n)) {
                for (size_t i = 0; i < n; ++i) {
                    if (message[i] < 0x20) {
                        message[i] = ' ';
                    }
                }
            } else {
                message[0] = 0;
            }
        }
    }
    char in_use[48] = "unknown";
    if (have_bytes) {
        std::snprintf(in_use, sizeof(in_use), "%.2f MB", bytes / 1048576.0);
    }
    LOG_ERROR("SCRIPT: %s hit an error that nothing catches (%s, Lua error %d); the game closes itself now "
              "(script memory in use: %s)%s%s",
              which, kind, code, in_use, message[0] ? ": " : "", message);
}

bool patch_script_panic_log() {
    static constexpr uint8_t kPanic[7] = {0x48, 0x8B, 0x41, 0x20, 0xFF, 0x50, 0x40};
    uint8_t* site = image_rva(kLuaPanicPath);
    if (std::memcmp(site, kPanic, sizeof(kPanic)) != 0) {
        LOG_ERROR("Script error path at 0x%08X does not match this build", kLuaPanicPath);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the script error stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    // rsp is 0 mod 16 here (luaD_throw's own frame); two pushes and 20h of shadow space keep it so.
    // rcx = L and edx = the error code are the logger's arguments and are needed again afterwards.
    e.b(0x51);                                          // push rcx
    e.b(0x52);                                          // push rdx
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x20}) e.b(b);  // sub rsp, 20h
    e.b(0x48); e.b(0xB8);                               // mov rax, log_script_panic
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&log_script_panic));
    e.b(0xFF); e.b(0xD0);                               // call rax
    for (uint8_t b : {0x48, 0x83, 0xC4, 0x20}) e.b(b);  // add rsp, 20h
    e.b(0x5A);                                          // pop rdx
    e.b(0x59);                                          // pop rcx
    for (uint8_t b : kPanic) e.b(b);                    // the original instructions (G(L)->panic(L))
    e.b(0xE9);                                          // jmp back (exit(1))
    const size_t back = e.imm32();
    e.fix32(back, site + sizeof(kPanic));
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the script error stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    uint8_t patch[sizeof(kPanic)];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const auto rel = static_cast<int32_t>(page - (site + 5));
    std::memcpy(patch + 1, &rel, 4);
    if (!write_code(site, patch, sizeof(patch))) {
        LOG_ERROR("Could not patch the script error path");
        return false;
    }
    LOG_INFO("Script errors that close the game are logged (SCRIPT: lines)");
    return true;
}

// Foot IK (stairs and slopes). Each leg's feet are placed by Havok's hkaFootPlacementIkSolver: the leg update
// (0x2A0400) copies the solver input from the leg object (+0xE0, made by 0x8311A0) and calls doFootPlacement
// (0x831280) at 0x2A0659 with the input in rdx. The character's pelvis is then lowered so both feet reach
// (0x382500). Several steps are fixed fractions per frame, the original game's values:
//  * the pelvis offset [chr+0x330] moves toward the legs' vertical error by 0.2 of it a frame (0x382742,
//    mulss from a rip constant), clamped to +-0.5;
//  * with no foot on the ground it decays by [chr+0x364] a frame (0.6 from the constructor, 0x382716);
//  * the solver blends its weight toward on or off by the input's onOffGain [+0x70] (0.2) a call, and turns
//    the foot toward the ground's slope by [+0x88] (0.2, new in Havok 2015) times that weight.
// At a high frame rate the pelvis followed every step of a staircase several times as fast, and the body
// bobbed with each step. The 0.2 gains become 1 - 0.8 ^ n and the decay 0.6 ^ n, n = frame time * 60 (or
// * 30 with FootIkPtdeSpeed). The solver's other gains are 1.0 (applied in full), so they need nothing.
constexpr uint32_t kFootSolveCall = 0x2A0659;   // call 0x831280 (rcx solver, rdx input, r8 output, r9 pose)
constexpr uint32_t kFootSolve = 0x831280;
constexpr uint32_t kPelvisDecaySite = 0x382716; // movss xmm0, dword ptr [rbx+0x364]
constexpr uint32_t kPelvisGainSite = 0x382742;  // mulss xmm0, dword ptr [rip+disp] (0.2)
constexpr uint32_t kHavokGain02 = 0x3E4CCCCD;   // 0.2f

std::atomic<int> g_foot_state{0};

bool patch_foot_ik() {
    auto* call = image_rva(kFootSolveCall);
    auto* decay = image_rva(kPelvisDecaySite);
    auto* gain = image_rva(kPelvisGainSite);
    int32_t call_rel = 0;
    std::memcpy(&call_rel, call + 1, 4);
    static constexpr uint8_t kDecayExpect[8] = {0xF3, 0x0F, 0x10, 0x83, 0x64, 0x03, 0x00, 0x00};
    if (call[0] != 0xE8 || call + 5 + call_rel != image_rva(kFootSolve) ||
        std::memcmp(decay, kDecayExpect, sizeof(kDecayExpect)) != 0 || !rip_mulss_is(gain, 0.2f, 0x05)) {
        LOG_ERROR("Foot IK sites do not match this build");
        return false;
    }
    auto* cells = static_cast<float*>(alloc_near(gain));
    auto* page = static_cast<uint8_t*>(alloc_near(gain));
    if (!cells || !page) {
        LOG_ERROR("Could not allocate the foot IK pages (Win32=%lu)", GetLastError());
        return false;
    }
    g_foot_cells = cells;
    write_foot_cells(current_step());

    CaveEmitter e{page};
    // Pelvis decay: xmm0 = [rbx+0x364] ^ n for 0 < value < 1 (x87, so no other register changes).
    uint8_t* decay_stub = page;
    for (uint8_t b : {0xF3, 0x0F, 0x10, 0x83, 0x64, 0x03, 0x00, 0x00}) e.b(b);  // movss xmm0,[rbx+0x364]
    e.b(0x9C);                                                                  // pushfq
    for (uint8_t b : {0x83, 0xBB, 0x64, 0x03, 0x00, 0x00, 0x00}) e.b(b);        // cmp dword [rbx+0x364],0
    e.b(0x7E);                                                                  // jle done
    const size_t jle_at = e.len;
    e.b(0);
    for (uint8_t b : {0x81, 0xBB, 0x64, 0x03, 0x00, 0x00}) e.b(b);              // cmp dword [rbx+0x364],1.0f
    e.d(0x3F800000);
    e.b(0x7D);                                                                  // jge done
    const size_t jge_at = e.len;
    e.b(0);
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x08}) e.b(b);                          // sub rsp,8
    e.b(0xD9);                                                                  // fld dword [rip+n]
    e.b(0x05);
    e.fix32(e.imm32(), &cells[kFootDecayN]);
    for (uint8_t b : {0xD9, 0x83, 0x64, 0x03, 0x00, 0x00}) e.b(b);              // fld dword [rbx+0x364]
    for (uint8_t b : {0xD9, 0xF1,                                               // fyl2x       y = n*log2(v)
                      0xD9, 0xC0,                                               // fld st(0)
                      0xD9, 0xFC,                                               // frndint     i, y
                      0xDC, 0xE9,                                               // fsub st(1),st   i, f
                      0xD9, 0xC9,                                               // fxch st(1)  f, i
                      0xD9, 0xF0,                                               // f2xm1
                      0xD9, 0xE8,                                               // fld1
                      0xDE, 0xC1,                                               // faddp st(1),st  2^f, i
                      0xD9, 0xFD,                                               // fscale      2^y, i
                      0xDD, 0xD9,                                               // fstp st(1)  v^n
                      0xD9, 0x1C, 0x24,                                         // fstp dword [rsp]
                      0xF3, 0x0F, 0x10, 0x04, 0x24,                             // movss xmm0,[rsp]
                      0x48, 0x83, 0xC4, 0x08})                                  // add rsp,8
        e.b(b);
    const size_t done = e.len;
    e.buf[jle_at] = static_cast<uint8_t>(done - (jle_at + 1));
    e.buf[jge_at] = static_cast<uint8_t>(done - (jge_at + 1));
    e.b(0x9D);                                                                  // popfq
    e.b(0xE9);                                                                  // jmp back
    e.fix32(e.imm32(), decay + 8);

    // Solver call: the input is a local copy made for this call, so its default 0.2 gains are replaced
    // in place and nothing has to be put back. rax is free at a call.
    uint8_t* solve_stub = page + e.len;
    for (uint8_t b : {0x81, 0x7A, 0x70}) e.b(b);                                // cmp dword [rdx+0x70],0.2f
    e.d(kHavokGain02);
    e.b(0x75);                                                                  // jne +9
    e.b(0x09);
    e.b(0x8B);                                                                  // mov eax,[rip+on/off]
    e.b(0x05);
    e.fix32(e.imm32(), &cells[kFootOnOff]);
    for (uint8_t b : {0x89, 0x42, 0x70}) e.b(b);                                // mov [rdx+0x70],eax
    for (uint8_t b : {0x81, 0xBA, 0x88, 0x00, 0x00, 0x00}) e.b(b);              // cmp dword [rdx+0x88],0.2f
    e.d(kHavokGain02);
    e.b(0x75);                                                                  // jne +12
    e.b(0x0C);
    e.b(0x8B);                                                                  // mov eax,[rip+rotation]
    e.b(0x05);
    e.fix32(e.imm32(), &cells[kFootRotation]);
    for (uint8_t b : {0x89, 0x82, 0x88, 0x00, 0x00, 0x00}) e.b(b);              // mov [rdx+0x88],eax
    for (uint8_t b : {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00}) e.b(b);              // jmp [rip+0]
    e.q(reinterpret_cast<uint64_t>(image_rva(kFootSolve)));

    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not make the foot IK stubs executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);

    const intptr_t decay_rel = decay_stub - (decay + 5);
    const intptr_t solve_rel = solve_stub - (call + 5);
    if (decay_rel < INT32_MIN || decay_rel > INT32_MAX || solve_rel < INT32_MIN || solve_rel > INT32_MAX) {
        LOG_ERROR("Foot IK stubs are out of range");
        return false;
    }
    uint8_t decay_jump[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const auto decay_rel32 = static_cast<int32_t>(decay_rel);
    std::memcpy(decay_jump + 1, &decay_rel32, 4);
    uint8_t call_patch[5] = {0xE8, 0, 0, 0, 0};
    const auto solve_rel32 = static_cast<int32_t>(solve_rel);
    std::memcpy(call_patch + 1, &solve_rel32, 4);
    if (!write_disp32(gain + 4, gain + 8, &cells[kFootPelvisGain]) || !write_code(decay, decay_jump, 8) ||
        !write_code(call, call_patch, 5)) {
        LOG_ERROR("Could not patch the foot IK");
        return false;
    }
    LOG_INFO("Foot IK follows the frame time (pelvis 0.2 / 0.6 and solver on/off 0.2 per 1/%d s, foot rotation "
             "0.2 per 1/60 s)",
             g_foot_ik_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30 : 60);
    return true;
}

// Foot placement for the human NPCs and summoned phantoms too (FootIkNpcs, as in Prepare to Die Edition). The placement
// above (0x382500, a method of the human characters' controller, rbx = the controller, its character at +0x10) asks
// the character's vt+0x150 (our player) at 0x382584 and leaves anyone else's feet as the animation has them (flat
// ground), so on stairs and slopes an NPC's feet floated or sank. The question now also says yes for a character
// whose controller has what the method reads past it with no check (+0x28, +0x48) and a leg (+0x318 or +0x320). Another
// player's character (WorldChrMan's player set past its first entry, ours) is placed only with FootIkPlayers (a bundled
// Prepare to Co-op's switch, footik.h) and otherwise left as the game has it. Human NPCs are of our class (PlayerIns)
// too, so the set decides, as in Prepare to Die Edition.
constexpr uint32_t kFootOthersSite = 0x382584;  // call qword ptr [rax+0x150] (rcx = the character)
constexpr uint32_t kWorldChrManRva = 0x1C77E50;  // WorldChrMan: +0x38 the player set's entries (6), +0x40 the set
constexpr uintptr_t kPlayerEntry = 0x38;         // one entry of the set, its character first (entry 0 = ours)
std::atomic<int> g_foot_npcs_state{0};
std::atomic<int> g_foot_npcs_told{0};

uint64_t read_q(uintptr_t at) {
    return *reinterpret_cast<const uint64_t*>(at);
}

// Another player's character: in WorldChrMan's player set past entry 0 (ours).
bool other_player(uintptr_t world, uintptr_t chr) {
    const uint32_t n = *reinterpret_cast<const uint32_t*>(world + 0x38);
    const uintptr_t set = static_cast<uintptr_t>(read_q(world + 0x40));
    if (!set || n > 16) return false;
    for (uint32_t i = 1; i < n; ++i) {
        if (read_q(set + i * kPlayerEntry) == chr) return true;
    }
    return false;
}

// After the game said no (rcx = the character, rdx = its controller): place this character's feet too.
extern "C" int foot_npcs_wanted(uintptr_t chr, uintptr_t ctrl) {
    const int npcs = g_foot_ik_npcs.load(std::memory_order_relaxed);
    const int players = g_foot_ik_players.load(std::memory_order_relaxed);
    if (!npcs && !players) return 0;
    int yes = 0;
    __try {
        if (chr && read_q(ctrl + 0x28) && read_q(ctrl + 0x48) && (read_q(ctrl + 0x318) || read_q(ctrl + 0x320))) {
            const uintptr_t world = static_cast<uintptr_t>(read_q(reinterpret_cast<uintptr_t>(image_rva(kWorldChrManRva))));
            if (!world) {
                yes = 0;
            } else if (other_player(world, chr)) {
                if (players) {
                    yes = 1;
                    g_foot_ik_players_placed.fetch_add(1, std::memory_order_relaxed);
                } else {
                    g_foot_ik_npcs_players.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (npcs) {
                yes = 1;
                g_foot_ik_npcs_placed.fetch_add(1, std::memory_order_relaxed);
                int expected = 0;
                if (g_foot_npcs_told.compare_exchange_strong(expected, 1)) {
                    LOG_INFO("FootIkNpcs: the first other character placed: %p (ours %p)", reinterpret_cast<void*>(chr),
                             reinterpret_cast<void*>(static_cast<uintptr_t>(read_q(world + 0x68))));
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        yes = 0;
    }
    return yes;
}

bool patch_foot_ik_npcs() {
    auto* site = image_rva(kFootOthersSite);
    static constexpr uint8_t kExpect[6] = {0xFF, 0x90, 0x50, 0x01, 0x00, 0x00};
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0 || site[-3] != 0x48 || site[-2] != 0x8B || site[-1] != 0x01) {
        LOG_ERROR("FootIkNpcs: the site does not match this build");
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("FootIkNpcs: could not allocate its page (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    // rcx = the character, rax = its vtable, rbx = the controller; rsp = 8 mod 16 here.
    e.b(0x51);                                                            // push rcx
    for (uint8_t b : {0x48, 0x83, 0xEC, 0x20}) e.b(b);                    // sub rsp,20h
    for (uint8_t b : {0xFF, 0x90, 0x50, 0x01, 0x00, 0x00}) e.b(b);        // call [rax+150h]: the game's answer
    for (uint8_t b : {0x84, 0xC0}) e.b(b);                                // test al,al
    e.b(0x75);                                                            // jnz done
    const size_t jnz_at = e.len;
    e.b(0);
    for (uint8_t b : {0x48, 0x8B, 0x4C, 0x24, 0x20}) e.b(b);              // mov rcx,[rsp+20h]  (the character)
    for (uint8_t b : {0x48, 0x8B, 0xD3}) e.b(b);                          // mov rdx,rbx        (the controller)
    for (uint8_t b : {0x48, 0xB8}) e.b(b);                                // mov rax,foot_npcs_wanted
    e.q(reinterpret_cast<uint64_t>(&foot_npcs_wanted));
    for (uint8_t b : {0xFF, 0xD0}) e.b(b);                                // call rax
    e.buf[jnz_at] = static_cast<uint8_t>(e.len - (jnz_at + 1));
    for (uint8_t b : {0x48, 0x83, 0xC4, 0x20}) e.b(b);                    // done: add rsp,20h
    e.b(0x59);                                                            // pop rcx
    e.b(0xC3);                                                            // ret
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("FootIkNpcs: could not make its stub executable (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const intptr_t rel = page - (site + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        LOG_ERROR("FootIkNpcs: its stub is out of range");
        return false;
    }
    uint8_t patch[6] = {0xE8, 0, 0, 0, 0, 0x90};
    const auto rel32 = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &rel32, 4);
    if (!write_code(site, patch, sizeof(patch))) {
        LOG_ERROR("FootIkNpcs: could not patch");
        return false;
    }
    LOG_INFO("FootIkNpcs: human NPCs and summoned phantoms place their feet on stairs and slopes (%s now); the other "
             "players' characters %s (FootIkPlayers)",
             g_foot_ik_npcs.load(std::memory_order_relaxed) ? "on" : "off",
             g_foot_ik_players.load(std::memory_order_relaxed) ? "too" : "not");
    return true;
}

// The three Prepare to Die Edition fixes of 1.9.0 that Remastered shares (src/ptde/slidecontact.cpp,
// slidesteer.cpp, soulcounter.cpp). Remastered's code is the same FromSoftware code, so each site is the
// twin of the PTDE one. The cutscene camera is not ported: Remastered's cutscenes already run at the frame
// rate. The three were first published for Prepare to Die Edition by DDTM in DSfix 3.0
// (https://github.com/DDTM-bit/DSfix-3.0---Dark-Souls-PTDE, GPL-3.0): the problems and the approach. This code
// was written separately.

double qpc_seconds() {
    static LARGE_INTEGER freq{};
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
}

// Calls `target` from a cave in the middle of game code: every volatile register and xmm0-xmm5 are saved and
// the stack is realigned, since the alignment at the site is not known. `args` loads rcx / rdx and `after`
// runs with the result in rax; the caller's rcx is at [rbp-0x10].
template <typename Args, typename After>
void emit_guarded_call(CaveEmitter& e, const void* target, Args args, After after) {
    e.b(0x55);                                                            // push rbp
    for (uint8_t b : {0x48, 0x89, 0xE5}) e.b(b);                          // mov rbp, rsp
    e.b(0x50);                                                            // push rax   [rbp-0x08]
    e.b(0x51);                                                            // push rcx   [rbp-0x10]
    e.b(0x52);                                                            // push rdx   [rbp-0x18]
    for (uint8_t b : {0x41, 0x50}) e.b(b);                                // push r8
    for (uint8_t b : {0x41, 0x51}) e.b(b);                                // push r9
    for (uint8_t b : {0x41, 0x52}) e.b(b);                                // push r10
    for (uint8_t b : {0x41, 0x53}) e.b(b);                                // push r11   [rbp-0x38]
    for (uint8_t b : {0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00}) e.b(b);  // sub rsp, 80h
    for (uint8_t b : {0x48, 0x83, 0xE4, 0xF0}) e.b(b);                    // and rsp, -16
    static const uint8_t kSave[6][5] = {{0x0F, 0x11, 0x44, 0x24, 0x20}, {0x0F, 0x11, 0x4C, 0x24, 0x30},
                                        {0x0F, 0x11, 0x54, 0x24, 0x40}, {0x0F, 0x11, 0x5C, 0x24, 0x50},
                                        {0x0F, 0x11, 0x64, 0x24, 0x60}, {0x0F, 0x11, 0x6C, 0x24, 0x70}};
    for (const auto& s : kSave) e.put(s, sizeof(s));  // movups [rsp+20h..70h], xmm0-5
    args(e);
    e.b(0x48);
    e.b(0xB8);  // mov rax, target
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(target));
    e.b(0xFF);
    e.b(0xD0);  // call rax
    after(e);
    for (const auto& s : kSave) {  // movups xmm0-5, [rsp+20h..70h]
        uint8_t load[5];
        std::memcpy(load, s, sizeof(load));
        load[1] = 0x10;
        e.put(load, sizeof(load));
    }
    for (uint8_t b : {0x48, 0x8D, 0x65, 0xC8}) e.b(b);  // lea rsp, [rbp-38h]
    for (uint8_t b : {0x41, 0x5B}) e.b(b);              // pop r11
    for (uint8_t b : {0x41, 0x5A}) e.b(b);              // pop r10
    for (uint8_t b : {0x41, 0x59}) e.b(b);              // pop r9
    for (uint8_t b : {0x41, 0x58}) e.b(b);              // pop r8
    e.b(0x5A);                                          // pop rdx
    e.b(0x59);                                          // pop rcx
    e.b(0x58);                                          // pop rax
    e.b(0x5D);                                          // pop rbp
}

bool finish_cave(uint8_t* site, size_t site_size, uint8_t* page, const char* what) {
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the %s stub (Win32=%lu)", what, GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const intptr_t rel = page - (site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("The %s stub is out of range", what);
        return false;
    }
    uint8_t patch[8];
    std::memset(patch, 0x90, sizeof(patch));
    patch[0] = 0xE9;
    const auto value = static_cast<int32_t>(rel);
    std::memcpy(patch + 1, &value, 4);
    if (!write_code(site, patch, site_size)) {
        LOG_ERROR("Could not patch the %s (Win32=%lu)", what, GetLastError());
        return false;
    }
    return true;
}

// Soul counter. The dialog that counts a soul pickup up on the HUD (fn 0x6742B0, this in rcx, frame time
// in xmm1) steps its shown value [+0x228] toward the total [+0x22C] by a step that grows with the amount
// left (tiers of 10M, 1M, ... 1), once a frame (0x6744DD). The step is multiplied by the frame time over
// the frame the step was made for (1/30 s, or 1/60 s without HudPtdeSpeed) and the fraction is carried to
// the next frame, so a large pickup is counted in the same time at any frame rate. One update adds at most
// four steps, so a hitch does not skip the count ahead.
// The game's protection checks this function (and its vtable entry 0x13AF1D0): with the protection on, the first soul
// pickups after the change add code 0x177A to the player status the game reports online (measured 2026-12-14). So the
// fix goes in only where this run's reports cannot carry it (soul_counter_unreported): the protection switched off
// (the online guard, or a bundled mod's dearxan), Seamless Co-op, or StartOffline with the login held too.
constexpr uint32_t kSoulFnRva = 0x6742B0;
constexpr uint32_t kSoulAddRva = 0x6744DD;  // add dword ptr [rdi+228h], eax
constexpr int kSoulSlots = 4;
constexpr double kSoulGapReset = 0.30;
constexpr double kSoulMaxScale = 4.0;
std::atomic<int> g_soul_state{0};

struct SoulSlot {
    const void* dialog = nullptr;
    double carry = 0.0;
    double seen = 0.0;
    int sign = 0;
    uint32_t stamp = 0;
};
SoulSlot g_soul_slots[kSoulSlots];
uint32_t g_soul_clock = 0;

SoulSlot* soul_slot_for(const void* dialog) {
    int oldest = 0;
    for (int i = 0; i < kSoulSlots; ++i) {
        if (g_soul_slots[i].dialog == dialog) {
            g_soul_slots[i].stamp = ++g_soul_clock;
            return &g_soul_slots[i];
        }
        if (g_soul_slots[i].stamp < g_soul_slots[oldest].stamp) {
            oldest = i;
        }
    }
    int pick = oldest;
    for (int i = 0; i < kSoulSlots; ++i) {
        if (g_soul_slots[i].dialog == nullptr) {
            pick = i;
            break;
        }
    }
    SoulSlot* s = &g_soul_slots[pick];
    *s = SoulSlot();
    s->dialog = dialog;
    s->stamp = ++g_soul_clock;
    return s;
}

void soul_add(uint8_t* dialog, int step) {
    SoulSlot* s = soul_slot_for(dialog);
    const double now = qpc_seconds();
    const double gap = s->seen > 0.0 ? now - s->seen : 0.0;
    s->seen = now;
    const int sign = step > 0 ? 1 : (step < 0 ? -1 : 0);
    if (gap > kSoulGapReset || (sign != 0 && s->sign != 0 && sign != s->sign)) {
        s->carry = 0.0;
    }
    if (sign != 0) {
        s->sign = sign;
    }
    double scale = static_cast<double>(g_frame_dt.load(std::memory_order_relaxed)) * static_cast<double>(hud_rate());
    if (!(scale > 0.0)) {
        scale = 1.0;
    }
    if (scale > kSoulMaxScale) {
        scale = kSoulMaxScale;
    }
    const double scaled = static_cast<double>(step) * scale + s->carry;
    const int add = static_cast<int>(scaled);  // toward zero, so the carry keeps the step's sign
    s->carry = scaled - static_cast<double>(add);
    *reinterpret_cast<int*>(dialog + 0x228) += add;
}

bool patch_soul_counter() {
    static const uint8_t kFnExpect[7] = {0x48, 0x8B, 0xC4, 0x55, 0x56, 0x57, 0x41};
    static const uint8_t kAddExpect[12] = {0x01, 0x87, 0x28, 0x02, 0x00, 0x00, 0x8B, 0x8F, 0x28, 0x02, 0x00, 0x00};
    uint8_t* fn = image_rva(kSoulFnRva);
    uint8_t* site = image_rva(kSoulAddRva);
    if (std::memcmp(fn, kFnExpect, sizeof(kFnExpect)) != 0 || std::memcmp(site, kAddExpect, sizeof(kAddExpect)) != 0) {
        LOG_ERROR("Soul counter at 0x%08X does not match this build. Not patching.", kSoulAddRva);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the soul counter stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&soul_add),
        [](CaveEmitter& c) {
            for (uint8_t b : {0x48, 0x89, 0xF9}) c.b(b);  // mov rcx, rdi (the dialog)
            for (uint8_t b : {0x89, 0xC2}) c.b(b);        // mov edx, eax (the game's step)
        },
        [](CaveEmitter&) {});
    e.b(0xE9);  // jmp back, after the add
    const size_t back = e.imm32();
    e.fix32(back, site + 6);
    if (!finish_cave(site, 6, page, "soul counter")) {
        return false;
    }
    LOG_INFO("Soul counter follows the frame time (site 0x%08X, %s speed, at most 4 steps a hitch)", kSoulAddRva,
             g_hud_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered");
    return true;
}

// The time played (src/common/playedclock.h): 0x758C59 cuts the frame's milliseconds (xmm0) to a whole number and
// 0x758C5E adds it to GameDataMan+0xA4 (rcx). The game loads rax and rcx anew after it. Whether the protection checks
// this function has not been measured, so the change goes in by the soul counter's rule (soul_counter_unreported).
constexpr uint32_t kPlayedAddRva = 0x758C5E;  // add dword ptr [rcx+0A4h], eax
std::atomic<int> g_played_state{0};

void played_add(uint8_t* game_data, float ms) {
    static double left = 0.0;
    *reinterpret_cast<uint32_t*>(game_data + 0xA4) += played_ms(static_cast<double>(ms), 30.0, left);  // (the original game's, 990 ms a second)
}

bool patch_played_time() {
    static const uint8_t kExpect[11] = {0xF3, 0x48, 0x0F, 0x2C, 0xC0, 0x01, 0x81, 0xA4, 0x00, 0x00, 0x00};
    uint8_t* site = image_rva(kPlayedAddRva);
    if (std::memcmp(site - 5, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("The time played at 0x%08X does not match this build. Not patching.", kPlayedAddRva);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the time played stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&played_add),
        [](CaveEmitter& c) {
            for (uint8_t b : {0x0F, 0x28, 0xC8}) c.b(b);  // movaps xmm1, xmm0 (rcx is GameDataMan)
        },
        [](CaveEmitter&) {});
    e.b(0xE9);  // jmp back, after the add
    const size_t back = e.imm32();
    e.fix32(back, site + 6);
    if (!finish_cave(site, 6, page, "time played")) {
        return false;
    }
    LOG_INFO("The time played runs as in the original game at 30 FPS (site 0x%08X)", kPlayedAddRva);
    return true;
}

// Frame rate the slide fixes are meant for: Remastered's own 60 FPS, or the original game's 30 (SlidePtdeSpeed).
// Both games run the same slide code, so the fixes only differ in how long one native frame is.
double slide_rate() {
    return g_slide_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
}

// Slide contact. The script input block (rebuilt each frame by fn 0x38A3E0) holds in the low bits of its byte
// [+0x3C4] what the game reported for the character: bit 0 is "feet on the ground / slide" (bit 19 of the
// state word [+0xC]); bit 3 is the previous frame's bit 0 (Remastered only). The byte goes to the character's
// behaviour graph as a variable each frame. On a steep slide bit 0 can miss for a single short frame at a high
// frame rate, and the slide animation cancels. The game itself is only ever as strict as one native frame, so
// the bit is kept until it has been missing for that long: 1/60 s (1/30 s with SlidePtdeSpeed). Frames of
// the native length or longer see no hold at all, so the game at its own rate (or below) is untouched. The
// hold is a little under a native frame (kContactMargin) so that frame-time jitter near the native rate cannot
// turn it on and off. A gap over 0.25 s (a load) drops it.
constexpr uint32_t kSlideContactRva = 0x38A47C;  // mov [rcx+3C4h], r8b
constexpr int kContactSlots = 64;
constexpr double kContactGapReset = 0.25;
constexpr double kContactMargin = 0.95;
std::atomic<int> g_slide_contact_state{0};

struct ContactSlot {
    const void* block = nullptr;
    double since = 1.0;  // seconds since the last real contact; the hold length or more means no hold
    unsigned held = 0;   // frames the bit has been held in the current miss
    double seen = 0.0;
    uint32_t stamp = 0;
};
ContactSlot g_contact_slots[kContactSlots];
uint32_t g_contact_stamp = 0;

ContactSlot* contact_slot_for(const void* block, bool* fresh) {
    ContactSlot* empty = nullptr;
    ContactSlot* oldest = &g_contact_slots[0];
    for (ContactSlot& s : g_contact_slots) {
        if (s.block == block) {
            *fresh = false;
            return &s;
        }
        if (s.block == nullptr && empty == nullptr) {
            empty = &s;
        }
        if (s.stamp < oldest->stamp) {
            oldest = &s;
        }
    }
    ContactSlot* s = empty != nullptr ? empty : oldest;
    s->block = block;
    s->since = 1.0;
    s->held = 0;
    s->seen = 0.0;
    *fresh = true;
    return s;
}

// The byte the game is about to store (bit 0 is this frame's contact) and the byte to store instead.
uint8_t slide_contact_byte(const void* block, uint32_t bits) {
    const uint8_t value = static_cast<uint8_t>(bits);
    const bool contact = (value & 1) != 0;
    const double hold = kContactMargin / slide_rate();
    bool fresh = false;
    ContactSlot* s = contact_slot_for(block, &fresh);
    const double now = qpc_seconds();
    const double gap = !fresh && s->seen > 0.0 ? now - s->seen : 1.0;
    s->seen = now;
    s->stamp = ++g_contact_stamp;

    double step = static_cast<double>(g_frame_dt.load(std::memory_order_relaxed));
    if (!(step > 0.0 && step <= kContactGapReset)) {
        step = hold;
    }
    // A load, or a step that is already a native frame, drops the bit as the game does.
    if (fresh || gap > kContactGapReset || step >= hold) {
        s->since = contact ? 0.0 : hold;
        s->held = 0;
        return value;
    }
    if (contact) {
        if (s->held != 0 && g_input_log.load(std::memory_order_relaxed) != 0) {
            static std::atomic<int> lines{0};
            if (lines.fetch_add(1, std::memory_order_relaxed) < 400) {
                LOG_INFO("[slide] contact came back after %u held frame(s), step %.2f ms, hold %.2f ms", s->held,
                         step * 1000.0, hold * 1000.0);
            }
        }
        s->since = 0.0;
        s->held = 0;
        return value;
    }
    if (s->since + step < hold) {
        s->since += step;
        ++s->held;
        return static_cast<uint8_t>(value | 1u);
    }
    s->since = hold;
    s->held = 0;
    return value;
}

bool patch_slide_contact() {
    static const uint8_t kStoreExpect[7] = {0x44, 0x88, 0x81, 0xC4, 0x03, 0x00, 0x00};
    static const uint8_t kReadExpect[8] = {0x44, 0x0F, 0xB6, 0x89, 0xC4, 0x03, 0x00, 0x00};
    uint8_t* site = image_rva(kSlideContactRva);
    if (std::memcmp(site, kStoreExpect, sizeof(kStoreExpect)) != 0 ||
        std::memcmp(image_rva(0x38A3E6), kReadExpect, sizeof(kReadExpect)) != 0) {
        LOG_ERROR("Slide contact at 0x%08X does not match this build. Not patching.", kSlideContactRva);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the slide contact stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&slide_contact_byte),
        [](CaveEmitter& c) {
            // rcx is still the block; the byte the game was about to store is in r8b.
            for (uint8_t b : {0x41, 0x0F, 0xB6, 0xD0}) c.b(b);  // movzx edx, r8b
        },
        [](CaveEmitter& c) {
            for (uint8_t b : {0x48, 0x8B, 0x4D, 0xF0}) c.b(b);              // mov rcx, [rbp-10h] (the block)
            for (uint8_t b : {0x88, 0x81, 0xC4, 0x03, 0x00, 0x00}) c.b(b);  // mov [rcx+3C4h], al
        });
    e.b(0xE9);  // jmp back, after the store
    const size_t back = e.imm32();
    e.fix32(back, site + sizeof(kStoreExpect));
    if (!finish_cave(site, sizeof(kStoreExpect), page, "slide contact")) {
        return false;
    }
    LOG_INFO("Slide contact holds a miss shorter than 1/%d s (site 0x%08X, %s feel)", static_cast<int>(slide_rate()),
             kSlideContactRva, g_slide_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered");
    return true;
}

// Slide steering. Havok's root motion for the pose (fn 0x843CC0, timer TtMotionExt) sums the animation
// layers' weights; when the total is under the skeleton's threshold ([skeleton+0x38], 0.1, set by the
// constructor at 0x8439B4) the root motion is divided by the threshold instead of the total, so it is scaled
// down. A slide's turn restarts its animation every frame, so the only live layer is one frame old, and
// after a short frame its weight is far under 0.1: the legs play the turn and the body barely moves.
// The weight of a layer that has played for t seconds is a smoothstep, 3x^2 - 2x^3 with x = t / blend time
// (ease-in curve 0, 0, 1, 1 from the control's constructor, 0x84BF29 here and 0x7C2CD0 in the original game),
// so for the small x of a frame it is proportional to the frame time squared. The root motion kept per
// frame is weight / threshold, and the animation moves by the frame time, so a slide's turn covers
// (frame time)^3 / threshold per frame and (frame time)^2 / threshold per second: it dies away as the frame
// rate rises. While the query runs the threshold is multiplied by (frame time * rate)^2, rate being 60 (30
// with SlidePtdeSpeed), which keeps the turn as long as it is at that rate whatever the frame rate. Remastered
// kept the original game's blend times and runs at twice the rate, so at 60 FPS its slide turn has a quarter of
// the original game's weight: with SlidePtdeSpeed the threshold is a quarter at 60 FPS, without it the
// game is left as it is there. Below the rate the factor grows (the game at 30 FPS keeps four times the
// weight of 60 FPS, so a slide would turn four times as far per second), but the weight stops growing as
// the square once a frame is a large part of the blend time, so the factor stops at 4. The stored threshold and
// the pose blending that uses it are unchanged.
constexpr uint32_t kSteerLoadRva = 0x843E49;  // movss xmm6, dword ptr [r14+38h]
constexpr uint32_t kSteerCtorRva = 0x8439B4;  // mov dword ptr [rcx+38h], 0.1f
std::atomic<int> g_slide_steer_state{0};
std::atomic<float>* g_steer_cell = nullptr;

bool patch_slide_steer() {
    static const uint8_t kLoadExpect[6] = {0xF3, 0x41, 0x0F, 0x10, 0x76, 0x38};
    static const uint8_t kSplatExpect[4] = {0x0F, 0xC6, 0xF6, 0x00};  // shufps xmm6, xmm6, 0 at 0x843E56
    static const uint8_t kCtorExpect[7] = {0xC7, 0x41, 0x38, 0xCD, 0xCC, 0xCC, 0x3D};
    uint8_t* site = image_rva(kSteerLoadRva);
    if (std::memcmp(site, kLoadExpect, sizeof(kLoadExpect)) != 0 ||
        std::memcmp(image_rva(0x843E56), kSplatExpect, sizeof(kSplatExpect)) != 0 ||
        std::memcmp(image_rva(kSteerCtorRva), kCtorExpect, sizeof(kCtorExpect)) != 0) {
        LOG_ERROR("Slide steering at 0x%08X does not match this build. Not patching.", kSteerLoadRva);
        return false;
    }
    auto* cell = static_cast<float*>(alloc_near(site));
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!cell || !page) {
        LOG_ERROR("Could not allocate the slide steering stub (Win32=%lu)", GetLastError());
        return false;
    }
    *cell = 1.0f;
    CaveEmitter e{page};
    e.put(kLoadExpect, sizeof(kLoadExpect));            // movss xmm6, [r14+38h]
    for (uint8_t b : {0xF3, 0x0F, 0x59, 0x35}) e.b(b);  // mulss xmm6, [rip+disp] (the scale)
    const size_t disp = e.imm32();
    e.fix32(disp, cell);
    e.b(0xE9);  // jmp back, to the movaps after the load
    const size_t back = e.imm32();
    e.fix32(back, site + sizeof(kLoadExpect));
    if (!finish_cave(site, sizeof(kLoadExpect), page, "slide steering")) {
        return false;
    }
    g_steer_cell = reinterpret_cast<std::atomic<float>*>(cell);
    LOG_INFO("Slide steering threshold follows the frame time (site 0x%08X, %s feel)", kSteerLoadRva,
             g_slide_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game" : "Remastered");
    return true;
}

// Called once per frame with the step handed to the game.
void write_slide_steer(float dt) {
    if (!g_steer_cell) {
        return;
    }
    float n = dt * static_cast<float>(slide_rate());
    if (!(n > 0.0f)) {
        n = 1.0f;
    }
    if (n > 2.0f) {
        n = 2.0f;
    }
    if (n < 0.03f) {
        n = 0.03f;
    }
    g_steer_cell->store(n * n, std::memory_order_relaxed);
}

// Kick (forward + R1) and jumping attack (forward + R2): the stick flick (src/common/stickflick.h). Remastered's
// flick is fn 0x399290 (rcx = manipulator, rdx = 16-byte result, xmm2 = frame time, xmm3 = side, 5th argument =
// forward; returns the result), the original game's code with its state at +0x23D (neutral byte) and +0x308 (four
// direction timers) and its values at 0x1A2C0A4 (0.06 s), 0x1A2C0A8 (0.3), 0x1A2C0AC (0.2). It is called once,
// from PadManipulator::Update (fn 0x396860, vtable 0x132F1E8 slot 8 at 0x132F228; rcx = manipulator, xmm1 = frame
// time, r8 = character), at 0x397191. The call goes to the real-time version through a near stub, and the update
// slot gets a wrapper that holds a fresh R1 / R2 press while it could still become a kick or a jumping attack. When
// another module already replaced that slot (its own wrapper), ours goes in front of it and calls it.
constexpr uint32_t kFlickFnRva = 0x399290;
constexpr uint32_t kFlickCallRva = 0x397191;  // call 140399290h
constexpr uint32_t kPadUpdateFnRva = 0x396860;
constexpr uint32_t kPadUpdateSlotRva = 0x132F228;
constexpr uint32_t kFlickWindowRva = 0x1A2C0A4;
constexpr uint32_t kFlickOnRva = 0x1A2C0A8;
constexpr uint32_t kFlickNeutralRva = 0x1A2C0AC;
std::atomic<int> g_stick_flick_state{0};
using PadUpdateFn = void (*)(void* self, float dt, void* chr);
PadUpdateFn g_pad_update = nullptr;

void hook_pad_update(void* self, float dt, void* chr) {
    g_pad_update(self, dt, chr);
    stickflick_after_update(static_cast<uint8_t*>(self));
}

// The module a code address belongs to ("an unnamed block" for code outside any module), for the log.
void module_name_of(const void* address, char* out, size_t size) {
    HMODULE module = nullptr;
    char path[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<const char*>(address), &module) &&
        GetModuleFileNameA(module, path, sizeof(path))) {
        const char* slash = std::strrchr(path, '\\');
        std::snprintf(out, size, "%s", slash ? slash + 1 : path);
    } else {
        std::snprintf(out, size, "an unnamed block");
    }
}

// True when ADDRESS is in committed executable memory (another module's replacement for a game function).
bool executable_code(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT) {
        return false;
    }
    const DWORD p = info.Protect & 0xFF;
    return p == PAGE_EXECUTE || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
}

bool patch_stick_flick() {
    static const uint8_t kCallExpect[5] = {0xE8, 0xFA, 0x20, 0x00, 0x00};
    static const uint8_t kFnExpect[16] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x0F, 0x29,
                                          0x74, 0x24, 0x40, 0x0F, 0x29, 0x7C, 0x24, 0x30};
    uint8_t* site = image_rva(kFlickCallRva);
    void** slot = reinterpret_cast<void**>(image_rva(kPadUpdateSlotRva));
    const auto* window = reinterpret_cast<const float*>(image_rva(kFlickWindowRva));
    const auto* on = reinterpret_cast<const float*>(image_rva(kFlickOnRva));
    const auto* neutral = reinterpret_cast<const float*>(image_rva(kFlickNeutralRva));
    auto near_value = [](const float* p, float v) { return *p > v - 1e-4f && *p < v + 1e-4f; };
    void* const in_slot = *slot;
    const bool chained = in_slot != image_rva(kPadUpdateFnRva);
    if (std::memcmp(site, kCallExpect, sizeof(kCallExpect)) != 0 ||
        std::memcmp(image_rva(kFlickFnRva), kFnExpect, sizeof(kFnExpect)) != 0 ||
        (chained && !executable_code(in_slot)) || !near_value(window, 0.06f) || !near_value(on, 0.3f) ||
        !near_value(neutral, 0.2f)) {
        LOG_ERROR("Stick flick at 0x%08X does not match this build. Not patching.", kFlickCallRva);
        return false;
    }
    char other[MAX_PATH] = {};
    if (chained) {
        module_name_of(in_slot, other, sizeof(other));
    }
    const bool ptde = g_stick_input_ptde_speed.load(std::memory_order_relaxed) != 0;
    StickFlickLayout layout;
    layout.neutral = 0x23D;
    layout.timers = 0x308;
    StickFlickConsts consts;
    consts.window = window;
    consts.on = on;
    consts.neutral = neutral;
    stickflick_configure(layout, consts, ptde ? 30.0 : 60.0);

    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the stick flick stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    e.b(0x48);
    e.b(0xB8);  // mov rax, stickflick_compute (same arguments and result as the game's function)
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&stickflick_compute));
    e.b(0xFF);
    e.b(0xE0);  // jmp rax
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the stick flick stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    const intptr_t rel = page - (site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("The stick flick stub is out of range");
        return false;
    }
    g_pad_update = reinterpret_cast<PadUpdateFn>(in_slot);
    if (!patch_pointer(slot, reinterpret_cast<void*>(&hook_pad_update))) {
        g_pad_update = nullptr;
        LOG_ERROR("Could not hook the pad update (Win32=%lu)", GetLastError());
        return false;
    }
    uint8_t call[5];
    call[0] = 0xE8;
    const auto value = static_cast<int32_t>(rel);
    std::memcpy(call + 1, &value, 4);
    if (!write_code(site, call, sizeof(call))) {
        patch_pointer(slot, reinterpret_cast<void*>(g_pad_update));
        LOG_ERROR("Could not patch the stick flick (Win32=%lu)", GetLastError());
        return false;
    }
    LOG_INFO("Kick and jumping attack input (stick flick) follow %s frames (call 0x%08X, pad update slot 0x%08X)",
             ptde ? "the original game's 30 FPS" : "Remastered's 60 FPS", kFlickCallRva, kPadUpdateSlotRva);
    if (chained) {
        LOG_INFO("Stick flick: the pad update was already replaced by %s; ours runs in front of it and calls it", other);
    }
    return true;
}

// Roll direction (src/common/rollhistory.h). Remastered's PadManipulator stick ring (fn 0x398920, rdi =
// manipulator, xmm13 = frame time): forward/back +0x264, side +0x2B4, index +0x304, length at 0x1A2C098 (6). After
// this update's entry is written, the walk at 0x398A23..0x398ADB leaves the weighted forward/back in xmm6, the side
// in xmm11, this update's values in xmm8 / xmm12 (xmm10 = 0, xmm9 = abs mask, both untouched). The walk goes to a
// cave that calls rollhistory_compute and loads those four registers, then on at 0x398ADC. Native frames of 30 FPS
// with StickInputPtdeSpeed, else Remastered's 60 (half as long).
constexpr uint32_t kRollWalkRva = 0x398A23;
constexpr uint32_t kRollAfterRva = 0x398ADC;
constexpr uint32_t kRollRingSizeRva = 0x1A2C098;
std::atomic<int> g_roll_state{0};
alignas(16) float g_roll_out[4];

void roll_walk(uint8_t* manip, float dt) {
    rollhistory_compute(manip, dt, g_roll_out);
}

bool patch_roll_direction() {
    static const uint8_t kWalkExpect[15] = {0x41, 0x0F, 0x28, 0xF2,                     // movaps xmm6, xmm10
                                            0x45, 0x0F, 0x28, 0xDA,                     // movaps xmm11, xmm10
                                            0x48, 0x63, 0x8F, 0x04, 0x03, 0x00, 0x00};  // movsxd rcx, [rdi+304h]
    static const uint8_t kAfterExpect[7] = {0x80, 0xBE, 0x1D, 0x02, 0x00, 0x00, 0x00};  // cmp byte [rsi+21Dh], 0
    uint8_t* site = image_rva(kRollWalkRva);
    const auto* ring_size = reinterpret_cast<const int*>(image_rva(kRollRingSizeRva));
    if (std::memcmp(site, kWalkExpect, sizeof(kWalkExpect)) != 0 ||
        std::memcmp(image_rva(kRollAfterRva), kAfterExpect, sizeof(kAfterExpect)) != 0 || *ring_size != 6) {
        LOG_ERROR("Roll direction history at 0x%08X does not match this build. Not patching.", kRollWalkRva);
        return false;
    }
    const bool ptde = g_stick_input_ptde_speed.load(std::memory_order_relaxed) != 0;
    RollHistoryLayout layout;
    layout.ring_y = 0x264;
    layout.ring_x = 0x2B4;
    layout.index = 0x304;
    rollhistory_configure(layout, ring_size, ptde ? 30.0 : 60.0);
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the roll direction stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&roll_walk),
        [](CaveEmitter& c) {
            for (uint8_t b : {0x48, 0x89, 0xF9}) c.b(b);        // mov rcx, rdi (the manipulator)
            for (uint8_t b : {0x41, 0x0F, 0x28, 0xCD}) c.b(b);  // movaps xmm1, xmm13 (the frame time)
        },
        [](CaveEmitter& c) {
            c.b(0x48);
            c.b(0xB8);  // mov rax, g_roll_out (rax is restored by the epilogue)
            const size_t out = c.imm64();
            c.fix64(out, reinterpret_cast<uint64_t>(&g_roll_out[0]));
            for (uint8_t b : {0xF3, 0x0F, 0x10, 0x30}) c.b(b);              // movss xmm6, [rax]
            for (uint8_t b : {0xF3, 0x44, 0x0F, 0x10, 0x58, 0x04}) c.b(b);  // movss xmm11, [rax+4]
            for (uint8_t b : {0xF3, 0x44, 0x0F, 0x10, 0x40, 0x08}) c.b(b);  // movss xmm8, [rax+8]
            for (uint8_t b : {0xF3, 0x44, 0x0F, 0x10, 0x60, 0x0C}) c.b(b);  // movss xmm12, [rax+12]
        });
    e.b(0xE9);  // jmp on, past the game's walk
    const size_t back = e.imm32();
    e.fix32(back, image_rva(kRollAfterRva));
    if (!finish_cave(site, 8, page, "roll direction")) {
        return false;
    }
    LOG_INFO("Roll direction remembers the stick as long as %s (site 0x%08X)",
             ptde ? "the original game at 30 FPS, 0.12 s" : "Remastered at 60 FPS, 0.058 s", kRollWalkRva);
    return true;
}

// Switchback animation (src/common/turnhistory.h). Remastered's TurnAnim (vtable 0x1330CB8): slot 3 at 0x1330CD0
// (0x39F5C0: rcx turn, rdx out, xmm2 frame time, r9 input, 3 stack arguments; returns out) writes the ring (angle
// +0x90, dir +0x108, index +0x180, length +0x184) and gets a wrapper that records the new entry. The movement
// update asks 0x39F980 (rcx turn, xmm1 threshold in degrees, r8 out; al) at 0x38218D (sprint, 105 at 0x1A2C158) and
// 0x382247 (run, 105 at 0x1A2C154); both calls go through near stubs to the native-grid check, which hands back to
// 0x39F980 at the native rate and below. Native frames of 30 FPS with StickInputPtdeSpeed, else 60.
constexpr uint32_t kTurnWriterSlotRva = 0x1330CD0;
constexpr uint32_t kTurnWriterFnRva = 0x39F5C0;
constexpr uint32_t kTurnCheckFnRva = 0x39F980;
constexpr uint32_t kTurnCheckSprintRva = 0x38218D;
constexpr uint32_t kTurnCheckRunRva = 0x382247;
std::atomic<int> g_switchback_state{0};
using TurnWriterFn = void* (*)(void* self, void* out, float dt, void* a4, void* a5, void* a6, uint64_t a7);
using TurnCheckFn = bool (*)(void* self, float threshold, uint32_t* out);
TurnWriterFn g_turn_writer = nullptr;
TurnCheckFn g_turn_check = nullptr;

void* hook_turn_writer(void* self, void* out, float dt, void* a4, void* a5, void* a6, uint64_t a7) {
    void* r = g_turn_writer(self, out, dt, a4, a5, a6, a7);
    turnhistory_record(static_cast<const uint8_t*>(self), current_step());
    return r;
}

bool hook_turn_check(void* self, float threshold, uint32_t* out) {
    const int r = turnhistory_check(static_cast<const uint8_t*>(self), threshold, out);
    if (r < 0) return g_turn_check(self, threshold, out);
    return r != 0;
}

bool patch_switchback() {
    static const uint8_t kCheckFnExpect[7] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x4C, 0x63};
    void** slot = reinterpret_cast<void**>(image_rva(kTurnWriterSlotRva));
    uint8_t* sites[2] = {image_rva(kTurnCheckSprintRva), image_rva(kTurnCheckRunRva)};
    auto call_target = [](const uint8_t* site) {
        int32_t rel = 0;
        std::memcpy(&rel, site + 1, 4);
        return site + 5 + rel;
    };
    if (*slot != image_rva(kTurnWriterFnRva) || sites[0][0] != 0xE8 || sites[1][0] != 0xE8 ||
        call_target(sites[0]) != image_rva(kTurnCheckFnRva) || call_target(sites[1]) != image_rva(kTurnCheckFnRva) ||
        std::memcmp(image_rva(kTurnCheckFnRva), kCheckFnExpect, sizeof(kCheckFnExpect)) != 0) {
        LOG_ERROR("Switchback check at 0x%08X does not match this build. Not patching.", kTurnCheckSprintRva);
        return false;
    }
    const bool ptde = g_stick_input_ptde_speed.load(std::memory_order_relaxed) != 0;
    TurnHistoryLayout layout;
    layout.angle = 0x90;
    layout.dir = 0x108;
    layout.index = 0x180;
    layout.size = 0x184;
    turnhistory_configure(layout, ptde ? 30.0 : 60.0);
    g_turn_check = reinterpret_cast<TurnCheckFn>(image_rva(kTurnCheckFnRva));
    // One near stub for both calls: mov rax, hook_turn_check ; jmp rax (same arguments and result).
    auto* page = static_cast<uint8_t*>(alloc_near(sites[0]));
    if (!page) {
        LOG_ERROR("Could not allocate the switchback stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    e.b(0x48);
    e.b(0xB8);
    const size_t fn = e.imm64();
    e.fix64(fn, reinterpret_cast<uint64_t>(&hook_turn_check));
    e.b(0xFF);
    e.b(0xE0);
    DWORD protect = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &protect)) {
        LOG_ERROR("Could not protect the switchback stub (Win32=%lu)", GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    for (uint8_t* site : sites) {
        const intptr_t rel = page - (site + 5);
        if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
            LOG_ERROR("The switchback stub is out of range");
            return false;
        }
    }
    g_turn_writer = reinterpret_cast<TurnWriterFn>(*slot);
    if (!patch_pointer(slot, reinterpret_cast<void*>(&hook_turn_writer))) {
        g_turn_writer = nullptr;
        LOG_ERROR("Could not hook the turn ring writer (Win32=%lu)", GetLastError());
        return false;
    }
    for (uint8_t* site : sites) {
        uint8_t call[5];
        call[0] = 0xE8;
        const auto value = static_cast<int32_t>(page - (site + 5));
        std::memcpy(call + 1, &value, 4);
        if (!write_code(site, call, sizeof(call))) {
            LOG_ERROR("Could not patch the switchback check (Win32=%lu)", GetLastError());
            return false;
        }
    }
    LOG_INFO("Switchback animation checks the stick over %s frames (sites 0x%08X, 0x%08X)",
             ptde ? "the original game's 30 FPS" : "Remastered's 60 FPS", kTurnCheckSprintRva, kTurnCheckRunRva);
    return true;
}

// SpEffect lifetimes on the native frame grid (src/common/effectlife.h). Remastered's effect node is the original
// game's with x64 offsets: +0 remaining time, +4 full duration, +8 tick timer, +0x29 expired, +0x38 row. Its update
// is fn 0x408C00. The new node's time is stored in fn 0x408960 at 0x4089A8 (comiss xmm1, xmm0 ; movss [rbx], xmm0)
// and a refreshed node's in fn 0x408A80 at 0x408AC4 (comiss xmm0, xmm1 ; movss [rbx], xmm1). Each pair goes to a
// cave that stores the adjusted time, does the game's comiss with the game's value, and jumps back to its jb.
constexpr uint32_t kEffectNewRva = 0x4089A8;
constexpr uint32_t kEffectRefreshRva = 0x408AC4;
std::atomic<int> g_speffect_state{0};

void store_effect_life(float* slot, float life) {
    const double rate = g_speffect_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    *slot = effectlife_adjust(life, static_cast<double>(current_step()), rate);
}

// SpEffect ticks (src/common/effectlife.h effecttick_next): fn 0x408C00 resets the tick timer (+8) to the row's
// motionInterval (+0xC) at 0x408C4A (movss xmm0, [rax+0Ch] ; movss [rcx+8], xmm0 ; jmp), rcx = the node, rax = the
// row, xmm3 = the frame step, xmm2 = 0 (used after). A cave stores the timer for the native period instead.
constexpr uint32_t kEffectTickRva = 0x408C4A;

void store_effect_tick(float* slot, float interval, float dt) {
    const double rate = g_speffect_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    *slot = effecttick_next(*slot, interval, static_cast<double>(dt), rate);
}

bool patch_speffect_timing() {
    static const uint8_t kNewExpect[9] = {0x0F, 0x2F, 0xC8, 0xF3, 0x0F, 0x11, 0x03, 0x72, 0x0D};
    static const uint8_t kRefreshExpect[9] = {0x0F, 0x2F, 0xC1, 0xF3, 0x0F, 0x11, 0x0B, 0x72, 0x0D};
    uint8_t* sites[2] = {image_rva(kEffectNewRva), image_rva(kEffectRefreshRva)};
    if (std::memcmp(sites[0], kNewExpect, sizeof(kNewExpect)) != 0 ||
        std::memcmp(sites[1], kRefreshExpect, sizeof(kRefreshExpect)) != 0) {
        LOG_ERROR("SpEffect timing at 0x%08X does not match this build. Not patching.", kEffectNewRva);
        return false;
    }
    for (int i = 0; i < 2; ++i) {
        auto* page = static_cast<uint8_t*>(alloc_near(sites[i]));
        if (!page) {
            LOG_ERROR("Could not allocate the SpEffect timing stub (Win32=%lu)", GetLastError());
            return false;
        }
        const bool refresh = i == 1;
        CaveEmitter e{page};
        emit_guarded_call(
            e, reinterpret_cast<const void*>(&store_effect_life),
            [refresh](CaveEmitter& c) {
                for (uint8_t b : {0x48, 0x89, 0xD9}) c.b(b);               // mov rcx, rbx (the node)
                if (!refresh) for (uint8_t b : {0x0F, 0x28, 0xC8}) c.b(b);  // movaps xmm1, xmm0 (the time)
            },
            [](CaveEmitter&) {});
        if (refresh) {
            for (uint8_t b : {0x0F, 0x2F, 0xC1}) e.b(b);  // comiss xmm0, xmm1
        } else {
            for (uint8_t b : {0x0F, 0x2F, 0xC8}) e.b(b);  // comiss xmm1, xmm0
        }
        e.b(0xE9);  // jmp back to the game's jb
        const size_t back = e.imm32();
        e.fix32(back, sites[i] + 7);
        if (!finish_cave(sites[i], 7, page, "SpEffect timing")) {
            return false;
        }
    }
    LOG_INFO("SpEffect lifetimes expire on %s frames (sites 0x%08X, 0x%08X)",
             g_speffect_ptde_speed.load(std::memory_order_relaxed) != 0 ? "the original game's 30 FPS"
                                                                         : "Remastered's 60 FPS",
             kEffectNewRva, kEffectRefreshRva);

    static const uint8_t kTickExpect[12] = {0xF3, 0x0F, 0x10, 0x40, 0x0C, 0xF3, 0x0F, 0x11, 0x41, 0x08, 0xEB, 0x0E};
    uint8_t* tick = image_rva(kEffectTickRva);
    if (std::memcmp(tick, kTickExpect, sizeof(kTickExpect)) != 0) {
        LOG_ERROR("SpEffect ticks at 0x%08X do not match this build. Not patching them.", kEffectTickRva);
        return true;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(tick));
    if (!page) {
        LOG_ERROR("Could not allocate the SpEffect tick stub (Win32=%lu)", GetLastError());
        return true;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&store_effect_tick),
        [](CaveEmitter& c) {
            for (uint8_t b : {0x48, 0x8D, 0x49, 0x08}) c.b(b);              // lea rcx, [rcx+8] (the timer)
            for (uint8_t b : {0xF3, 0x0F, 0x10, 0x48, 0x0C}) c.b(b);        // movss xmm1, [rax+0Ch] (the interval)
            for (uint8_t b : {0x0F, 0x28, 0xD3}) c.b(b);                    // movaps xmm2, xmm3 (the frame step)
        },
        [](CaveEmitter&) {});
    e.b(0xE9);  // jmp back to the game's jmp
    const size_t back = e.imm32();
    e.fix32(back, tick + 10);
    // The jump takes the first 8 of the 10 bytes; the cave comes back after them.
    if (finish_cave(tick, 8, page, "SpEffect ticks")) {
        LOG_INFO("SpEffect ticks (heals and damage over time, lava) come on %s frames (site 0x%08X)",
                 g_speffect_ptde_speed.load(std::memory_order_relaxed) != 0 ? "the original game's 30 FPS"
                                                                             : "Remastered's 60 FPS",
                 kEffectTickRva);
    }
    return true;
}

// Bullet hit records on the native frame grid (src/common/effectlife.h). Remastered's records are the original
// game's with x64 offsets: record +0 entries, +8 lifetime, +0x18 count; entry +0 target id, +4 remaining time,
// +8 next. The bullet manager's update (fn 0x3C8DD0) counts them down with the frame step (fn 0x3C4DA0, record
// fn 0x3C4360) before it updates the bullets. Every entry gets its time in fn 0x3C4E40 (the insert is inlined in
// five places, all calling it) at 0x3C4EC7: movss [r8+4], xmm6 ; jmp to the epilogue. That goes to a cave that
// stores the adjusted time and jumps back to the game's jmp.
constexpr uint32_t kHitRecordTimeRva = 0x3C4EC7;
std::atomic<int> g_hitrecord_state{0};
std::atomic<int> g_distortion_state{0};

// Heat haze (distortion particles, FXParticleAppearance_Distortion) on the native frame grid. The haze scrolls its
// normal map by a phase the game integrates in real time: phase += speed(t) * (t - t_prev) (0x141180750; the step is
// subss xmm6, [r8+14h] at 0x14118079A, xmm7 = [r8+18h] the node clock now). One native frame's step is a tenth of the
// pattern for the fast heat ripple (speed 3) at 30 FPS, a twentieth at 60; at 240 FPS it is drawn so finely that it
// reads as shaking instead of a rolling wave. The step is taken between the two clock values rounded to the 1/30 s
// grid (SfxDistortionPtdeSpeed, the original game's look and that of effects ported from it) or the 1/60 s grid
// (Remastered's own), so the pattern jumps as it does at that rate while size, colour and position follow every frame.
// The relay uses SSE only: the flags of the cmp before the site are read by a jump after it.
bool patch_sfx_distortion() {
    constexpr uint32_t kSiteRva = 0x0118079A;   // subss xmm6, dword ptr [r8+14h]
    constexpr uint32_t kClockRva = 0x01180781;  // movss xmm7, dword ptr [r8+18h]
    static const uint8_t kSite[] = {0xF3, 0x41, 0x0F, 0x5C, 0x70, 0x14};
    static const uint8_t kClock[] = {0xF3, 0x41, 0x0F, 0x10, 0x78, 0x18};
    uint8_t* site = g_image + kSiteRva;
    if (std::memcmp(site, kSite, sizeof(kSite)) != 0 || std::memcmp(g_image + kClockRva, kClock, sizeof(kClock)) != 0) {
        LOG_ERROR("FixSfxDistortion: the heat haze step at %p does not match this build. Not patching.", site);
        return false;
    }
    auto* relay = static_cast<uint8_t*>(alloc_near(site));
    if (!relay) {
        LOG_ERROR("FixSfxDistortion: no memory near the game for the relay. Not patching.");
        return false;
    }
    const float rate = g_sfx_distortion_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0f : 60.0f;
    float* k = reinterpret_cast<float*>(relay + 0x80);
    k[0] = rate;
    k[1] = 0.5f;
    k[2] = 1.0f / rate;
    uint8_t* p = relay;
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) *p++ = b;
    };
    auto rip32 = [&](const void* target) {  // disp32 of an instruction that ends right after it
        const int32_t disp = static_cast<int32_t>(reinterpret_cast<const uint8_t*>(target) - (p + 4));
        std::memcpy(p, &disp, 4);
        p += 4;
    };
    put({0x48, 0x8D, 0x64, 0x24, 0xF0});        // lea rsp, [rsp-10h]
    put({0xF3, 0x0F, 0x7F, 0x2C, 0x24});        // movdqu [rsp], xmm5
    put({0xF3, 0x41, 0x0F, 0x10, 0x70, 0x18});  // movss xmm6, [r8+18h]   clock now
    put({0xF3, 0x0F, 0x59, 0x35}); rip32(&k[0]);  // mulss xmm6, rate
    put({0xF3, 0x0F, 0x58, 0x35}); rip32(&k[1]);  // addss xmm6, 0.5
    put({0x66, 0x0F, 0x3A, 0x0A, 0xF6, 0x09});  // roundss xmm6, xmm6, floor
    put({0xF3, 0x41, 0x0F, 0x10, 0x68, 0x14});  // movss xmm5, [r8+14h]   clock at the previous update
    put({0xF3, 0x0F, 0x59, 0x2D}); rip32(&k[0]);  // mulss xmm5, rate
    put({0xF3, 0x0F, 0x58, 0x2D}); rip32(&k[1]);  // addss xmm5, 0.5
    put({0x66, 0x0F, 0x3A, 0x0A, 0xED, 0x09});  // roundss xmm5, xmm5, floor
    put({0xF3, 0x0F, 0x5C, 0xF5});              // subss xmm6, xmm5        whole frames crossed
    put({0xF3, 0x0F, 0x59, 0x35}); rip32(&k[2]);  // mulss xmm6, 1/rate
    put({0xF3, 0x0F, 0x6F, 0x2C, 0x24});        // movdqu xmm5, [rsp]
    put({0x48, 0x8D, 0x64, 0x24, 0x10});        // lea rsp, [rsp+10h]
    put({0xE9}); rip32(site + sizeof(kSite));   // jmp back
    DWORD old = 0;
    VirtualProtect(relay, 0x1000, PAGE_EXECUTE_READ, &old);
    FlushInstructionCache(GetCurrentProcess(), relay, 0x100);
    if (!VirtualProtect(site, sizeof(kSite), PAGE_EXECUTE_READWRITE, &old)) return false;
    site[0] = 0xE9;
    const int32_t rel = static_cast<int32_t>(relay - (site + 5));
    std::memcpy(site + 1, &rel, 4);
    site[5] = 0x90;
    DWORD ignored = 0;
    VirtualProtect(site, sizeof(kSite), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kSite));
    LOG_INFO("FixSfxDistortion: heat haze scrolls on the %s frame grid (%p)",
             rate == 30.0f ? "original game's 30 FPS" : "60 FPS", site);
    return true;
}

// Swaying effect particles (FixSfxSway) on the native frame grid. The effect library's swaying movements
// (FXClusterMovement_Yurayura, node type 84, and FXClusterMovement_PartialFollow, type 105) turn every particle by a
// random angle once a counter passes the node's limit (5 in most effects), and the counter (+0x20) goes up once a
// frame in the cluster's per-call function (0x140F69750, 0x140F6A280). Remastered rebuilt most swaying effects for its
// 60 FPS (mostly with lower limits), so its own particles turned as made only at 60 FPS, the original game's (the PTDE
// effects mod) only at 30, and at 240 FPS every particle turned four times as often as at 60. Before each per-call
// function adds its one, the counter moves by the native frames (1/30 s with SfxSwayPtdeSpeed, else 1/60 s) the
// frame's step crossed, less one. A small cave at each entry: mov eax, [cell] ; add [rcx+20h], eax ; the moved
// instructions ; jmp back.
std::atomic<int> g_sway_state{0};
double g_sway_clock = 0.0;

void write_sway_cell(float dt) {
    double step = static_cast<double>(dt);
    if (!(step > 0.0) || step > 1.0) step = 1.0 / 60.0;
    const double rate = g_sfx_sway_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    const double before = g_sway_clock;
    g_sway_clock += step;
    if (g_sway_clock > 86400.0) g_sway_clock -= 86400.0;  // a day: whole on both grids
    const double was = before > g_sway_clock ? before - 86400.0 : before;
    long ticks = static_cast<long>(std::floor(g_sway_clock * rate + 1e-4) - std::floor(was * rate + 1e-4));
    if (ticks < 0) ticks = 0;
    if (ticks > 15) ticks = 15;
    *g_sway_cell = static_cast<int32_t>(ticks - 1);
}

bool patch_sfx_sway() {
    struct Site {
        uint32_t rva;
        uint8_t bytes[8];
        size_t len;
        const char* what;
    };
    // push rdi ; sub rsp,30h  /  mov rax,rsp ; push rbp ; lea rbp,[rax-38h]: no rip-relative operands, so they move.
    static const Site kSites[2] = {
        {0x00F69750, {0x40, 0x57, 0x48, 0x83, 0xEC, 0x30}, 6, "effect sway counter (Yurayura)"},
        {0x00F6A280, {0x48, 0x8B, 0xC4, 0x55, 0x48, 0x8D, 0x68, 0xC8}, 8, "effect sway counter (PartialFollow)"},
    };
    for (const Site& s : kSites) {
        if (std::memcmp(g_image + s.rva, s.bytes, s.len) != 0) {
            LOG_ERROR("FixSfxSway: the %s at 0x%08X does not match this build. Not patching.", s.what, s.rva);
            return false;
        }
    }
    auto* cell = static_cast<int32_t*>(alloc_near(g_image + kSites[0].rva));
    if (!cell) {
        LOG_ERROR("FixSfxSway: no memory near the game for the frame cell. Not patching.");
        return false;
    }
    *cell = 0;
    g_sway_clock = 0.0;
    g_sway_cell = cell;
    for (const Site& s : kSites) {
        uint8_t* site = g_image + s.rva;
        auto* page = static_cast<uint8_t*>(alloc_near(site));
        if (!page) {
            LOG_ERROR("FixSfxSway: no memory near the game for the %s cave. Not patching.", s.what);
            return false;
        }
        CaveEmitter e{page};
        e.b(0x8B);
        e.b(0x05);  // mov eax, [rip + cell]
        const size_t at = e.imm32();
        e.fix32(at, cell);
        for (uint8_t b : {0x01, 0x41, 0x20}) e.b(b);  // add [rcx+20h], eax
        e.put(s.bytes, s.len);
        e.b(0xE9);  // jmp back
        const size_t back = e.imm32();
        e.fix32(back, site + s.len);
        if (!finish_cave(site, s.len, page, s.what)) return false;
    }
    LOG_INFO("FixSfxSway: swaying effect particles turn on the %s frame grid (0x%08X, 0x%08X)",
             g_sfx_sway_ptde_speed.load(std::memory_order_relaxed) != 0 ? "original game's 30 FPS" : "60 FPS",
             kSites[0].rva, kSites[1].rva);
    return true;
}

// Effect trails (FixSfxTrails). FXParticleAppearance_Tracer (node type 40) keeps a trail's points in a history whose
// size is fixed when the trail starts (init 0x14117FAB0, trail +0x64): min(node data +0x90 * n, ceil(lifetime * n /
// step)) + 2, a step of 0 counting as 1/60 s, with the lifetime at +0x8C and n = the node's interpolated points
// (+0x94) + 1. The update (0x14117DD30) commits once more than the node's step (+0x88) has passed since the last
// commit (comiss at 0x14117EA13: xmm0 = now - last commit), and 260 of Remastered's 263 trail nodes have a step of 0:
// above 60 FPS the history fills before the lifetime ends and the oldest points drop early, so the trail is cut to
// about lifetime * 60 / FPS. The compare now uses a step just under a whole number of 60 FPS frames, so no frame rate
// sits on its border:
//  - SfxTrailsPtdeSpeed (the original game's look, and that of effects ported from it): the step the history needs to
//    hold 90% of the lifetime, 0.9 * n * lifetime / (capacity - 2n - 1), raised to 0.95/60 s when that is at most
//    1.05/60 s, else 0.95/30 s (a point every other frame at 60 FPS, as at 30). 62 of the 263 nodes get 0.95/30 s.
//  - else (Remastered's own 60 FPS look): 0.95/60 s, a point every frame up to 60 FPS, as before, and every 1/60 s
//    above it.
// An authored step above 1/30 s is kept (none in the game's data); a NaN step stays NaN (no commit, as before).
// rbx = the trail, rdi = the node's data; the cave keeps rax, xmm1 and xmm2 and leaves the compare's flags for the jbe
// after the site.
std::atomic<int> g_trails_state{0};
std::atomic<int> g_exposure_state{0};

bool patch_sfx_trails() {
    constexpr uint32_t kSiteRva = 0x0117EA13;  // comiss xmm0, [rdi+88h] ; jbe (no commit)
    static const uint8_t kSite[] = {0x0F, 0x2F, 0x87, 0x88, 0x00, 0x00, 0x00, 0x0F, 0x86};
    uint8_t* site = g_image + kSiteRva;
    if (std::memcmp(site, kSite, sizeof(kSite)) != 0) {
        LOG_ERROR("FixSfxTrails: the trail commit at %p does not match this build. Not patching.", site);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("FixSfxTrails: no memory near the game for the cave. Not patching.");
        return false;
    }
    const bool ptde = g_sfx_trails_ptde_speed.load(std::memory_order_relaxed) != 0;
    float* k = reinterpret_cast<float*>(page + 0x100);
    k[0] = 0.9f;                  // the share of the history the lifetime may fill
    k[1] = 0.95f / 30.0f;         // the 30 Hz step, and the most a needed step may be
    k[2] = 2.0f / 60.0f + 1e-4f;  // steps above this (a 30 FPS frame) are kept as authored
    k[3] = 1.05f / 60.0f;         // needed steps up to this get the 60 Hz step
    k[4] = 0.95f / 60.0f;         // the 60 Hz step
    auto* mode = reinterpret_cast<int32_t*>(page + 0x120);
    *mode = ptde ? 1 : 0;
    CaveEmitter e{page};
    auto put = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) e.b(b);
    };
    // A forward short jump: the opcode now, its distance set by land() at the target.
    auto jump = [&](uint8_t op) {
        e.b(op);
        const size_t at = e.len;
        e.b(0);
        return at;
    };
    auto land = [&](size_t at) { page[at] = static_cast<uint8_t>(e.len - (at + 1)); };
    put({0x48, 0x8D, 0x64, 0x24, 0xD8});                    // lea rsp, [rsp-28h]
    put({0x0F, 0x11, 0x0C, 0x24});                          // movups [rsp], xmm1
    put({0x0F, 0x11, 0x54, 0x24, 0x10});                    // movups [rsp+10h], xmm2
    put({0x48, 0x89, 0x44, 0x24, 0x20});                    // mov [rsp+20h], rax
    put({0x0F, 0x57, 0xC9});                                // xorps xmm1, xmm1          needed step 0
    put({0x8B, 0x05});                                      // mov eax, [rip + mode]
    e.fix32(e.imm32(), mode);
    put({0x85, 0xC0});                                      // test eax, eax
    const size_t to_have = jump(0x74);                      // je have_need              (Remastered's look)
    put({0x8B, 0x87, 0x94, 0x00, 0x00, 0x00});              // mov eax, [rdi+94h]        interpolated points
    put({0x85, 0xC0});                                      // test eax, eax
    put({0x7D, 0x02});                                      // jge +2
    put({0x31, 0xC0});                                      // xor eax, eax
    put({0xFF, 0xC0});                                      // inc eax                   n
    put({0xF3, 0x0F, 0x2A, 0xC8});                          // cvtsi2ss xmm1, eax
    put({0xF3, 0x0F, 0x59, 0x8F, 0x8C, 0x00, 0x00, 0x00});  // mulss xmm1, [rdi+8Ch]     * lifetime
    put({0xF3, 0x0F, 0x59, 0x0D});                          // mulss xmm1, [rip + 0.9]
    e.fix32(e.imm32(), &k[0]);
    put({0x8D, 0x44, 0x00, 0x01});                          // lea eax, [rax+rax+1]      2n + 1
    put({0xF7, 0xD8});                                      // neg eax
    put({0x03, 0x43, 0x64});                                // add eax, [rbx+64h]        capacity - (2n + 1)
    const size_t to_zero = jump(0x7E);                      // jle zero_need
    put({0xF3, 0x0F, 0x2A, 0xD0});                          // cvtsi2ss xmm2, eax
    put({0xF3, 0x0F, 0x5E, 0xCA});                          // divss xmm1, xmm2          needed step
    put({0xF3, 0x0F, 0x5D, 0x0D});                          // minss xmm1, [rip + 0.95/30]
    e.fix32(e.imm32(), &k[1]);
    const size_t to_have2 = jump(0xEB);                     // jmp have_need
    land(to_zero);
    put({0x0F, 0x57, 0xC9});                                // zero_need: xorps xmm1, xmm1
    land(to_have);
    land(to_have2);
    put({0xF3, 0x0F, 0x5F, 0x8F, 0x88, 0x00, 0x00, 0x00});  // have_need: maxss xmm1, [rdi+88h] (a NaN step stays NaN)
    put({0x0F, 0x2F, 0x0D});                                // comiss xmm1, [rip + 2/60]
    e.fix32(e.imm32(), &k[2]);
    const size_t to_keep1 = jump(0x7A);                     // jp keep                   NaN
    const size_t to_keep2 = jump(0x77);                     // ja keep                   above a 30 FPS frame
    put({0x0F, 0x2F, 0x0D});                                // comiss xmm1, [rip + 1.05/60]
    e.fix32(e.imm32(), &k[3]);
    const size_t to_30 = jump(0x77);                        // ja use30
    put({0xF3, 0x0F, 0x10, 0x0D});                          // movss xmm1, [rip + 0.95/60]
    e.fix32(e.imm32(), &k[4]);
    const size_t to_keep3 = jump(0xEB);                     // jmp keep
    land(to_30);
    put({0xF3, 0x0F, 0x10, 0x0D});                          // use30: movss xmm1, [rip + 0.95/30]
    e.fix32(e.imm32(), &k[1]);
    land(to_keep1);
    land(to_keep2);
    land(to_keep3);
    put({0x0F, 0x2F, 0xC1});                                // keep: comiss xmm0, xmm1
    put({0x0F, 0x10, 0x0C, 0x24});                          // movups xmm1, [rsp]
    put({0x0F, 0x10, 0x54, 0x24, 0x10});                    // movups xmm2, [rsp+10h]
    put({0x48, 0x8B, 0x44, 0x24, 0x20});                    // mov rax, [rsp+20h]
    put({0x48, 0x8D, 0x64, 0x24, 0x28});                    // lea rsp, [rsp+28h]
    e.b(0xE9);                                              // jmp back to the jbe
    e.fix32(e.imm32(), site + 7);
    if (!finish_cave(site, 7, page, "effect trail commit")) return false;
    LOG_INFO("FixSfxTrails: effect trails keep their length at any frame rate, %s (0x%08X)",
             ptde ? "as in the original game (SfxTrailsPtdeSpeed)" : "as at Remastered's 60 FPS", kSiteRva);
    return true;
}

// Effect spawn timing (FixSfxSpawnRate). The effect state machine (0x140FE2E60, the original game's 0x546550) runs an
// emitter template's state each frame: templates 2020 and 2024 (and 2023) wait until the state's clock (node +0x78)
// reaches the interval of their timing block (+0x0C, or +0x10), then spawn and restart the clock at 0, dropping
// whatever the last frame went past the interval. Remastered raised every interval below 1/30 s to exactly 1/30 s in
// its data (3,247 values; the Prepare to Die Edition effects mod does the same), and its other intervals are whole
// sixtieths (3,179 values): at 60 FPS every one of them sits on a frame's end, so a frame that came a fraction of a
// millisecond early made the emitter wait a whole frame more. In the original game the same 1/30 s rule thinned the
// Demon Ruins bonfire's particles from 878 to 646 a second at 30 FPS. The clock is now compared with 1/600 s added
// (0.05/30 s, the margin of the original game's fix): the state's movss load goes through a cave that adds it. The
// templates whose intervals Remastered counts in whole milliseconds (2031 to 2035) round the clock to a millisecond
// and get at least 33 ms from the game itself, so they keep the half millisecond that rounding gives.
std::atomic<int> g_spawn_state{0};

bool patch_sfx_spawn_rate() {
    struct Site {
        uint32_t rva;
        uint8_t bytes[9];
        const char* what;
    };
    // movss xmm0, [rbx+78h] ; comiss xmm0, [rdi+0Ch] / [rdi+10h] ; jb (wait). Only the 5-byte load moves.
    static const Site kSites[2] = {
        {0x00FE300E, {0xF3, 0x0F, 0x10, 0x43, 0x78, 0x0F, 0x2F, 0x47, 0x0C}, "effect spawn timer (templates 2020, 2024)"},
        {0x00FE30CC, {0xF3, 0x0F, 0x10, 0x43, 0x78, 0x0F, 0x2F, 0x47, 0x10}, "effect spawn timer (template 2023)"},
    };
    for (const Site& s : kSites) {
        if (std::memcmp(g_image + s.rva, s.bytes, sizeof(s.bytes)) != 0) {
            LOG_ERROR("FixSfxSpawnRate: the %s at 0x%08X does not match this build. Not patching.", s.what, s.rva);
            return false;
        }
    }
    for (const Site& s : kSites) {
        uint8_t* site = g_image + s.rva;
        auto* page = static_cast<uint8_t*>(alloc_near(site));
        if (!page) {
            LOG_ERROR("FixSfxSpawnRate: no memory near the game for the %s cave. Not patching.", s.what);
            return false;
        }
        auto* margin = reinterpret_cast<float*>(page + 0x80);
        *margin = 0.05f / 30.0f;
        CaveEmitter e{page};
        e.put(s.bytes, 5);                                   // movss xmm0, [rbx+78h]
        for (uint8_t b : {0xF3, 0x0F, 0x58, 0x05}) e.b(b);  // addss xmm0, [rip + margin]
        e.fix32(e.imm32(), margin);
        e.b(0xE9);  // jmp back to the comiss
        e.fix32(e.imm32(), site + 5);
        if (!finish_cave(site, 5, page, s.what)) return false;
    }
    LOG_INFO("FixSfxSpawnRate: effect spawn timers fire up to 1/600 s early, off the frame's end (0x%08X, 0x%08X)",
             kSites[0].rva, kSites[1].rva);
    return true;
}

void store_hit_record_time(uint8_t* entry, float life) {
    *reinterpret_cast<float*>(entry + 4) =
        hitrecord_adjust(life, static_cast<double>(current_step()), bullet_rate());
}

bool patch_bullet_hit_timing() {
    static const uint8_t kExpect[8] = {0xF3, 0x41, 0x0F, 0x11, 0x70, 0x04, 0xEB, 0x02};
    uint8_t* site = image_rva(kHitRecordTimeRva);
    if (std::memcmp(site, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("Bullet hit record timing at 0x%08X does not match this build. Not patching.", kHitRecordTimeRva);
        return false;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("Could not allocate the bullet hit record stub (Win32=%lu)", GetLastError());
        return false;
    }
    CaveEmitter e{page};
    emit_guarded_call(
        e, reinterpret_cast<const void*>(&store_hit_record_time),
        [](CaveEmitter& c) {
            for (uint8_t b : {0x4C, 0x89, 0xC1}) c.b(b);  // mov rcx, r8 (the entry)
            for (uint8_t b : {0x0F, 0x28, 0xCE}) c.b(b);  // movaps xmm1, xmm6 (the record's lifetime)
        },
        [](CaveEmitter&) {});
    e.b(0xE9);  // jmp back to the game's jmp to the epilogue
    const size_t back = e.imm32();
    e.fix32(back, site + 6);
    if (!finish_cave(site, 6, page, "bullet hit record timing")) {
        return false;
    }
    LOG_INFO("Bullet hit records run out on %s frames (site 0x%08X)",
             g_bullet_ptde_speed.load(std::memory_order_relaxed) != 0 ? "the original game's 30 FPS"
                                                                       : "Remastered's 60 FPS",
             kHitRecordTimeRva);
    return true;
}

// Event script waits on native frames (src/common/eventwait.h). Remastered's EcTestPassTime (vtable RVA 0x1400390)
// counts a wait down in slot 1 (fn 0x7E8D00: rcx = the condition, xmm1 = the frame time; remaining at +0x28, done
// bit 0 of +0x10). The slot points to ours, which counts the wait in game time and ends it on the frame nearest to
// the native countdown's end.
constexpr uint32_t kPassTimeVtableRva = 0x1400390;
constexpr uint32_t kPassTimeTestRva = 0x7E8D00;
std::atomic<int> g_eventwait_state{0};

void hook_pass_time(uint8_t* self, float dt) {
    const double rate = g_event_wait_ptde_speed.load(std::memory_order_relaxed) != 0 ? 30.0 : 60.0;
    const bool done = eventwait::step(self, reinterpret_cast<float*>(self + 0x28), dt, rate, GetTickCount64());
    self[0x10] = static_cast<uint8_t>(done ? (self[0x10] | 1) : (self[0x10] & 0xFE));
}

bool patch_event_waits() {
    static const uint8_t kExpect[8] = {0xF3, 0x0F, 0x10, 0x51, 0x28, 0x0F, 0x57, 0xC0};
    auto** slot = reinterpret_cast<void**>(image_rva(kPassTimeVtableRva + 8));
    uint8_t* test = image_rva(kPassTimeTestRva);
    if (*slot != test || std::memcmp(test, kExpect, sizeof(kExpect)) != 0) {
        LOG_ERROR("FixEventWaits: the event wait test (vtable 0x%08X) does not match this build. Not patching.",
                  kPassTimeVtableRva);
        return false;
    }
    if (!patch_pointer(slot, reinterpret_cast<void*>(&hook_pass_time))) {
        LOG_ERROR("FixEventWaits: could not patch the event wait test (Win32=%lu)", GetLastError());
        return false;
    }
    LOG_INFO("FixEventWaits: event script waits last as at %s (the wait test, vtable 0x%08X)",
             g_event_wait_ptde_speed.load(std::memory_order_relaxed) != 0 ? "the original game's 30 FPS"
                                                                           : "Remastered's 60 FPS",
             kPassTimeVtableRva);
    return true;
}

// FixNetworkTimers. The game's network code keeps its time in 1/60 s frames, from two places that
// receive a fixed 1/60 on every displayed frame:
//  * The network manager (FrpgNetManImp, [0x1C8A9A0]) is updated from the world frame (0x15CE90), which
//    loads the constant 1/60 (0x12CCC78) as its step and passes it at 0x15D622 to the update (0x77BFE0).
//    That steps the matchmaking controllers (0x7F6510: invasion, visitor, arena quick match and the
//    others) and the network databases (+0xB48 to +0xBA0: connection, nodes, wandering ghosts, blood
//    messages, bloodstains, bonfires, event meddling, item vagrants, rankings, arena entrants, invitations
//    and the rest), with their request intervals (messages every 120 s, ghosts played every 6 to 18 s),
//    the lifetimes of what they hold (a wandering ghost's 40 s, a statue's 300 s) and the time limits of
//    their server jobs (10 s and 60 s, SchedUtil::TimeoutDecoratorJob 0x10E14D0).
//  * In game, the network step (NS_FRPG::TestNetStep, a retail step despite its name) runs its one state,
//    entry 0 of its step table (0x1A2A078), the update 0x28CB40, with the scheduler's step. It hands that
//    step to the wandering ghosts (WanderGhostMan, 0x420050: each ghost's clock at +0x10, checked against
//    the ghost database's times) and to the session manager's update (FrpgSessionManagerImp [0x1C7D010],
//    0x50BA40, called at 0x28CC0A), and to the bloodstain and summon sign managers, which do not use it.
//    The session update counts the Steam block list's refresh (0x503BF0: every 12 s, ISteamFriends blocked
//    and ignored users), the 1-second window of its traffic counters (+0x308), the host's empty-room timer
//    (+0x328), the lone member's 10 s (+0x364, 0x50FB10) and its job queue (+0x380), where a guest's join
//    sequence (0x50DEB0) has 60 s to finish. Outside the game the boot flow (table 0x1C8B080) calls the
//    session update from its title, login and loading entries with its own step; no session runs there.
// So at 120 FPS all of it ran twice as fast as the game's own 60 FPS (a 2026-12 player report measured the
// block list refreshing every 6 s), at 240 FPS four times. The call at 0x15D622 goes through a relay that
// scales the step by frame time * 60, as Havok's (same function; Arxan leaves both alone), and the network
// step's table entry, plain data, is swapped for a function that hands the update frame time * 60 * its
// step. (A 2026-12-04 first version swapped the boot flow's entry 70 instead, on the belief that the flow
// sits there in game: it sits in entry 68 there, which calls no session update, and entry 70 only waits for
// the game to end on a quit to the title. Measured on a running game.)
constexpr uint32_t kNetManCall = 0x15D622;   // call FrpgNetManImp::Update in the world frame (0x15CE90)
constexpr uint32_t kNetManUpdate = 0x77BFE0;
constexpr uint32_t kNetStepSlot = 0x1A2A078;    // TestNetStep's step table, entry 0
constexpr uint32_t kNetStepUpdate = 0x28CB40;
constexpr uint32_t kNetStepSessionCall = 0x28CC0A;  // call FrpgSessionManagerImp::Update in that update
constexpr uint32_t kSessionUpdate = 0x50BA40;

// A step state is called as (step, step time) and may get a pointer in r8 (the dispatchers pass one): the
// hook passes r8 and r9 on untouched.
using NetStepFn = uint64_t (*)(void* step, float frame_time, void* r8, void* r9);
NetStepFn g_net_step = nullptr;
std::atomic<int> g_net_step_logged{0};

uint64_t hook_net_step(void* step, float frame_time, void* r8, void* r9) {
    float scaled = frame_time;
    if (g_scheduler_active.load(std::memory_order_acquire) != 0) {
        scaled = scaled_frame(frame_time);
        if (g_net_step_logged.exchange(1) == 0) {
            LOG_INFO("Network step: incoming=%.9f corrected=%.9f", frame_time, scaled);
        }
    }
    return g_net_step(step, scaled, r8, r9);
}

bool patch_network_timers() {
    // movaps xmm1,xmm6 ; mov rcx,[rip+FrpgNetManImp] ; call <update>
    static const uint8_t kNetCallHead[] = {0x0F, 0x28, 0xCE, 0x48, 0x8B, 0x0D};
    // TestNetStep's update: mov [rsp+10h],rbx ; mov [rsp+18h],rbp ; mov [rsp+20h],rsi ; push rdi ; sub rsp,70h
    static const uint8_t kNetStepHead[] = {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18,
                                           0x48, 0x89, 0x74, 0x24, 0x20, 0x57, 0x48, 0x83, 0xEC, 0x70};
    // ... mov rcx,[rip+FrpgSessionManagerImp] ; movaps xmm1,xmm6 ; call <session update>
    static const uint8_t kSessionCallHead[] = {0x0F, 0x28, 0xCE, 0xE8};
    auto** slot = reinterpret_cast<void**>(image_rva(kNetStepSlot));
    uint8_t* update = image_rva(kNetStepUpdate);
    const uint8_t* call = image_rva(kNetStepSessionCall);
    int32_t rel = 0;
    std::memcpy(&rel, call + 1, sizeof(rel));
    if (*slot != update || std::memcmp(update, kNetStepHead, sizeof(kNetStepHead)) != 0 ||
        std::memcmp(call - 3, kSessionCallHead, sizeof(kSessionCallHead)) != 0 ||
        call + 5 + rel != image_rva(kSessionUpdate) ||
        std::memcmp(image_rva(kNetManCall) - 10, kNetCallHead, sizeof(kNetCallHead)) != 0) {
        LOG_ERROR("FixNetworkTimers: the network updates do not match this build (network step entry %p). "
                  "Not patching.", *slot);
        return false;
    }
    g_net_step = reinterpret_cast<NetStepFn>(update);
    if (!patch_pointer(slot, reinterpret_cast<void*>(&hook_net_step))) {
        LOG_ERROR("FixNetworkTimers: could not patch the network step's table (Win32=%lu). Not patching.",
                  GetLastError());
        return false;
    }
    float* cell = nullptr;
    g_net_relay = relay_scaled_call(kNetManCall, kNetManUpdate, "Network manager", &cell);
    if (!g_net_relay) {
        LOG_ERROR("FixNetworkTimers: only the network step (session manager, wandering ghosts) counts real time "
                  "(the network manager's call was left as it is)");
        return false;
    }
    g_net_cell = cell;
    LOG_INFO("FixNetworkTimers: the network manager and the network step (session manager, wandering ghosts) "
             "count real time (their step scaled by %.6f, follows the frame time)", *cell);
    return true;
}

void try_delayed_patches() {
    // Arxan rejects .text writes during the protected startup path. Wait until
    // the scheduler switch has stuck and the process has been up for a few seconds.
    if (g_scheduler_active.load(std::memory_order_acquire) == 0 || GetTickCount64() - g_install_ms < 5000) {
        return;
    }
    int expected = 0;
    if (g_havok_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_havok();
        g_havok_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_net_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_network_timers.load(std::memory_order_relaxed) == 0 || patch_network_timers();
        g_net_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_menu_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_menu();
        g_menu_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_speed_state.compare_exchange_strong(expected, 1)) {
        const bool ok = !g_fix_graze.load(std::memory_order_relaxed) || patch_speed();
        g_speed_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_decay_state.compare_exchange_strong(expected, 1)) {
        const bool ok = !g_fix_damping.load(std::memory_order_relaxed) || patch_decay();
        g_decay_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_bullet_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_bullets();
        g_bullet_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_slide_state.compare_exchange_strong(expected, 1)) {
        const bool ok = !g_fix_slide.load(std::memory_order_relaxed) || patch_slide();
        g_slide_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_jump_state.compare_exchange_strong(expected, 1)) {
        const bool ok = !g_fix_jump.load(std::memory_order_relaxed) || patch_jump();
        g_jump_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_foot_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_foot_ik.load(std::memory_order_relaxed) == 0 || patch_foot_ik();
        g_foot_state.store(ok ? 2 : -1);
    }
    // Always in place (the settings page switches FootIkNpcs live); with it off the question is the game's.
    expected = 0;
    if (g_foot_npcs_state.compare_exchange_strong(expected, 1)) {
        g_foot_npcs_state.store(patch_foot_ik_npcs() ? 2 : -1);
    }
    expected = 0;
    if (g_step_down_state.compare_exchange_strong(expected, 1)) {
        const bool ok = (!g_fix_step_down.load(std::memory_order_relaxed) &&
                         !g_step_height_ptde.load(std::memory_order_relaxed)) ||
                        patch_ground_snap();
        g_step_down_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_step_up_state.compare_exchange_strong(expected, 1)) {
        // Also for FixStepDown alone: the wrapper hands each frame's time step to its reach.
        const bool ok = (g_fix_step_up.load(std::memory_order_relaxed) == 0 &&
                         g_fix_step_down.load(std::memory_order_relaxed) == 0) ||
                        patch_step_up();
        g_step_up_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_velocity_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_step_down.load(std::memory_order_relaxed) == 0 || patch_velocity_call();
        g_velocity_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_move_dt_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_move_dt();
        g_move_dt_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_gauge_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_ui.load(std::memory_order_relaxed) == 0 || patch_gauge();
        g_gauge_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_gauge_follow_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_ui.load(std::memory_order_relaxed) == 0 || patch_gauge_follow();
        g_gauge_follow_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_stamina_tick_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_stamina_tick.load(std::memory_order_relaxed) == 0 || patch_stamina_tick();
        g_stamina_tick_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_soul_state.compare_exchange_strong(expected, 1)) {
        // With the protection on, a changed soul counter is reported online (code 0x177A): only where this run's
        // reports cannot carry it.
        bool ok = true;
        if (g_fix_soul_counter.load(std::memory_order_relaxed) != 0) {
            if (const char* why = soul_counter_unreported()) {
                LOG_INFO("FixSoulCounter: in, as %s", why);
                ok = patch_soul_counter();
            } else {
                LOG_INFO("FixSoulCounter: not in this run: the game's protection is on and the game can go online "
                         "(beside PvP Overhaul), where it reports a changed soul counter as tampering");
            }
        }
        g_soul_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_played_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_timers.load(std::memory_order_relaxed) == 0 || !soul_counter_unreported() ||
                        patch_played_time();
        g_played_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_slide_contact_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_slide_contact.load(std::memory_order_relaxed) == 0 || patch_slide_contact();
        g_slide_contact_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_slide_steer_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_slide_steer.load(std::memory_order_relaxed) == 0 || patch_slide_steer();
        g_slide_steer_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_switchback_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_switchback.load(std::memory_order_relaxed) == 0 || patch_switchback();
        g_switchback_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_hitrecord_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_bullet_hit_timing.load(std::memory_order_relaxed) == 0 || patch_bullet_hit_timing();
        g_hitrecord_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_distortion_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_sfx_distortion.load(std::memory_order_relaxed) == 0 || patch_sfx_distortion();
        g_distortion_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_sway_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_sfx_sway.load(std::memory_order_relaxed) == 0 || patch_sfx_sway();
        g_sway_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_trails_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_sfx_trails.load(std::memory_order_relaxed) == 0 || patch_sfx_trails();
        g_trails_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_exposure_state.compare_exchange_strong(expected, 1)) {
        // Also installed when off while the settings page can switch it on (the hooks then pass everything through
        // and read nothing), and in the diagnostics build for its readings (`sfxexp`).
        const int mode = g_sfx_exposure_ptde.load(std::memory_order_relaxed);
        const bool ok = (mode == 0 && !FPSU_DIAGNOSTICS && !g_settings_menu_on.load(std::memory_order_relaxed)) ||
                        sfx_exposure_install(mode);
        g_exposure_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_spawn_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_sfx_spawn_rate.load(std::memory_order_relaxed) == 0 || patch_sfx_spawn_rate();
        g_spawn_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_roll_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_roll_direction.load(std::memory_order_relaxed) == 0 || patch_roll_direction();
        g_roll_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_eventwait_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_event_waits.load(std::memory_order_relaxed) == 0 || patch_event_waits();
        g_eventwait_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_speffect_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_speffect_timing.load(std::memory_order_relaxed) == 0 || patch_speffect_timing();
        g_speffect_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_stick_flick_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_stick_flick.load(std::memory_order_relaxed) == 0 || patch_stick_flick();
        g_stick_flick_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_objgauge_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_input_log.load(std::memory_order_relaxed) == 0 || patch_objgauge_log();
        g_objgauge_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_swirl_state.compare_exchange_strong(expected, 1)) {
        const bool ok = true;  // the swirl counters are handled in hook_loading
        g_swirl_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_camera_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_camera() && (g_fix_camera.load(std::memory_order_relaxed) == 0 || patch_camera_gains());
        g_camera_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_ghost_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_ghosts.load(std::memory_order_relaxed) == 0 || patch_ghosts();
        g_ghost_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_turn_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_lock_on_turn.load(std::memory_order_relaxed) == 0 || patch_turn();
        g_turn_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_frame_const_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_frame_constants();
        g_frame_const_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_script_gc_state.compare_exchange_strong(expected, 1)) {
        const bool ok = g_fix_script_memory.load(std::memory_order_relaxed) == 0 || patch_script_gc();
        g_script_gc_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_script_panic_state.compare_exchange_strong(expected, 1)) {
        const bool ok = patch_script_panic_log();
        g_script_panic_state.store(ok ? 2 : -1);
    }
    expected = 0;
    if (g_trace_state.compare_exchange_strong(expected, 1)) {
        const bool ok = !trace_active() || (patch_trace() && patch_graze_probe());
        g_trace_state.store(ok ? 2 : -1);
    }
}

void note_presses_impl(void* detector, void* input_state, void* resolved, size_t stride, size_t action_offset,
                       size_t bits_offset, uint8_t kind, bool* held) {
    if (g_scheduler_active.load(std::memory_order_acquire) == 0 || !detector || !input_state || !resolved) {
        return;
    }
    auto* base = static_cast<uint8_t*>(resolved);
    auto* entry = *reinterpret_cast<uint8_t**>(base + 0x10);
    auto* end = *reinterpret_cast<uint8_t**>(base + 0x18);
    auto* bits = *reinterpret_cast<uint32_t**>(static_cast<uint8_t*>(input_state) + bits_offset);
    if (!entry || !end || end < entry || static_cast<size_t>(end - entry) > 0x1000 || !bits) {
        return;
    }

    spin_lock(g_pulse_lock);
    *held = true;
    PulseSource* source = nullptr;
    for (auto& candidate : g_sources) {
        if ((candidate.detector == detector && candidate.kind == kind) || !candidate.detector) {
            source = &candidate;
            if (!candidate.detector) {
                candidate.detector = detector;
                candidate.kind = kind;
            }
            break;
        }
    }
    if (!source) {
        *held = false;
        spin_unlock(g_pulse_lock);
        return;
    }
    for (; entry + stride <= end; entry += stride) {
        const int action = *reinterpret_cast<int*>(entry + action_offset);
        if (action < 0 || action >= kMaxActions) {
            continue;
        }
        const uint32_t mask = 1u << (action & 31);
        uint32_t* word = &source->bits[static_cast<unsigned>(action) >> 5];
        const bool active = (bits[static_cast<unsigned>(action) >> 5] & mask) != 0;
        const bool was = (*word & mask) != 0;
        if (active) {
            *word |= mask;
        } else {
            *word &= ~mask;
        }
        if (!active || was) {
            continue;
        }
        const uint64_t now = GetTickCount64();
        if (g_input_log.load(std::memory_order_relaxed) != 0 && ((action >= 0x50 && action <= 0x54) || action == 0x70)) {
            LOG_INFO("[input] pulse action=0x%02X source=%s", action,
                     kind == 0 ? "press" : (kind == 1 ? "press-alt" : (kind == 2 ? "repeat" : "repeat-alt")));
        }
        const uint64_t batch = static_cast<uint64_t>(g_pulse_batch_ms.load(std::memory_order_relaxed));
        int64_t generation = g_pulse_generation.load(std::memory_order_relaxed);
        if (generation == 0 || now - batch > 40) {
            generation = g_pulse_generation.fetch_add(1) + 1;
            g_pulse_batch_ms.store(static_cast<int64_t>(now), std::memory_order_relaxed);
        }
        g_action_generation[action].store(generation, std::memory_order_relaxed);
        g_action_ms[action].store(static_cast<int64_t>(now), std::memory_order_relaxed);
    }
    *held = false;
    spin_unlock(g_pulse_lock);
}

// The input structures belong to the game; if one of them is ever not what the layout above
// expects, skip the pulse instead of faulting inside the game's input thread.
void note_presses(void* detector, void* input_state, void* resolved, size_t stride, size_t action_offset,
                  size_t bits_offset, uint8_t kind) {
    bool held = false;
    __try {
        note_presses_impl(detector, input_state, resolved, stride, action_offset, bits_offset, kind, &held);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (held) {
            spin_unlock(g_pulse_lock);
        }
        static std::atomic<int> reported{0};
        if (reported.fetch_add(1) < 3) {
            LOG_ERROR("Input pulse read faulted and was skipped (layout mismatch?)");
        }
    }
}

void try_install_hold_state();

void hook_sim(void* step, float frame_time) {
    remote_game_frame();
    if (g_scheduler_active.load(std::memory_order_acquire) == 0) {
        g_sim(step, frame_time);
        return;
    }
    g_sim_count.fetch_add(1, std::memory_order_relaxed);
    // Measure first: the work below (first-time patching, logging) must not count as frame time.
    const float dt = advance_frame_dt();
#if FPSU_DIAGNOSTICS
    if (g_step_log.load(std::memory_order_relaxed) > 0) {
        g_step_log.fetch_sub(1);
        LOG_INFO("A step after the loading screen: %.3f ms", dt * 1000.0f);
    }
#endif
    apply_frame_step(dt);
    write_gauge_factors(dt);
    write_slide_steer(dt);
    if (g_fix_hold.load(std::memory_order_relaxed) != 0) {
        try_install_hold_state();
    }
    try_delayed_patches();
    update_speed_factors();
    const float corrected = scaled_frame(frame_time);
    ladder_update(corrected);
    if (g_sim_logged.exchange(1) == 0) {
        LOG_INFO("Simulation step: incoming=%.9f corrected=%.9f target=%u variable=%d", frame_time, corrected,
                 g_target_fps.load(), g_variable_dt.load());
    }
    sample_script_memory();
    g_sim(step, corrected);
}

// Title, common, and in-game menus are their own scheduler steps. Each still
// receives a fixed 1/60 on every displayed frame, so widget animation runs at
// TargetFPS/60. Scale that step the same way as simulation.
float menu_step_time(float frame_time) {
    if (g_scheduler_active.load(std::memory_order_acquire) == 0) {
        return frame_time;
    }
    const float corrected = scaled_frame(frame_time);
    if (g_menu_step_logged.exchange(1) == 0) {
        LOG_INFO("Menu animation step: incoming=%.9f corrected=%.9f", frame_time, corrected);
    }
    return corrected;
}

void hook_common_menu(void* step, float frame_time, void* context) {
    g_common_menu(step, menu_step_time(frame_time), context);
}

void hook_ingame_menu(void* step, float frame_time, void* context) {
    g_ingame_menu(step, menu_step_time(frame_time), context);
}

void hook_title_menu(void* step, float frame_time, void* context) {
    g_title_menu(step, menu_step_time(frame_time), context);
}

// The loading screen dialog (FrpgMenuDlgNowLoading, vtable slot 16 = update) is not run by the menu
// steps hooked above, and it is drawn while the simulation is stopped, so it gets a fixed 1/60 on
// every frame it is drawn and its swirl ran at the display rate. It is given the real time since
// its previous update instead.
constexpr uint32_t kLoadingVtable = 0x13CA258;
constexpr uint32_t kLoadingFn = 0x6FEC50;
using DialogUpdateFn = void (*)(void* dialog, float frame_time);
DialogUpdateFn g_loading = nullptr;
void** g_loading_slot = nullptr;
std::atomic<int> g_loading_logged{0};

void hook_loading(void* dialog, float frame_time) {
    static int64_t freq = 0;
    static int64_t last = 0;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    float dt = frame_time;
    if (last != 0) {
        const double elapsed = static_cast<double>(now.QuadPart - last) / static_cast<double>(freq);
        if (elapsed > 0.0 && elapsed < 0.25) {
            dt = static_cast<float>(elapsed);
        }
    }
    last = now.QuadPart;
    if (g_input_log.load(std::memory_order_relaxed) != 0) {
        static int64_t mark = 0;
        static uint32_t calls = 0;
        static double sum = 0.0;
        static uint32_t swirl_mark = 0;
        if (mark == 0) {
            mark = now.QuadPart;
        }
        ++calls;
        sum += frame_time;
        const double wall = static_cast<double>(now.QuadPart - mark) / static_cast<double>(freq);
        if (wall >= 1.0) {
            const uint32_t swirl = g_swirl_total.load(std::memory_order_relaxed);
            LOG_INFO("[loading] %u updates, incoming dt summed %.3f s over %.3f s wall, swirl steps %u", calls, sum, wall,
                     swirl - swirl_mark);
            swirl_mark = swirl;
            calls = 0;
            sum = 0.0;
            mark = now.QuadPart;
        }
    }
    if (g_loading_logged.exchange(1) == 0) {
        LOG_INFO("Loading screen step: incoming=%.9f corrected=%.9f", frame_time, dt);
    }
    // The dialog adds one to two counters ([+0x208], [+0x20C], wrapping at 100) every time it is
    // updated; they turn the bonfire swirl. Set them so that its own increment lands on the value
    // they should have after the 1/30 s steps that really elapsed. (Done here, through the vtable,
    // so it works from the very first loading screen, before code patches are allowed.)
    {
        auto* counters = reinterpret_cast<int*>(static_cast<uint8_t*>(dialog) + 0x208);
        const uint32_t steps = swirl_steps();
        if (counters[0] >= 0 && counters[0] < 100 && counters[1] >= 0 && counters[1] < 100) {
            counters[0] = static_cast<int>((static_cast<uint32_t>(counters[0]) + steps) % 100) - 1;
            counters[1] = static_cast<int>((static_cast<uint32_t>(counters[1]) + steps) % 100) - 1;
        }
    }
    g_loading(dialog, dt);
}

bool install_loading_hook() {
    g_loading_slot = reinterpret_cast<void**>(image_rva(kLoadingVtable) + 16 * sizeof(void*));
    if (*g_loading_slot != image_rva(kLoadingFn)) {
        LOG_ERROR("Loading screen update slot does not match this build");
        g_loading_slot = nullptr;
        return false;
    }
    g_loading = reinterpret_cast<DialogUpdateFn>(*g_loading_slot);
    if (!patch_pointer(g_loading_slot, reinterpret_cast<void*>(hook_loading))) {
        g_loading = nullptr;
        g_loading_slot = nullptr;
        LOG_ERROR("Could not hook the loading screen update (Win32=%lu)", GetLastError());
        return false;
    }
    LOG_INFO("Loading screen update follows real time");
    return true;
}

// Held-button counters. The HUD shortcut handler asks the input system for the state of the D-pad
// buttons (index 0xC = down, 0xD = up; slot 6 of the input object's vtable): the answer is the
// number of frames the button has been held, and 15 triggers the hold action (down: back to the
// first quick item). Counted in frames, 15 is a quarter of a second at 60 FPS and 62 ms at 240, so
// the hold fired during an ordinary tap (and below 60 FPS it took longer). The answer is the count a
// 60 FPS game would have reached in the real time the button has been down, and 15 is reported
// once. Below 60 FPS that count moves by several per frame, so the frame that would pass 15 reports
// 15 itself.
constexpr uint32_t kInputObjectRva = 0x1CB5420;
constexpr uint32_t kHoldStateFn = 0xC95E50;
constexpr int kHoldFrames = 15;
using HoldStateFn = int (*)(void* self, int index);
HoldStateFn g_hold_orig = nullptr;
std::atomic<int> g_hold_state{0};
int g_hold_attempts = 0;

struct HoldTrack {
    int64_t start = 0;
    int last = 0;
};
HoldTrack g_hold[2];

int hook_hold_state(void* self, int index) {
    const int result = g_hold_orig(self, index);
    if (index != 0xC && index != 0xD) {
        return result;
    }
    static int64_t freq = 0;
    HoldTrack& t = g_hold[index - 0xC];
    if (result <= 0) {
        t.start = 0;
        t.last = 0;
        return result;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    if (t.start == 0 || result == 1) {
        t.start = now.QuadPart;
        t.last = 0;
    }
    const double held = static_cast<double>(now.QuadPart - t.start) / static_cast<double>(freq);
    int n = 1 + static_cast<int>(held * 60.0);
    if (n > kHoldFrames && t.last < kHoldFrames) {
        n = kHoldFrames;
    }
    int answer = n;
    if (n == t.last) {
        answer = n | 0x100;  // already reported this count; a threshold test must not see it twice
    } else {
        t.last = n;
    }
    if (g_input_log.load(std::memory_order_relaxed) != 0 && (answer == 0xF || answer == 1)) {
        LOG_INFO("[input] hold index=0x%X answer=0x%X (game counted %d, %.3f s held)", index, answer, result, held);
    }
    return answer;
}

void try_install_hold_state() {
    if (g_hold_state.load(std::memory_order_relaxed) != 0 || ++g_hold_attempts > 3000) {
        return;
    }
    const uintptr_t object = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(image_rva(kInputObjectRva)));
    if (!object) {
        return;
    }
    const uintptr_t vtable = safe_value<uintptr_t>(object);
    void* in_slot = nullptr;
    if (!vtable || !safe_get(vtable + 6 * sizeof(void*), &in_slot)) {
        return;
    }
    void** slot = reinterpret_cast<void**>(vtable) + 6;
    if (in_slot != image_rva(kHoldStateFn)) {
        LOG_ERROR("Input state slot does not match this build");
        g_hold_state.store(-1);
        return;
    }
    g_hold_orig = reinterpret_cast<HoldStateFn>(in_slot);
    if (!patch_pointer(slot, reinterpret_cast<void*>(hook_hold_state))) {
        g_hold_orig = nullptr;
        LOG_ERROR("Could not hook the held-button counters (Win32=%lu)", GetLastError());
        g_hold_state.store(-1);
        return;
    }
    g_hold_state.store(1);
    LOG_INFO("D-pad hold counter follows real time (hold = 15 frames at 60 FPS)");
}

void hook_fx(void* manager, float frame_time) {
    // Code patches are applied only from the simulation hook (the thread that runs the patched
    // code), never from here, so no other thread can be executing a site while it is rewritten.
    if (g_scheduler_active.load(std::memory_order_acquire) == 0) {
        g_fx(manager, frame_time);
        return;
    }
    const float corrected = scaled_frame(frame_time);
    if (g_fx_logged.exchange(1) == 0) {
        LOG_INFO("FX step: incoming=%.9f corrected=%.9f", frame_time, corrected);
    }
    g_fx(manager, corrected);
}

void hook_remo(void* step, float frame_time, void* task) {
    if (g_scheduler_active.load(std::memory_order_acquire) == 0) {
        g_remo(step, frame_time, task);
        return;
    }
    const float corrected = scaled_frame(frame_time);
    if (g_remo_logged.exchange(1) == 0) {
        LOG_INFO("Remo step: incoming=%.9f corrected=%.9f", frame_time, corrected);
    }
    g_remo(step, corrected, task);
}

void hook_press(void* detector, void* input_state, void* entries, void* settings, float frame_time) {
    void* resolved = g_press_lookup(settings, 0);
    g_press(detector, input_state, entries, settings, frame_time);
    note_presses(detector, input_state, resolved, 8, 4, 0x198, 0);
}

void hook_press_alt(void* detector, void* input_state, void* entries, void* settings, float frame_time) {
    void* resolved = g_press_alt_lookup(settings, 0);
    g_press_alt(detector, input_state, entries, settings, frame_time);
    note_presses(detector, input_state, resolved, 8, 4, 0x50, 1);
}

void hook_repeat(void* detector, void* input_state, void* entries, void* settings, float frame_time) {
    void* resolved = g_repeat_lookup(settings, 0);
    g_repeat(detector, input_state, entries, settings, correct_repeat_time(frame_time));
    note_presses(detector, input_state, resolved, 12, 8, 0x198, 2);
}

void hook_repeat_alt(void* detector, void* input_state, void* entries, void* settings, float frame_time) {
    void* resolved = g_repeat_alt_lookup(settings, 0);
    g_repeat_alt(detector, input_state, entries, settings, correct_repeat_time(frame_time));
    note_presses(detector, input_state, resolved, 12, 8, 0x50, 3);
}

bool writable_private(const MEMORY_BASIC_INFORMATION& info) {
    return info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && (info.Protect & 0xFF) == PAGE_READWRITE &&
           (info.Protect & PAGE_GUARD) == 0;
}

// Memory scans. The game keeps allocating and releasing memory while these walk it, so a page
// that VirtualQuery reported as committed can be gone by the time it is read. The regions are read
// in chunks through safe_read (saferead.h), which cannot fault: a vanished page ends that region's
// scan (counted as a fault) instead of raising an access violation. A structured guard caught those
// too, but PvP Overhaul's crash handler ends the game on the first-chance exception before it runs.
struct ScanStats {
    unsigned regions = 0;
    unsigned faults = 0;
    uint64_t bytes = 0;
};

constexpr size_t kScanChunk = 0x10000;  // bytes per read; a multiple of 8

// Calls TEST(chunk, address of chunk[0], words) for each chunk of [begin, end) (8-aligned words, chunks overlapping by
// OVERLAP words so a pattern of OVERLAP + 1 words is not cut in two) until it returns true. False when a chunk could
// not be read (*faulted) or nothing matched.
template <typename Test>
bool scan_chunks(uintptr_t begin, uintptr_t end, size_t overlap, bool* faulted, Test test) {
    std::unique_ptr<uintptr_t[]> buffer(new (std::nothrow) uintptr_t[kScanChunk / 8]);
    uintptr_t* chunk = buffer.get();
    if (!chunk) {
        *faulted = true;
        return false;
    }
    uintptr_t at = (begin + 7) & ~uintptr_t{7};
    while (at + (overlap + 1) * 8 <= end) {
        const size_t bytes = end - at < kScanChunk ? static_cast<size_t>((end - at) & ~uintptr_t{7}) : kScanChunk;
        if (!safe_read(at, chunk, bytes)) {
            *faulted = true;
            return false;
        }
        const size_t words = bytes / 8;
        if (test(chunk, at, words)) {
            return true;
        }
        if (at + bytes >= end) {
            break;
        }
        at += bytes - overlap * 8;
    }
    return false;
}

uint8_t* scan_region_for_scheduler(uintptr_t begin, uintptr_t end, uintptr_t vtable, bool* faulted) {
    uint8_t* found = nullptr;
    scan_chunks(begin, end, 1, faulted, [&](const uintptr_t* words, uintptr_t base, size_t n) {
        for (size_t i = 0; i + 1 < n; ++i) {
            if (words[i] == vtable && words[i + 1] == 0) {
                found = reinterpret_cast<uint8_t*>(base + i * 8);
                return true;
            }
        }
        return false;
    });
    return found;
}

// The mode word is the LONG 4 just before a pointer to the scheduler (the pointer at an 8-aligned address of at least
// begin + 8, as the original walk had it).
LONG* scan_region_for_mode(uintptr_t begin, uintptr_t end, const uint8_t* scheduler, bool* faulted) {
    LONG* found = nullptr;
    const uintptr_t first = ((begin + 15) & ~uintptr_t{7}) - 8;
    scan_chunks(first, end, 1, faulted, [&](const uintptr_t* words, uintptr_t base, size_t n) {
        for (size_t i = 1; i < n; ++i) {
            if (words[i] == reinterpret_cast<uintptr_t>(scheduler) && static_cast<LONG>(words[i - 1] & 0xFFFFFFFF) == 4) {
                found = reinterpret_cast<LONG*>(base + (i - 1) * 8);
                return true;
            }
        }
        return false;
    });
    return found;
}

// Walks the writable private regions from `from` on. `preferred_heap` restricts the walk to the game's
// 0x02001000-byte heap block (fast); otherwise every other writable private region up to
// `max_region` bytes is walked. The retail layout keeps the object in the first kind or in a
// small region; larger limits are only used after the quick passes have failed for a while.
// PvP Overhaul makes the game's heap blocks larger (that one 0x07801000 bytes), so beside it the flipper is found by
// the second walk, which can meet other objects with the flipper's method table first (2026-12-14: three in a small
// region below the heap, none with an owner); activate_scheduler takes the next one until one has an owner.
constexpr uint64_t kQuickRegionLimit = 0x08000000;
constexpr uint64_t kAnyRegionLimit = ~uint64_t{0};
uint8_t* find_scheduler(uintptr_t vtable, bool preferred_heap, uint64_t max_region, ScanStats* stats,
                        uintptr_t from = 0x10000) {
    uintptr_t address = 0x10000;
    MEMORY_BASIC_INFORMATION info{};
    while (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) && info.RegionSize) {
        const uintptr_t next = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
        if (next <= address) {
            break;
        }
        const bool size_ok = preferred_heap ? info.RegionSize == 0x02001000
                                             : info.RegionSize != 0x02001000 && info.RegionSize <= max_region;
        if (writable_private(info) && size_ok && next > from) {
            bool faulted = false;
            const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
            const uintptr_t begin = base > from ? base : from;
            stats->regions++;
            stats->bytes += next - begin;
            uint8_t* hit = scan_region_for_scheduler(begin, next, vtable, &faulted);
            if (faulted) {
                stats->faults++;
            }
            if (hit) {
                return hit;
            }
        }
        address = next;
    }
    return nullptr;
}

LONG* find_mode(uint8_t* scheduler, uint64_t max_region, ScanStats* stats) {
    uintptr_t address = 0x10000;
    MEMORY_BASIC_INFORMATION info{};
    while (VirtualQuery(reinterpret_cast<void*>(address), &info, sizeof(info)) && info.RegionSize) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(info.BaseAddress);
        const uintptr_t next = base + info.RegionSize;
        if (next <= address) {
            break;
        }
        if (writable_private(info) && info.RegionSize <= max_region) {
            bool faulted = false;
            stats->regions++;
            stats->bytes += info.RegionSize;
            LONG* hit = scan_region_for_mode(base, next, scheduler, &faulted);
            if (faulted) {
                stats->faults++;
            }
            if (hit) {
                return hit;
            }
        }
        address = next;
    }
    return nullptr;
}

struct WindowSearch {
    DWORD pid;
    bool found;
};

BOOL CALLBACK find_window(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<WindowSearch*>(parameter);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == search->pid && IsWindowVisible(window) && GetWindow(window, GW_OWNER) == nullptr) {
        // A message box is not the game's window: one of ours (or a bundled mod's) can be up before the game has made
        // its own.
        wchar_t name[8] = L"";
        if (GetClassNameW(window, name, 8) && wcscmp(name, L"#32770") == 0) return TRUE;
        search->found = true;
        return FALSE;
    }
    return TRUE;
}

bool has_window() {
    WindowSearch search{GetCurrentProcessId(), false};
    EnumWindows(find_window, reinterpret_cast<LPARAM>(&search));
    return search.found;
}

bool try_hook_remo() {
    if (g_remo) {
        return true;
    }
    void* value = *g_remo_slot;
    if (value != image_rva(kBuild.remo_fn)) {
        return false;
    }
    g_remo = reinterpret_cast<RemoFn>(value);
    if (!patch_pointer(g_remo_slot, reinterpret_cast<void*>(hook_remo))) {
        g_remo = nullptr;
        LOG_ERROR("Could not hook Remo (Win32=%lu)", GetLastError());
        return false;
    }
    LOG_INFO("Remo callback hooked");
    return true;
}

void rollback() {
    if (g_qpc_iat && g_qpc) {
        patch_pointer(g_qpc_iat, reinterpret_cast<void*>(g_qpc));
    }
    if (g_sim_slot && g_sim) {
        patch_pointer(g_sim_slot, reinterpret_cast<void*>(g_sim));
    }
    if (g_fx_slot && g_fx) {
        patch_pointer(g_fx_slot, reinterpret_cast<void*>(g_fx));
    }
    if (g_press_slot && g_press) {
        patch_pointer(g_press_slot, reinterpret_cast<void*>(g_press));
    }
    if (g_press_alt_slot && g_press_alt) {
        patch_pointer(g_press_alt_slot, reinterpret_cast<void*>(g_press_alt));
    }
    if (g_repeat_slot && g_repeat) {
        patch_pointer(g_repeat_slot, reinterpret_cast<void*>(g_repeat));
    }
    if (g_repeat_alt_slot && g_repeat_alt) {
        patch_pointer(g_repeat_alt_slot, reinterpret_cast<void*>(g_repeat_alt));
    }
    if (g_common_menu_slot && g_common_menu) {
        patch_pointer(g_common_menu_slot, reinterpret_cast<void*>(g_common_menu));
    }
    if (g_ingame_menu_slot && g_ingame_menu) {
        patch_pointer(g_ingame_menu_slot, reinterpret_cast<void*>(g_ingame_menu));
    }
    if (g_title_menu_slot && g_title_menu) {
        patch_pointer(g_title_menu_slot, reinterpret_cast<void*>(g_title_menu));
    }
    if (g_remo_slot && g_remo) {
        patch_pointer(g_remo_slot, reinterpret_cast<void*>(g_remo));
    }
    if (g_loading_slot && g_loading) {
        patch_pointer(g_loading_slot, reinterpret_cast<void*>(g_loading));
    }
    g_scheduler_active.store(0, std::memory_order_release);
}

// A bundled mod may hold the game's start with a window of its own for as long as the player likes (extension.h,
// holds_start): that time does not count, and that window is not the game's.
bool start_held() {
    const DsrExtension* ext = dsr_extension();
    return ext && ext->holds_start && ext->holds_start();
}

// Waits for the game's window. The hooks below are installed only once it exists, so nothing is
// modified while the game (and its copy protection) is still starting up.
bool wait_for_window(DWORD timeout_ms) {
    for (DWORD waited = 0; waited < timeout_ms;) {
        const bool held = start_held();
        if (!held && has_window() && !start_held()) {
            LOG_INFO("Game window is up after %lu ms", waited);
            return true;
        }
        Sleep(250);
        if (!held) waited += 250;
    }
    return false;
}

constexpr DWORD kSearchTimeoutMs = 150000;
constexpr unsigned kFlipperCandidates = 8;  // objects with the flipper's method table looked at per pass

uint8_t* g_scheduler_object = nullptr;
LONG* g_scheduler_mode = nullptr;

// One line of flipper state for the heartbeat: a rest or a map reload may replace the scheduler
// object, and this shows whether the one the mod switched is still the active one.
// Once a second: log when the flipper object's state changes (the game switching it back, or
// replacing the object after a rest or map load), with the time since the mod switched it.
void flipper_tick() {
    if (!g_scheduler_object) {
        return;
    }
    static int last = -1;
    static int lines = 0;
    uintptr_t vtable = 0;
    LONG mode = -1;
    bool ok = true;
    ok = safe_get(reinterpret_cast<uintptr_t>(g_scheduler_object), &vtable) &&
         safe_get(reinterpret_cast<uintptr_t>(g_scheduler_mode), &mode);
    const uintptr_t v60 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper60_vtable));
    const uintptr_t v140 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper140_vtable));
    const int state = !ok ? 3 : (vtable == v140 ? 1 : (vtable == v60 ? 0 : 2)) + 10 * static_cast<int>(mode);
    if (state != last && lines < 30) {
        ++lines;
        last = state;
        LOG_INFO("Flipper state: %s, mode %ld", !ok ? "unreadable" : (vtable == v140 ? "140 Hz" : (vtable == v60 ? "60 Hz" : "other")), mode);
    }
}

void describe_flipper(char* out, unsigned size) {
    uintptr_t vtable = 0;
    LONG mode = -1;
    bool ok = true;
    ok = safe_get(reinterpret_cast<uintptr_t>(g_scheduler_object), &vtable) &&
         safe_get(reinterpret_cast<uintptr_t>(g_scheduler_mode), &mode);
    const uintptr_t v60 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper60_vtable));
    const uintptr_t v140 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper140_vtable));
    std::snprintf(out, size, "flipper %s, mode %ld, menu queries suppressed %llu",
                  !ok ? "unreadable" : (vtable == v140 ? "140 Hz (switched)" : (vtable == v60 ? "60 Hz (the game resets it right after the switch; normal)" : "other")),
                  mode, static_cast<unsigned long long>(g_menu_suppressed.load(std::memory_order_relaxed)));
}

void describe_heartbeat(char* out, unsigned size) {
    char flipper[192];
    describe_flipper(flipper, sizeof(flipper));
    char ai[48];
    char other[48];
    take_script_memory(g_ai_script_memory, ai, sizeof(ai));
    take_script_memory(g_other_script_memory, other, sizeof(other));
    std::snprintf(out, size, "%s, script memory MB (low-high) AI %s, other %s", flipper, ai, other);
}

bool activate_scheduler() {
    const uintptr_t vtable60 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper60_vtable));
    const uintptr_t vtable140 = reinterpret_cast<uintptr_t>(image_rva(kBuild.flipper140_vtable));
    bool remo_warned = false;
    bool logged_scheduler = false;
    bool logged_no_mode = false;
    ScanStats stats{};
    unsigned passes = 0;
    LOG_INFO("Looking for the 60 Hz flipper (for up to %lu s).", kSearchTimeoutMs / 1000);
    for (DWORD waited = 0; waited < kSearchTimeoutMs;) {
        try_hook_remo();
        ++passes;
        // Quick passes cover the usual places; after 20 s, every fourth pass also walks regions of
        // any size in case this system's allocator lays the heap out differently.
        const bool wide = waited >= 20000 && passes % 4 == 0;
        const uint64_t limit = wide ? kAnyRegionLimit : kQuickRegionLimit;
        // Each object with the flipper's method table in turn (the heap block first), until one has an owner.
        uint8_t* scheduler = nullptr;
        LONG* mode = nullptr;
        unsigned candidates = 0;
        for (int heap = 1; heap >= 0 && !mode; --heap) {
            for (uintptr_t from = 0x10000; candidates < kFlipperCandidates && !mode;) {
                uint8_t* found = find_scheduler(vtable60, heap != 0, limit, &stats, from);
                if (!found) break;
                ++candidates;
                scheduler = found;
                from = reinterpret_cast<uintptr_t>(found) + 8;
                if (!logged_scheduler) {
                    logged_scheduler = true;
                    LOG_INFO("60 Hz flipper object found at %p after %lu ms", scheduler, waited);
                }
                mode = find_mode(scheduler, waited >= 20000 ? kAnyRegionLimit : kQuickRegionLimit, &stats);
            }
        }
        if (mode && candidates > 1) {
            LOG_INFO("The flipper with an owner is at %p (object %u of those with its method table)", scheduler,
                     candidates);
        }
        if (scheduler) {
            if (mode) {
                // The 140 Hz flipper writes the high-refresh timing constants.
                // Mode 4 is the retail 60 Hz owner state; 5 keeps that flipper selected.
                for (int attempt = 0; attempt < 5; ++attempt) {
                    patch_pointer(reinterpret_cast<void**>(scheduler), reinterpret_cast<void*>(vtable140));
                    InterlockedExchange(mode, 5);
                    if (*reinterpret_cast<uintptr_t*>(scheduler) == vtable140 && *mode == 5) {
                        g_scheduler_object = scheduler;
                        g_scheduler_mode = mode;
                        g_scheduler_active.store(1, std::memory_order_release);
                        LOG_INFO("Flipper switched at %p. Owner mode at %p is 5. TargetFPS=%u", scheduler, mode,
                                 g_target_fps.load());
                        return true;
                    }
                    Sleep(100);
                }
                LOG_ERROR("Flipper switch did not stick (vtable %p, mode %ld); will look again",
                          *reinterpret_cast<void**>(scheduler), *mode);
            } else if (!logged_no_mode) {
                logged_no_mode = true;
                LOG_INFO("Found the flipper but not its owner mode yet (still starting up?); will keep looking");
            }
        }
        if (!g_remo && waited >= 30000 && !remo_warned) {
            remo_warned = true;
            LOG_INFO("Remo callback is %p (expected %p). Cinematics stay on the retail clock.",
                     *g_remo_slot, image_rva(kBuild.remo_fn));
        }
        // Quick polling while the game is starting, then a gentler one.
        const DWORD pause = waited < 20000 ? 250 : 1000;
        Sleep(pause);
        waited += pause;
    }
    // Explain the failure: is a 140 Hz flipper already selected (display frequency set high)?
    ScanStats probe{};
    uint8_t* already = find_scheduler(vtable140, true, kAnyRegionLimit, &probe);
    if (!already) {
        already = find_scheduler(vtable140, false, kAnyRegionLimit, &probe);
    }
    LOG_ERROR("The 60 Hz flipper was not found within %lu s (%u passes, %u regions, %u guarded faults). "
              "A 140 Hz flipper object %s. In System > PC Settings > Display, set Frequency to your monitor's "
              "refresh rate and Vertical sync to off, then restart the game.",
              kSearchTimeoutMs / 1000, passes, stats.regions, stats.faults,
              already ? "IS already present (the game selected it itself)" : "was not found either");
    return false;
}

}  // namespace

void footik_set_players(bool on) {
    const int was = g_foot_ik_players.exchange(on ? 1 : 0);
    if (g_foot_npcs_state.load() == 2 && was != (on ? 1 : 0)) {
        LOG_INFO("FootIkPlayers = %s: %s", on ? "true" : "false",
                 on ? "the other players' characters place their feet on stairs and slopes"
                    : "the other players' characters keep their animation's feet (the game's own)");
    }
}

bool footik_players() {
    return g_foot_npcs_state.load() == 2 && g_foot_ik_players.load(std::memory_order_relaxed) != 0;
}

// The image base: the bundled mod asks before this mod's own start-up has recognized the image (recognize_image sets
// the same value later).
static void net_image() {
    if (!g_image) g_image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
}

bool netsample_set_rate(int per_second) {
    net_image();
    if (per_second < kNetGameRate) per_second = kNetGameRate;
    AcquireSRWLockExclusive(&g_net_lock);
    const int was = g_net_written.load();
    const bool ok = net_write_reload_locked(per_second);
    ReleaseSRWLockExclusive(&g_net_lock);
    if (ok && was != per_second) {
        LOG_INFO("Network sample: the player's update goes %d times a second (%s)", per_second,
                 g_net_real_time.load() ? "in real time, FixGhosts" : "in the game's 60 FPS frames");
    }
    return ok;
}

int netsample_rate() { return g_net_written.load(); }

bool netsample_real_time() { return g_net_real_time.load() != 0; }

int netsample_floor() {
    net_image();
    int floor = INT32_MIN;
    AcquireSRWLockShared(&g_net_lock);
    const uint8_t* site = image_rva(kGhostNetReload);
    if (net_reload_known(site)) {
        int32_t value = 0;
        std::memcpy(&value, site + 6, sizeof(value));
        if (value > 0) floor = -value;
    }
    ReleaseSRWLockShared(&g_net_lock);
    return floor;
}

void harness_teleport(const void* body, const float* pos, int frames) {
    std::memcpy(g_tp_pos, pos, sizeof(float) * 3);
    g_tp_pos[3] = 1.0f;
    g_tp_body.store(static_cast<const uint8_t*>(body), std::memory_order_relaxed);
    g_tp_frames.store(frames, std::memory_order_relaxed);
}

int step_down_mode(int set, long counts[3]) {
    if (set >= 1 && set <= 3) {
        g_step_down_mode.store(set, std::memory_order_relaxed);
    }
    if (counts) {
        counts[0] = g_clock_lookaheads.load(std::memory_order_relaxed);
        counts[1] = g_clock_dooms.load(std::memory_order_relaxed);
        counts[2] = g_clock_held.load(std::memory_order_relaxed);
    }
    return g_step_down_mode.load(std::memory_order_relaxed);
}

int snap_cap_found(int set) {
    if (set == 0 || set == 1) g_snap_cap_found.store(set, std::memory_order_relaxed);
    return g_snap_cap_found.load(std::memory_order_relaxed);
}

long stamina_tick_count() {
    return stamina_ticks_carried();
}

bool ghost_sample_counts(long counts[3]) {
    for (int i = 0; i < 3; ++i) counts[i] = g_ghost_samples[i].load(std::memory_order_relaxed);
    return g_ghost_on;
}

int land_carry(int set, long counts[4]) {
    if (set == 0 || set == 1) {
        g_land_carry.store(set, std::memory_order_relaxed);
    }
    if (counts) {
        counts[0] = g_carry_landings.load(std::memory_order_relaxed);
        counts[1] = g_carry_frames.load(std::memory_order_relaxed);
        counts[2] = g_carry_jumps.load(std::memory_order_relaxed);
        counts[3] = g_carry_air_deferred.load(std::memory_order_relaxed);
    }
    return g_land_carry.load(std::memory_order_relaxed);
}

bool ground_snap_debug(const void* phys, float* factor, int* lifted) {
    const SnapDebug& debug = g_snap_debug[(reinterpret_cast<uintptr_t>(phys) >> 4) & 63];
    if (debug.phys != phys) {
        return false;
    }
    *factor = debug.factor;
    *lifted = debug.lifted;
    return true;
}

bool graze_trace_take(const void* mc, GrazeTrace* out) {
    GrazeSlot& slot = g_graze_slots[(reinterpret_cast<uintptr_t>(mc) >> 4) & 63];
    if (slot.mc.load(std::memory_order_relaxed) != mc) {
        return false;
    }
    *out = slot.data;
    slot.data = GrazeTrace();
    return true;
}

void camera_record(double seconds, const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_camrec_mu);
    if (!g_camrec) {
        g_camrec_cap = 40000;
        g_camrec = new CamRow[g_camrec_cap];
    }
    g_camrec_n = 0;
    g_camrec_path = path;
    g_camrec_until.store(camrec_now() + seconds);
}

bool camera_trace(CameraTrace* out) {
    if (g_cam_trace_valid.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    *out = g_cam_trace;
    return true;
}

namespace {

// Start offline (INI StartOffline). The boot flow is a step machine (constructor 0x801990) that runs
// table[step] on every update from a table of step functions at 0x1C8B080, filled by a static initializer
// (0x371B0) before WinMain. Step 45 (fn 0x803D80) decides whether to log in: it gets the network options
// (fn 0x755D40, [[GameDataMan 0x1C8A530]+0x58]) and, when the launch setting byte +0x3F (Network settings >
// Launch setting: 1 Start Online, 0 Start Offline, as the FrpgMenuDlgNetworkOption dialog stores it at
// 0x14B087) is 0, calls 0x2CB0C0(0) and goes to the offline steps (0x3B); otherwise it goes to the login
// (0x2E). Nothing else reads that byte (the dialog shows and stores it). The table entry, plain data, is
// swapped for a function that sets the launch setting to Start Offline and then runs the game's step, so
// the game takes its own offline path and the menu shows the setting it started with. Seamless Co-op
// (ds1sc.dll) runs its own networking and is left alone.
// The login itself is step 46 (fn 0x803DD0, the step at [flow+0x10]). Step 45 is not the only way there: the
// title menu's Log In (offered after an offline start) sets step 46 at once (0x8050C5), and so does step 53
// (fn 0x8045A0, at 0x8045E7), neither asking the launch setting. So entry 46 is swapped too, and asks the online
// guard (onlineguard.h): with the game's protection switched off and nothing but this DLL's changes in the game's
// code, the game logs in and the guard watches from then on. Otherwise (the protection on in this run, a trainer's
// change, a debugger) it runs the game's step 45 with the launch setting at Start Offline, and the game takes its own
// offline path again. Up to 3.6.0 a Log In took the game online with the protection on, which reports the mod's
// changes as tampering. The step runs on every update while it is the step; once allowed, the guard answers at once.
constexpr uint32_t kLaunchStepSlot = 0x1C8B1E8;  // table entry 45
constexpr uint32_t kLaunchStepFn = 0x803D80;
constexpr uint32_t kLoginStepSlot = 0x1C8B1F0;  // table entry 46
constexpr uint32_t kLoginStepFn = 0x803DD0;
constexpr uint32_t kNetworkOptionsFn = 0x755D40;
constexpr size_t kLaunchSetting = 0x3F;

using LaunchStepFn = uint64_t (*)(void* flow);
// The step functions get the frame time in xmm1; the login step uses it.
using LoginStepFn = uint64_t (*)(void* flow, float dt);
using NetworkOptionsFn = uint8_t* (*)();
LaunchStepFn g_launch_step = nullptr;
LoginStepFn g_login_step = nullptr;
NetworkOptionsFn g_network_options = nullptr;
// Both steps swapped with the protection on: this run cannot log in (FixSoulCounter's gate).
std::atomic<int> g_offline_held{0};

bool seamless_coop_loaded() {
    return GetModuleHandleW(L"ds1sc.dll") != nullptr;
}

// A mod built into this DLL that runs the game's networking itself (extension.h, runs_networking).
bool bundled_mod_networking() {
    const DsrExtension* ext = dsr_extension();
    return ext && ext->runs_networking && ext->runs_networking();
}

uint64_t hook_launch_step(void* flow) {
    if (seamless_coop_loaded()) {
        static std::atomic<int> said{0};
        if (said.exchange(1) == 0) {
            LOG_INFO("StartOffline: Seamless Co-op is loaded, so the launch setting is left as it is");
        }
    } else if (bundled_mod_networking()) {
        static std::atomic<int> said{0};
        if (said.exchange(1) == 0) {
            LOG_INFO("StartOffline: %s runs the online play, so the launch setting is left as it is", dsr_extension()->name);
        }
    } else if (uint8_t* options = g_network_options()) {
        const uint8_t was = options[kLaunchSetting];
        options[kLaunchSetting] = 0;
        LOG_INFO("StartOffline: starting offline (the launch setting was %s)", was ? "Start Online" : "Start Offline");
    }
    return g_launch_step(flow);
}

uint64_t hook_login_step(void* flow, float dt) {
    // The FPS Unlock alone with Dark Souls 1.0 on (DarkSouls10): its rules stay out of the final game's online play.
    const bool rules_offline = !seamless_coop_loaded() && !bundled_mod_networking() && v100game_holds_offline();
    if (const char* why = seamless_coop_loaded() ? nullptr : dsr_must_stay_offline()) {
        if (uint8_t* options = g_network_options()) {
            options[kLaunchSetting] = 0;
            LOG_INFO("StartOffline: the game was about to log in; it stays offline: %s", why);
        }
        return g_launch_step(flow);
    }
    if (rules_offline) {
        if (uint8_t* options = g_network_options()) {
            options[kLaunchSetting] = 0;
            static std::atomic<int> said{0};
            if (said.exchange(1) == 0) {
                LOG_INFO("StartOffline: the game was about to log in; it stays offline while Dark Souls 1.0 "
                         "(DarkSouls10) is on");
            }
        }
        return g_launch_step(flow);
    }
    if (!seamless_coop_loaded() && !bundled_mod_networking() && !onlineguard::allow_login()) {
        // A refusal never reaches the login. The launch step reads the same options pointer (0x755D40) itself and
        // needs it: a game without one could not have taken its own offline path either.
        if (uint8_t* options = g_network_options()) {
            options[kLaunchSetting] = 0;
            if (g_protection_off.load(std::memory_order_relaxed) == 0) {
                LOG_INFO("StartOffline: the game was about to log in (the title menu's Log In); it stays offline, as the "
                         "game's protection is on in this run (see Online guard above)");
            }
        }
        return g_launch_step(flow);
    }
    v100game_note_login();
    return g_login_step(flow, dt);
}

bool install_start_offline() {
    if (seamless_coop_loaded()) {
        LOG_INFO("StartOffline: Seamless Co-op is loaded, so the launch setting is left as it is");
        return true;
    }
    if (bundled_mod_networking()) {
        LOG_INFO("StartOffline: %s runs the online play, so the launch setting is left as it is", dsr_extension()->name);
        return true;
    }
    // push rbx ; sub rsp,20h ; mov rbx,rcx ; call <network options> ; cmp byte ptr [rax+3Fh],0 ; jne
    static const uint8_t kStepHead[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8};
    static const uint8_t kStepCheck[] = {0x80, 0x78, 0x3F, 0x00, 0x75};
    // mov rax,[rip+GameDataMan] ; mov rax,[rax+58h] ; ret
    static const uint8_t kOptionsTail[] = {0x48, 0x8B, 0x40, 0x58, 0xC3};
    auto** slot = reinterpret_cast<void**>(image_rva(kLaunchStepSlot));
    uint8_t* step = image_rva(kLaunchStepFn);
    uint8_t* options = image_rva(kNetworkOptionsFn);
    int32_t rel = 0;
    std::memcpy(&rel, step + sizeof(kStepHead), sizeof(rel));
    const uint8_t* check = step + sizeof(kStepHead) + 4;
    if (*slot != step || std::memcmp(step, kStepHead, sizeof(kStepHead)) != 0 || check + rel != options ||
        std::memcmp(check, kStepCheck, sizeof(kStepCheck)) != 0 || options[0] != 0x48 || options[1] != 0x8B ||
        options[2] != 0x05 || std::memcmp(options + 7, kOptionsTail, sizeof(kOptionsTail)) != 0) {
        LOG_ERROR("StartOffline: the launch step does not match this build (table entry %p). Not changing it.", *slot);
        onlineguard::enforce_now("StartOffline could not hold the game offline");
        return false;
    }
    g_launch_step = reinterpret_cast<LaunchStepFn>(step);
    g_network_options = reinterpret_cast<NetworkOptionsFn>(options);
    if (!patch_pointer(slot, reinterpret_cast<void*>(hook_launch_step))) {
        LOG_ERROR("StartOffline: could not swap the launch step (Win32=%lu)", GetLastError());
        onlineguard::enforce_now("StartOffline could not hold the game offline");
        return false;
    }
    LOG_INFO("StartOffline: the game will start offline (launch step 0x%08X)", kLaunchStepFn);
    // push rdi ; sub rsp,40h ; mov qword ptr [rsp+20h],-2
    static const uint8_t kLoginHead[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0xC7,
                                         0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF};
    auto** login_slot = reinterpret_cast<void**>(image_rva(kLoginStepSlot));
    uint8_t* login = image_rva(kLoginStepFn);
    if (*login_slot != login || std::memcmp(login, kLoginHead, sizeof(kLoginHead)) != 0) {
        LOG_ERROR("StartOffline: the login step does not match this build (table entry %p): the title menu's Log In can "
                  "still take the game online",
                  *login_slot);
        onlineguard::enforce_now("the title menu's Log In cannot be checked");
        return true;
    }
    g_login_step = reinterpret_cast<LoginStepFn>(login);
    if (!patch_pointer(login_slot, reinterpret_cast<void*>(hook_login_step))) {
        LOG_ERROR("StartOffline: could not swap the login step (Win32=%lu): the title menu's Log In can still take the "
                  "game online",
                  GetLastError());
        onlineguard::enforce_now("the title menu's Log In cannot be checked");
        return true;
    }
    v100game_note_login_hooked();
    if (v100game_holds_offline()) {
        LOG_INFO("StartOffline: the title menu's Log In keeps the game offline while Dark Souls 1.0 (DarkSouls10) is on "
                 "(login step 0x%08X)",
                 kLoginStepFn);
    } else if (g_protection_off.load(std::memory_order_relaxed) != 0) {
        LOG_INFO("StartOffline: the title menu's Log In goes online once the online guard has checked the game's code "
                 "(login step 0x%08X)",
                 kLoginStepFn);
    } else {
        g_offline_held.store(1, std::memory_order_relaxed);
        LOG_INFO("StartOffline: the title menu's Log In keeps the game offline too, as the game's protection is on in "
                 "this run (login step 0x%08X)",
                 kLoginStepFn);
    }
    return true;
}

}  // namespace

// FixSoulCounter's gate: why this run cannot report the soul counter fix online, or nullptr when it can.
const char* soul_counter_unreported() {
    const DsrExtension* ext = dsr_extension();
    if (g_protection_off.load(std::memory_order_relaxed) != 0) {
        return "the game's protection is switched off (the online guard is on)";
    }
    if (ext && ext->arxan_neutered && ext->arxan_neutered()) {
        return "the game's protection is switched off by the bundled mod";
    }
    if (seamless_coop_loaded()) {
        return "Seamless Co-op runs the online play";
    }
    if (g_offline_held.load(std::memory_order_relaxed) != 0) {
        return "the game is held offline (StartOffline)";
    }
    return nullptr;
}

namespace {

// SkipIntro. On PC the boot flow goes from step 1 (InitMenu, fn 0x801BC0) straight to step 3 (step 2, the
// console attention dialog, is never used). Step 3 (fn 0x803330) waits until the title menu is free (fn
// 0x681EA0: menu flag 0x11 clear and a byte), then sets menu flag 0x3C (fn 0x71ABF0(0x3C, 1); flags at
// [MenuMan 0x1C88D98]+0x30+id*4), which opens the logo dialog (FrpgMenuDlgLogo), and goes to step 4 (fn
// 0x803370), which waits until the dialog's last logo clears the flag (0x70F1B2) and goes on to the title
// screen. Nothing else sets that flag. The table entry is swapped for a function that does the same without
// setting the flag, so the dialog never opens and step 4 goes straight on. A swap, not a code patch: another
// mod that patches the step's code or skips the logos its own way (Seamless Co-op) leads to the same place,
// and a table entry another mod has already replaced is left alone.
constexpr uint32_t kLogoStepSlot = 0x1C8B098;  // table entry 3
constexpr uint32_t kLogoStepFn = 0x803330;
constexpr uint32_t kTitleFreeFn = 0x681EA0;

using TitleFreeFn = bool (*)();
TitleFreeFn g_title_free = nullptr;

uint64_t hook_logo_step(void* flow) {
    if (!g_title_free()) {
        return 0;
    }
    *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(flow) + 0x10) = 4;  // step 4, with no logo dialog open
    static std::atomic<int> said{0};
    if (said.exchange(1) == 0) {
        LOG_INFO("SkipIntro: the start-up logos were skipped");
    }
    return 0;
}

bool install_skip_intro() {
    // push rbx ; sub rsp,20h ; mov rbx,rcx ; call <title free> ; test al,al ; je ; mov edx,1 ; lea ecx,[rdx+3Bh] ;
    // call <set menu flag> ; mov dword ptr [rbx+10h],4
    static const uint8_t kStepHead[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8};
    static const uint8_t kStepMid[] = {0x84, 0xC0, 0x74, 0x14, 0xBA, 0x01, 0x00, 0x00, 0x00, 0x8D, 0x4A, 0x3B, 0xE8};
    static const uint8_t kStepNext[] = {0xC7, 0x43, 0x10, 0x04, 0x00, 0x00, 0x00};
    // sub rsp,28h ; mov ecx,11h ; call <menu flag>
    static const uint8_t kFreeHead[] = {0x48, 0x83, 0xEC, 0x28, 0xB9, 0x11, 0x00, 0x00, 0x00, 0xE8};
    auto** slot = reinterpret_cast<void**>(image_rva(kLogoStepSlot));
    uint8_t* step = image_rva(kLogoStepFn);
    uint8_t* free_fn = image_rva(kTitleFreeFn);
    if (*slot != step) {
        LOG_INFO("SkipIntro: the logo step was already replaced (table entry %p, another mod?); left as it is", *slot);
        return true;
    }
    int32_t rel = 0;
    std::memcpy(&rel, step + sizeof(kStepHead), sizeof(rel));
    const uint8_t* mid = step + sizeof(kStepHead) + 4;
    const uint8_t* next = mid + sizeof(kStepMid) + 4;
    if (std::memcmp(step, kStepHead, sizeof(kStepHead)) != 0 || mid + rel != free_fn ||
        std::memcmp(mid, kStepMid, sizeof(kStepMid)) != 0 || std::memcmp(next, kStepNext, sizeof(kStepNext)) != 0 ||
        std::memcmp(free_fn, kFreeHead, sizeof(kFreeHead)) != 0) {
        LOG_ERROR("SkipIntro: the logo step does not match this build. The logos are shown.");
        return false;
    }
    g_title_free = reinterpret_cast<TitleFreeFn>(free_fn);
    if (!patch_pointer(slot, reinterpret_cast<void*>(hook_logo_step))) {
        LOG_ERROR("SkipIntro: could not swap the logo step (Win32=%lu)", GetLastError());
        return false;
    }
    LOG_INFO("SkipIntro: the start-up logos will be skipped (logo step 0x%08X)", kLogoStepFn);
    return true;
}

// The boot flow's table swaps (SkipIntro, StartOffline), once the game window is up: the table is filled
// before the window exists and is first read after it. FixFramerateKick, FixController, FixAmbientSound and
// FixExitCrash go in here too: like them they apply whether or not FPSUnlock is on.
void install_boot_flow() {
    static std::atomic<int> done{0};
    if (done.exchange(1) != 0) {
        return;
    }
    if (g_skip_intro.load(std::memory_order_relaxed) != 0) {
        install_skip_intro();
    } else {
        LOG_INFO("SkipIntro: false (the start-up logos are shown)");
    }
    if (g_start_offline.load(std::memory_order_relaxed) != 0) {
        install_start_offline();
    }
    v100game_note_boot_flow();
    framekick_install(g_fix_framerate_kick.load(std::memory_order_relaxed) != 0);
    padbind_install(g_fix_controller.load(std::memory_order_relaxed) != 0);
    ambient_install(g_fix_ambient_sound.load(std::memory_order_relaxed) != 0);
    exitcrash_install(g_fix_exit_crash.load(std::memory_order_relaxed) != 0);
}

// The executable must be the supported build before anything at an RVA is touched.
bool recognize_image() {
    g_image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_image);
    if (!g_image || dos->e_magic != IMAGE_DOS_SIGNATURE) {
        LOG_ERROR("Could not read the game image");
        return false;
    }
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64) {
        LOG_ERROR("DarkSoulsRemastered.exe is not the expected 64-bit image");
        return false;
    }
    LOG_INFO("EXE timestamp=%08lX size=%08lX checksum=%08lX", nt->FileHeader.TimeDateStamp,
             nt->OptionalHeader.SizeOfImage, nt->OptionalHeader.CheckSum);
    if (nt->FileHeader.TimeDateStamp != kBuild.timestamp ||
        nt->OptionalHeader.SizeOfImage != kBuild.image_size ||
        nt->OptionalHeader.CheckSum != kBuild.checksum) {
        LOG_ERROR("This DarkSoulsRemastered.exe is not the supported 2022 Steam build");
        return false;
    }
    LOG_INFO("Recognized %s", kBuild.name);
    return true;
}

}  // namespace

bool boot_flow_apply() {
    if (!recognize_image()) {
        return false;
    }
    if (!wait_for_window(120000)) {
        LOG_ERROR("The game window did not appear within 120 seconds");
        return false;
    }
    install_boot_flow();
    return true;
}

bool patches_apply() {
    if (!recognize_image()) {
        return false;
    }
    if (!validate_static_sites()) {
        // SkipIntro and StartOffline check their own sites and still apply.
        if (wait_for_window(120000)) {
            install_boot_flow();
        }
        return false;
    }

    g_sim_slot = reinterpret_cast<void**>(image_rva(kBuild.sim_vtable));
    g_fx_slot = reinterpret_cast<void**>(image_rva(kBuild.fx_vtable));
    g_remo_slot = reinterpret_cast<void**>(image_rva(kBuild.remo_slot));
    g_press_slot = reinterpret_cast<void**>(image_rva(kBuild.press_vtable));
    g_press_alt_slot = reinterpret_cast<void**>(image_rva(kBuild.press_alt_vtable));
    g_repeat_slot = reinterpret_cast<void**>(image_rva(kBuild.repeat_vtable));
    g_repeat_alt_slot = reinterpret_cast<void**>(image_rva(kBuild.repeat_alt_vtable));
    g_common_menu_slot = reinterpret_cast<void**>(image_rva(kBuild.common_menu_vtable));
    g_ingame_menu_slot = reinterpret_cast<void**>(image_rva(kBuild.ingame_menu_vtable));
    g_title_menu_slot = reinterpret_cast<void**>(image_rva(kBuild.title_menu_vtable));

    g_qpc = reinterpret_cast<QpcFn>(*g_qpc_iat);
    g_sim = reinterpret_cast<SimFn>(*g_sim_slot);
    g_fx = reinterpret_cast<FxFn>(*g_fx_slot);
    g_menu = reinterpret_cast<MenuFn>(image_rva(kBuild.menu_query));
    g_press = reinterpret_cast<InputFn>(*g_press_slot);
    g_press_alt = reinterpret_cast<InputFn>(*g_press_alt_slot);
    g_repeat = reinterpret_cast<InputFn>(*g_repeat_slot);
    g_repeat_alt = reinterpret_cast<InputFn>(*g_repeat_alt_slot);
    g_common_menu = reinterpret_cast<MenuStepFn>(*g_common_menu_slot);
    g_ingame_menu = reinterpret_cast<MenuStepFn>(*g_ingame_menu_slot);
    g_title_menu = reinterpret_cast<MenuStepFn>(*g_title_menu_slot);
    g_press_lookup = reinterpret_cast<LookupFn>(image_rva(kBuild.press_lookup));
    g_press_alt_lookup = reinterpret_cast<LookupFn>(image_rva(kBuild.press_alt_lookup));
    g_repeat_lookup = reinterpret_cast<LookupFn>(image_rva(kBuild.repeat_lookup));
    g_repeat_alt_lookup = reinterpret_cast<LookupFn>(image_rva(kBuild.repeat_alt_lookup));

    if (!wait_for_window(120000)) {
        LOG_ERROR("The game window did not appear within 120 seconds");
        return false;
    }
    // Table swaps, made well before the logos end: the step table is filled before the window exists.
    install_boot_flow();
    Sleep(1500);  // let start-up settle before anything is modified
    g_install_ms = GetTickCount64();
    g_qpc_thunk = make_qpc_thunk();
    if (!g_qpc_thunk) {
        LOG_ERROR("Could not allocate the frame pacer thunk (Win32=%lu)", GetLastError());
        return false;
    }
    if (!patch_pointer(g_qpc_iat, g_qpc_thunk) ||
        !patch_pointer(g_sim_slot, reinterpret_cast<void*>(hook_sim)) ||
        !patch_pointer(g_fx_slot, reinterpret_cast<void*>(hook_fx)) ||
        !patch_pointer(g_press_slot, reinterpret_cast<void*>(hook_press)) ||
        !patch_pointer(g_press_alt_slot, reinterpret_cast<void*>(hook_press_alt)) ||
        !patch_pointer(g_repeat_slot, reinterpret_cast<void*>(hook_repeat)) ||
        !patch_pointer(g_repeat_alt_slot, reinterpret_cast<void*>(hook_repeat_alt)) ||
        !patch_pointer(g_common_menu_slot, reinterpret_cast<void*>(hook_common_menu)) ||
        !patch_pointer(g_ingame_menu_slot, reinterpret_cast<void*>(hook_ingame_menu)) ||
        !patch_pointer(g_title_menu_slot, reinterpret_cast<void*>(hook_title_menu))) {
        LOG_ERROR("Could not install a vtable hook (Win32=%lu)", GetLastError());
        rollback();
        return false;
    }
    if (!activate_scheduler()) {
        rollback();
        return false;
    }
    if (g_fix_ui.load(std::memory_order_relaxed) != 0) {
        install_loading_hook();
    }
    diag_watchdog_start(
        [] { return g_sim_count.load(std::memory_order_relaxed); },
        [] { return g_frame_dt.load(std::memory_order_relaxed) * 1000.0f; },
        describe_heartbeat, flipper_tick);
    LOG_INFO("DS1 Remastered FPS Unlock v" FPSU_DSR_VERSION_STR " active. Frame cap %u FPS, %s step.", g_target_fps.load(),
             g_variable_dt.load() ? "measured frame time" : "fixed 1/TargetFPS");
    return true;
}
