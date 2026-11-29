#pragma once

// Internal render resolution (work in progress, 2.3.0).
//
// The game draws its 3D scene into render targets the render target manager (NS_FRPG::RenderTargetManImp, constructor
// 0x100A1E0) creates at fixed sizes: 1024x720 for the scene, its depth and copies, 512x360 and 256x180 for depth of
// field and glare, 128x90 for the bloom. Before the constructor runs, the sizes written into it are replaced: 1024x720
// becomes width x height and the smaller ones keep their ratio to it (1/2, 1/4, 1/8).
// Returns false and changes nothing when the code does not match this build.
bool resolution_install(int width, int height, bool scale_post = false);

struct IDirect3DDevice9;
struct IDirect3DSurface9;
// From CreateDevice: the hooks that hand the post-processing copies a 1024x720 version of the scene.
void resolution_hook_device(IDirect3DDevice9* device);
// The render resolution is in use (its device hooks are in place).
bool resolution_is_active();
// The frame buffer's size (the game's 1280x720 target as this module made it); 0 while inactive.
void resolution_frame_size(int* width, int* height);
// DSfix is there: the original-size post targets are made under its device wrapper (before resolution_hook_device).
void resolution_bypass_dsfix(bool on);

// Before a device Reset: releases the reduced copies (default pool).
void resolution_reset();
// The frame's last scale-down when it is larger than the screen (Supersampling): exact area average (on by default;
// RemoteControl "reduce 0/1" for comparisons).
void resolution_set_present_reduce(bool on);
// Diagnostics: switch single replacements off (bit i = kSwaps[i], bit 7 = the area-average copies).
void resolution_set_swap_off_mask(int mask);
void resolution_force_dof_repair(int frames);  // RemoteControl `dofrepair N` (diagnostics)

// The depth of field's smooth composite on or off (RemoteControl `dof`, for comparing with the game's own).
void resolution_set_smooth_dof(bool on);
// DepthOfFieldStrength: the depth of field's blur weight times this (1 = the game's).
void resolution_set_dof_strength(float strength);
// DepthOfFieldResolution: 100 = the depth of field's blur levels made at half (and a quarter of) the render size
// (full: at the render size, level 3 at half) with the game's widths; other values scale those widths in percent
// (RemoteControl `dofhr`); 0 = the game's 512x360 and 256x180 levels (read smoothly).
void resolution_set_dof_resolution(int percent, bool full);
// Diagnostics: the composite shows only blur level 1-3 everywhere (0: the game's weights).
void resolution_force_dof_level(int level);

// EffectsResolution: the game's low-resolution effects (glows, mist, fog, smoke, drawn into a 512x360 target and
// stretched over the scene) drawn larger. 0 the game's; 1 at the scene's size against its own depth, 8-bit target; 2
// the same in a 16-bit float target laid over the scene with a fine dither (8-bit without float blending); 3 at half
// the scene's size in float, over a half-size depth, laid over by the game's own upsample (the default). Before
// resolution_install (which turns it off with RenderScalePost); RemoteControl `effects` any time.
void resolution_set_effects(int mode);
// RemoteControl `fxalign` (diagnostics): extra shifts of the half-size depth copy (qdx, qdy) and of the effects'
// soft-edge depth reads (fdx, fdy), in the scene's pixels, +x right, +y down.
void resolution_set_fx_align(float qdx, float qdy, float fdx, float fdy);
// WaterResolution: the water's ripples at 0 the game's 512x360, 1 half the scene's size, 2 the scene's size (set before
// the device is made; RemoteControl `water N` switches between 1 and 2, or 0, later).
void resolution_set_water(int mode);
// The surface the water's reflection pass was really drawn into this frame (ours with WaterResolution), for a copy of it.
IDirect3DSurface9* resolution_reflection_source(IDirect3DSurface9* game_surface);

// HighPrecisionColor: the scene's colour targets above 8 bits and the final picture dithered into 8 bits (smooth fog,
// smoke and glows): mode 2 10-bit (the depth of field's rate kept apart), 1 16-bit float, 0 the game's 8 bits. Before
// resolution_install; not with RenderScalePost or DSfix.
void resolution_set_high_precision_color(int mode);
// HighPrecisionOutput: with the 10-bit or float scene, the game's frame buffer (the final composite and HUD target)
// made A2R10G10B10 and the picture handed to the screen at 10 bits a channel; the composite's dither then a 10-bit
// step. Before resolution_install. resolution_output_10bit: in use (the device should get a 10-bit back buffer);
// resolution_output_8bit_back: the back buffer stayed 8-bit after all (the dither goes back to an 8-bit step).
void resolution_set_high_precision_output(bool want);
bool resolution_output_10bit();
void resolution_output_8bit_back();
// RemoteControl `dither N` (diagnostics): the composite's dither, 2 per channel and new every frame (the default), 1 the
// same noise every frame, 0 the 2.9.0 ordered dither.
void resolution_set_dither_mode(int mode);
// RemoteControl `neardump` (diagnostics): the depth of field's near blur mask after its next draw, into a file.
void resolution_near_dump();
void resolution_near_force(bool on);
// After the device exists and before the game makes its targets: 10bit needs a target the scene can blend into,
// filter and multisample at `samples` (AntialiasingSamples); else float, else the game's 8 bits.
void resolution_check_scene_format(IDirect3DDevice9* dev, int samples);

// Sun and moon with DSfix's render resolution. The lens flare (sun, moon) measures how much of a 24x24 pixel probe at the
// sun is visible with an occlusion query, and takes a new count only while it is below 1.5 x the probe's expected
// area (w x h x 0.8; 0.8 = the 1024 wide scene in the 1280 wide frame buffer; 0xFD3A20). DSfix enlarges the scene and
// its viewports behind the game's back, so the probe grows with it: once the sun is uncovered its count is far above
// that limit and is never taken, and the sun or moon stays hidden until it leaves the screen and comes back. Here the
// expected area grows by DSfix's enlargement too. (Our own RenderResolution needs nothing: the game sizes its frame
// buffer and viewports itself and the probe stays 24x24.)
// DSfix 3.0 (since 2026-10-09) corrects this itself: it wraps the game's occlusion queries and divides every count by
// its renderWidth x renderHeight / (1024 x 720), whether or not it makes the resolution. On top of that, the change
// here would leave the sun and moon that many times too faint, and beside our RenderResolution DSfix's division alone
// does. So the expected area becomes 0.8 x probe_factor / (DSfix's factor when it divides, else 1), decided at the
// game's first count by who asks the real query for it (resolution_sun_hook_device).
// probe_factor: how much larger the probe comes out (DSfix's factor when DSfix makes the resolution, 1 when ours does);
// dsfix_factor: DSfix's renderWidth x renderHeight / (1024 x 720).
bool resolution_dsfix_sun(double probe_factor, double dsfix_factor);
// From device creation, on the real device (under DSfix's wrapper): watches the first occlusion count for the above.
void resolution_sun_hook_device(IDirect3DDevice9* dev);

// Water beside DSfix 2.x's dofOverrideResolution (FixWater). DSfix makes every 512x360 texture the game asks for
// (override x 16/9) x override, among them the water's buffer of surface normals, but the game still reads that buffer
// with a 512x360 texel (c164), so the ripples break into blocks. DSfix 3.0 (and Durante's repository since 2016, after
// the 2.4 release) sets c164 itself; here it is set the same way when it still holds 512x360. Only while DSfix makes
// the resolution: with our RenderResolution the game's 512x360 targets are made beside DSfix and keep their size.
void resolution_water_hook_device(IDirect3DDevice9* dev, int dof_override);
