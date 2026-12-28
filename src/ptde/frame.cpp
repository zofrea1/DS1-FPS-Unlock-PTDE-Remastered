#include "frame.h"

#include "fpsu_buildcfg.h"
#include "camera.h"
#include "cutscenecam.h"
#include "deep.h"
#include "diag.h"
#include "fixes.h"
#include "footik.h"
#include "gauge.h"
#include "ghost.h"
#include "limiter.h"
#include "loadwatch.h"
#include "log.h"
#include "present.h"
#include "d3d.h"
#include "d3dperf.h"
#include "gamma.h"
#include "profile.h"
#include "remote.h"
#include "phases.h"
#include "occl.h"
#include "inputcache.h"
#include "rendermath.h"

#include <intrin.h>
#include "atoc.h"
#include "shadowmap.h"
#include "drawdist.h"
#include "foliage.h"
#include "dsfix.h"
#include "resolution.h"
#include "menuscale.h"
#include "saferead.h"
#include "script.h"
#include "sfx.h"
#include "slidecontact.h"
#include "slidesteer.h"
#include "ladder.h"
#include "snap.h"
#include "stepup.h"
#include "bullettrace.h"
#include "sfxsway.h"
#include "sfxwatch.h"
#include "soulcounter.h"
#include "flick.h"
#include "roll.h"
#include "switchback.h"
#include "speffect.h"
#include "eventwaits.h"
#include "hitrecord.h"
#include "playedtime.h"
#include "trace.h"
#include "turn.h"
#include "ui.h"
#include "watch.h"

#define WIN32_LEAN_AND_MEAN
#include <atomic>
#include <windows.h>
#include <mmsystem.h>
#include <tlhelp32.h>

#include <cstdint>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "winmm.lib")

volatile int g_cmd_totals[6] = {};

namespace {

volatile float g_forced_step = 0.0f;  // frame_force_step (diagnostics)

// Fixed-base 32-bit image (checked at install). All addresses are absolute.
constexpr uint32_t kImageBase = 0x00400000;
constexpr uint32_t kImageSize = 0x011C2000;

// The draw thread's dispatcher (0xBAC4D0) fetches a command with `call 0x578190` and
// switches on it (0..5). During gameplay commands 2, 3 and 4 each fire once per
// frame; command 5 fires instead in loading screens. Command 2 is used as the frame
// boundary (and 5, so loading screens keep a sane step).
constexpr uint32_t kDispatchCall = 0x00BAC4ED;
constexpr uint32_t kGetCmdFn = 0x00578190;

// WinMain's frame loop calls this once per frame, and the call is the whole body of the loop.
// The function reads the pad, keyboard and mouse before it steps the world.
constexpr uint32_t kGameFrameCall = 0x01025AA7;
constexpr uint32_t kGameFrameFn = 0x00F91770;

// The engine's 1/30 second step, one pooled float in .rdata loaded directly by 37
// pieces of code.
constexpr uint32_t kTimestepVa = 0x011E7E90;

// `mov dword ptr [esi+0x248], 2` in the swap-interval setter (0xFFB640). DSfix
// rewrites the immediate to 5; without it the render thread waits two vertical
// blanks per frame, which is the 30 FPS lock.
constexpr uint32_t kVblankStoreVa = 0x00FFB688;
constexpr uint32_t kVblankImmVa = 0x00FFB68E;

using GetCmdFn = int(__fastcall*)(void* self, void* edx);
GetCmdFn g_orig = nullptr;
using GameFrameFn = char (*)();
GameFrameFn g_game_frame = nullptr;


constexpr int kCommands = 6;
constexpr float kMinStep = 1.0f / 1000.0f;
// Longest measured frame written as it is. It leaves headroom over the lowest MaxFPS (10), so the
// game keeps real time down to 8 FPS; a longer frame (a hitch, loading) becomes one step of this length.
constexpr float kMaxStep = 1.0f / 8.0f;

struct State {
    Settings cfg;
    float* step = nullptr;
    LARGE_INTEGER freq{};
    LONGLONG period = 0;      // ticks per target frame
    LONGLONG last = 0;        // tick of the previous frame boundary
    LONGLONG start = 0;
    LONGLONG report = 0;
    bool driver = false;
    int rate = 0;
    double last_dt_ms = 0.0;

    // per-window survey
    int count[kCommands]{};
    int frames = 0;
    double dt_min = 1e9;
    double dt_max = 0.0;
    double dt_sum = 0.0;
    float written = 0.0f;
    bool survey_done = false;

