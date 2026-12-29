#pragma once

#include <cstddef>
#include <functional>
#include <string>

// MaxFPS range. A value outside it is clamped to the nearest end.
constexpr int kMinMaxFps = 10;
constexpr int kMaxMaxFps = 1000;

// A switch set to auto (SfxDistortionPtdeSpeed, SfxSwayPtdeSpeed, SfxTrailsPtdeSpeed, SfxExposurePtde): settings_load
// resolves it to
// 1 or 0 (see settings_resolve_effect_looks), so nothing after it sees this value.
constexpr int kAuto = -1;

struct Settings {
    // Master switch: false leaves the game completely unchanged (every fix and diagnostic off).
    bool fps_unlock = true;
    // Frame rate cap (INI MaxFPS, old name TargetFPS), kMinMaxFps..kMaxMaxFps.
    int target_fps = 120;
    // Hand the game the measured frame time instead of a fixed 1/TargetFPS. TargetFPS then
    // only caps the frame rate, and the game keeps real-time speed when the rate dips.
    bool variable_frame_time = true;
    bool faster_loads = true;  // no frame waits behind a loading screen (loadwatch.h)
    // De-duplicates menu button presses so one press is not seen several times per frame at
    // high frame rates. Turn off if menus ever stop responding.
    bool menu_input_filter = true;
    // Stand the character up if it stays seated at a bonfire with no menu open.
    // INI key BonfireFix (BonfireUnstick is accepted). Default on when the key is absent.
    bool bonfire_unstick = true;
    // Start the game offline (INI StartOffline, DisableOnlineMode accepted): when the boot flow reads the launch
    // setting (Network settings > Launch setting), it is set to Start Offline first, so the game takes its own
    // offline path. Left alone when Seamless Co-op (ds1sc.dll) is loaded. Applies whether or not FPSUnlock is on.
    // (Off since 3.9.0: the online guard, onlineguard.h, is there for playing online.)
    bool start_offline = false;
    // Skip the start-up logos (INI SkipIntro, IntroSkip accepted): the logo dialog is never opened and the game
    // goes straight on to the title screen. Applies whether or not FPSUnlock is on.
    bool skip_intro = true;
    // Dark Souls 1.0 (src/common/v100.h): the game's rules as they were on the 1.00 disc. Off by default. Independent
    // of FPSUnlock. The FPS Unlock alone keeps them out of the final game's online play: with it on the game starts
    // offline and stays so. In Prepare to Co-op's build the host of a session decides it for everyone in the session.
    bool dark_souls_10 = false;
    // The game's own frame rate check ends online play after 30 seconds that averaged 15 FPS or less, which one
    // long pause is enough for (see framekick.h). true leaves the check out. Independent of FPSUnlock.
    bool fix_framerate_kick = true;
    // A controller the game first sees while it runs is read but has no button bindings, so it does nothing in the
    // game (see padbind.h). true has the game make them. Independent of FPSUnlock.
    bool fix_controller = true;
    // An area's ambient sound that has stopped (a death, a warp, a summon) or could not start stays silent until
    // another area or a load from the title menu (see ambient.h). true has the game start it again. Independent of
    // FPSUnlock.
    bool fix_ambient_sound = true;
    // The game frees the physics world's constraint collision filter before the world when it closes, and the world
    // then calls the freed filter, which now and then crashes the game on its way out (see exitcrash.h). true takes
    // the filter out of the world's listeners first. Independent of FPSUnlock.
    bool fix_exit_crash = true;
    // The game's sound follows the Windows default playback device when it changes while the game runs
    // (audiodevice.h). Independent of FPSUnlock.
    bool follow_default_audio_device = true;
    // Writes DSR-FPS-Unlock-trace.csv with per-character update samples. Off by
    // default: the file is large and the hook costs a little per update.
    bool trace = false;
    // Sprint slowdown near geometry, airborne momentum and slope slide scaled to the frame time.
    // HUD gauge fill speed (Estus, stamina and boss bars).
    bool fix_ui = true;
    // HUD bars move at the original game's speed (INI HudPtdeSpeed). Remastered kept the original game's
    // per-frame steps for its bars but runs them 60 times a second, so they fill and drain twice as fast as
    // in Prepare to Die Edition. Needs FixUI.
    bool hud_ptde_speed = true;
    // Sprint stamina drain ticks every 0.1 s on average at any frame rate (it rounded up to a whole frame).
    bool fix_stamina_tick = true;
    // D-pad hold (down: back to the first quick item) needs a quarter second at any frame rate.
    bool fix_dpad_hold = true;
    // Diagnostic: log the HUD shortcut (D-pad) actions with timestamps.
    bool input_log = false;
    // Diagnostics builds: the remote control (commands in fpsu-cmd.txt, answers in fpsu-remote.txt) runs only with
    // RemoteControl = true, as in the PTDE build, so a diagnostics build in a player's hands has none.
    bool remote_control = false;
    bool fix_graze = true;
    bool fix_damping = true;
    bool fix_slide = true;
    // Jump take-off: keeps a running jump at full distance when the take-off loses one frame of root motion
    // (half-length jumps at 30 FPS). Set false to A/B test.
    bool fix_jump = true;
    // Steep slides: the script's ground contact bit is kept while a miss is shorter than 0.95 of a native frame
    // (0.95 / 30 s with SlidePtdeSpeed, 0.95 / 60 s without), so one short missed frame at the lip does not cancel
    // the slide animation. A frame of the selected rate or longer is not held.
    bool fix_slide_contact = true;
    // Slide steering: Havok's root-motion weight threshold follows the frame time, so the body moves with
    // the turn animation instead of the legs only.
    bool fix_slide_steer = true;
    // The HUD soul counter steps with the frame time (at the original game's speed with HudPtdeSpeed).
    bool fix_soul_counter = true;
    // FixSlideContact and FixSlideSteer reproduce the original game's 30 FPS slide at any frame rate (INI
    // SlidePtdeSpeed); false reproduces Remastered's own 60 FPS slide. Remastered kept the original game's
    // animation blend times, so a restarted slide turn carries a quarter of the weight at 60 FPS.
    bool slide_ptde_speed = true;
    // Kick (forward + R1) and jumping attack (forward + R2): the stick flick (a push from neutral past 0.3
    // between two frames) and the press that has to come with it follow native frames in real time
    // (src/common/stickflick.h). The roll direction's memory of the stick (5 entries) covers native frames
    // (src/common/rollhistory.h). stick_input_ptde_speed (INI StickInputPtdeSpeed, also StickFlickPtdeSpeed): native
    // frames of the original game's 30 FPS for both; false: Remastered's own 60 FPS (half as long, so a kick needs a
    // quicker push and the roll remembers the stick for half as long).
    bool fix_stick_flick = true;
    bool fix_roll_direction = true;
    // Switchback animation: the turn it looks for is measured over native frames (src/common/turnhistory.h).
    bool fix_switchback = true;
    bool stick_input_ptde_speed = true;
    // SpEffect lifetimes expire on native frames (src/common/effectlife.h), so status build-up from effects that
    // are applied again and again (Blighttown's swamp) keeps its rate. speffect_ptde_speed (INI SpEffectPtdeSpeed):
    // the original game's 30 FPS frames; false: Remastered's own 60 FPS frames.
    bool fix_speffect_timing = true;
    bool speffect_ptde_speed = true;
    // Bullet hit records run out on native frames (src/common/effectlife.h), so Poison and Toxic Mist clouds and
    // other lingering attacks hit a target standing in them at the native rate (frames of BulletPtdeSpeed's rate).
    bool fix_bullet_hit_timing = true;
    // Event script waits last as at the native rate (src/common/eventwait.h): each ends on the frame nearest to the
    // native countdown's end, so scripted sequences keep their timing. event_wait_ptde_speed (INI EventWaitPtdeSpeed):
    // the original game's 30 FPS (its waits run a frame long where its rounding left them: 0.5 s lasts 0.533 s);
    // false: Remastered's own 60 FPS.
    bool fix_event_waits = true;
    bool event_wait_ptde_speed = true;
    // The three effect looks below depend on whose effects the game draws: the original game's were made at 30 FPS,
    // Remastered's own at 60. Each *PtdeSpeed switch is 1 (the original game's look), 0 (Remastered's) or kAuto (the
    // default): the original game's when the Prepare to Die Edition effects mod is installed, else Remastered's.
    // Heat haze (distortion effects) scrolls on the native frame grid (patch_sfx_distortion): the original game's 30 FPS
    // with SfxDistortionPtdeSpeed, else Remastered's 60.
    bool fix_sfx_distortion = true;
    int sfx_distortion_ptde_speed = kAuto;
    // Swaying effect particles turn on the native frame grid (patch_sfx_sway): the original game's 30 FPS with
    // SfxSwayPtdeSpeed, else Remastered's 60.
    bool fix_sfx_sway = true;
    int sfx_sway_ptde_speed = kAuto;
    // Effect trails keep their length above 60 FPS (patch_sfx_trails): as in the original game with
    // SfxTrailsPtdeSpeed, else as at Remastered's 60 FPS.
    bool fix_sfx_trails = true;
    int sfx_trails_ptde_speed = kAuto;
    // Effects follow the scene's exposure as in the original game, brighter in dark places, instead of each area's
    // fixed effect gain (src/dsr/sfxexposure.cpp).
    int sfx_exposure_ptde = kAuto;
    // Effect spawn timers fire up to 1/600 s early, so an interval that is a whole number of frames does not sit on
    // a frame's end (patch_sfx_spawn_rate).
    bool fix_sfx_spawn_rate = true;
    // Feeds the move-control dispatcher the real frame time instead of a
    // hardcoded 1/60 (ladder slides overshoot the floor at high FPS without it).
    bool fix_move_dt = true;
    // Scales the ground step-down allowance to the frame rate (ledge/lip drop
    // boost and ladder fall-through at high FPS). Set false to A/B test.
    bool fix_step_down = true;
    bool fix_step_up = true;
    // A slide down a ladder takes as long as in the original game at 30 FPS, at any frame rate (each of its
    // short animations cost a frame, so it ran faster the higher the frame rate). Set false to A/B test.
    bool fix_ladder_slide = true;
    // Makes the lock-on camera pan (target switches, locking onto an enemy near the edge of the
    // screen) take the same time at any frame rate. Set false to A/B test.
    bool fix_camera = true;
    // Pan the lock-on camera, and turn the body toward the target, at the speed of the original Dark
    // Souls (30 FPS) instead of the snappier Remastered speed (INI LockOnPtdeSpeed, old name
    // CameraPtdeSpeed). Needs FixCamera / FixLockOnTurn. On when the key is missing (since 1.8.0, like the
    // movement switches below; before, a missing key kept Remastered's speed).
    bool camera_ptde_speed = true;
    // Movement values of the original Dark Souls where Remastered differs. Remastered kept several per-frame
    // values of the 30 FPS game but applies them 60 times a second, and changed two.
    //   slide_ptde (SlideFrictionPtde): slide momentum off a steep slope fades at 0.65 per 1/30 s and stops
    //     below 0.1 m/s (Remastered 0.65 per 1/60 s, 0.07 m/s). Needs FixSlide.
    //   graze_ptde (GrazePtde): the graze slow-down and recovery run at 0.8 / 1.2 per 1/30 s. Needs FixGraze.
    //   step_down_ptde (StepDownPtde): the ground snap may pull the body down 0.4 per 1/30 s, and the ladder
    //     exit's one-frame snap is spread over 1/30 s. Needs FixStepDown.
    //   step_height_ptde (StepHeightPtde): step-up height 0.30 instead of 0.31.
    //   air_damping_ptde (AirDampingPtde): airborne momentum fades at 0.95 per 1/30 s (Remastered 0.975 per
    //     1/60 s). Needs FixDamping.
    bool slide_ptde = true;
    bool graze_ptde = true;
    bool step_down_ptde = true;
    bool step_height_ptde = true;
    bool air_damping_ptde = true;
    // Projectiles at the original game's rates (INI BulletPtdeSpeed): a ground-crawling bullet (the undead dragon's
    // acid) loses speed at each landing per 1/30 s and fades its ground hold per 1/30 s, and repeating bullets fire
    // on the original game's 30 FPS schedule. false: Remastered's own rates (per 1/60 s) at any frame rate. The
    // slide needs FixDamping, the schedule FixTimers.
    bool bullet_ptde_speed = true;
    // Lock-on body turn (torso, head and hips toward the target) follows the frame time.
    bool fix_lock_on_turn = true;
    // Foot IK (feet on stairs and slopes, the pelvis lowered to reach them) follows the frame time (INI FixFootIk).
    bool fix_foot_ik = true;
    // Foot IK at the original game's speed: Remastered kept its per-frame pelvis and on/off gains, so at 60 FPS
    // the pelvis followed the feet twice as fast (INI FootIkPtdeSpeed). Needs FixFootIk.
    bool foot_ik_ptde_speed = true;
    // Human NPCs and summoned phantoms place their feet on stairs and slopes too; the game does it for your character
    // only (INI FootIkNpcs).
    bool foot_ik_npcs = true;
    // Bloodstain and wandering ghost replays play, and the player's replay data is recorded, in real time.
    bool fix_ghosts = true;
    // Per-frame 1/60 timers and fades: weapon buff glow, ragdoll blend-in, a load queue countdown, and the item glow (at the
    // original game's speed).
    bool fix_timers = true;
    // The follow camera's pivot and look-at point ease toward their targets by 1/60 of the gap a frame.
    bool fix_smoothing = true;
    // Velocities derived from one frame's movement times 60: the powered ragdoll and 3D sound (Doppler).
    bool fix_velocity = true;
    // The game's network code (matchmaking, its databases of messages, bloodstains and ghosts, the session)
    // counts real time instead of 1/60 s a frame (INI FixNetworkTimers).
    bool fix_network_timers = true;
    // Script garbage collection at least every 30 (AI) / 60 frames, as at 60 FPS. Without it the AI
    // script heap can fill at a high frame rate in a crowded area and the game closes itself.
    bool fix_script_memory = true;
    // Hardware write-watch on character height (implies trace). Diagnostic only.
    bool watch = false;
    // PatchWatch (patchwatch.h): log every patched run the game puts other bytes into. Diagnostic only.
    bool patch_watch = false;
    // FPS Unlock Settings: the in-game page (settingsmenu.h), opened with SettingsMenuKey (a virtual key, F1 by
    // default; 0 = none) or Y on a controller in the game's PC settings screen.
    bool settings_menu = true;
    int settings_menu_key = 0x70;
    // The language of the mod's own text (lang.h): "auto" follows the game's; else a code (fr, de, it, es, es-419,
    // pt-BR, pl, ru, ja, ko, zh-TW, zh-CN, en).
    char language[24] = "auto";
};

