#pragma once

#include <functional>
#include <string>

// MaxFPS range. A value outside it is clamped to the nearest end.
constexpr int kMinMaxFps = 10;
constexpr int kMaxMaxFps = 1000;

struct Settings {
    // Master switch: false leaves the game unchanged (every fix and diagnostic off), except skip_intro and
    // fix_framerate_kick.
    bool fps_unlock = true;
    // [Phones]: PhoneProfile = auto (the Phone* keys replace the plain ones when the game runs translated for an ARM
    // CPU), true (always), false (never). phone_applied: they were applied.
    int phone_profile = 0;  // 0 auto, 1 on, 2 off
    bool phone_applied = false;
    // Frames per second the game should aim for (a cap), kMinMaxFps..kMaxMaxFps. PTDE runs at
    // 30 FPS natively.
    int target_fps = 120;
    // true: wait at the start of the frame, before input is read. false: wait just before Present.
    bool fps_limit_early = true;
    // Overwrite the engine's fixed 1/30 step with the measured frame time.
    bool driver = true;
    // Change the game's swap-interval bookkeeping the way DSfix does (2 -> 5) so the
    // render thread stops waiting for two vertical blanks per frame.
    bool vblank_patch = true;
    // Exclusive fullscreen refresh rate: -1 leaves the game's choice alone, 0 uses the
    // highest rate the display offers at the game's resolution, N asks for N Hz.
    int fullscreen_refresh = -1;
    // Diagnostic: a [perf] line every 5 s (frame, game update and render times, thread CPU use, Direct3D calls per
    // frame); F10 samples every busy thread for 10 s and logs where the time goes (see profile.h).
    bool profile = false;
    bool profile_spikes = true;
    int profile_capture_ms = 1;
    bool profile_d3d = true;
    bool profile_streams = true;
    bool profile_imports = false;
    // Development remote control (remote.h): commands from fpsu-cmd.txt beside the game. Diagnostics builds only.
    bool remote_control = false;
    // With RemoteControl: every new shader written to fpsu-shaders (slow on an SD card).
    bool remote_shader_dumps = true;
    // With RemoteControl: false leaves the Direct3D device unhooked (no frame logs or screenshots; for measurements).
    int remote_device_hooks = 1;
    // RemoteControlStartup: RemoteControl commands run once at the start, separated by ';' (tests on machines where
    // fpsu-cmd.txt is hard to write, such as the Steam Deck).
    std::string remote_control_startup;  // 0 none, 1 all, 2 Present only (screenshots, nothing per draw)
    // Frame-rate independence fixes for constants tuned for 30 FPS (see fixes.h).
    bool fix_slide = true;
    bool fix_damping = true;
    bool fix_timers = true;
    bool fix_smoothing = true;
    // Velocities the game derives from one frame's movement times 30 (powered ragdoll, 3D sound Doppler).
    bool fix_velocity = true;
    // Script garbage collection at least every 15 (AI) / 30 frames, as at 30 FPS (see script.h). Without it the
    // script heap can fill at a high frame rate in a crowded area and the game closes itself.
    bool fix_script_memory = true;
    bool fix_graze = true;
    // Ground snap-down reach and the ladder-exit cap (INI FixStepDown; FixLadder is the old name).
    bool fix_step_down = true;
    bool fix_step_up = true;
    bool fix_camera = true;
    // Lock-on body turn: the torso, head and root bones turn toward the target at the original speed.
    bool fix_lock_on_turn = true;
    // Foot IK (feet on stairs and slopes, the pelvis lowered to reach them) at the original speed (see footik.h).
    bool fix_foot_ik = true;
    // Foot placement for the human NPCs too (summoned phantoms among them), not only your character (see footik.h).
    bool foot_ik_npcs = true;
    // Bloodstain and wandering ghost replays play, and the player's replay data is recorded, in real time.
    bool fix_ghosts = true;
    // Effect particle spawn intervals below 1/30 s are raised to just under 1/30 s as effects load (Remastered's
    // rule, off the 30 FPS frame), so emitters spawn as densely as at 30 FPS.
    bool fix_sfx_spawn_rate = true;
    bool fix_sfx_actions = true;
    // Heat haze (distortion effects) scrolls on the 30 FPS frame grid, as it was authored (see sfx.h).
    bool fix_sfx_distortion = true;
    // Swaying effect particles turn on the 30 FPS clock, as they were authored (see sfx.h).
    bool fix_sfx_sway = true;
    // Effect trails keep their whole length above 60 FPS (see sfx.h).
    bool fix_sfx_trails = true;
    // Internal render resolution of the 3D scene and the HUD (resolution.h): -1 = auto (the monitor's resolution),
    // 0 = the game's own 1024x720 (HUD 1280x720), else width x height.
    int render_width = -1;
    int render_height = -1;
    // Renders this many times the resolution above in each direction and scales the picture down (anti-aliasing).
    float supersampling = 1.0f;
    // Depth of field: the blur weight times this (1 = the game's, 0 = none, up to 2), with RenderResolution.
    float dof_strength = 1.0f;
    // The depth of field's blur levels with the game's widths at half the render size (1), at the render size (2, level 3
    // at half) or the game's 512x360 (0).
    int dof_resolution = 1;
    // The game's low-resolution effects (glows, mist, fog, smoke) at half the scene's size (3), its full size (2) or
    // the game's 512x360 (0) (resolution.h), with RenderResolution.
    int effects_resolution = 3;
    // WaterResolution: the water's ripples at 0 the game's 512x360, 1 half the render size (default), 2 the render size.
    int water_resolution = 1;
    // HighPrecisionColor: the scene's colour targets at more than 8 bits, dithered into the 8-bit picture
    // (resolution.h), with RenderResolution. 0 off (8-bit), 1 16-bit float (float), 2 10-bit (true, the default).
    int high_precision_color = 2;
    // HighPrecisionOutput: with HighPrecisionColor, the finished picture handed to the screen at 10 bits a channel
    // (the game's frame buffer and the back buffer A2R10G10B10) instead of dithered into 8 (resolution.h).
    // 0 false, 1 true (with DXVK), 2 auto (the default: with DXVK, when Windows composes the game's display above 8
    // bits, in HDR or Auto Color Management).
    int high_precision_output = 2;
    int ui_scale_world = 100;      // UIScaleWorld: marks over things in the world (layout.h)
    bool even_frame_steps = true;  // EvenFrameSteps: the cap's schedule as the frames' clock (frame.cpp)
    bool faster_loads = true;      // FasterLoads: no frame waits behind a loading screen (loadwatch.h)
    // With the game's own anti-aliasing (multisampling) on: alpha-tested surfaces write coverage (atoc.h).
    bool alpha_to_coverage = true;
    // With it on: the depth the effects and the depth of field read stays exact through the multisampling (one
    // float a sample), so it stays right at the edges of grass (atoc.h).
    bool fix_antialiasing_depth = true;
    bool fix_antialiasing_depth_16 = false;  // FixAntialiasingDepth = 16bit (tests): the 16-bit variant even where float works
    // AntialiasingSamples: the scene's multisampling, 2 (the game's own count), 4 or 8 (atoc.h).
    int antialiasing_samples = 2;
    // Who switches it on: 1 = this mod (AntialiasingSamples 2/4/8: on whatever the game's Antialiasing option says),
    // 2 = off (AntialiasingSamples = off), 0 = the game's option (AntialiasingSamples = game; phones by default).
    int antialiasing_mode = 1;
    bool render_scale_post = false;  // experiment: scale the post-processing targets too
    // Anisotropic filtering level for surface textures (0/1 = the game's own filtering).
    int anisotropic_filtering = 16;
    // The INI still lists ShadowBias (removed in 2.6.0, shadowmap.cpp): told once in the log.
    bool shadow_bias_listed = false;
    // With FixAspect active: the HUD and menus keep their 16:9 shape instead of stretching with the screen (layout.h).
    bool fix_aspect_ui = true;
    // The HUD's corner groups at this size, percent (50..100).
    int ui_scale = 100;
    // UIScaleText: the letters of the HUD's texts (and the marks') at 0 their part's size (auto), else this percent.
    int ui_scale_text = 0;
    // UIScaleMenus: the in-game menu's screens about the middle of the screen at 0 UIScale's size (auto), else this
    // percent (100 = the game's).
    int ui_scale_menus = 0;
    // FixBossBarOverlap: the prompts and the item windows above them go up over a boss's health bar while one is shown.
    bool fix_boss_bar_overlap = true;
    // The shadow map's side: 2048 (the game's), 4096 or 8192 (shadowmap.h).
    int shadow_map_resolution = 4096;
    // DrawMapPieces: 0 game, 1 adjacent (the rooms next to the player's too), 2 all, 3 adjacent+ (the rooms up to three
    // steps away) (drawdist.h).
    int draw_map_pieces = 1;  // adjacent (the default since 2.8.0; game up to 2.7.0)
    // DrawMapObjects: with DrawMapPieces adjacent/all, the added rooms' objects are loaded and drawn too (drawdist.h).
    bool draw_map_objects = true;
    // OcclusionCulling (occl.h): 0 off, 1 (true) the pieces DrawMapPieces adjacent/all add are skipped while hidden,
    // 2 (all) every map piece, the game's own too, whatever DrawMapPieces says.
    int occlusion_culling = 1;
    // The level-of-detail switch distances in percent of the game's (drawdist.h).
    int lod_distance = 100;
    // The fires' (torches, bonfires) level-of-detail distances in percent of the game's (drawdist.h).
    int effect_lod_distance = 100;
    // Grass, flowers, bushes, ivy and leaves sway in the wind as in Remastered; strength and speed in percent of
    // Remastered's (foliage.h).
    bool foliage_sway = true;
    int foliage_sway_strength = 100;
    int foliage_sway_speed = 100;
    // The leaves of trees sway too (contributed; off by default): Firelink Shrine, the Undead Burg and Parish, the way
    // to Sen's Fortress, Anor Londo (foliage.h). Switched at once on the settings page.
    bool foliage_tree_sway = false;
    // The mouse pointer hides over the game window after two seconds without moving (cursor.h).
    bool hide_mouse_cursor = true;
    // FPS Unlock Settings (settingsmenu.cpp): the in-game page, and the key that opens it (0 = none).
    bool settings_menu = true;
    int settings_menu_key = 0x70;  // VK_F1
    // The language of the mod's own text (lang.h): "auto" follows the game's; else a code (fr, de, it, es, es-419,
    // pt-BR, pl, ru, ja, ko, zh-TW, zh-CN, en).
    char language[24] = "auto";
    // With DSfix's render resolution: the sun and moon no longer stay hidden after something passes in front.
    bool fix_sun_with_dsfix = true;
    // With DSfix 2.x's dofOverrideResolution and its resolution: the water surfaces no longer break into blocks (off
    // beside DSfix 3.0, which corrects them itself).
    bool fix_water_with_dsfix = true;
    // YieldToDSFix: with DSfix loaded, DSfix's own settings decide the resolution (and what rides on it), the
    // texture filtering, the fullscreen refresh rate (FullscreenRefreshRate off), and the HUD and menus (UIScale,
    // UIScaleWorld, UIScaleText, UIScaleMenus, FixBossBarOverlap, FixAspect and FixAspectUI off); ours step back
    // (dsfix.h).
    bool yield_to_dsfix = false;
    // YieldToRtxRemix: 0 auto (when RTX Remix is installed beside the game), 1 always, 2 never. rtx_remix_applied: it
    // applies (settings.cpp sets the picture, Direct3D-level and effects-code settings it lists).
    int yield_to_rtx_remix = 0;
    bool rtx_remix_applied = false;
    // HUD gauge fill speed (HP, stamina, boss bars) and the loading screen swirl.
    bool fix_ui = true;
    // Sprint stamina drain takes one point every 0.1 s on average at any frame rate (the game rounded each
    // tick up to a whole frame and dropped the remainder).
    bool fix_stamina_tick = true;
    // Steep slides: keep the script's contact bit for 1/30 s after the last real contact (see slidecontact.h).
    bool fix_slide_contact = true;
    // Slide steering: scale Havok's root-motion threshold for a one-frame-old turn layer (see slidesteer.h).
    bool fix_slide_steer = true;
    // Ladder slides take as long as at 30 FPS: the slide's segments play slower by the frame each loses (see ladder.h).
    bool fix_ladder_slide = true;
    // In-engine cutscene cameras blend between their 30 FPS keys (see cutscenecam.h).
    bool fix_cutscene_camera = true;
    // HUD soul counter steps with the frame time, at most four of the game's steps per update (see soulcounter.h).
    bool fix_soul_counter = true;
    // Kick (forward + R1) and jumping attack (forward + R2): the stick flick keeps the original game's 30 FPS
    // timing in real time (see flick.h and stickflick.h).
    bool fix_stick_flick = true;
    // Roll direction: the game's short memory of the stick (5 entries of 1/30 s) covers the same time at any frame
    // rate (see roll.h and rollhistory.h).
    bool fix_roll_direction = true;
    // Switchback (reversal) animation: the turn it looks for is measured over the original game's frames
    // (see switchback.h and turnhistory.h).
    bool fix_switchback = true;
    // SpEffect lifetimes expire on the original game's 30 FPS frames (see speffect.h and effectlife.h): status
    // build-up from effects that are applied again and again (Blighttown's swamp) at the original rate.
    bool fix_speffect_timing = true;
    // Bullet hit records run out on the original game's 30 FPS frames (see hitrecord.h and effectlife.h): Poison
    // and Toxic Mist clouds and other lingering attacks hit a target standing in them at the original rate.
    bool fix_bullet_hit_timing = true;
    // Event script waits last as in the original game at 30 FPS (see eventwaits.h and src/common/eventwait.h): each
    // ends on the frame nearest to the original's, so scripted sequences keep their timing (the Undead Burg's barrel
    // thrower is no longer hit by his own barrel at a high frame rate).
    bool fix_event_waits = true;
    // Stand the character up if it stays seated at a bonfire with no menu open (reverse hollowing bug).
    bool bonfire_unstick = true;
    // Diagnostic: log the HUD shortcut (D-pad) actions with timestamps.
    bool input_log = false;
    // Diagnostic: F9 records the player's state to a CSV; F4/F5/F6/F7 switch the frame
    // rate live to 30/60/120/240 FPS.
    bool trace = false;
    // Diagnostic: log the dragons' acid and the pool it leaves ([bullet] lines, see bullettrace.h).
    bool bullet_trace = false;
    // Diagnostic: an effect id whose first emitter timing block gets hardware watchpoints (see sfxwatch.h); 0 = off.
    int sfx_watch = 0;
    // Diagnostic: hash every vertex shader constant upload to count presents whose content did
    // not change. Costs noticeable CPU per frame; leave off for normal play.
    bool content_probe = false;
    // Diagnostic: hardware write watchpoints on player fields, e.g. "c:1B8,p:180". F8 arms/reports.
    char watch[96] = {};
    // Disable the game's catch-up loop that re-presents a frame until the display's
    // vblank counter reaches its 30 FPS schedule.
    bool skip_present_repeat = false;
    // Run Direct3D 9 on Vulkan through DXVK (dxvk_d3d9.dll beside this DLL). On by default since 2.3.0.
    bool dxvk = true;
    // DXVK may take exclusive fullscreen (dxvk.allowFse), which G-SYNC / variable refresh needs under DXVK (dxvk.h):
    // 0 auto (only while Windows HDR is off for the display), 1 always, 2 never.
    int dxvk_exclusive_fullscreen = 0;
    // DXVK's frames go out through a DXGI flip-model swap chain instead of a Vulkan one (dxgipresent.h): HDR stays on
    // and variable refresh works without exclusive fullscreen. DxvkExclusiveFullscreen then has nothing to do.
    bool dxvk_dxgi_present = true;
    // DxvkPacedPresent: 1 flips timed to the game's steps, 0 the GPU flips each frame when done, 3 auto (timed at the
    // cap, when done below it; dxgipresent.h). Default auto since 3.2.0 (timed before).
    int dxvk_paced_present = 3;
    // DxvkMaxFrameLatency: frames the game may have queued ahead of the GPU under DXVK (d3d9.maxFrameLatency); 0 =
    // DXVK's own (the game's 3). Default 1: where the graphics card is the limit, the game ran three frames ahead and
    // its pictures reached the display 22 ms after their time instead of 16 (2026-11-29), with the same frame rate.
    int dxvk_max_frame_latency = 1;
    int dxvk_hdr_swap_chain = 0;  // 0 off, 1 scRGB (true), 2 hdr10  // DxvkHdrSwapChain: scRGB swap chain on an HDR display (dxgipresent.h)
    bool scan_watch = false;  // [Diagnostics] ScanWatch: the display's refreshes and session hotkeys (scanwatch.h)
    // The game's brightness gamma ramp (gamma.h): 0 auto and 1 passed on (as the system Direct3D 9 does), 2 never.
    int gamma_ramp = 0;
    // Render thread CPU (see d3dperf.h): the render target the game reads back every frame is copied two frames late
    // instead of waiting for the GPU, and sampler state calls that repeat the value in place skip Direct3D.
    bool async_readback = true;
    bool filter_sampler_states = true;
    // Vertex shader constants that repeat what the device holds skip Direct3D (see d3dperf.h). Off by default: in the
    // game under 1% of the registers repeat, so the comparison cost more than it saved.
    bool filter_shader_constants = false;
    // Depth-stencil and offscreen surfaces made and released every frame are kept and handed out again (surfpool.h).
    bool reuse_surfaces = true;
    bool skip_unused_reflection = true;  // SkipUnusedReflection (passcull.h)
    // The game's read locks count without kernel calls (rwlock.h).
    bool fast_read_locks = true;
    // The game's mutexes (DLPlainMutex) without kernel calls (mutex.h).
    bool fast_mutexes = true;
    // Textures go to the graphics card on the loading thread as they are made, not at their first draw (texpreload.h).
    bool preload_textures = true;
    // The loader's drive type question (GetDriveTypeW for every file, asked while it holds the locks the game thread
    // waits on) is answered once per drive (drivetype.h). Independent of FPSUnlock.
    bool cache_drive_type = true;
    // CacheInputReads (inputcache.h): 0 false, 1 true, 2 auto (under Wine).
    int cache_input_reads = 2;
    // The effects library's debug checks (stack fills and guard checks, see ffx.h) are skipped.
    bool fast_effects = true;
    // Two hot render-thread math helpers run as SSE with identical results (see rendermath.h).
    bool fast_render_math = true;
    // RenderMathPrecision: relaxed (true) lets the render thread's matrix multiplies and multiply-adds round in float
    // (rendermath.cpp g_relaxed_tid); exact (false) keeps every result identical to the original's.
    bool render_math_relaxed = true;
    // Make the game window borderless and cover its monitor. Needs the game set to
    // windowed mode. Skipped if DSfix's own borderlessFullscreen is on.
    // 0 = false, 1 = true, 2 = auto (the default: only while the game runs on this mod's DXVK).
    int borderless = 2;
    // Per-monitor DPI aware (set in DllMain before the game makes its window): real pixels on scaled displays.
    bool dpi_aware = true;
    // Keep a real XInput gamepad when the game's four Windows 7 device ids do not match.
    bool fix_controller = true;
    // Keep the game thread's Steam calls out of the Steam client's regular pause (steamguard.h).
    bool steam_pause_guard = true;
    // Fill a display taller than 16:9 (16:10, the Steam Deck's 1280x800). The horizontal
    // view stays the same and the extra height shows more of the world. A 16:9 display
    // is left alone. Missing key keeps this on.
    bool fix_aspect = true;
    // Skip the autosave notice and the Bandai Namco, FromSoftware and Havok logos at start-up (see intro.h).
    // Independent of FPSUnlock.
    bool skip_intro = true;
    // Set the large address aware flag on DARKSOULS.exe so the game gets 4 GB of address space from its next start
    // (laa.h). Independent of FPSUnlock.
    bool large_address_aware = true;
    // The INI still lists ReversedDepth (removed in 3.8.0, an experiment that changed next to nothing): told once in
    // the log.
    bool reversed_depth_listed = false;
    // The game's own frame rate check ends online play after 30 seconds that averaged 15 FPS or less, which one
    // long pause is enough for (see framekick.h). true leaves the check out. Independent of FPSUnlock.
    bool fix_framerate_kick = true;
    // The game's sound follows the Windows default playback device when it changes while the game runs
    // (audiodevice.h). Independent of FPSUnlock.
    bool follow_default_audio_device = true;
    // The game's keyboard no longer asks DirectInput to keep the Windows key from Windows, which also held back
    // other programs' hotkeys while the game was in front (hotkeys.h). Independent of FPSUnlock.
    bool allow_hotkeys = true;
    // Dark Souls 1.0 (src/common/v100.h): the game's rules as they were on the 1.00 disc. Off by default. Independent
    // of FPSUnlock. In Prepare to Co-op's build the host of a session decides it for everyone in the session.
    bool dark_souls_10 = false;
    // Log a per-command summary for this many seconds after start (0 = off).
    int survey_seconds = 0;
};

// Reads PTDE-FPS-Unlock.ini from the same directory as the DLL.
Settings settings_load(const wchar_t* dll_path);
// The INI file settings_load reads (beside the DLL).
void settings_ini_path(const wchar_t* dll_path, wchar_t* full, size_t size);

// Every key of PTDE-FPS-Unlock.ini in file order (key in lower case, value trimmed, # comments cut; section
// headers carry no meaning). A mod built into this DLL keeps its own keys in the same file (see extension.h).
// false when the file cannot be read.
bool settings_read_keys(const wchar_t* dll_path,
                        const std::function<void(const std::string& key, const std::string& value)>& fn);
// true for 1, true, yes or on (any case).
bool settings_parse_bool(const std::string& value);