    // Render-thread busy time: command 2 (start of the frame's render work) to
    // command 4 (end of it), and how long the limiter waited. Together they show
    // how much of the frame budget the CPU actually uses.
    LONGLONG t_cmd2 = 0;
    int spans = 0;
    double span_sum = 0.0;
    double span_max = 0.0;
    double wait_sum = 0.0;

} g;

double ms_between(LONGLONG a, LONGLONG b) {
    return 1000.0 * static_cast<double>(b - a) / static_cast<double>(g.freq.QuadPart);
}

// CPU use of the render thread over the last survey window: close to 100% means the
// frame is CPU-bound, far below it means the thread is waiting on the GPU or driver.
// (Enumerating every thread here caused a visible hitch once a second, so only the
// calling thread is measured.)
ULONGLONG g_draw_cpu_prev = 0;
bool g_draw_cpu_primed = false;

void draw_cpu_summary(double window_s, char* out, size_t cap) {
    FILETIME create{}, exit{}, kernel{}, user{};
    if (!GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)) {
        out[0] = 0;
        return;
    }
    const ULONGLONG cpu = ((static_cast<ULONGLONG>(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime) +
                          ((static_cast<ULONGLONG>(user.dwHighDateTime) << 32) | user.dwLowDateTime);
    const double pct = 100.0 * static_cast<double>(cpu - g_draw_cpu_prev) / 1e7 / window_s;
    g_draw_cpu_prev = cpu;
    if (!g_draw_cpu_primed) {
        g_draw_cpu_primed = true;
        out[0] = 0;
        return;
    }
    std::snprintf(out, cap, " | render thread cpu %.0f%%", pct);
}

void survey_report(LONGLONG now) {
    if (g.cfg.survey_seconds <= 0 || g.survey_done) {
        return;
    }
    const double window = ms_between(g.report, now) / 1000.0;
    if (window < 1.0) {
        return;
    }
    char line[700];
    int n = std::snprintf(line, sizeof(line), "%.2fs: frames=%d (%.1f fps)", window, g.frames, g.frames / window);
    if (g.frames > 0) {
        n += std::snprintf(line + n, sizeof(line) - n, " dt avg %.3f min %.3f max %.3f ms, step written %.6f s",
                           g.dt_sum / g.frames, g.dt_min, g.dt_max, g.written);
    }
    if (g.spans > 0) {
        n += std::snprintf(line + n, sizeof(line) - n, " | render busy avg %.3f max %.3f ms, limiter wait avg %.3f ms",
                           g.span_sum / g.spans, g.span_max, g.frames ? g.wait_sum / g.frames : 0.0);
    }
    n += std::snprintf(line + n, sizeof(line) - n, " | cmds");
    for (int i = 0; i < kCommands; ++i) {
        n += std::snprintf(line + n, sizeof(line) - n, " c%d=%d", i, g.count[i]);
    }
    draw_cpu_summary(window, line + n, sizeof(line) - n);
    LOG_INFO("%s", line);
    std::memset(g.count, 0, sizeof(g.count));
    g.frames = 0;
    g.dt_min = 1e9;
    g.dt_max = 0.0;
    g.dt_sum = 0.0;
    g.spans = 0;
    g.span_sum = 0.0;
    g.span_max = 0.0;
    g.wait_sum = 0.0;
    g.report = now;
    if (ms_between(g.start, now) / 1000.0 >= g.cfg.survey_seconds) {
        g.survey_done = true;
        LOG_INFO("Survey finished");
    }
}

std::atomic<long long> g_boundary_qpc{0};
std::atomic<bool> g_loading_screen{false};  // the last boundary was a loading screen's (command 5)
bool g_even_steps = true;  // EvenFrameSteps
LONGLONG g_last_clock = 0;  // the previous frame's clock (even steps)
uint32_t g_even = 0, g_uneven = 0;  // frames on the schedule's clock / on the boundary's (for the survey)
bool g_on_schedule = false;       // the frame's clock is its place on the cap's schedule
bool g_last_on_schedule = false;  // ... and so was the frame's before it

// The frame's clock. Measured at this boundary, the step carries how long the game thread's update took (2-5 ms,
// different each frame: the render thread picks the frame up when the update hands it over), so at a cap the game
// can keep, the steps still wandered a millisecond or two either side (the 2026-11-14 log at a 120 cap: 6.5 to 10.3
// ms around 8.33), and with variable refresh the display followed. The cap's schedule (FPSLimitPoint = early: the
// game thread waits there before reading input) is even: a frame that came on it takes its place on the schedule as
// its time, so the steps are the cap's exactly, and DXVK's flips (dxgipresent.cpp) follow the same clock. A frame more
// than half a step late, a frame the cap did not wait for, a cap off or at another point: the boundary's time. The
// cap's thread queues each frame's time (limiter_take_slot), so a boundary takes its own frame's even when the game
// thread is already waiting for the next.
LONGLONG frame_clock(LONGLONG t) {
    LONGLONG s = 0;
    g_on_schedule = false;
    if (!limiter_take_slot(&s) || !g_even_steps || !limiter_is_on() || limiter_point() != kLimitEarly) return t;
    if (s <= g_last_clock || s > t || t - s > g.freq.QuadPart / 4) {
        ++g_uneven;
        return t;
    }
    ++g_even;
    g_on_schedule = true;
    return s;
}

// The step of a frame between two places on the cap's schedule is the cap's own, to the last bit: 1/cap as the
// nearest float. Counted from the schedule's clock ticks it was a ten-millionth of a second short or long
// (0.0333333 or 0.0333334 s at a 30 cap, against the game's 1/30 = 0.03333333507), and the game's animation
// events sit on whole 1/30 s frames: with steps a hair short, a frame that should have reached an event's end
// stopped just before it and the event lasted one frame more. At a 30 cap two running jumps in three went 2.82 m
// where the unmodded game's go 2.56 m (the jump's gravity comes back at 0.3 s into it, and the body lands on the
// frame that reaches it), and at 60 three in four went half a frame further (2026-11-27). 1/60, 1/120 and 1/240
// are the game's own step halved, so their frames land on the same event times.
float even_step(LONGLONG from, LONGLONG to, float measured) {
    if (!g_on_schedule || !g_last_on_schedule) return measured;
    const int fps = limiter_requested_fps();
    if (fps <= 0) return measured;
    const double period = static_cast<double>(g.freq.QuadPart) / static_cast<double>(fps);
    const double off = static_cast<double>(to - from) - period;
    return off > -2.0 && off < 2.0 ? 1.0f / static_cast<float>(fps) : measured;
}

// The loading screen's state, FrpgMenuMan [0x13786D0] +7ECh; FrpgMenuDlgNowLoading's update (0xC383C0) moves it on.
constexpr uint32_t kMenuManVar = 0x013786D0;
constexpr uint32_t kMenuLoadingScreen = 0x7EC;

void loads_frame() {
    static LoadWatch watch;
    const uint32_t menus = safe_value<uint32_t>(static_cast<uintptr_t>(kMenuManVar));
    watch.frame(menus ? safe_value<int>(static_cast<uintptr_t>(menus + kMenuLoadingScreen)) : 0);
}

// Runs on the draw thread at every frame boundary.
void frame_boundary() {
    // The cap waits on the game thread or just before Present (here only when neither could be hooked). Its wait
    // falls inside the gap since the previous boundary, so the step below is the capped frame time.
    limiter_frame_boundary();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const LONGLONG t_real = now.QuadPart;
    const LONGLONG t = frame_clock(t_real);
    g_last_clock = t;
    g.wait_sum += limiter_take_wait_ms();
    loads_frame();
    if (g.last != 0) {
        const double dt_ms = ms_between(g.last, t);
        g.last_dt_ms = dt_ms;
        ++g.frames;
        g.dt_sum += dt_ms;
        if (dt_ms < g.dt_min) g.dt_min = dt_ms;
        if (dt_ms > g.dt_max) g.dt_max = dt_ms;
        if (g.driver) {
            float dt = even_step(g.last, t, static_cast<float>(dt_ms / 1000.0));
            if (dt < kMinStep) dt = kMinStep;
            if (dt > kMaxStep) dt = kMaxStep;
            if (g_forced_step > 0.0f) dt = g_forced_step;
            *g.step = dt;
            g.written = dt;
        }
        const double step = g.driver ? static_cast<double>(g.written) : 1.0 / 30.0;
        fixes_update(step);
        sfx_sway_frame(step);
        sfxwatch_tick();
        sfxsway_tick();
        sfx_trails_tick();
        sfx_jitter_tick();
        sfx_actions_tick();
        drawdist_tick();
        occl_game_frame();
        footik_update(step);
        slidesteer_update(step);
        ladder_update(step);
        ghost_frame(step);
        script_sample();
    }
    watch_poll();
#if FPSU_DIAGNOSTICS  // Trace's hotkeys; a release build has no Trace (see fpsu_buildcfg.h)
    if (g.cfg.trace) {
        static const int kRates[4] = {30, 60, 120, 240};
        static const int kKeys[4] = {VK_F4, VK_F5, VK_F6, VK_F7};
        for (int i = 0; i < 4; ++i) {
            if ((GetAsyncKeyState(kKeys[i]) & 0x8000) != 0 && g.rate != kRates[i]) {
                g.rate = kRates[i];
                g.period = g.freq.QuadPart / g.rate;
                if (g.driver) {
                    limiter_set_fps(g.rate);  // taken up by the waiting thread at its next wait
                }
                LOG_INFO("Trace: frame rate set to %d FPS", g.rate);
            }
        }
        trace_frame(g.last ? ms_between(g.last, t) : 0.0, g.rate);
        fixes_poll_hotkeys();
        deep_frame(g.last ? ms_between(g.last, t) : 0.0, g.rate);
        gauge_frame(g.last ? ms_between(g.last, t) : 0.0);
    }
#endif
    g.last = t;
    g_last_on_schedule = g_on_schedule;
    g_boundary_qpc.store(t, std::memory_order_release);
    if (g_even_steps && g_even + g_uneven >= 3000) {
        LOG_INFO("EvenFrameSteps: %u of %u frames on the cap's even clock (the others at their boundary's time: late, "
                 "loading, or no cap at the early point)", g_even, g_even + g_uneven);
        g_even = g_uneven = 0;
    }
    survey_report(t);
}

int __fastcall hook_getcmd(void* self, void* edx) {
    if (!g_render_thread_id) {
        g_render_thread_id = GetCurrentThreadId();
    }
    // Forward first: if DSfix's FPS unlock is on it writes its own step in here, and
    // ours (written afterwards) is the one the game sees.
    const int cmd = g_orig(self, edx);
    if (cmd >= 0 && cmd < kCommands) {
        ++g.count[cmd];
        ++g_cmd_totals[cmd];
    }
    if (cmd == 2 || cmd == 5) {
        g_loading_screen.store(cmd == 5, std::memory_order_relaxed);
        frame_boundary();
        if (profile_enabled()) {
            profile_frame_boundary();
        }
        if (cmd == 2) {
            LARGE_INTEGER stamp{};
            QueryPerformanceCounter(&stamp);
            g.t_cmd2 = stamp.QuadPart;
            d3dperf_frame();
            rendermath_render_frame();
            phases_render_frame();
            occl_render_frame();
            gamma_frame();
        }
    } else if (cmd == 4 && g.t_cmd2 != 0) {
        LARGE_INTEGER stamp{};
        QueryPerformanceCounter(&stamp);
        const double span = ms_between(g.t_cmd2, stamp.QuadPart);
        ++g.spans;
        if (profile_enabled()) {
            profile_render_span(span);
        }
        g.span_sum += span;
        if (span > g.span_max) g.span_max = span;
    }
    return cmd;
}

bool make_writable(void* address, size_t size);

char hook_game_frame() {
    limiter_wait_early();
    remote_game_frame();
    phases_game_frame();
    inputcache_game_frame();
    if (!profile_enabled()) {
        if (!phases_active()) return g_game_frame();
        const uint64_t t = __rdtsc();
        const char r = g_game_frame();
        phases_frame_ticks(__rdtsc() - t);
        return r;
    }
    LARGE_INTEGER a{}, b{};
    profile_game_frame_begin();
    QueryPerformanceCounter(&a);
    const uint64_t t = __rdtsc();
    const char result = g_game_frame();
    phases_frame_ticks(__rdtsc() - t);
    QueryPerformanceCounter(&b);
    profile_game_frame(1000.0 * static_cast<double>(b.QuadPart - a.QuadPart) / static_cast<double>(g.freq.QuadPart));
    return result;
}

// The cap's early point. Refuses an unexpected build instead of jumping into the wrong function.
bool install_game_frame_hook() {
    auto* site = reinterpret_cast<uint8_t*>(kGameFrameCall);
    if (site[0] != 0xE8) {
        LOG_ERROR("Game-frame call opcode is %02X, expected E8. The early point is not available.", site[0]);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, site + 1, sizeof(rel));
    const uint32_t target = kGameFrameCall + 5 + static_cast<uint32_t>(rel);
    if (target != kGameFrameFn) {
        LOG_ERROR("Game-frame call goes to %08X, expected %08X. The early point is not available.", target,
                  kGameFrameFn);
        return false;
    }
    g_game_frame = reinterpret_cast<GameFrameFn>(target);
    const int32_t new_rel = static_cast<int32_t>(reinterpret_cast<uint32_t>(&hook_game_frame) - (kGameFrameCall + 5));
    if (!make_writable(site + 1, 4)) {
        LOG_ERROR("Could not unprotect the game-frame call (Win32=%lu). The early point is not available.",
                  GetLastError());
        return false;
    }
    std::memcpy(site + 1, &new_rel, sizeof(new_rel));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    LOG_INFO("FPS cap waits at %08X, before input is read", kGameFrameCall);
    return true;
}

bool make_writable(void* address, size_t size) {
    DWORD old = 0;
    return VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &old) != 0;
}

bool apply_vblank_patch() {
    static constexpr uint8_t kPrefix[6] = {0xC7, 0x86, 0x48, 0x02, 0x00, 0x00};
    auto* store = reinterpret_cast<uint8_t*>(kVblankStoreVa);
    if (std::memcmp(store, kPrefix, sizeof(kPrefix)) != 0) {
        LOG_ERROR("Swap-interval store at %08X does not match this build. Not patching.", kVblankStoreVa);
        return false;
    }
    uint32_t imm = 0;
    std::memcpy(&imm, store + 6, sizeof(imm));
    if (imm == 5) {
        LOG_INFO("Swap-interval bookkeeping is already 5 (DSfix patched it first)");
        return true;
    }
    if (imm != 2) {
        LOG_ERROR("Swap-interval immediate is %u, expected 2. Not patching.", imm);
        return false;
    }
    if (!make_writable(store + 6, 4)) {
        LOG_ERROR("Could not unprotect the swap-interval store (Win32=%lu)", GetLastError());
        return false;
    }
    const uint32_t five = 5;
    std::memcpy(store + 6, &five, sizeof(five));
    FlushInstructionCache(GetCurrentProcess(), store, 10);
    LOG_INFO("Swap-interval bookkeeping changed from 2 to 5 at %08X", kVblankImmVa);
    return true;
}

}  // namespace

