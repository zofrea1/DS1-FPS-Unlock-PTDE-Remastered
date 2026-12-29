#include "bonfire.h"
#include "fpsu_buildcfg.h"
#include "diag.h"
#include "extension.h"
#include "gamelang.h"
#include "loadwatch.h"
#include "log.h"
#include "proxy.h"
#include "patches.h"
#include "settings.h"
#include "remote.h"
#include "settingsmenu.h"
#include "overlay.h"
#include "state.h"
#include "trace.h"
#include "fpsu_version.h"
#include "inputdump.h"
#include "ladder.h"
#include "watch.h"
#include "patchwatch.h"
#include "audiodevice.h"
#include "onlineguard.h"
#include "v100game.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cwchar>

namespace {

HMODULE g_self = nullptr;

// PvP Overhaul (metal-crow's Dark Souls Overhaul): a d3d11.dll in the game folder with its settings file d3d11_mod.ini
// beside it. It is played online, so StartOffline is not applied: the game's own launch setting decides, which may be
// Start Offline (saved while StartOffline was on; Overhaul plays from a copy of the save). It binds F1 to F11.
bool overhaul_installed(const wchar_t* game_dir) {
    wchar_t dll[MAX_PATH], ini[MAX_PATH];
    if (swprintf_s(dll, L"%sd3d11.dll", game_dir) < 0 || swprintf_s(ini, L"%sd3d11_mod.ini", game_dir) < 0) {
        return false;
    }
    return GetFileAttributesW(dll) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(ini) != INVALID_FILE_ATTRIBUTES;
}

bool filename_is_game(const wchar_t* path) {
    const wchar_t* slash = wcsrchr(path, L'\\');
    const wchar_t* name = slash ? slash + 1 : path;
    return _wcsicmp(name, L"DarkSoulsRemastered.exe") == 0;
}

// A bundled mod that was to run the online play and could not (extension.h): it may know only once its `start` has run.
void keep_offline_for_extension(Settings* settings) {
    const char* why = dsr_must_stay_offline();
    if (!why) return;
    settings->start_offline = true;
    g_start_offline.store(1, std::memory_order_relaxed);
    LOG_INFO("StartOffline: on for this run, whatever the INI says: %s", why);
}

DWORD WINAPI worker(void*) {
    wchar_t dll_path[MAX_PATH];
    GetModuleFileNameW(g_self, dll_path, MAX_PATH);
    log_init(dll_path, L"DSR-FPS-Unlock.log");
    diag_install(dll_path, L"DSR-FPS-Unlock-crash.dmp");
    LOG_INFO("DS1 Remastered FPS Unlock v" FPSU_DSR_VERSION_STR "%s", FPSU_DIAGNOSTICS ? " (diagnostics build)" : "");
    const DsrExtension* ext = dsr_extension();
    if (ext) LOG_INFO("Built together with %s", ext->name);

    wchar_t exe_path[MAX_PATH];
    GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    char exe_narrow[MAX_PATH];
    WideCharToMultiByte(CP_UTF8, 0, exe_path, -1, exe_narrow, MAX_PATH, nullptr, nullptr);
    LOG_INFO("EXE: %s", exe_narrow);
    // ChainDll's mod, early (the online guard stands aside for it: onlineguard.h). The game's first
    // DirectInput8Create loads it at the latest (proxy.cpp).
    proxy_chain_load();

    Settings settings = settings_load(dll_path);
    {
        // The mod's own text follows the game's language (gamelang.cpp), or the INI's Language key.
        wchar_t game_dir[MAX_PATH];
        lstrcpynW(game_dir, exe_path, MAX_PATH);
        if (wchar_t* slash = wcsrchr(game_dir, L'\\')) slash[1] = 0;
        gamelang_init(settings.language, game_dir);
        if (overhaul_installed(game_dir)) {
            LOG_INFO("PvP Overhaul is installed (d3d11.dll and d3d11_mod.ini in the game folder)");
            if (settings.start_offline) {
                settings.start_offline = false;
                LOG_INFO("StartOffline: not applied beside PvP Overhaul; the game's own launch setting decides (Network "
                         "settings: it may have saved Start Offline)");
            }
            if (settings.settings_menu_key >= VK_F1 && settings.settings_menu_key <= VK_F11) {
                LOG_INFO("SettingsMenuKey: F%d is one of PvP Overhaul's keys (F1 to F11); the settings page opens with "
                         "F12 instead",
                         settings.settings_menu_key - VK_F1 + 1);
                settings.settings_menu_key = VK_F12;
            }
        }
    }
#if !FPSU_DIAGNOSTICS
    if (settings.trace || settings.watch || settings.input_log || settings.patch_watch) {
        LOG_INFO("Trace, Watch, InputLog and PatchWatch are diagnostics, which this release build does not include. "
                 "Ignored.");
        settings.trace = settings.watch = settings.input_log = settings.patch_watch = false;
    }
#endif
    // The run took the game's protection over at DllMain (onlineguard.h). When that failed, the FPS Unlock's changes
    // would be reported online as tampering, so this run stays offline (the title menu's Log In included).
    const onlineguard::Outcome guard = onlineguard::wait();
    g_protection_off.store(guard == onlineguard::Outcome::On ? 1 : 0, std::memory_order_relaxed);
    if (guard == onlineguard::Outcome::Failed && !settings.start_offline) {
        settings.start_offline = true;
        LOG_INFO("StartOffline: on for this run: the game's protection could not be switched off (see the line above), "
                 "and online it would report the FPS Unlock's changes as tampering");
    }
    // Dark Souls 1.0 on: its rules stay out of the final game's online play, so the run starts offline and its login
    // step keeps it there (patches.cpp hook_login_step). A bundled mod that runs the online play itself (Prepare to
    // Co-op on) decides the rules instead, and StartOffline then leaves the launch setting to it.
    if (settings.dark_souls_10 && !settings.start_offline) {
        wchar_t dir[MAX_PATH];
        lstrcpynW(dir, exe_path, MAX_PATH);
        if (wchar_t* slash = wcsrchr(dir, L'\\')) slash[1] = 0;
        if (overhaul_installed(dir)) {
            LOG_INFO("DarkSouls10: beside PvP Overhaul the game's own launch setting decides; the 1.0 rules wait for a "
                     "run that starts offline");
        } else {
            settings.start_offline = true;
            LOG_INFO("StartOffline: on for this run: Dark Souls 1.0 (DarkSouls10) is on, and its rules are kept out of "
                     "the final game's online play");
        }
    }
    LOG_INFO("FPSUnlock: %s", settings.fps_unlock ? "true" : "false");
    LOG_INFO("MaxFPS: %d", settings.target_fps);
    LOG_INFO("BonfireFix: %s", settings.bonfire_unstick ? "true" : "false");
    g_start_offline.store(settings.start_offline ? 1 : 0, std::memory_order_relaxed);
    g_skip_intro.store(settings.skip_intro ? 1 : 0, std::memory_order_relaxed);
    g_fix_framerate_kick.store(settings.fix_framerate_kick ? 1 : 0, std::memory_order_relaxed);
    g_fix_controller.store(settings.fix_controller ? 1 : 0, std::memory_order_relaxed);
    g_fix_ambient_sound.store(settings.fix_ambient_sound ? 1 : 0, std::memory_order_relaxed);
    g_fix_exit_crash.store(settings.fix_exit_crash ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("StartOffline: %s, SkipIntro: %s", settings.start_offline ? "true" : "false",
             settings.skip_intro ? "true" : "false");
    // A mod built into this DLL (extension.h) may hold this mod's changes to the game until it allows them (Prepare
    // to Co-op neuters Arxan first).
    if (ext && ext->wait_patching) {
        const bool neutered = ext->wait_patching();
        LOG_INFO("Arxan: %s", neutered                         ? "neutered (the patches below stay in)"
                              : guard == onlineguard::Outcome::On ? "switched off by the FPS Unlock's online guard (above)"
                                                                  : "as the game has it");
    }
    // The sound device: its own switch, whatever FPSUnlock (fmod_event64.dll's import table, not the game's code).
    audiodevice_install(settings.follow_default_audio_device);
    // Dark Souls 1.0 (v100.h): its own switch, whatever FPSUnlock, after a bundled mod's hold on patching.
    v100game_install(settings.dark_souls_10);
    // FPSUnlock is the master switch: nothing below, diagnostics included, runs without it. StartOffline, SkipIntro,
    // FixFramerateKick, FixController, FixAmbientSound, FixExitCrash and FollowDefaultAudioDevice have their own
    // switches. A bundled mod does not depend on it.
    if (!settings.fps_unlock) {
        if (FPSU_DIAGNOSTICS && settings.remote_control) {
            // The anti-cheat baseline (acprobe.h): the harness with none of the fixes. The page hooks the game's
            // controller and keyboard imports and the swap chain; game commands run from the swap chain's Present.
            if (settings.patch_watch) {
                std::wstring dir(dll_path);
                dir.resize(dir.find_last_of(L'\\') + 1);
                patchwatch_start(dir);
            }
            settingsmenu_install(dll_path, settings);
            remote_frames_from_present();
            remote_start(dll_path);
            LOG_INFO("FPSUnlock is false: the remote control runs anyway (diagnostics build, RemoteControl = true)");
        }
        if (ext && ext->start) ext->start(g_self);
        keep_offline_for_extension(&settings);
        if (settings.start_offline || settings.skip_intro || settings.fix_framerate_kick || settings.fix_controller ||
            settings.fix_ambient_sound || settings.fix_exit_crash) {
            LOG_INFO("FPSUnlock is false. Only StartOffline, SkipIntro, FixFramerateKick, FixController, "
                     "FixAmbientSound%s apply.",
                     settings.follow_default_audio_device ? ", FixExitCrash and FollowDefaultAudioDevice"
                                                          : " and FixExitCrash");
            boot_flow_apply();
        } else {
            LOG_INFO(settings.follow_default_audio_device
                         ? "FPSUnlock is false. The game is unchanged, except the sound device (FollowDefaultAudioDevice)."
                         : "FPSUnlock is false. The game is unchanged.");
        }
        return 0;
    }
    if ((settings.trace || settings.watch) && !trace_start(dll_path)) {
        LOG_ERROR("Trace was requested but the CSV could not be opened");
    }
    if (settings.input_log) {
        inputdump_start(dll_path);
    }
    if (settings.patch_watch) {
        std::wstring dir(dll_path);
        dir.resize(dir.find_last_of(L'\\') + 1);
        patchwatch_start(dir);
    }
    if (settings.watch && !watch_start(dll_path)) {
        LOG_ERROR("Watch was requested but could not start");
    }
    g_target_fps.store(static_cast<uint32_t>(settings.target_fps), std::memory_order_relaxed);
    g_variable_dt.store(settings.variable_frame_time ? 1 : 0, std::memory_order_relaxed);
    g_frame_dt.store(1.0f / static_cast<float>(settings.target_fps), std::memory_order_relaxed);
    LOG_INFO("VariableFrameTime: %s", settings.variable_frame_time ? "true" : "false");
    g_faster_loads = settings.faster_loads;
    LOG_INFO("FasterLoads: %s", settings.faster_loads ? "true" : "false");
    g_menu_filter.store(settings.menu_input_filter ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("MenuInputFilter: %s", settings.menu_input_filter ? "true" : "false");
    g_fix_camera.store(settings.fix_camera ? 1 : 0, std::memory_order_relaxed);
    g_camera_ptde_speed.store(settings.camera_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    g_fix_lock_on_turn.store(settings.fix_lock_on_turn ? 1 : 0, std::memory_order_relaxed);
    g_fix_ghosts.store(settings.fix_ghosts ? 1 : 0, std::memory_order_relaxed);
    g_fix_foot_ik.store(settings.fix_foot_ik ? 1 : 0, std::memory_order_relaxed);
    g_foot_ik_ptde_speed.store(settings.foot_ik_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    g_foot_ik_npcs.store(settings.foot_ik_npcs ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixFootIk: %s, FootIkPtdeSpeed: %s, FootIkNpcs: %s", settings.fix_foot_ik ? "true" : "false",
             settings.foot_ik_ptde_speed ? "true" : "false", settings.foot_ik_npcs ? "true" : "false");
    LOG_INFO("FixCamera: %s, FixLockOnTurn: %s, LockOnPtdeSpeed: %s, FixGhosts: %s", settings.fix_camera ? "true" : "false",
             settings.fix_lock_on_turn ? "true" : "false", settings.camera_ptde_speed ? "true" : "false",
             settings.fix_ghosts ? "true" : "false");
    g_input_log.store(settings.input_log ? 1 : 0, std::memory_order_relaxed);
    g_fix_hold.store(settings.fix_dpad_hold ? 1 : 0, std::memory_order_relaxed);
    g_fix_stamina_tick.store(settings.fix_stamina_tick ? 1 : 0, std::memory_order_relaxed);
    g_fix_ui.store(settings.fix_ui ? 1 : 0, std::memory_order_relaxed);
    g_hud_ptde_speed.store(settings.hud_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixUI: %s, HudPtdeSpeed: %s", settings.fix_ui ? "true" : "false", settings.hud_ptde_speed ? "true" : "false");
    g_fix_graze.store(settings.fix_graze ? 1 : 0, std::memory_order_relaxed);
    g_fix_damping.store(settings.fix_damping ? 1 : 0, std::memory_order_relaxed);
    g_fix_slide.store(settings.fix_slide ? 1 : 0, std::memory_order_relaxed);
    g_fix_jump.store(settings.fix_jump ? 1 : 0, std::memory_order_relaxed);
    g_fix_slide_contact.store(settings.fix_slide_contact ? 1 : 0, std::memory_order_relaxed);
    g_fix_slide_steer.store(settings.fix_slide_steer ? 1 : 0, std::memory_order_relaxed);
    g_fix_soul_counter.store(settings.fix_soul_counter ? 1 : 0, std::memory_order_relaxed);
    g_slide_ptde_speed.store(settings.slide_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixSlideContact: %s, FixSlideSteer: %s, SlidePtdeSpeed: %s, FixSoulCounter: %s",
             settings.fix_slide_contact ? "true" : "false", settings.fix_slide_steer ? "true" : "false",
             settings.slide_ptde_speed ? "true" : "false", settings.fix_soul_counter ? "true" : "false");
    g_fix_stick_flick.store(settings.fix_stick_flick ? 1 : 0, std::memory_order_relaxed);
    g_fix_roll_direction.store(settings.fix_roll_direction ? 1 : 0, std::memory_order_relaxed);
    g_fix_switchback.store(settings.fix_switchback ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixSwitchback: %s", settings.fix_switchback ? "true" : "false");
    g_stick_input_ptde_speed.store(settings.stick_input_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixStickFlick: %s, FixRollDirection: %s, StickInputPtdeSpeed: %s", settings.fix_stick_flick ? "true" : "false",
             settings.fix_roll_direction ? "true" : "false", settings.stick_input_ptde_speed ? "true" : "false");
    g_fix_speffect_timing.store(settings.fix_speffect_timing ? 1 : 0, std::memory_order_relaxed);
    g_speffect_ptde_speed.store(settings.speffect_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixSpEffectTiming: %s, SpEffectPtdeSpeed: %s", settings.fix_speffect_timing ? "true" : "false",
             settings.speffect_ptde_speed ? "true" : "false");
    g_fix_bullet_hit_timing.store(settings.fix_bullet_hit_timing ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixBulletHitTiming: %s", settings.fix_bullet_hit_timing ? "true" : "false");
    g_fix_event_waits.store(settings.fix_event_waits ? 1 : 0, std::memory_order_relaxed);
    g_event_wait_ptde_speed.store(settings.event_wait_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixEventWaits: %s, EventWaitPtdeSpeed: %s", settings.fix_event_waits ? "true" : "false",
             settings.event_wait_ptde_speed ? "true" : "false");
    g_fix_sfx_distortion.store(settings.fix_sfx_distortion ? 1 : 0, std::memory_order_relaxed);
    g_sfx_distortion_ptde_speed.store(settings.sfx_distortion_ptde_speed == 0 ? 0 : 1, std::memory_order_relaxed);
    g_fix_sfx_sway.store(settings.fix_sfx_sway ? 1 : 0, std::memory_order_relaxed);
    g_sfx_sway_ptde_speed.store(settings.sfx_sway_ptde_speed == 0 ? 0 : 1, std::memory_order_relaxed);
    g_fix_sfx_trails.store(settings.fix_sfx_trails ? 1 : 0, std::memory_order_relaxed);
    g_sfx_trails_ptde_speed.store(settings.sfx_trails_ptde_speed == 0 ? 0 : 1, std::memory_order_relaxed);
    g_sfx_exposure_ptde.store(settings.sfx_exposure_ptde == 0 ? 0 : 1, std::memory_order_relaxed);
    g_settings_menu_on.store(settings.settings_menu ? 1 : 0, std::memory_order_relaxed);
    g_fix_sfx_spawn_rate.store(settings.fix_sfx_spawn_rate ? 1 : 0, std::memory_order_relaxed);
    g_fix_move_dt.store(settings.fix_move_dt ? 1 : 0, std::memory_order_relaxed);
    g_fix_step_down.store(settings.fix_step_down ? 1 : 0, std::memory_order_relaxed);
    g_fix_step_up.store(settings.fix_step_up ? 1 : 0, std::memory_order_relaxed);
    ladder_configure(settings.fix_ladder_slide);
    g_slide_ptde.store(settings.slide_ptde ? 1 : 0, std::memory_order_relaxed);
    g_graze_ptde.store(settings.graze_ptde ? 1 : 0, std::memory_order_relaxed);
    g_step_down_ptde.store(settings.step_down_ptde ? 1 : 0, std::memory_order_relaxed);
    g_step_height_ptde.store(settings.step_height_ptde ? 1 : 0, std::memory_order_relaxed);
    g_air_damping_ptde.store(settings.air_damping_ptde ? 1 : 0, std::memory_order_relaxed);
    g_bullet_ptde_speed.store(settings.bullet_ptde_speed ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("SlideFrictionPtde: %s, GrazePtde: %s, StepDownPtde: %s, StepHeightPtde: %s, AirDampingPtde: %s, "
             "BulletPtdeSpeed: %s",
             settings.slide_ptde ? "true" : "false", settings.graze_ptde ? "true" : "false",
             settings.step_down_ptde ? "true" : "false", settings.step_height_ptde ? "true" : "false",
             settings.air_damping_ptde ? "true" : "false", settings.bullet_ptde_speed ? "true" : "false");
    g_fix_timers.store(settings.fix_timers ? 1 : 0, std::memory_order_relaxed);
    g_fix_smoothing.store(settings.fix_smoothing ? 1 : 0, std::memory_order_relaxed);
    g_fix_velocity.store(settings.fix_velocity ? 1 : 0, std::memory_order_relaxed);
    g_fix_script_memory.store(settings.fix_script_memory ? 1 : 0, std::memory_order_relaxed);
    g_fix_network_timers.store(settings.fix_network_timers ? 1 : 0, std::memory_order_relaxed);
    LOG_INFO("FixTimers: %s, FixSmoothing: %s, FixVelocity: %s, FixScriptMemory: %s, FixNetworkTimers: %s",
             settings.fix_timers ? "true" : "false", settings.fix_smoothing ? "true" : "false",
             settings.fix_velocity ? "true" : "false", settings.fix_script_memory ? "true" : "false",
             settings.fix_network_timers ? "true" : "false");
    settingsmenu_install(dll_path, settings);
    if (settings.remote_control) {
        remote_start(dll_path);
    } else if (FPSU_DIAGNOSTICS) {
        LOG_INFO("Remote control: off (RemoteControl = false); fpsu-cmd.txt is not read");
    }
    // A bundled mod, after FPS Unlock Settings so that it can add its page.
    if (ext && ext->start) ext->start(g_self);
    keep_offline_for_extension(&settings);
    if (!patches_apply()) {
        LOG_ERROR("FPS unlock was not installed.");
    } else if (settings.bonfire_unstick) {
        bonfire_start();
    }
    return 0;
}

// This mod's DllMain changes to the game: FPS Unlock Settings draws in the game's swap chain, so its DXGI factory is
// watched from the start (the game makes it early; only that import is changed here, and what it leads to passes
// straight on unless the page is on). With SettingsMenu or FPSUnlock off nothing of it goes in, so a player whose
// overlay does not get on with it has a way out. A bundled mod that draws in the frame asks for it too.
void early() {
    wchar_t dll_path[MAX_PATH];
    GetModuleFileNameW(g_self, dll_path, MAX_PATH);
    const DsrExtension* ext = dsr_extension();
    if (settings_overlay_wanted(dll_path) || (ext && ext->wants_present && ext->wants_present())) overlay_early();
}

}  // namespace

const char* dsr_fps_unlock_version() { return FPSU_DSR_VERSION_STR; }

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = instance;
        DisableThreadLibraryCalls(instance);
        wchar_t exe_path[MAX_PATH];
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        if (!filename_is_game(exe_path)) {
            return TRUE;
        }
        g_is_game.store(1, std::memory_order_release);
#if FPSU_DIAGNOSTICS
        // PatchWatch: this DLL's writes into the game's image are recorded from here on, a bundled mod's included.
        // Only with PatchWatch on: a bundling build ships as a diagnostics build, and its players' VirtualProtect
        // calls stay the system's own.
        {
            wchar_t dll_path[MAX_PATH];
            GetModuleFileNameW(instance, dll_path, MAX_PATH);
            if (settings_patch_watch_wanted(dll_path)) patchwatch_record_start(instance);
        }
#endif
        // A bundled mod (extension.h) first: it may run `early` itself, once the game may be changed. Without one taking
        // the game's protection over, the online guard takes it over here (onlineguard.h), and `early` runs from
        // dearxan's callback at the game's entry point.
        const DsrExtension* ext = dsr_extension();
        if (!(ext && ext->attach && ext->attach(instance, &early))) {
            wchar_t dll_path[MAX_PATH];
            GetModuleFileNameW(instance, dll_path, MAX_PATH);
            if (!onlineguard::attach(instance, dll_path, &early)) early();
        }
        HANDLE thread = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (thread) {
            CloseHandle(thread);
        }
    } else if (reason == DLL_PROCESS_DETACH) {
        watch_stop();
        trace_stop();
    }
    return TRUE;
}
