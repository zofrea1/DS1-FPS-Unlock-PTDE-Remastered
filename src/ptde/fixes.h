#pragma once

// Per-frame constants in the game's code that were tuned for a fixed 30 FPS, made
// frame-rate independent. Each fix retargets the 32-bit address operand of one load so it
// reads a value this module recomputes every frame from the measured frame time:
//
//   slide gravity   1.0  per frame      -> scaled by dt * 30
//   slide friction  0.65 per frame      -> 0.65 ^ (dt * 30)
//   air damping     0.95 per frame      -> 0.95 ^ (dt * 30)
//   timers          + or - 1/30 / frame -> dt
//   smoothing       lerp factor 1/30    -> 1 - (1 - 1/30) ^ (dt * 30)
//   HUD gauges      |gap| * 0.5 and 1.0 per frame -> 1 - 0.5 ^ (dt * 30) and dt * 30
//   graze check     |delta| * 30 < 1    -> |delta| / dt < 1; 0.8 / 1.2 per frame -> ^ (dt * 30)
//   item glow fade  [+0x18] / 60 / frame -> [+0x18] * dt / 2 (timers group)
//   velocities      delta * 30          -> delta / dt (3D sound); the ragdoll driver's pull keeps its 30 per
//                                          second, min(30, 1 / dt) (see the site table)
//   copied step     the 1/30 step copied into settings -> a fixed 1/30 (always on)
//
// At exactly 30 FPS every value equals the game's original constant.
struct FixFlags {
    bool slide = true;    // slope gravity and ground friction of the movement controller
    bool damping = true;  // airborne horizontal momentum decay
    bool timers = true;   // per-frame 1/30 second timers (fades, countdowns)
    bool smoothing = true;  // per-frame 1/30 interpolation factor
    bool ui = true;         // HUD gauge fill speed (HP, stamina, boss and enemy bars)
    bool graze = true;      // walk-speed multiplier that slows the character when its per-frame movement is small
    bool velocity = true;   // velocities from one frame's movement times 30 (powered ragdoll, 3D sound)
};

bool fixes_install(const FixFlags& flags);

// Frame time passed to the last fixes_update, in seconds.
double fixes_last_dt();
// The slope gravity, slide friction and air damping the movement controller reads for the next body: 0 the frame's
// own share, 1 one whole 30 FPS frame's, 2 none (FixStepDown's retail clock, snap.cpp).
void fixes_velocity_step(int kind);

// Called on the render thread at every frame boundary with the frame time in seconds.
void fixes_update(double dt);

// Ctrl+1..7, Ctrl+9 and Ctrl+0 (foot IK) toggle the groups at run time (diagnostic; INI Trace = true).
void fixes_poll_hotkeys();