// Whether the Prepare to Die Edition effects mod is installed in the game folder DIR (more than half of Remastered's
// effect archives replaced): what auto means for SfxDistortionPtdeSpeed, SfxSwayPtdeSpeed and SfxTrailsPtdeSpeed.
bool settings_effects_mod_installed(const wchar_t* dir);

// Reads DSR-FPS-Unlock.ini from the same directory as the DLL (a build that bundles another mod: DSR-Coop-FPS-Unlock.ini,
// else DSR-FPS-Unlock.ini; see extension.h).
Settings settings_load(const wchar_t* dll_path);
// The INI file settings_load reads (beside the DLL).
void settings_ini_path(const wchar_t* dll_path, wchar_t* full, size_t size);

// Every key of the INI in file order (key in lower case, value trimmed, # comments cut; section headers carry no
// meaning). A mod built into this DLL keeps its own keys in the same file (see extension.h). false when the file cannot
// be read.
bool settings_read_keys(const wchar_t* dll_path,
                        const std::function<void(const std::string& key, const std::string& value)>& fn);
// true for 1, true, yes or on (any case).
bool settings_parse_bool(const std::string& value);

// DllMain, before the log is open: whether FPS Unlock Settings will be wanted (FPSUnlock and SettingsMenu both on), so
// the watch on the game's DXGI factory and swap chain goes in only then. Reads the INI with Win32 calls only, logs
// nothing.
bool settings_overlay_wanted(const wchar_t* dll_path);
// DllMain, the same way: whether PatchWatch is on ([Diagnostics] PatchWatch), so this DLL's writes into the game's image
// are recorded from the start only then (patchwatch.h).
bool settings_patch_watch_wanted(const wchar_t* dll_path);
// DllMain, the same way: StartOffline (or its other name DisableOnlineMode). With it false the online guard watches
// from the start; with it true from a Log In that passed its check (onlineguard.h).
bool settings_start_offline_wanted(const wchar_t* dll_path);
// DllMain, the same way: [Diagnostics] GuardReportOnly. The online guard then logs what it finds and does not close the
// game. Always false in a release build.
bool settings_guard_report_only_wanted(const wchar_t* dll_path);
// DllMain, the same way: [Diagnostics] GuardOffline. With StartOffline = true the guard watches from the start too, as
// online, so it can be tested while the game stays offline. Always false in a release build.
bool settings_guard_offline_wanted(const wchar_t* dll_path);