void frame_set_even_steps(bool on) { g_even_steps = on; }

long long frame_boundary_qpc() { return g_boundary_qpc.load(std::memory_order_acquire); }

bool frame_loading_screen() { return g_loading_screen.load(std::memory_order_relaxed); }

void frame_force_step(float seconds) {
    g_forced_step = seconds > 0.0f && seconds <= kMaxStep ? seconds : 0.0f;
    LOG_INFO("Frame step %s", g_forced_step > 0.0f ? "forced" : "measured again");
}

bool frame_install(const Settings& settings) {
    g_even_steps = settings.even_frame_steps;
    g_faster_loads = settings.faster_loads;
    if (reinterpret_cast<uint32_t>(GetModuleHandleW(nullptr)) != kImageBase) {
        LOG_ERROR("The game image is not loaded at its preferred base; absolute hook addresses are invalid");
        return false;
    }
    auto* site = reinterpret_cast<uint8_t*>(kDispatchCall);
    if (site[0] != 0xE8) {
        LOG_ERROR("Draw-thread fetch site opcode is %02X, expected E8", site[0]);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, site + 1, sizeof(rel));
    const uint32_t target = kDispatchCall + 5 + static_cast<uint32_t>(rel);
    if (target == kGetCmdFn) {
        LOG_INFO("Draw-thread fetch call is unhooked (goes to the game's own getter)");
    } else if (target < kImageBase || target >= kImageBase + kImageSize) {
        LOG_INFO("Draw-thread fetch call is already detoured to %08X; chaining in front of it", target);
    } else {
        LOG_ERROR("Draw-thread fetch call goes to %08X inside the game, expected %08X. Not hooking.", target,
                  kGetCmdFn);
        return false;
    }
    g_orig = reinterpret_cast<GetCmdFn>(target);

    g.cfg = settings;
    QueryPerformanceFrequency(&g.freq);
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    g.start = now.QuadPart;
    g.report = now.QuadPart;
    g.rate = settings.target_fps;
    g.period = g.freq.QuadPart / g.rate;
    g.step = reinterpret_cast<float*>(kTimestepVa);

    if (settings.driver) {
        if (!make_writable(g.step, sizeof(float))) {
            LOG_ERROR("Could not unprotect the timestep constant (Win32=%lu)", GetLastError());
        } else {
            timeBeginPeriod(1);
            g.driver = true;
        }
        if (settings.vblank_patch) {
            apply_vblank_patch();
        }
        if (g.driver) {
            limiter_start(settings.target_fps);
            LimitPoint point = settings.fps_limit_early ? kLimitEarly : kLimitPresent;
            if (point == kLimitEarly && !install_game_frame_hook()) {
                // Never no cap: 1.8.0's point needs only the frame hook below.
                point = kLimitBoundary;
                LOG_ERROR("FPS cap waits when the render thread takes a frame instead (as in 1.8.0)");
            }
            limiter_set_point(point);  // present_install() falls back the same way when it cannot hook Present
        }
    }

    const int32_t new_rel = static_cast<int32_t>(reinterpret_cast<uint32_t>(&hook_getcmd) - (kDispatchCall + 5));
    if (!make_writable(site + 1, 4)) {
        LOG_ERROR("Could not unprotect the draw-thread fetch call (Win32=%lu)", GetLastError());
        return false;
    }
    std::memcpy(site + 1, &new_rel, sizeof(new_rel));
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    LOG_INFO("Frame hook installed at %08X: driver=%s target=%d FPS vblank_patch=%s survey=%ds",
             kDispatchCall, g.driver ? "on" : "off", settings.target_fps, settings.vblank_patch ? "on" : "off",
             settings.survey_seconds);
    diag_watchdog_start([] { return static_cast<uint64_t>(g_cmd_totals[2]); },
                        [] { return static_cast<float>(g.last_dt_ms); }, script_describe);
    diag_set_stall_report(profile_stall_report);
    watch_set_spec(settings.watch);
    if (settings.driver) {
        FixFlags flags;
        flags.slide = settings.fix_slide;
        flags.damping = settings.fix_damping;
        flags.timers = settings.fix_timers;
        flags.smoothing = settings.fix_smoothing;
        flags.graze = settings.fix_graze;
        flags.ui = settings.fix_ui;
        flags.velocity = settings.fix_velocity;
        fixes_install(flags);
        ui_install(settings);
        if (settings.fix_step_down) {
            snap_install();
        }
        if (settings.fix_step_up || settings.fix_step_down) {
            stepup_install(settings.fix_step_up);
        }
        if (settings.fix_camera) {
            camera_install();
        }
        if (settings.fix_lock_on_turn) {
            turn_install();
        }
        if (settings.fix_foot_ik) {
            footik_install();
        }
        // Always in place (the settings page and Prepare to Co-op switch it while the game runs); with both off it
        // gives the game's own answer.
        footik_set_npcs(settings.foot_ik_npcs);
        footik_others_install();
        if (settings.fix_ghosts) {
            ghost_install();
        }
        // SfxWatch shares the effect registration hook; a Watch of player fields keeps the debug registers.
        if (settings.sfx_watch > 0 && settings.watch[0] == 0) sfxwatch_set_target(settings.sfx_watch);
        if (settings.fix_sfx_spawn_rate || sfxwatch_wanted()) {
            sfx_install(settings.fix_sfx_spawn_rate);
        }
        if (settings.fix_sfx_actions) {
            sfx_actions_install();
            sfx_actions_stats(settings.trace);
        }
        if (settings.fix_sfx_distortion) {
            sfx_distortion_install();
        }
        if (settings.fix_sfx_sway) {
            sfx_sway_install();
            sfx_jitter_install(settings.trace);
        }
        if (settings.fix_sfx_trails) {
            sfx_trails_install(true, settings.trace);
        }
        // Before the game makes its render targets: its anti-aliasing's sample count (it multisamples only when on).
        atoc_set_msaa_samples(settings.antialiasing_samples);
        // And who switches it on: AntialiasingSamples (whatever the game's option says), off, or the game's option.
        // Kept off while DSfix makes the resolution, which needs the game's anti-aliasing off (dllmain.cpp).
        atoc_set_aa_mode(settings.antialiasing_mode, settings.antialiasing_samples,
                         dsfix_changes_resolution() &&
                             (dsfix_yields() || settings.render_width == 0 || settings.render_height == 0));
        // Its packed depth through the multisampling (not beside DSfix, which reads the game's depth its own way).
        if (settings.fix_antialiasing_depth && !dsfix_loaded()) {
            atoc_fix_depth_install(settings.antialiasing_samples, settings.fix_antialiasing_depth_16);
        }
        // YieldToDSFix: the game's own 2048 map (DSfix decides the picture). Beside DSfix otherwise, the larger map's
        // scissor rectangles are put back beneath DSfix's device (shadowmap.cpp).
        if (dsfix_yields()) {
            if (settings.shadow_map_resolution != 2048) {
                LOG_INFO("ShadowMapResolution: the game's own 2048x2048 map while YieldToDSFix is on (DSfix decides "
                         "the picture)");
            }
        } else {
            shadowmap_set_resolution(settings.shadow_map_resolution);
        }
        drawdist_install(settings.draw_map_pieces, settings.lod_distance, settings.effect_lod_distance);
        drawdist_set_widen(settings.draw_map_objects ? 15 : 7);
        if (settings.draw_map_pieces != 0) {
            LOG_INFO("DrawMapObjects = %s: %s", settings.draw_map_objects ? "true" : "false",
                     settings.draw_map_objects ? "the objects of the rooms DrawMapPieces adds are loaded and drawn too "
                                                 "(ladders, doors, crates, barrels, item corpses)"
                                               : "objects keep the game's rooms");
        }
        // OcclusionCulling: true acts on the pieces DrawMapPieces adds (nothing to do with game), all on every map
        // piece. A diagnostics build installs it always, for Ctrl+Shift+O (off / added / all) and RemoteControl.
        const int occl_mode = settings.occlusion_culling == 2 ? 2
                              : settings.occlusion_culling == 1 && settings.draw_map_pieces != 0 ? 1 : 0;
        // DrawMapPieces adjacent/all also need it for the pieces of other rooms that reach into the player's (occl.cpp),
        // and SkipUnusedReflection to leave the map pieces out of a mirrored pass it does not send (their work too).
        bool occl = occl_mode != 0 || settings.draw_map_pieces != 0 || settings.skip_unused_reflection;
#if FPSU_DIAGNOSTICS
        occl = true;
#endif
        if (occl && occl_install()) {
            occl_set_mode(occl_mode);
            occl_set_inside(settings.draw_map_pieces != 0);
            occl_set_zbias(settings.draw_map_pieces != 0);
            if (occl_mode == 1) {
                LOG_INFO("OcclusionCulling: the map pieces DrawMapPieces adds are skipped while something in front "
                         "hides them");
            } else if (occl_mode == 2) {
                LOG_INFO("OcclusionCulling = all: every map piece is skipped while something in front hides it (the "
                         "game's own too)");
            }
        }
        foliage_configure(settings.foliage_sway, settings.foliage_sway_strength, settings.foliage_sway_speed,
                          settings.foliage_tree_sway);
        foliage_install();
        int rw = settings.render_width, rh = settings.render_height;
        // YieldToDSFix: DSfix's renderWidth/renderHeight decide, and with them its anti-aliasing, SSAO and depth of
        // field; ours (Supersampling, the depth of field's and effects' resolution, HighPrecisionColor) stay off.
        if (dsfix_yields()) rw = rh = 0;
        if (rw < 0 || rh < 0) {
            // auto: the primary monitor (the game's window or full screen covers it) in the game's own coordinates:
            // its real pixels when DPI aware (DpiAware, set in DllMain), else the scaled-down size Windows gives a
            // DPI-unaware game on a scaled display, which is all the game's window shows.
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi) &&
                mi.rcMonitor.right - mi.rcMonitor.left >= 640 && mi.rcMonitor.bottom - mi.rcMonitor.top >= 360) {
                rw = static_cast<int>(mi.rcMonitor.right - mi.rcMonitor.left);
                rh = static_cast<int>(mi.rcMonitor.bottom - mi.rcMonitor.top);
            } else {
                rw = rh = 0;
            }
        }
        if (rw > 0 && rh > 0 && settings.supersampling > 1.0f) {
            rw = static_cast<int>(rw * settings.supersampling + 0.5f) & ~1;
            rh = static_cast<int>(rh * settings.supersampling + 0.5f) & ~1;
        }
        if (rw > 0 && rh > 0) {
            // Ours takes precedence over DSfix's renderWidth/renderHeight: the game creates its targets at our size
            // and DSfix (which looks for the game's 1024x720 targets) leaves them alone.
            if (dsfix_changes_resolution()) {
                LOG_INFO("Resolution: DSfix's renderWidth/renderHeight are set; this mod's resolution takes precedence");
            }
            resolution_set_dof_strength(settings.dof_strength);
            resolution_set_dof_resolution(settings.dof_resolution != 0 ? 100 : 0, settings.dof_resolution == 2);
            resolution_set_effects(settings.effects_resolution);
            resolution_set_water(settings.water_resolution);
            // Beside DSfix: kept unless DSfix's SMAA runs on this scene. Its last pass reads the scene with sRGB
            // decoding (DSfix's SMAA.fx: SRGBTexture true, SRGBWriteEnable true), which a 10-bit or float target does
            // not have, so the gamma went on twice: Firelink at 1600x900 (2026-11-17, DSfix 3.0) 2.3 times as bright,
            // washed out. DSfix's FXAA and SSAO on the 10-bit scene, and DSfix at another size (its effects then never
            // find the scene: they check its size), gave the same picture as the 8-bit scene.
            const char* dsfix_match = nullptr;
            const bool dsfix_smaa = dsfix_smaa_on_scene(rw, rh, &dsfix_match);
            resolution_set_high_precision_color(dsfix_smaa ? 0 : settings.high_precision_color);
            if (settings.high_precision_color && dsfix_smaa) {
                LOG_INFO("HighPrecisionColor: off beside DSfix's SMAA, which runs on this mod's %dx%d scene (%s): it "
                         "needs the 8-bit scene's sRGB reads. DSfix's FXAA, or another DSfix size, keeps it on", rw, rh,
                         dsfix_match);
            } else if (settings.high_precision_color && dsfix_loaded()) {
                LOG_INFO("HighPrecisionColor: on beside DSfix (its SMAA does not run on this mod's scene)");
            }
            // HighPrecisionOutput: 10 bits a channel to the screen. Through DXVK only (the system Direct3D 9 takes a
            // 10-bit back buffer in exclusive fullscreen alone), not beside DSfix (it wraps the device and keeps its
            // own picture), and by default only where Windows composes the display above 8 bits (HDR or Auto Color
            // Management: the desktop in 16-bit float), so the steps finer than 8 bits reach the screen.
            // Under Proton the game's Direct3D 9 is Proton's DXVK; whether its swap chain can be 10-bit is asked of
            // the window's Vulkan surface when the device is made (vkprobe.h).
            if (settings.high_precision_color && !dsfix_loaded() && settings.high_precision_output &&
                (d3d_dxvk_expected() || d3d_under_proton())) {
                char text[256] = {};
                primary_display_hdr(text, sizeof(text));
                float white = 1.0f;
                const int mode = display_hdr_white(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &white);
                const bool want = settings.high_precision_output == 1 || mode == 1 || mode == 2;
                resolution_set_high_precision_output(want);
                LOG_INFO("HighPrecisionOutput = %s: %s (%s)", settings.high_precision_output == 1 ? "true" : "auto",
                         want ? "10 bits a channel to the screen"
                              : "8 bits a channel, dithered (Windows composes the display in 8 bits)",
                         text);
            }
            if (resolution_install(rw, rh, settings.render_scale_post) && dsfix_loaded()) {
                resolution_bypass_dsfix(!settings.render_scale_post);
            }
        }
        if (dsfix_changes_resolution() && settings.fix_sun_with_dsfix) {
            // The sun and moon beside DSfix's resolution: the probe grows with DSfix's resolution when ours is off;
            // DSfix 3.0 divides the counts by its resolution either way (checked at the first count).
            int dw = 0, dh = 0;
            dsfix_render_size(&dw, &dh);
            const double dsfix_factor = (static_cast<double>(dw) * dh) / (1024.0 * 720.0);
            resolution_dsfix_sun(resolution_is_active() ? 1.0 : dsfix_factor, dsfix_factor);
        }
        if (settings.fix_slide_contact) {
            slidecontact_install();
        }
        if (settings.fix_slide_steer) {
            slidesteer_install();
        }
        ladder_configure(settings.fix_ladder_slide);
        if (settings.fix_cutscene_camera) {
            cutscenecam_install();
        }
        if (settings.fix_soul_counter) {
            soulcounter_install();
        }
        if (settings.fix_stick_flick) {
            flick_install();
        }
        if (settings.fix_speffect_timing) {
            speffect_install();
        }
        if (settings.fix_bullet_hit_timing) {
            hitrecord_install();
        }
        if (settings.fix_timers) {
            playedtime_install();
        }
        if (settings.fix_event_waits) {
            eventwaits_install();
        }
        if (settings.fix_roll_direction) {
            roll_install();
        }
        if (settings.fix_switchback) {
            switchback_install();
        }
    }
    script_install(settings.driver && settings.fix_script_memory);
    if (settings.bullet_trace) {
        bullettrace_install();
    }
    if (settings.trace) {
        sfxsway_install();
    }
    present_install(settings);
    if (settings.profile) {
        log_set_buffered(true);
        profile_configure(settings.profile_spikes, settings.profile_capture_ms, settings.profile_streams);
        profile_set_imports(settings.profile_imports);
        profile_start();
    }
    if (settings.remote_control) {
        remote_set_shader_dumps(settings.remote_shader_dumps);
        remote_set_device_hooks(settings.remote_device_hooks);
        remote_start();
        if (!settings.remote_control_startup.empty()) remote_queue(settings.remote_control_startup);
        menuscale_install();
    }
    return true;
}
