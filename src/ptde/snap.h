#pragma once

// Caps the ground-snap pull at the bottom of a ladder slide (see snap.cpp).
bool snap_install();
long snap_capped_count();
long snap_wall_rise_count();  // frames whose rise up a wall was cut (snap.cpp)
struct SnapWallRise {
    const void* body;
    float pos[3];  // the body's frame-start position
    float snap, lift, dt;
    unsigned long long ms;
};
unsigned snap_wall_rise_events(SnapWallRise* out, unsigned max);  // newest first
// FixStepUp's redone window (stepup.cpp): the next snap of BODY ends one WINDOW_DT frame that replaces its last
// REPLACED frames (the step-down reach counts it as one 30 FPS frame).
void snap_redo_begin(const void* body, float window_dt, unsigned replaced);
void snap_redo_end();
void snap_set_enabled(bool on);
bool snap_enabled();
// The controller's wrapper (stepup.cpp) around each body's frame: BEGIN before the move with the frame's own time
// step and the body's position (the reach for the frame, and the retail clock), END after it with the position the
// move left it at (the ground test one retail frame ahead).
void snap_frame_begin(const void* body, float dt, const float* pos);
void snap_frame_end(const void* body, float dt, const float* pos);
void snap_clock_counts(long* lookaheads, long* dooms, long* held);
// The landing carry (a body that lands before its retail frame's end keeps its speed over the ground up to the
// boundary) and the jump's own retail frame: on with the retail clock; off for comparisons.
void snap_set_carry(bool on);
// The ladder-exit cap also on unlifted frames that found ground (the rule up to 3.2.0; comparisons only).
void snap_set_cap_found(bool on);
// The retail clock's velocity rules for bodies other than the local player's: 0 none (the default), 2 all (the rule
// of the 3.2.0 test builds; comparisons only).
void snap_set_other_bodies(int mode);
int snap_other_bodies();
bool snap_cap_found();
void snap_carry_counts(long* landings, long* frames, long* jumps, long* ended, long* deferred);
// Comparisons (RemoteControl `stepdown N`): 0 off, 1 the retail clock (the default), 2 the rule of 2.0.0 to 3.1.0,
// 3 the exact 1/30 s sliding window alone.
void snap_set_mode(int mode);
int snap_mode();
// Last snap call for a body (for the trace): proxy height minus frame-start height, the factor
// applied, whether the lift ran, and a running call count.
bool snap_debug(const void* body, float* dy, float* factor, int* lifted, unsigned* calls);
// The retail clock's record for a body, as text (RemoteControl `gstate`).
int snap_debug_state(const void* body, char* out, size_t size);
