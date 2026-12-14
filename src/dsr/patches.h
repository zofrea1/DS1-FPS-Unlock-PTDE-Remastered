#pragma once

#include <string>

// Installs the framerate patches. The game executable on disk is not modified.
// Returns false when this executable is not the supported build.
bool patches_apply();

// SkipIntro and StartOffline alone (FPSUnlock off): recognizes the executable, waits for the game window and
// swaps the boot flow's step-table entries. patches_apply does the same as part of its install.
bool boot_flow_apply();

// FixStepDown's rule (the diagnostics build's `stepdown N`): 1 the retail clock (the default), 2 the rule of 1.8.0
// to 3.1.0, 3 the exact sliding window alone; -1 only reads. COUNTS gets the retail clock's ground tests asked one
// frame ahead, the ones that found no ground, and the frames held level.
int step_down_mode(int set, long counts[3]);
// Diagnostics: the landing carry and its companions (the jump's retail frame, the held velocity's chains, in the
// air from a retail frame's start) off (0) / on (1), any other value only reports; counts: landings carried,
// frames moved at a landing's speed, jumps that started a retail frame, frames kept out of the air.
int land_carry(int set, long counts[4]);
// Diagnostics: how many sprint stamina ticks FixStaminaTick has carried the leftover of.
long stamina_tick_count();
// Diagnostics: FixGhosts' samples so far (replay samples played, replay samples recorded, network samples taken);
// false when FixGhosts is not in.
bool ghost_sample_counts(long counts[3]);
// Diagnostics: FixStepDown's ladder-exit cap also on flagged frames that found ground (1, the rule up to 3.2.0) or
// only on put-backs (0, the default); any other value only reads.
int snap_cap_found(int set);
// Diagnostics: BODY (a character's physics body) is put at POS, its physics proxy included, by its own update for
// the next FRAMES frames.
void harness_teleport(const void* body, const float* pos, int frames);

// The ground snap's last decision for a physics body (for the trace): whether the lift happened and
// the factor the ladder-exit cap applied to the snap. False when the body has no record.
bool ground_snap_debug(const void* phys, float* factor, int* lifted);

// The follow camera's state right after its last update (for the trace): the step it got, the yaw/pitch
// blend weight it used (+0x23C), the look-at boost (+0x130) and its hold timer (+0x134), yaw and pitch,
// the camera position (+0x100), the lock-on target point (+0x250) and whether it is locked on (+0x260).
struct CameraTrace {
    float step = 0.0f;
    float weight = 0.0f;
    float boost = 0.0f;
    float boost_hold = 0.0f;
    float yaw = 0.0f;
    float pitch = 0.0f;
    float pos[3] = {0.0f, 0.0f, 0.0f};
    float target[3] = {0.0f, 0.0f, 0.0f};
    int locked = -1;
    const void* chr = nullptr;  // the character the camera follows (the update's third argument)
};
bool camera_trace(CameraTrace* out);
// Diagnostics (harness `camrec SECONDS NAME`): the follow camera after each update for `seconds`, to `path` (CSV).
void camera_record(double seconds, const std::wstring& path);

// The sprint graze check (fn 0x379B10) as seen since the last call for this move control (for the trace):
// how many times it ran, and for the first two runs the caller (RVA of the return address), the thread,
// the speed it was about to test (body movement / frame time) and the multiplier it started from.
struct GrazeTrace {
    unsigned calls = 0;
    unsigned caller[2] = {0, 0};
    unsigned thread[2] = {0, 0};
    float speed[2] = {-1.0f, -1.0f};
    float mul[2] = {-1.0f, -1.0f};
};
bool graze_trace_take(const void* mc, GrazeTrace* out);
