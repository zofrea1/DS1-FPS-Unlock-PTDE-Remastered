#include "settingsmenu.h"
#include "patchwatch.h"

#include "ambient.h"
#include "extension.h"
#include "fpsu_buildcfg.h"
#include "loadwatch.h"
#include "log.h"
#include "netsample.h"
#include "overlay.h"
#include "padbind.h"
#include "patches.h"
#include "proxy.h"
#include "remote.h"
#include "settings.h"
#include "settingspage.h"
#include "sfxexposure.h"
#include "state.h"
#include "trace.h"
#include "v100.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbt.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

// FPS Unlock Settings in Remastered. The page, the INI and the controls are src/common/settingspage.cpp; here are
// Remastered's rows, the drawing (overlay.cpp, the swap chain's Present) and the game's controls:
//   * the controller: the game reads it with XInputGetState from XINPUT1_3.dll (imported by ordinal 2); that import is
//     pointed at a wrapper, which notes each pad and gives the game none while the page has the controls (and so is
//     another module's import of it when that module's jump stands over the game's thunk: PvP Overhaul's);
//   * the keyboard and mouse: the game's DirectInput devices (proxy.cpp, which watches their reads);
//   * the System menu's screens (the System list and each screen it opens: NS_FRPG::FrpgMenuDlgSystem, ...Option,
//     found by their run-time type information): each one's method that runs once a frame while it is up is counted
//     (hook_system_screens); while one runs, Y opens the page and a line at the bottom says so.
// The rows: the frame rate cap and the switches that pick the original game's or Remastered's own behaviour. Most of
// those are read by the fixes every time (the atomics in state.h), so they apply at once; the few that are set into
// the game's code at start say they apply after a restart. The fixes themselves stay in the INI.
namespace {

std::wstring g_dir;  // the game folder, with its trailing backslash
bool g_effects_mod = false;

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool on(const char* v) {
    const std::string s = lower(v);
    return s == "true" || s == "1" || s == "on" || s == "yes";
}
int look(const char* v) { return lower(v) == "auto" ? (g_effects_mod ? 1 : 0) : (on(v) ? 1 : 0); }

// ---------------------------------------------------------------- rows
void apply_max_fps(const char* v) {
    int n = std::atoi(v);
    n = n < kMinMaxFps ? kMinMaxFps : (n > kMaxMaxFps ? kMaxMaxFps : n);
    g_target_fps.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
}
void apply_faster_loads(const char* v) { g_faster_loads = on(v); }
void apply_variable(const char* v) { g_variable_dt.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_lock_on(const char* v) { g_camera_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_slide_friction(const char* v) { g_slide_ptde.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_graze(const char* v) { g_graze_ptde.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_step_down(const char* v) { g_step_down_ptde.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_step_height(const char* v) { g_step_height_ptde.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_air(const char* v) { g_air_damping_ptde.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_foot_ik(const char* v) { g_foot_ik_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_foot_ik_npcs(const char* v) { g_foot_ik_npcs.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_slide(const char* v) { g_slide_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_hud(const char* v) { g_hud_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_v100(const char* v) { v100::set_own(on(v)); }
void apply_speffect(const char* v) { g_speffect_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_event_wait(const char* v) { g_event_wait_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_bullet(const char* v) { g_bullet_ptde_speed.store(on(v) ? 1 : 0, std::memory_order_relaxed); }
void apply_sway(const char* v) { g_sfx_sway_ptde_speed.store(look(v), std::memory_order_relaxed); }
void apply_exposure(const char* v) {
    g_sfx_exposure_ptde.store(look(v), std::memory_order_relaxed);
    sfx_exposure_set("mode", static_cast<float>(look(v)));
}

const SettingsMenuChoice kFps[] = {{"30", L"30"},   {"40", L"40"},   {"45", L"45"},   {"60", L"60"},   {"72", L"72"},
                                   {"90", L"90"},   {"100", L"100"}, {"120", L"120"}, {"144", L"144"}, {"165", L"165"},
                                   {"180", L"180"}, {"200", L"200"}, {"225", L"225"}, {"240", L"240"}, {"288", L"288"},
                                   {"300", L"300"}, {"360", L"360"}, {"480", L"480"}};
const SettingsMenuChoice kOnOff[] = {{"true", L"On"}, {"false", L"Off"}};
const SettingsMenuChoice kFeel[] = {{"true", L"The original game's"}, {"false", L"Remastered's"}};
// Dark Souls 1.0 (src/common/v100.h). Prepare to Co-op's build has the row on its Co-op page instead (the host decides).
const SettingsMenuChoice kRulesChoice[] = {{"false", L"Off (the final game)"}, {"true", L"On (offline)"}};
const SettingsMenuRow kRules[] = {
    {"DarkSouls10", L"Dark Souls 1.0", L"The true Dark Souls starts here. The game's rules as they were on its first release: enemy souls, "
     L"toughness and AI, weapon, armour and spell balance, drops and prices, equip load. Its bugs and data mistakes "
     L"stay fixed. "
     L"The game plays offline while it is on.", kRulesChoice,
     _countof(kRulesChoice), apply_v100, false,
     L"Applies at once in a game started offline; else at the next start, which is offline", "false"},
};
const SettingsMenuChoice kLook[] = {{"auto", L"Auto"}, {"true", L"The original game's"}, {"false", L"Remastered's"}};

const SettingsMenuRow kFrame[] = {
    {"MaxFPS", L"Frame rate cap", L"The highest frame rate the game runs at. Keep it a little below what your PC holds "
     L"in busy places, and below your display's refresh rate (set Frequency in the game's PC settings).", kFps,
     _countof(kFps), apply_max_fps, false},
    {"FasterLoads", L"Faster loading screens", L"The game loads one step a frame, so the frame rate cap holds a load back. On: "
     L"behind a loading screen it runs as fast as your PC can. The lower the cap, the more it saves.", kOnOff,
     _countof(kOnOff), apply_faster_loads, false},
    {"VariableFrameTime", L"Real time when the frame rate dips", L"On: the game is handed the measured frame time, so "
     L"it keeps its speed when the frame rate dips. Off: a fixed step of 1/cap, so it runs slow below the cap.",
     kOnOff, _countof(kOnOff), apply_variable, false},
    {"MenuInputFilter", L"Menu presses counted once", L"One button press is not seen several times a frame in the menus "
     L"at a high frame rate. Turn it off if a menu ever stops responding.", kOnOff, _countof(kOnOff), nullptr, false},
    {"BonfireFix", L"Stand up from a stuck bonfire", L"After resting, a character left seated with no menu and no way "
     L"to stand is told to stand.", kOnOff, _countof(kOnOff), nullptr, false},
    {"StartOffline", L"Start offline", L"The game starts in offline mode (the modded game stays off the online "
     L"servers). To play online again, also set the game's Launch setting back to Start Online.", kOnOff,
     _countof(kOnOff), nullptr, false, L"Applies at the next start of the game"},
    {"SkipIntro", L"Skip the start-up logos", L"Straight to the title screen.", kOnOff, _countof(kOnOff), nullptr, false,
     L"Applies at the next start of the game"},
};
const SettingsMenuRow kMovement[] = {
    {"LockOnPtdeSpeed", L"Lock-on turn speed", L"The lock-on camera's pan and the body's turn toward the target. "
     L"Remastered turns twice as fast as the original game.", kFeel, _countof(kFeel), apply_lock_on, false},
    {"SlideFrictionPtde", L"Sliding off a slope", L"Momentum after sliding off a steep slope fades as in the original "
     L"game; Remastered stops it twice as fast.", kFeel, _countof(kFeel), apply_slide_friction, false},
    {"GrazePtde", L"Walls and corners", L"Running into a wall or a corner slows you down, and you pick up speed again, "
     L"at the original game's pace; Remastered does both twice as fast.", kFeel, _countof(kFeel), apply_graze, false},
    {"StepDownPtde", L"Ground that drops away", L"How far the character holds on to ground that drops away (a rounded "
     L"ledge, a steep slope) before falling; Remastered holds on twice as far.", kFeel, _countof(kFeel),
     apply_step_down, false},
    {"StepHeightPtde", L"Step height", L"The highest step climbed without a jump: 0.30 m in the original game, 0.31 m "
     L"in Remastered.", kFeel, _countof(kFeel), apply_step_height, false},
    {"AirDampingPtde", L"Momentum in the air", L"Momentum after walking or running off a ledge fades at the original "
     L"game's rate (about 2% faster over a second than Remastered's).", kFeel, _countof(kFeel), apply_air, false},
    {"FootIkPtdeSpeed", L"Feet on stairs and slopes", L"The hips settle onto stairs and slopes at the original game's "
     L"speed; Remastered settles them twice as fast.", kFeel, _countof(kFeel), apply_foot_ik, false},
    {"FootIkNpcs", L"NPCs' feet on the ground", L"Human NPCs and summoned phantoms place their feet on stairs and "
     L"slopes, as your character does.", kOnOff, _countof(kOnOff), apply_foot_ik_npcs, false},
    {"SlidePtdeSpeed", L"Slides", L"A slide's contact and its turns as in the original game (30 FPS) or as in "
     L"Remastered (60 FPS), where a turn carries a quarter of the weight.", kFeel, _countof(kFeel), apply_slide, false},
    {"StickInputPtdeSpeed", L"Stick timing", L"Kicks, jumping attacks, a roll's direction and switchbacks follow the "
     L"original game's 30 FPS (the most forgiving timing) or Remastered's 60 FPS (twice as quick).", kFeel,
     _countof(kFeel), nullptr, false},
};
const SettingsMenuRow kTiming[] = {
    {"HudPtdeSpeed", L"HUD bars", L"Health, stamina and boss bars fill and drain at the original game's speed; "
     L"Remastered moves them twice as fast.", kFeel, _countof(kFeel), apply_hud, false},
    {"SpEffectPtdeSpeed", L"Poison and other effects", L"Effects over time tick on the original game's 30 FPS (the "
     L"swamp poisons 30 points a second) or Remastered's 60 FPS (36).", kFeel, _countof(kFeel), apply_speffect, false},
    {"EventWaitPtdeSpeed", L"Scripted waits", L"Scripted sequences keep the original game's timing (30 FPS) or "
     L"Remastered's (60 FPS).", kFeel, _countof(kFeel), apply_event_wait, false},
    {"BulletPtdeSpeed", L"Crawling and repeating attacks", L"Projectiles that crawl along the ground (the undead "
     L"dragon's acid) and repeating ones keep the original game's slide and schedule, or Remastered's.", kFeel,
     _countof(kFeel), apply_bullet, false},
    {"SfxDistortionPtdeSpeed", L"Heat haze", L"Lava and fire haze rolls on the original game's 30 FPS or Remastered's "
     L"60. Auto: the original game's with the PTDE effects mod installed.", kLook, _countof(kLook), nullptr, false},
    {"SfxSwayPtdeSpeed", L"Swaying particles", L"Swaying effects turn on the original game's 30 FPS or Remastered's "
     L"60. Auto: the original game's with the PTDE effects mod installed.", kLook, _countof(kLook), apply_sway, false},
    {"SfxTrailsPtdeSpeed", L"Trails", L"Weapon and effect trails as long as in the original game (30 FPS) or "
     L"Remastered (60). Auto: the original game's with the PTDE effects mod installed.", kLook, _countof(kLook),
     nullptr, false},
    {"SfxExposurePtde", L"Effect brightness", L"Effects brighten in dark places and dim against bright views as in the "
     L"original game, or keep each area's fixed brightness as in Remastered. Auto: the original game's with the PTDE "
     L"effects mod installed.", kLook, _countof(kLook), apply_exposure, false},
};

// ---------------------------------------------------------------- the controller
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, void*);
XInputGetStateFn g_xinput_get_state = nullptr;
volatile LONG g_pad_buttons[4] = {};
volatile LONG g_pad_stick[4] = {};  // lx in the low 16 bits, ly in the high 16
volatile LONG g_blank = 0;          // the page has the controls
// Diagnostics (the harness's `stick` and `pad` commands): pad 0 reads these instead until g_inject_until (a tick
// count), also with no controller connected.
volatile LONG g_inject_buttons = 0;
volatile LONG g_inject_stick = 0;   // as g_pad_stick
volatile LONG g_inject_right = 0;   // the right stick, as g_pad_stick (rx low, ry high)
volatile LONG g_inject_triggers = 0;  // left trigger in the low byte, right in the next
volatile LONG64 g_inject_until = 0;
DWORD g_inject_packet = 0;
volatile LONG g_fake_pad_announced = 0;
volatile LONG g_fake_pad_on = 0;          // pad 0 reported connected (neutral) from the first injected input on
volatile LONG64 g_fake_pad_ready_at = 0;  // a tick count: the game has had the arrival and a moment for the bindings
constexpr ULONGLONG kFakePadSettle = 300;  // ms after the arrival is handled: the next input update makes the bindings
HWND harness_game_window();

// The fake pad's arrival, told the way Windows tells a real one (diagnostics). With no controller attached the game
// sees pad 0 connected only through its 5 s re-probe, which does not raise its input manager's "devices changed" flag,
// so the pad's bindings are never made; a button prompt then looks up a pad binding in an empty list and the game
// crashes (0x54C4C9, xplay8 dump 50980, map-feat.md 10). WM_DEVICECHANGE / DBT_DEVICEARRIVAL with a device interface
// header (type 5) makes the game's own handler re-probe the pads and raise the flag, so the bindings follow.
// A message below WM_USER with a pointer cannot be posted (ERROR_MESSAGE_SYNC_ONLY), and the XInput hook may run on
// the window's own thread, so a helper thread sends it: the game's pump handles it in its own time.
DEV_BROADCAST_DEVICEINTERFACE_W g_fake_pad_arrival = {sizeof(DEV_BROADCAST_DEVICEINTERFACE_W),
                                                      DBT_DEVTYP_DEVICEINTERFACE, 0, {}, {0}};

DWORD WINAPI announce_fake_pad_thread(void* window) {
    DWORD_PTR answer = 0;
    const LRESULT sent = SendMessageTimeoutW(static_cast<HWND>(window), WM_DEVICECHANGE, DBT_DEVICEARRIVAL,
                                             reinterpret_cast<LPARAM>(&g_fake_pad_arrival), SMTO_ABORTIFHUNG, 10000,
                                             &answer);
    LOG_INFO("[cmd] fake pad 0: device arrival %s to the game window %p (error %lu; its bindings are made then)",
             sent ? "handled" : "NOT handled", window, sent ? 0ul : GetLastError());
    InterlockedExchange64(&g_fake_pad_ready_at, static_cast<LONG64>(GetTickCount64() + kFakePadSettle));
    return 0;
}

void announce_fake_pad() {
    if (g_fake_pad_announced) return;
    HWND window = harness_game_window();
    if (!window) return;
    if (InterlockedCompareExchange(&g_fake_pad_announced, 1, 0) != 0) return;  // once, sent or not
    if (HANDLE t = CreateThread(nullptr, 0, &announce_fake_pad_thread, window, 0, nullptr)) {
        CloseHandle(t);
    } else {
        LOG_INFO("[cmd] fake pad 0: no thread for the device arrival (error %lu)", GetLastError());
        InterlockedExchange64(&g_fake_pad_ready_at, static_cast<LONG64>(GetTickCount64()));
    }
}

// Before an injected input with no real pad 0 (the remote control's thread, never the game's: the arrival needs the
// game's own message pump): pad 0 is reported connected and neutral, its arrival is told to the game, and the input
// waits until the game has handled it and had a moment to make the pad's bindings. Up to 2026-12-04 the first input
// went in on the same XInputGetState call that started the arrival, so a button prompt on screen could look up the
// bindings before they were made: a `stick` 1 s after the first load, with a message's "Read message" prompt shown,
// crashed at 0x54C4C9 (xplay22, dump 12392 on the 5600x3d), the crash announce_fake_pad was made for.
void fake_pad_ready() {
    if (!FPSU_DIAGNOSTICS || !g_xinput_get_state) return;
    const LONG64 ready = InterlockedCompareExchange64(&g_fake_pad_ready_at, 0, 0);
    if (ready && static_cast<LONG64>(GetTickCount64()) >= ready) return;
    if (!g_fake_pad_on) {
        uint8_t probe[16] = {};
        if (g_xinput_get_state(0, probe) == 0) return;  // a real pad 0: Windows told the game of its arrival
        InterlockedExchange(&g_fake_pad_on, 1);
    }
    if (!harness_game_window()) return;  // no window yet: nothing can show a prompt either
    announce_fake_pad();
    const ULONGLONG t0 = GetTickCount64();
    for (;;) {
        const LONG64 at = InterlockedCompareExchange64(&g_fake_pad_ready_at, 0, 0);
        if (at && static_cast<LONG64>(GetTickCount64()) >= at) {
            static volatile LONG told = 0;
            if (InterlockedExchange(&told, 1) == 0) {
                LOG_INFO("[cmd] fake pad 0: the first input waited %llu ms for the game's bindings",
                         static_cast<unsigned long long>(GetTickCount64() - t0));
            }
            return;
        }
        if (GetTickCount64() - t0 > 5000) {
            LOG_INFO("[cmd] fake pad 0: the game did not handle the arrival within 5 s; the input goes in anyway");
            InterlockedExchange64(&g_fake_pad_ready_at, static_cast<LONG64>(GetTickCount64()));
            return;
        }
        Sleep(20);
    }
}

DWORD WINAPI hk_xinput_get_state(DWORD index, void* state) {
    DWORD result = g_xinput_get_state(index, state);
    // Once the harness has used it, pad 0 stays connected (neutral between its presses): the game stops reading a pad
    // it found missing, and the injected stick did nothing in the world (2026-11-26).
    const LONG64 inject_until = InterlockedCompareExchange64(&g_inject_until, 0, 0);
    if (FPSU_DIAGNOSTICS && index == 0 && state && (inject_until != 0 || g_fake_pad_on) &&
        (result != 0 || static_cast<LONG64>(GetTickCount64()) < inject_until)) {
        if (result != 0) announce_fake_pad();  // no real pad 0: tell the game one arrived (once)
        const bool now = static_cast<LONG64>(GetTickCount64()) < inject_until;
        auto* b = static_cast<uint8_t*>(state);
        std::memset(b, 0, 16);
        const DWORD packet = ++g_inject_packet;
        const WORD buttons = now ? static_cast<WORD>(g_inject_buttons) : 0;
        const LONG st = now ? g_inject_stick : 0;
        const LONG rs = now ? g_inject_right : 0;
        const LONG tr = now ? g_inject_triggers : 0;
        const int16_t lx = static_cast<int16_t>(st & 0xFFFF), ly = static_cast<int16_t>((st >> 16) & 0xFFFF);
        const int16_t rx = static_cast<int16_t>(rs & 0xFFFF), ry = static_cast<int16_t>((rs >> 16) & 0xFFFF);
        std::memcpy(b, &packet, 4);
        std::memcpy(b + 4, &buttons, 2);
        b[6] = static_cast<uint8_t>(tr & 0xFF);
        b[7] = static_cast<uint8_t>((tr >> 8) & 0xFF);
        std::memcpy(b + 8, &lx, 2);
        std::memcpy(b + 10, &ly, 2);
        std::memcpy(b + 12, &rx, 2);
        std::memcpy(b + 14, &ry, 2);
        result = 0;
    }
    if (index < 4) {
        if (result != 0 || !state) {
            InterlockedExchange(&g_pad_buttons[index], 0);
            InterlockedExchange(&g_pad_stick[index], 0);
        } else {
            // XINPUT_STATE: packet (4), buttons (2), triggers (2), lx, ly, rx, ry.
            auto* b = static_cast<uint8_t*>(state);
            WORD buttons = 0;
            int16_t lx = 0, ly = 0;
            std::memcpy(&buttons, b + 4, 2);
            std::memcpy(&lx, b + 8, 2);
            std::memcpy(&ly, b + 10, 2);
            InterlockedExchange(&g_pad_buttons[index], buttons);
            InterlockedExchange(&g_pad_stick[index],
                                static_cast<LONG>((static_cast<uint32_t>(static_cast<uint16_t>(ly)) << 16) |
                                                  static_cast<uint16_t>(lx)));
            if (g_blank) std::memset(b + 4, 0, 12);
        }
    }
    // The bundled mod's view (extension.h, D33): its buttons hidden from the game, on every slot.
    if (result == 0 && state) {
        if (const DsrInputMask* mask = dsr_input_mask()) {
            auto* b = static_cast<uint8_t*>(state);
            WORD buttons = 0;
            std::memcpy(&buttons, b + 4, 2);
            buttons = static_cast<WORD>(buttons & ~mask->xinput_buttons);
            std::memcpy(b + 4, &buttons, 2);
        }
    }
    return result;
}

// MODULE's own import of a function (DLL name prefix, function name or ordinal) pointed at HOOK; the original in
// *ORIGINAL. False when the module does not import it, or (with EXPECT) when its import is not EXPECT: then nothing is
// changed and *ORIGINAL is what the import holds.
bool hook_module_import(HMODULE module, const char* dll_prefix, const char* name, WORD ordinal, void* hook,
                        void** original, const void* expect = nullptr) {
    auto* base = reinterpret_cast<uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    const size_t prefix = std::strlen(dll_prefix);
    for (auto* d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d) {
        const char* dll = reinterpret_cast<const char*>(base + d->Name);
        if (_strnicmp(dll, dll_prefix, prefix) != 0 || !d->OriginalFirstThunk) continue;
        auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk);
        auto* iat = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++iat) {
            bool match = false;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
                match = ordinal != 0 && IMAGE_ORDINAL(names->u1.Ordinal) == ordinal;
            } else {
                const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
                match = std::strcmp(reinterpret_cast<const char*>(by_name->Name), name) == 0;
            }
            if (!match) continue;
            DWORD old = 0;
            void** slot = reinterpret_cast<void**>(&iat->u1.Function);
            if (expect && *slot != expect) {
                *original = *slot;
                return false;
            }
            if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
            *original = *slot;
            InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), hook);
            VirtualProtect(slot, sizeof(void*), old, &old);
            return true;
        }
    }
    return false;
}

// The game's own import of a function, as hook_module_import.
bool hook_import(const char* dll_prefix, const char* name, WORD ordinal, void* hook, void** original) {
    return hook_module_import(GetModuleHandleW(nullptr), dll_prefix, name, ordinal, hook, original);
}

// The game's keyboard also goes through user32 (its menus): GetKeyboardState and GetAsyncKeyState, called through the
// same imports, see no key while the page has the controls.
using GetKeyboardStateFn = BOOL(WINAPI*)(PBYTE);
using GetAsyncKeyStateFn = SHORT(WINAPI*)(int);
GetKeyboardStateFn g_get_keyboard_state = nullptr;
GetAsyncKeyStateFn g_get_async_key_state = nullptr;

BOOL WINAPI hk_get_keyboard_state(PBYTE keys) {
    const BOOL ok = g_get_keyboard_state(keys);
    if (ok && keys && g_blank) std::memset(keys, 0, 256);
    if (ok && keys) {
        if (const DsrInputMask* mask = dsr_input_mask()) {
            for (int k = 0; k < 256; ++k) {
                if (mask->has_vk(k)) keys[k] = 0;
            }
        }
    }
    return ok;
}

SHORT WINAPI hk_get_async_key_state(int vk) {
    const SHORT state = g_get_async_key_state(vk);
    if (g_blank) return 0;
    const DsrInputMask* mask = dsr_input_mask();
    return mask && mask->has_vk(vk) ? 0 : state;
}

// The game reads the controller only through its thunk for that import (jmp [import] at 0x82F790; six calls go to the
// thunk, nothing else reads the import). PvP Overhaul (d3d11.dll, Beta36) puts a jump to its own code over the thunk,
// and its code calls XInputGetState through its own import of it (XINPUT1_3, ordinal 2, as the game's): the game's
// import is no longer reached, so beside Overhaul neither Y nor the controller in the page did anything (2026-12-14;
// Overhaul installs before this DLL). When the thunk is such a jump into another module whose import of
// XInputGetState still holds the function the game's held, that import is pointed at the same wrapper: each read
// goes through it once, as before. The thunk is looked at when the import is hooked and then every frame until it
// has been followed, so a module that puts its jump there later is followed as well.
constexpr uintptr_t kXInputThunk = 0x82F790;
volatile LONG g_xinput_followed = 0;

void follow_xinput_thunk() {
    if (!g_xinput_get_state || g_xinput_followed) return;
    const uint8_t* thunk = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr)) + kXInputThunk;
    uintptr_t to = 0;
    int32_t rel = 0;
    if (thunk[0] == 0xFF && thunk[1] == 0x25) {
        std::memcpy(&rel, thunk + 2, 4);
        if (rel != 0) return;  // jmp [import]: the game's own
        std::memcpy(&to, thunk + 6, 8);  // jmp [rip+0] ; dq target
    } else if (thunk[0] == 0xE9) {
        std::memcpy(&rel, thunk + 1, 4);
        to = reinterpret_cast<uintptr_t>(thunk) + 5 + static_cast<intptr_t>(rel);
    } else {
        return;
    }
    // Outside any other module (or an address still being written): said once, and looked at again next frame.
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(to), &module) ||
        !module || module == GetModuleHandleW(nullptr)) {
        static volatile LONG said = 0;
        if (InterlockedExchange(&said, 1) == 0) {
            LOG_INFO("FPS Unlock Settings: the game's XInputGetState thunk jumps to %p, outside any other module: the "
                     "controller is not seen", reinterpret_cast<void*>(to));
        }
        return;
    }
    if (InterlockedCompareExchange(&g_xinput_followed, 1, 0) != 0) return;
    wchar_t path[MAX_PATH] = L"?";
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* file = wcsrchr(path, L'\\') ? wcsrchr(path, L'\\') + 1 : path;
    void* held = nullptr;
    if (hook_module_import(module, "xinput", "XInputGetState", 2, reinterpret_cast<void*>(&hk_xinput_get_state), &held,
                           reinterpret_cast<const void*>(g_xinput_get_state))) {
        LOG_INFO("FPS Unlock Settings: the game's XInputGetState thunk jumps into %ls, so the controller through its "
                 "import of XInputGetState as well", file);
    } else {
        LOG_INFO("FPS Unlock Settings: the game's XInputGetState thunk jumps into %ls, whose import of XInputGetState "
                 "%s: the controller is not seen", file, held ? "holds another function" : "was not found");
    }
}

bool hook_xinput() {
    void* original = nullptr;
    if (!hook_import("xinput", "XInputGetState", 2, reinterpret_cast<void*>(&hk_xinput_get_state), &original)) {
        return false;
    }
    g_xinput_get_state = reinterpret_cast<XInputGetStateFn>(original);
    LOG_INFO("FPS Unlock Settings: the controller through the game's import of XInputGetState");
    follow_xinput_thunk();
    return true;
}

void hook_user32_keys() {
    void* original = nullptr;
    const bool a = hook_import("user32", "GetKeyboardState", 0, reinterpret_cast<void*>(&hk_get_keyboard_state),
                               &original);
    if (a) g_get_keyboard_state = reinterpret_cast<GetKeyboardStateFn>(original);
    const bool b = hook_import("user32", "GetAsyncKeyState", 0, reinterpret_cast<void*>(&hk_get_async_key_state),
                               &original);
    if (b) g_get_async_key_state = reinterpret_cast<GetAsyncKeyStateFn>(original);
    LOG_INFO("FPS Unlock Settings: the game's user32 keyboard reads watched (GetKeyboardState %s, GetAsyncKeyState %s)",
             a ? "yes" : "no", b ? "yes" : "no");
}

// ---------------------------------------------------------------- the System menu's screens
// The PC settings screen's method table slot 16 (+0x80), the screen's own method, runs once a frame while the screen is
// up and not otherwise (counted with `pcprobe` on 2026-11-23: slots 16, 19 and 31 once a frame, 23 and 25 twice, 15
// forty times, all only while it is up). Every screen of the System menu has the same layout (slots 15 and 19 their
// base class's, 16 each its own), so each one's slot 16 is counted (the user, 2026-11-26: the page from the whole
// System menu, as in Prepare to Die Edition). Each goes through a thunk that only counts (lock inc [count];
// jmp [original]: no register changed, whatever the method takes); the counts are watched every frame.
constexpr int kScreenSlot = 16;
// 3.4.0: the title screen's menu too (the user, 2026-12-09), but not while the list of saved characters is up over
// it (its own buttons).
struct SystemScreen {
    const char* rtti;
    const char* what;
    // 0 the System menu, 1 the title screen's menu, 2 the saved characters' list, 3 the start menu's tabs, 4 a screen
    // opened from the start menu
    int kind = 0;
};
// The start menu (the user, 2026-12-10: the hint there too, gone while Inventory, Equipment or Status is open and
// back with the start menu), as in Prepare to Die Edition (src/ptde/settingsmenu.cpp): its row of tabs is
// FrpgMenuDlgStartTab, up for as long as the start menu is, under its screens too.
constexpr SystemScreen kSystemScreens[] = {
    {".?AVFrpgMenuDlgSystem@NS_FRPG@@", "System list"},
    {".?AVFrpgMenuDlgEnvOption@NS_FRPG@@", "game options"},
    {".?AVFrpgMenuDlgDispOption@NS_FRPG@@", "display"},
    {".?AVFrpgMenuDlgSoundOption@NS_FRPG@@", "sound"},
    {".?AVFrpgMenuDlgPcOption@NS_FRPG@@", "PC settings"},
    {".?AVFrpgMenuDlgKeyOption@NS_FRPG@@", "key config"},
    {".?AVFrpgMenuDlgNetworkOption@NS_FRPG@@", "network"},
    {".?AVFrpgMenuDlgTitle@NS_FRPG@@", "title menu", 1},
    {".?AVFrpgMenuDlgProfileSelect@NS_FRPG@@", "saved characters", 2},
    {".?AVFrpgMenuDlgStartTab@NS_FRPG@@", "start menu", 3},
    {".?AVFrpgMenuDlgInventory@NS_FRPG@@", "inventory", 4},
    {".?AVFrpgMenuDlgEquipment@NS_FRPG@@", "equipment", 4},
    {".?AVFrpgMenuDlgIngameStatus@NS_FRPG@@", "status", 4},
};
constexpr int kScreenCount = sizeof(kSystemScreens) / sizeof(kSystemScreens[0]);
volatile LONG* g_screen_counts = nullptr;  // one a screen (0 for a screen not found)
// The start menu's row of tabs says itself what it is doing (FrpgMenuDlgStartTab; 2026-12-10, the user: after the
// start menu was closed the hint stayed and Y still opened the page, "pressing Y when start is closed"). Seen with a
// trace of the object against the buttons, as in Prepare to Die Edition (its +0xF4): +0x20C is 1 while the row itself
// has the controls, from 8 ms after it opens; 0 from the press that opens one of its screens or closes the menu; 1
// again ~40 ms after a screen is left. The object is freed within 10 ms of the closing press, so the word is copied
// by the row's own thunk as it runs, never read from here.
constexpr int32_t kStartTabOwn = 0x20C;
volatile LONG* g_start_own = nullptr;
ULONGLONG g_start_ran = 0;  // the last time the row ran
LONG g_screen_seen_calls[kScreenCount] = {};
LONG g_screen_report[kScreenCount] = {};
ULONGLONG g_kind_seen[5] = {};  // by SystemScreen kind: the last time one of its screens ran

const uint8_t* find_bytes(const uint8_t* from, const uint8_t* to, const void* what, size_t n) {
    const auto* w = static_cast<const uint8_t*>(what);
    for (const uint8_t* p = from; p + n <= to; ++p) {
        if (*p == w[0] && std::memcmp(p, w, n) == 0) return p;
    }
    return nullptr;
}

// The method table of the class named NAME (".?AV...@@"): its type descriptor holds the name 0x10 bytes in; the
// complete object locator (signature 1, offset 0) points at the descriptor and at itself (image-relative); the method
// table follows the pointer to the locator.
void** find_vtable(const char* name) {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    const IMAGE_SECTION_HEADER* rdata = nullptr;
    const uint8_t* text = nullptr;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (std::memcmp(sec[i].Name, ".rdata", 6) == 0) rdata = &sec[i];
    }
    for (int i = 0; i < nt->FileHeader.NumberOfSections && !text; ++i) {
        if (sec[i].Characteristics & IMAGE_SCN_CNT_CODE) continue;
        const uint8_t* s = base + sec[i].VirtualAddress;
        text = find_bytes(s, s + sec[i].Misc.VirtualSize, name, std::strlen(name) + 1);
    }
    if (!text || !rdata) return nullptr;
    const uint32_t td = static_cast<uint32_t>(text - 0x10 - base);
    const uint8_t* r0 = base + rdata->VirtualAddress;
    const uint8_t* r1 = r0 + rdata->Misc.VirtualSize;
    for (const uint8_t* p = r0; p + 24 <= r1; p += 4) {
        uint32_t col[6];
        std::memcpy(col, p, sizeof(col));
        if (col[0] != 1 || col[1] != 0 || col[3] != td || col[5] != static_cast<uint32_t>(p - base)) continue;
        const uint64_t at = reinterpret_cast<uint64_t>(p);
        for (const uint8_t* q = r0; q + 16 <= r1; q += 8) {
            uint64_t v = 0;
            std::memcpy(&v, q, 8);
            if (v == at) return reinterpret_cast<void**>(const_cast<uint8_t*>(q + 8));
        }
    }
    return nullptr;
}

// Diagnostics: every slot of the screen's method table counted (a thunk per slot: lock inc [count]; jmp [original],
// no register touched), to see which ones run while the screen is up. `pcprobe` installs, `pcreport` logs.
void** g_pc_vtable = nullptr;
constexpr int kProbeSlots = 48;
volatile LONG* g_probe_counts = nullptr;
LONG g_probe_last[kProbeSlots] = {};

void probe_install() {
    if (!g_pc_vtable || g_probe_counts) return;
    auto* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!page) return;
    auto* counts = reinterpret_cast<volatile LONG*>(page + 0x1000);
    auto* originals = reinterpret_cast<void**>(page + 0x1400);
    for (int i = 0; i < kProbeSlots; ++i) {
        uint8_t* code = page + i * 16;
        originals[i] = g_pc_vtable[i];
        const int32_t to_count = static_cast<int32_t>(reinterpret_cast<uint8_t*>(const_cast<LONG*>(&counts[i])) - (code + 7));
        code[0] = 0xF0; code[1] = 0xFF; code[2] = 0x05;  // lock inc dword ptr [rip+x]
        std::memcpy(code + 3, &to_count, 4);
        const int32_t to_orig = static_cast<int32_t>(reinterpret_cast<uint8_t*>(&originals[i]) - (code + 13));
        code[7] = 0xFF; code[8] = 0x25;  // jmp qword ptr [rip+x]
        std::memcpy(code + 9, &to_orig, 4);
    }
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    DWORD old = 0;
    if (!VirtualProtect(g_pc_vtable, kProbeSlots * sizeof(void*), PAGE_READWRITE, &old)) return;
    for (int i = 0; i < kProbeSlots; ++i) g_pc_vtable[i] = page + i * 16;
    VirtualProtect(g_pc_vtable, kProbeSlots * sizeof(void*), old, &old);
    g_probe_counts = counts;
    LOG_INFO("[pcprobe] %d slots counted", kProbeSlots);
}

void probe_report() {
    if (!g_probe_counts) return;
    std::string line;
    for (int i = 0; i < kProbeSlots; ++i) {
        const LONG n = g_probe_counts[i];
        if (n != g_probe_last[i]) line += " [" + std::to_string(i) + "]+" + std::to_string(n - g_probe_last[i]);
        g_probe_last[i] = n;
    }
    LOG_INFO("[pcprobe] since last:%s", line.empty() ? " none" : line.c_str());
}

void** safe_find_vtable(const char* name) {
    __try {
        return find_vtable(name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// One page: a 32-byte thunk a screen, then their counts (+0x1000), the original methods (+0x1400) and, for the start
// menu's row of tabs, its own word on whether it has the controls (+0x1800, kStartTabOwn).
int hook_system_screens() {
    auto* page = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!page) return 0;
    auto* counts = reinterpret_cast<volatile LONG*>(page + 0x1000);
    auto* originals = reinterpret_cast<void**>(page + 0x1400);
    auto* start_own = reinterpret_cast<volatile LONG*>(page + 0x1800);
    void** slots[kScreenCount] = {};
    std::string found, missing;
    for (int i = 0; i < kScreenCount; ++i) {
        void** vtable = safe_find_vtable(kSystemScreens[i].rtti);
        if (!vtable) {
            missing += std::string(missing.empty() ? "" : ", ") + kSystemScreens[i].what;
            continue;
        }
        if (i == 4) g_pc_vtable = vtable;  // `pcprobe`
        slots[i] = vtable + kScreenSlot;
        originals[i] = *slots[i];
        uint8_t* code = page + i * 32;
        if (kSystemScreens[i].kind == 3) {
            // mov eax, [rcx+kStartTabOwn] ; mov [rip+to_own], eax (rax is free at a method's entry)
            const int32_t to_own =
                static_cast<int32_t>(reinterpret_cast<uint8_t*>(const_cast<LONG*>(start_own)) - (code + 12));
            code[0] = 0x8B;
            code[1] = 0x81;
            std::memcpy(code + 2, &kStartTabOwn, 4);
            code[6] = 0x89;
            code[7] = 0x05;
            std::memcpy(code + 8, &to_own, 4);
            code += 12;
        }
        const int32_t to_count =
            static_cast<int32_t>(reinterpret_cast<uint8_t*>(const_cast<LONG*>(&counts[i])) - (code + 7));
        const int32_t to_orig = static_cast<int32_t>(reinterpret_cast<uint8_t*>(&originals[i]) - (code + 13));
        code[0] = 0xF0;  // lock inc dword ptr [rip+to_count]
        code[1] = 0xFF;
        code[2] = 0x05;
        std::memcpy(code + 3, &to_count, 4);
        code[7] = 0xFF;  // jmp qword ptr [rip+to_orig]
        code[8] = 0x25;
        std::memcpy(code + 9, &to_orig, 4);
        found += std::string(found.empty() ? "" : ", ") + kSystemScreens[i].what;
    }
    DWORD old = 0;
    if (found.empty() || !VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) return 0;
    FlushInstructionCache(GetCurrentProcess(), page, 0x1000);
    int hooked = 0;
    for (int i = 0; i < kScreenCount; ++i) {
        if (!slots[i] || !VirtualProtect(slots[i], sizeof(void*), PAGE_READWRITE, &old)) continue;
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slots[i]), page + i * 32);
        VirtualProtect(slots[i], sizeof(void*), old, &old);
        ++hooked;
    }
    g_screen_counts = counts;
    g_start_own = start_own;
    LOG_INFO("FPS Unlock Settings: the System menu's screens watched (slot %d of each): %s%s%s", kScreenSlot,
             found.c_str(), missing.empty() ? "" : "; not found: ", missing.c_str());
    return hooked;
}

// Diagnostics (`screens`): which screens' methods ran since the last report.
void screens_report() {
    std::string line;
    for (int i = 0; i < kScreenCount && g_screen_counts; ++i) {
        const LONG n = g_screen_counts[i];
        if (n != g_screen_report[i]) {
            line += std::string(" ") + kSystemScreens[i].what + " +" + std::to_string(n - g_screen_report[i]);
        }
        g_screen_report[i] = n;
    }
    LOG_INFO("[screens] since last:%s", line.empty() ? " none" : line.c_str());
}

// ---------------------------------------------------------------- the keyboard
int dik_of(int vk) {
    static const uint8_t kLetters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                         0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    if (vk >= 'A' && vk <= 'Z') return kLetters[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 0x02 + (vk - '1');
    if (vk == '0') return 0x0B;
    if (vk >= VK_F1 && vk <= VK_F10) return 0x3B + (vk - VK_F1);
    switch (vk) {
        case VK_F11: return 0x57;
        case VK_F12: return 0x58;
        case VK_ESCAPE: return 0x01;
        case VK_BACK: return 0x0E;
        case VK_RETURN: return 0x1C;
        case VK_UP: return 0xC8;
        case VK_DOWN: return 0xD0;
        case VK_LEFT: return 0xCB;
        case VK_RIGHT: return 0xCD;
        case VK_PRIOR: return 0xC9;
        case VK_NEXT: return 0xD1;
        case VK_SPACE: return 0x39;
        case VK_OEM_MINUS: return 0x0C;
        default: return 0;
    }
}

bool key(int vk) {
    if (vk == VK_SHIFT) return proxy_key(0x2A) || proxy_key(0x36);
    if (vk == VK_CONTROL) return proxy_key(0x1D) || proxy_key(0x9D);
    if (vk == VK_RETURN && proxy_key(0x9C)) return true;  // the keypad's Enter
    return proxy_key(dik_of(vk));
}

bool game_window_focused() {
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

void blank(bool b) {
    InterlockedExchange(&g_blank, b ? 1 : 0);
    proxy_set_blank(b);
}

// ---------------------------------------------------------------- diagnostics: the harness's player and controller
// pos (logged), tp X Y Z [FACING] (the player's body), fps N (the cap), stick LX LY MS (the left stick, -1 .. 1, on pad
// 0), pad BUTTONS MS (A+B, UP, RS ...), mark TEXT (a line in the trace CSV and the log). The player's body: WorldChrMan
// [0x1C77E50] +0x68 the player, +0x68 its ChrCtrl, +0x28 the body (+0x10 position, +0x20 the previous one, +4 facing).
constexpr uintptr_t kHarnessWorldRva = 0x1C77E50;

bool harness_read(uintptr_t at, uintptr_t* out) {
    __try {
        *out = *reinterpret_cast<const uintptr_t*>(at);
        return *out > 0x10000;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}


uintptr_t harness_body() {
    const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    uintptr_t world = 0, chr = 0, ctrl = 0, body = 0;
    if (!harness_read(image + kHarnessWorldRva, &world) || !harness_read(world + 0x68, &chr) ||
        !harness_read(chr + 0x68, &ctrl) || !harness_read(ctrl + 0x28, &body)) {
        return 0;
    }
    return body;
}

bool harness_floats(uintptr_t at, float* out, int n, bool write) {
    __try {
        for (int i = 0; i < n; ++i) {
            if (write) {
                reinterpret_cast<float*>(at)[i] = out[i];
            } else {
                out[i] = reinterpret_cast<const float*>(at)[i];
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void harness_inject(WORD buttons, float lx, float ly, int ms) {
    auto axis = [](float v) {
        v = v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
        return static_cast<uint16_t>(static_cast<int16_t>(v * 32767.0f));
    };
    fake_pad_ready();
    InterlockedExchange(&g_inject_buttons, buttons);
    InterlockedExchange(&g_inject_stick, static_cast<LONG>((static_cast<uint32_t>(axis(ly)) << 16) | axis(lx)));
    InterlockedExchange(&g_inject_right, 0);
    InterlockedExchange(&g_inject_triggers, 0);
    InterlockedExchange64(&g_inject_until, static_cast<LONG64>(GetTickCount64() + (ms > 0 ? ms : 0)));
}

}  // namespace

void settingsmenu_inject(unsigned short buttons, int lx, int ly, int rx, int ry, int lt, int rt, int ms) {
    auto axis = [](int v) { return static_cast<uint16_t>(static_cast<int16_t>(v < -32768 ? -32768 : (v > 32767 ? 32767 : v))); };
    auto trig = [](int v) { return static_cast<uint32_t>(v < 0 ? 0 : (v > 255 ? 255 : v)); };
    fake_pad_ready();
    InterlockedExchange(&g_inject_buttons, buttons);
    InterlockedExchange(&g_inject_stick, static_cast<LONG>((static_cast<uint32_t>(axis(ly)) << 16) | axis(lx)));
    InterlockedExchange(&g_inject_right, static_cast<LONG>((static_cast<uint32_t>(axis(ry)) << 16) | axis(rx)));
    InterlockedExchange(&g_inject_triggers, static_cast<LONG>(trig(lt) | (trig(rt) << 8)));
    InterlockedExchange64(&g_inject_until, static_cast<LONG64>(GetTickCount64() + (ms > 0 ? ms : 0)));
}

unsigned short settingsmenu_buttons(const char* list) {
    static const struct {
        const char* name;
        WORD bit;
    } kButtons[] = {{"UP", 0x0001}, {"DOWN", 0x0002}, {"LEFT", 0x0004}, {"RIGHT", 0x0008}, {"START", 0x0010},
                    {"BACK", 0x0020}, {"LS", 0x0040}, {"RS", 0x0080}, {"LB", 0x0100}, {"RB", 0x0200},
                    {"A", 0x1000}, {"B", 0x2000}, {"X", 0x4000}, {"Y", 0x8000}};
    WORD bits = 0;
    std::string all(list);
    size_t at = 0;
    while (at <= all.size()) {
        size_t end = all.find('+', at);
        if (end == std::string::npos) end = all.size();
        const std::string one = all.substr(at, end - at);
        for (const auto& b : kButtons) {
            if (one == b.name) bits = static_cast<WORD>(bits | b.bit);
        }
        at = end + 1;
    }
    return bits;
}

namespace {

WORD harness_buttons(const char* list) { return settingsmenu_buttons(list); }

// fakefocus 1: the game reads its input only while GetForegroundWindow (and GetActiveWindow) answer its own window;
// its imports of both answer with the game's window, so the harness's input works while another window is in front.
using WindowFn = HWND(WINAPI*)();
WindowFn g_real_foreground = nullptr;
WindowFn g_real_active = nullptr;
volatile LONG g_fake_focus = 0;
HWND g_game_window = nullptr;

BOOL CALLBACK harness_find_window(HWND h, LPARAM) {
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pid == GetCurrentProcessId() && IsWindowVisible(h) && !GetWindow(h, GW_OWNER)) {
        g_game_window = h;
        return FALSE;
    }
    return TRUE;
}

HWND harness_game_window() {
    if (!g_game_window || !IsWindow(g_game_window)) {
        g_game_window = nullptr;
        EnumWindows(&harness_find_window, 0);
    }
    return g_game_window;
}

HWND WINAPI hk_foreground() {
    if (g_fake_focus) {
        if (HWND h = harness_game_window()) return h;
    }
    return g_real_foreground ? g_real_foreground() : nullptr;
}

HWND WINAPI hk_active() {
    if (g_fake_focus) {
        if (HWND h = harness_game_window()) return h;
    }
    return g_real_active ? g_real_active() : nullptr;
}

bool hook_import(const char* dll_prefix, const char* name, WORD ordinal, void* hook, void** original);

std::mutex g_shots_lock;
std::string g_shots_name;
int g_shots_left = 0, g_shots_index = 0, g_shots_ms = 100;
volatile LONG g_open_request = 0;  // `open 1` / `open 0` from the remote control: 2 open, 1 close, for frame()
unsigned g_sfx_group = 0;
ULONGLONG g_shots_next = 0;

// camrec SECONDS NAME: the follow camera after each update to fpsu-camrec-NAME.csv (yaw, recentre, boost ...). Apart
// from harness_command, whose __try allows no objects.
bool camrec_command(const std::string& cmd) {
    if (cmd.rfind("camrec ", 0) != 0) return false;
    double secs = 3.0;
    char nm[64] = "x";
    sscanf_s(cmd.c_str() + 7, "%lf %63s", &secs, nm, static_cast<unsigned>(sizeof(nm)));
    const std::string n(nm);
    camera_record(secs, g_dir + L"fpsu-camrec-" + std::wstring(n.begin(), n.end()) + L".csv");
    LOG_INFO("[cmd] camrec %.1f s %s", secs, nm);
    return true;
}

// shots NAME N MS: N back-buffer shots NAME_00.bmp.. MS ms apart (the first on the next frame). Set here on the remote
// control's thread, taken by frame() on the render thread. Apart from harness_command, whose __try allows no objects.
bool shots_command(const std::string& cmd) {
    char name[64] = {};
    int n = 0, every = 0;
    if (std::sscanf(cmd.c_str(), "shots %63s %d %d", name, &n, &every) != 3) return false;
    std::lock_guard<std::mutex> lock(g_shots_lock);
    g_shots_name = name;
    g_shots_ms = every;
    g_shots_left = n;
    g_shots_index = 0;
    g_shots_next = 0;
    LOG_INFO("[cmd] shots %s %d every %d ms", name, n, every);
    return true;
}

bool harness_command(const std::string& cmd) {
    if (!FPSU_DIAGNOSTICS) return false;
    if (cmd.compare(0, 4, "v100") == 0) return v100::command(cmd.c_str());  // Dark Souls 1.0's state (v100.h)
    if (cmd == "fakefocus 1" || cmd == "fakefocus 0") {
        if (!g_real_foreground) {
            void* fg = nullptr;
            void* act = nullptr;
            const bool a = hook_import("user32", "GetForegroundWindow", 0, reinterpret_cast<void*>(&hk_foreground), &fg);
            const bool b = hook_import("user32", "GetActiveWindow", 0, reinterpret_cast<void*>(&hk_active), &act);
            g_real_foreground = reinterpret_cast<WindowFn>(fg);
            g_real_active = reinterpret_cast<WindowFn>(act);
            LOG_INFO("[cmd] fakefocus: GetForegroundWindow %s, GetActiveWindow %s", a ? "hooked" : "not imported",
                     b ? "hooked" : "not imported");
        }
        InterlockedExchange(&g_fake_focus, cmd.back() == '1' ? 1 : 0);
        LOG_INFO("[cmd] fakefocus %c (game window %p)", cmd.back(), static_cast<void*>(harness_game_window()));
        return true;
    }
    if (camrec_command(cmd)) return true;
    if (padbind_command(cmd)) return true;
    if (ambient_command(cmd)) return true;
    if (cmd == "padquiet 1" || cmd == "padquiet 0") {
        // Pad 0 connected (neutral) without telling the game, as Steam Input's virtual pad appears: the game finds it
        // at its next look, within 5 s. 0: gone again, with the removal told as Windows does.
        const bool on = cmd.back() == '1';
        InterlockedExchange(&g_fake_pad_announced, 1);
        InterlockedExchange64(&g_fake_pad_ready_at, static_cast<LONG64>(GetTickCount64()));
        InterlockedExchange64(&g_inject_until, 0);
        InterlockedExchange(&g_fake_pad_on, on ? 1 : 0);
        HWND window = harness_game_window();
        DWORD_PTR answer = 0;
        if (!on && window) {
            SendMessageTimeoutW(window, WM_DEVICECHANGE, DBT_DEVICEREMOVECOMPLETE,
                                reinterpret_cast<LPARAM>(&g_fake_pad_arrival), SMTO_ABORTIFHUNG, 5000, &answer);
        }
        LOG_INFO("[cmd] padquiet %d: pad 0 %s", on ? 1 : 0, on ? "connected, the game not told" : "gone, the game told");
        return true;
    }
    if (shots_command(cmd)) return true;
    if (patchwatch_command(cmd)) return true;
    if (cmd == "stamtick") {
        LOG_INFO("[cmd] stamtick: %ld sprint stamina ticks carried their leftover", stamina_tick_count());
        return true;
    }
    float v[4] = {};
    int ms = 0;
    char name[64] = {};
    if (cmd == "pos") {
        const uintptr_t body = harness_body();
        float p[3] = {}, prev[3] = {}, head[4] = {}, p110[3] = {};
        if (!body || !harness_floats(body + 0x10, p, 3, false) || !harness_floats(body + 0x20, prev, 3, false) ||
            !harness_floats(body, head, 4, false) || !harness_floats(body + 0x110, p110, 3, false)) {
            LOG_INFO("[cmd] pos: no player");
        } else {
            LOG_INFO("[cmd] pos %.3f %.3f %.3f facing %.4f (body +0..+0xC %.4f %.4f %.4f %.4f; previous %.3f %.3f %.3f; "
                     "+0x110 %.3f %.3f %.3f)",
                     p[0], p[1], p[2], head[1], head[0], head[1], head[2], head[3], prev[0], prev[1], prev[2], p110[0],
                     p110[1], p110[2]);
        }
        return true;
    }
    if (std::sscanf(cmd.c_str(), "tp %f %f %f %f", &v[0], &v[1], &v[2], &v[3]) >= 3) {
        const bool facing = std::sscanf(cmd.c_str(), "tp %*f %*f %*f %f", &v[3]) == 1;
        const uintptr_t body = harness_body();
        const bool ok = body && harness_floats(body + 0x10, v, 3, true) && harness_floats(body + 0x20, v, 3, true) &&
                        harness_floats(body + 0x110, v, 3, true) && (!facing || harness_floats(body + 4, &v[3], 1, true));
        if (ok) {
            harness_teleport(reinterpret_cast<const void*>(body), v, 20);
        }
        LOG_INFO("[cmd] tp %.3f %.3f %.3f%s: %s", v[0], v[1], v[2], facing ? " (facing set)" : "", ok ? "done" : "no player");
        return true;
    }
    if (std::sscanf(cmd.c_str(), "face %f", &v[0]) == 1) {
        const uintptr_t body = harness_body();
        LOG_INFO("[cmd] face %.4f: %s", v[0], body && harness_floats(body + 4, v, 1, true) ? "done" : "no player");
        return true;
    }
    if (std::sscanf(cmd.c_str(), "fasterloads %d", &ms) == 1) {
        g_faster_loads = ms != 0;
        LOG_INFO("[cmd] fasterloads %d", ms != 0 ? 1 : 0);
        return true;
    }
    if (std::sscanf(cmd.c_str(), "vsync %d", &ms) == 1) {  // as if the game's Vertical sync were on
        g_test_vsync = ms != 0;
        LOG_INFO("[cmd] vsync %d", ms != 0 ? 1 : 0);
        return true;
    }
    if (std::sscanf(cmd.c_str(), "fps %d", &ms) == 1) {
        g_target_fps.store(static_cast<uint32_t>(ms < 10 ? 10 : ms), std::memory_order_relaxed);
        LOG_INFO("[cmd] fps %u", g_target_fps.load());
        return true;
    }
    if (std::sscanf(cmd.c_str(), "stick %f %f %d", &v[0], &v[1], &ms) == 3) {
        harness_inject(0, v[0], v[1], ms);
        LOG_INFO("[cmd] stick %.2f %.2f for %d ms", v[0], v[1], ms);
        return true;
    }
    if (std::sscanf(cmd.c_str(), "pad %63s %d", name, &ms) == 2) {
        harness_inject(harness_buttons(name), 0.0f, 0.0f, ms);
        LOG_INFO("[cmd] pad %s for %d ms", name, ms);
        return true;
    }
    if (std::sscanf(cmd.c_str(), "padstick %63s %f %f %d", name, &v[0], &v[1], &ms) == 4) {
        harness_inject(harness_buttons(name), v[0], v[1], ms);
        LOG_INFO("[cmd] padstick %s %.2f %.2f for %d ms", name, v[0], v[1], ms);
        return true;
    }
    if (cmd.rfind("landcarry", 0) == 0) {
        // landcarry [0|1]: the landing carry and its companions off / on (comparisons); alone it reports.
        long counts[4] = {};
        const int on = land_carry(cmd.size() > 10 ? std::atoi(cmd.c_str() + 10) : -1, counts);
        LOG_INFO("[cmd] landcarry %d: %ld landings carried over %ld frames, %ld jumps started a retail frame, %ld "
                 "frames kept out of the air until their retail frame's end",
                 on, counts[0], counts[1], counts[2], counts[3]);
        return true;
    }
    if (cmd.rfind("stepdown", 0) == 0) {
        // stepdown [1|2|3]: FixStepDown's rule (the retail clock / the rule of 1.8.0 to 3.1.0 / the exact window).
        long counts[3] = {0, 0, 0};
        const int mode = step_down_mode(cmd.size() > 9 ? std::atoi(cmd.c_str() + 9) : -1, counts);
        LOG_INFO("[cmd] stepdown mode %d; retail clock: %ld ground tests ahead, %ld without ground, %ld frames held "
                 "level", mode, counts[0], counts[1], counts[2]);
        return true;
    }
    if (cmd.rfind("peek ", 0) == 0) {
        // peek ADDR [N]: N (8) qwords from ADDR (hex; an address below the image's size is taken as an RVA).
        unsigned long long a = 0;
        int n = 8;
        std::sscanf(cmd.c_str(), "peek %llx %d", &a, &n);
        const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        if (a < 0x4000000ULL) a += image;
        for (int i = 0; i < n && i < 64; i += 2) {
            uintptr_t w[2] = {};
            if (!harness_read(static_cast<uintptr_t>(a) + i * 8, &w[0]) ||
                !harness_read(static_cast<uintptr_t>(a) + i * 8 + 8, &w[1])) {
                break;
            }
            LOG_INFO("[cmd]   %llX: %016llX %016llX", a + i * 8ULL, static_cast<unsigned long long>(w[0]),
                     static_cast<unsigned long long>(w[1]));
        }
        return true;
    }
    if (cmd == "sfxgroups") {
        // The loaded maps' effect resources (FrpgSfxMan [0x141C7A058] +0x18 -> +0x20: 0x70-byte entries, group at
        // +0x5C, as 0x1404FB01C reads it).
        const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        uintptr_t man = 0, holder = 0, table = 0;
        if (harness_read(image + 0x1C7A058, &man) && man && harness_read(man + 0x18, &holder) && holder &&
            harness_read(holder + 0x20, &table) && table) {
            for (int k = 0; k < 16; ++k) {
                uintptr_t q[14] = {};
                bool ok = true;
                // Raw reads: an entry holds zeros, which harness_read counts as a failure.
                __try {
                    for (int j = 0; j < 14; ++j) q[j] = *reinterpret_cast<const uintptr_t*>(table + k * 0x70 + j * 8);
                } __except (EXCEPTION_EXECUTE_HANDLER) {
                    ok = false;
                }
                if (!ok) break;
                LOG_INFO("[cmd] sfxgroup %d at %llX: %016llX %016llX %016llX %016llX | +0x58 %016llX", k,
                         static_cast<unsigned long long>(table + k * 0x70), static_cast<unsigned long long>(q[0]),
                         static_cast<unsigned long long>(q[1]), static_cast<unsigned long long>(q[2]),
                         static_cast<unsigned long long>(q[3]), static_cast<unsigned long long>(q[11]));
            }
        } else {
            LOG_INFO("[cmd] sfxgroups: no table");
        }
        return true;
    }
    if (std::sscanf(cmd.c_str(), "sfxat %d %f %f %f %f", &ms, &v[0], &v[1], &v[2], &v[3]) >= 4 ||
        std::sscanf(cmd.c_str(), "sfx %d", &ms) == 1) {
        // sfx ID [AHEAD] [UP] [SIDE] [GROUP]: effect ID once, AHEAD m in front of the player (4), UP m above its feet
        // (1.5), SIDE m to its right (0), turned as the player faces; GROUP the map's effect resources (hex, from
        // sfxgroups; default the last one set). sfxat ID X Y Z [YAW]: at a world position. The game's own one-shot
        // spawn (0x1404FAF90) wants a map object as owner; its inner call is made instead: 0x1404F9DC0(out handle,
        // group, id, matrix, 0), then the handle released (0x140FDC4E0).
        const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        const uintptr_t body = harness_body();
        float p[3] = {}, yaw = 0.0f;
        const bool at = cmd.rfind("sfxat ", 0) == 0;
        if (!body || !harness_floats(body + 0x10, p, 3, false) || !harness_floats(body + 4, &yaw, 1, false)) {
            LOG_INFO("[cmd] sfx: no player");
            return true;
        }
        if (at) {
            p[0] = v[0];
            p[1] = v[1];
            p[2] = v[2];
            if (std::sscanf(cmd.c_str(), "sfxat %*d %*f %*f %*f %f", &v[3]) == 1) yaw = v[3];
        } else {
            float ahead = 4.0f, up = 1.5f, side = 0.0f;
            unsigned group = 0;
            if (std::sscanf(cmd.c_str(), "sfx %*d %f %f %f %x", &ahead, &up, &side, &group) == 4) g_sfx_group = group;
            p[0] += std::sin(yaw) * ahead + std::cos(yaw) * side;
            p[1] += up;
            p[2] += std::cos(yaw) * ahead - std::sin(yaw) * side;
        }
        alignas(16) float m[16] = {std::cos(yaw), 0.0f, -std::sin(yaw), 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                                   std::sin(yaw), 0.0f, std::cos(yaw),  0.0f, p[0], p[1], p[2], 1.0f};
        alignas(16) unsigned char handle[0x80] = {};
        using SpawnFn = void*(__fastcall*)(void* out, unsigned group, int id, const float* matrix, int zero);
        using ReleaseFn = void(__fastcall*)(void* handle);
        bool ok = g_sfx_group != 0;
        if (ok) {
            __try {
                reinterpret_cast<SpawnFn>(image + 0x4F9DC0)(handle, g_sfx_group, ms, m, 0);
                reinterpret_cast<ReleaseFn>(image + 0xFDC4E0)(handle);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                ok = false;
            }
        }
        LOG_INFO("[cmd] sfx %d at %.3f %.3f %.3f yaw %.4f group %08X: %s", ms, p[0], p[1], p[2], yaw, g_sfx_group,
                 ok ? "spawned" : "failed");
        return true;
    }
    int area = 0, block = 0, point = -1;
    if (std::sscanf(cmd.c_str(), "warp %d %d %d", &area, &block, &point) == 3) {
        // warp AREA BLOCK POINT: what the scripts' WarpNextStage does (0x1404AAED0): the map id (mAA_BB_00_00) to
        // GameMan +0x1C (0x1402C8A50), the spawn point's entity to +0x20 (0x1402C8A90), then WarpNextStageKick
        // (0x1404AE9C0). POINT: a player start or bonfire spot of that map (e.g. 1310998, Tomb of the Giants).
        const uintptr_t image = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        int map = (area << 24) | (block << 16);
        using SetMapFn = void(__fastcall*)(const int*);
        using SetPointFn = void(__fastcall*)(int);
        using KickFn = char(__fastcall*)(void*);
        bool ok = true;
        __try {
            reinterpret_cast<SetMapFn>(image + 0x2C8A50)(&map);
            reinterpret_cast<SetPointFn>(image + 0x2C8A90)(point);
            reinterpret_cast<KickFn>(image + 0x4AE9C0)(nullptr);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            ok = false;
        }
        LOG_INFO("[cmd] warp m%02d_%02d point %d: %s", area, block, point, ok ? "kicked" : "exception");
        return true;
    }
    if (cmd.rfind("sfxexp", 0) == 0) {
        // sfxexp: the effect exposure's readings; sfxexp NAME VALUE changes the rule (mode, scale, power, gain,
        // calib, fixed: see src/dsr/sfxexposure.cpp).
        char what[32] = {};
        float value = 0.0f;
        if (std::sscanf(cmd.c_str(), "sfxexp %31s %f", what, &value) == 2) {
            LOG_INFO("[cmd] sfxexp %s %g: %s", what, value, sfx_exposure_set(what, value) ? "set" : "unknown name");
        }
        SfxExposureState st;
        if (!sfx_exposure_state(&st)) {
            LOG_INFO("[cmd] sfxexp: not installed");
            return true;
        }
        LOG_INFO("[cmd] sfxexp mode %d lum %.5f (reads %llu, misses %llu, format %u) key %.3f min %.3f max %.3f gain "
                 "%.3f -> %.3f exposure %.3f (Remastered's world exposure %.3f) banks %d:%d -> %d:%d t %.3f", st.mode, st.lum,
                 st.reads, st.misses, st.format, st.key, st.min_lum, st.max_lum, st.gain_in, st.gain_out, st.exposure,
                 st.lum >= 0.0f ? st.key / (std::fmin(std::fmax(st.lum, st.min_lum), st.max_lum) + 0.0001f) : 0.0f,
                 st.bank_a < 0 ? -1 : (st.bank_a >> 8) & 0x7F, st.bank_a < 0 ? -1 : st.bank_a & 0xFF,
                 st.bank_b < 0 ? -1 : (st.bank_b >> 8) & 0x7F, st.bank_b < 0 ? -1 : st.bank_b & 0xFF, st.bank_t);
        return true;
    }
    if (cmd.rfind("snapcap", 0) == 0) {
        // snapcap [0|1]: FixStepDown's ladder-exit cap only on put-backs (0, the default) or on every flagged
        // unlifted frame as up to 3.2.0 (1, comparisons); alone it reports.
        const int on = snap_cap_found(cmd.size() > 8 ? std::atoi(cmd.c_str() + 8) : -1);
        LOG_INFO("[cmd] snapcap %d (%s)", on, on ? "flagged frames on the ground capped too, as up to 3.2.0"
                                                 : "only put-backs capped");
        return true;
    }
    if (cmd.rfind("mark ", 0) == 0) {
        trace_mark(cmd.c_str() + 5);
        LOG_INFO("[cmd] mark %s", cmd.c_str() + 5);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------- diagnostics: one remote control command
// From the remote control's thread (remote.cpp, which reads fpsu-cmd.txt): this file's commands. shot NAME (NAME.bmp
// in the game folder), open 0|1, rate, the harness's (harness_command) and the probes'.
bool command(const std::string& cmd) {
    if (cmd.rfind("shot ", 0) == 0) {
        const std::string name = cmd.substr(5);
        if (g_dir.empty()) {
            LOG_INFO("[cmd] shot %s: FPS Unlock Settings is off (SettingsMenu = false), so nothing draws pictures",
                     name.c_str());
            return true;
        }
        overlay_request_shot((g_dir + std::wstring(name.begin(), name.end()) + L".bmp").c_str());
        LOG_INFO("[cmd] shot %s", name.c_str());
    } else if (cmd == "open 1" || cmd == "open 0") {
        InterlockedExchange(&g_open_request, cmd == "open 1" ? 2 : 1);
    } else if (cmd == "pcprobe") {
        probe_install();
    } else if (cmd == "pcreport") {
        probe_report();
    } else if (cmd == "screens") {
        screens_report();
    } else if (cmd == "footik npcs 1" || cmd == "footik npcs 0") {
        g_foot_ik_npcs.store(cmd.back() == '1' ? 1 : 0, std::memory_order_relaxed);
        LOG_INFO("[cmd] FootIkNpcs %c", cmd.back());
    } else if (cmd == "footik") {
        LOG_INFO("[cmd] FootIkNpcs %d, FootIkPlayers %d: %lld calls placed an NPC's feet, %lld another player's, "
                 "%lld left to the game (another player's character)", g_foot_ik_npcs.load(),
                 g_foot_ik_players.load(), g_foot_ik_npcs_placed.load(), g_foot_ik_players_placed.load(),
                 g_foot_ik_npcs_players.load());
    } else if (cmd == "netsample" || cmd.rfind("netsample ", 0) == 0) {
        // netsample [RATE]: the player's network sample (netsample.h, D6).
        const std::string arg = cmd.size() > 10 ? cmd.substr(10) : std::string();
        if (!arg.empty()) {
            const int rate = std::atoi(arg.c_str());
            LOG_INFO("[cmd] netsample %d: %s", rate, netsample_set_rate(rate) ? "written" : "failed");
        }
        LOG_INFO("[cmd] netsample: rate %d (%s), floor %d", netsample_rate(),
                 netsample_real_time() ? "real time" : "frames", netsample_floor());
    } else if (cmd == "ghosts") {
        // ghosts: FixGhosts' samples so far (at any frame rate: 3 replay samples a second played per ghost, 3 recorded
        // while the recorder runs, the network rate's samples taken).
        long counts[3] = {};
        const bool on = ghost_sample_counts(counts);
        LOG_INFO("[cmd] ghosts: FixGhosts %s; replay samples played %ld, recorded %ld, network samples %ld",
                 on ? "in" : "not in", counts[0], counts[1], counts[2]);
    } else if (harness_command(cmd)) {
    } else if (cmd == "rate") {
        LOG_INFO("[cmd] rate %.1f presents a second (cap %u)", overlay_present_rate(), g_target_fps.load());
    } else {
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- every frame (the game's render thread)
void frame(int width, int height) {
    sfx_exposure_present();
    remote_present_frame();
    follow_xinput_thunk();
    if (FPSU_DIAGNOSTICS) {
        if (const LONG open = InterlockedExchange(&g_open_request, 0)) settingspage_set_open(open == 2);
        std::lock_guard<std::mutex> lock(g_shots_lock);
        if (g_shots_left > 0 && GetTickCount64() >= g_shots_next) {
            char n[16];
            std::snprintf(n, sizeof(n), "_%02d", g_shots_index++);
            const std::string name = g_shots_name + n;
            overlay_request_shot((g_dir + std::wstring(name.begin(), name.end()) + L".bmp").c_str());
            --g_shots_left;
            g_shots_next = GetTickCount64() + static_cast<ULONGLONG>(g_shots_ms);
        }
    }
    const ULONGLONG now = GetTickCount64();
    for (int i = 0; i < kScreenCount && g_screen_counts; ++i) {
        const LONG calls = g_screen_counts[i];
        if (calls != g_screen_seen_calls[i]) {
            g_screen_seen_calls[i] = calls;
            g_kind_seen[kSystemScreens[i].kind] = now;
            if (kSystemScreens[i].kind == 3) g_start_ran = now;
        }
    }
    // The hint shows and Y opens the page: in the System menu, on the title menu while the saved characters' list is
    // not up over it, and on the start menu while none of its screens is open.
    const auto up = [now](int kind) { return g_kind_seen[kind] && now - g_kind_seen[kind] < 300; };
    // The start menu at once, by its row's own word: there while the row has the controls (so not under Inventory,
    // Equipment or Status), and gone with the press that closes the menu. The row stops running with that press: 80
    // ms without it is "closed" (five frames at 60 FPS), where the other screens keep their 300.
    const bool start_menu = g_start_ran && now - g_start_ran < 80 && g_start_own && (*g_start_own & 0xFF) == 1;  // one byte: the rest is not the game's
    // A System screen opened from the start menu goes with it: the row runs under such a screen, so once the row
    // has stopped (80 ms) the screen's 300 ms count for nothing (review of 2026-12-10: Y opened the page for 0.3 s
    // after the menu was closed from a System screen). On the title screen the row never runs: there the System
    // screens' own calls are the newer ones, by far.
    const bool row_runs = g_start_ran && now - g_start_ran < 80;
    const bool system_menu = up(0) && (row_runs || g_kind_seen[0] > g_start_ran + 1000);
    const bool system_screen = system_menu || (up(1) && !up(2)) || start_menu;
    SettingsPageInput in;
    for (int i = 0; i < 4; ++i) {
        in.pad = static_cast<uint16_t>(in.pad | static_cast<uint16_t>(g_pad_buttons[i]));
        const LONG st = g_pad_stick[i];
        const int x = static_cast<int16_t>(st & 0xFFFF), y = static_cast<int16_t>((st >> 16) & 0xFFFF);
        if (std::abs(x) > std::abs(in.lx)) in.lx = x;
        if (std::abs(y) > std::abs(in.ly)) in.ly = y;
    }
    in.keyboard = game_window_focused();
    in.key = key;
    in.pad_opens = system_screen;
    settingspage_frame(in);
    if (settingspage_is_open()) {
        const SettingsPageImage* img = settingspage_panel(width, height);
        if (img) overlay_draw(0, img, (width - img->w) / 2, (height - img->h) / 2);
    } else if (system_screen) {
        const SettingsPageImage* img = settingspage_hint(width, height, settingspage_hint_line());
        if (img) overlay_draw(1, img, (width - img->w) / 2, height - img->h - height / 54);
    }
}

}  // namespace

// SettingsMenu = false: Present only for SfxExposurePtde's luminance readback.
static void exposure_frame(int, int) { sfx_exposure_present(); }

void settingsmenu_install(const wchar_t* dll_path, const Settings& settings) {
    const DsrExtension* ext = dsr_extension();
    if (!settings.settings_menu && ext && ext->input_mask) {
        // The bundled mod hides some input while its own view is open (extension.h, D33): the controller and keyboard
        // imports are hooked for that alone; with no mask they pass everything through.
        hook_xinput();
        hook_user32_keys();
    }
    if (!settings.settings_menu) {
        if (g_sfx_exposure_ptde.load(std::memory_order_relaxed) != 0 && overlay_install(exposure_frame)) {
            LOG_INFO("FPS Unlock Settings: off (SettingsMenu = false); the swap chain's Present is hooked only for "
                     "SfxExposurePtde");
        } else {
            LOG_INFO("FPS Unlock Settings: off (SettingsMenu = false); the game's swap chain is left alone");
        }
        return;
    }
    wchar_t dir[MAX_PATH];
    lstrcpynW(dir, dll_path, MAX_PATH);
    wchar_t* slash = wcsrchr(dir, L'\\');
    if (slash) slash[1] = 0;
    g_dir = dir;
    g_effects_mod = settings_effects_mod_installed(dir);
    wchar_t ini[MAX_PATH];
    settings_ini_path(dll_path, ini, MAX_PATH);
    settingspage_init(ini, settings.settings_menu_key, blank);
    settingspage_add_page(L"Frame rate", kFrame, _countof(kFrame));
    settingspage_add_page(L"Movement", kMovement, _countof(kMovement));
    settingspage_add_page(L"Timing", kTiming, _countof(kTiming));
    if (!ext || ext->stands_aside) settingspage_add_page(L"Game rules", kRules, _countof(kRules));
    const bool pad = hook_xinput();
    hook_user32_keys();
    const bool pc = hook_system_screens() > 0;
    if (!overlay_install(frame)) return;
    char k[16] = "none";
    const int key_vk = settings.settings_menu_key;
    if (key_vk >= VK_F1 && key_vk <= VK_F24) std::snprintf(k, sizeof(k), "F%d", key_vk - VK_F1 + 1);
    LOG_INFO("FPS Unlock Settings: open with %s%s%s", k,
             pad && pc ? ", or Y on a controller on the start menu, in the System menu and on the title menu" : "",
             !pad ? " (the controller's import was not found: keyboard only)"
             : !pc ? " (the System menu's screens were not found: the key only)"
                   : "");
}

void settingsmenu_add_page(const wchar_t* title, const SettingsMenuRow* rows, int count) {
    settingspage_add_page(title, rows, count);
}

bool settingsmenu_command(const std::string& line) { return FPSU_DIAGNOSTICS && command(line); }
