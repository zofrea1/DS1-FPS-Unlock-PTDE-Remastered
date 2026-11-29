#include "snap.h"

#include "fixes.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {

// The movement controller's frame (fn 0xEC08B0) is: lift the physics proxy by the step
// height (setPosition at 0xEC09BA), move it, then put it back down by adding [body+0xB4]
// (-0.3) to its height (the load at 0xEC0AF8). When the lift is skipped, as at the bottom of
// a ladder slide, the -0.3 is still applied, so the body is pulled down 0.3 through the
// floor on every frame of the exit until it finds a lower one: one frame at 30 FPS, many at
// high rates. The loaded operand is scaled here so an unbalanced frame is capped at the one
// retail frame's worth (0.3) per episode, spread over frames by dt*30.
//
// Only a put-back is capped, never a snap onto ground. The -0.3 is what the ground test (0xEBF940) writes to
// [body+0xB4] when it finds no ground: minus the step height, the lift put back. When it finds ground it writes the
// way down to that ground instead, and the game skips the lift on its own wherever its stair probe (0xEBF3C0, which
// returns the step height for the frame) answers 0, as it does on steep ground: walking up or down a slope of about
// 30 degrees or more, every frame is unlifted and its snap is the few centimetres onto the slope. Up to 3.2.0 those
// frames were capped too, so after the first one of a walk no snap was applied at all, at any frame rate: the body
// was no longer held onto the slope, slid back down the hollow branch to Ash Lake's Great Magic Barrier (it climbs it
// at 30 and 120 FPS with the fix off) and left the ground walking down steep paths (user report 2026-11-28). So a
// frame whose ground test found ground ([body+0x32], stored at 0xEC0AE9 before the load) keeps the game's snap and
// ends the episode, as a lifted frame does.
//
// Whether a frame was balanced is recorded exactly: a stub in front of the lift's setPosition
// call notes which body was lifted; the snap site reads and clears that note.
constexpr uint32_t kLiftCall = 0x00EC09BA;   // call 0x8F2380 (proxy setPosition, lifted)
constexpr uint32_t kSetPosition = 0x008F2380;
constexpr uint32_t kSite = 0x00EC0AF8;       // movss xmm1, [ebx+0xB4]
constexpr uint32_t kReturn = 0x00EC0B00;

constexpr float kStep = 0.3f;
constexpr float kCap = 0.3f;

struct Episode {
    const void* body = nullptr;
    float applied = 0.0f;
    ULONGLONG last_ms = 0;
};
Episode g_episodes[16];
volatile long g_capped = 0;
volatile long g_enabled = 1;
volatile long g_cap_found = 0;  // 1: cap unlifted frames that found ground too (the rule up to 3.2.0, RemoteControl `snapcap`)
volatile long g_wall_rise = 0;  // frames whose rise up a wall was put back (see snap_factor)
// The last wall rises put back (RemoteControl `wallrise`): which body, where, the snap and lift, the frame time.
SnapWallRise g_wall_events[64];
volatile long g_wall_seen_off = 0;  // the same frames while switched off (logged only)

// Ground snap reach. Each frame the body is lifted by the step height [body+0xD4] (0.3), moved,
// then a sphere is cast down from the lifted position and the body is put onto ground it finds within reach;
// [body+0x208] (0.4) is that reach, the most the body can be pulled down below where its move left it in one
// frame (the same value times 0.8 is the cast sphere's radius). At 30 FPS that is also a rate limit: a surface
// that drops away by more than 0.4 in one 1/30 s frame (12 m/s) lets the body leave it. At 120 FPS the surface
// drops 1/4 as much per frame, so the body stays glued to a sloped lip and rides it down at up to 0.4 per frame
// (a boost of over a metre in three frames). The retail rule is "the snap pulls at most 0.4 over one 1/30 s
// frame", so for each frame the reach is 0.4 minus what the snap pulled over the part of the last 1/30 s that
// the frame does not cover itself.
//
// That window is exact: its length is 1/30 s minus the frame's own time step, and the oldest frame that falls
// partly inside it counts by the part inside. So the limit is 12 m/s at any frame rate, also at rates that do
// not divide 30 (2.0.0 to 3.1.0 counted whole frames, to the nearest, with a tolerance of 1.2: 14.4 m/s at 60,
// 120 and 240 FPS, but 16 at 40 and 100, 17.3 at 72, and between 10.8 and 21.6 at 45). The time step is the
// frame's own when the controller's wrapper (stepup.cpp) hands it over before the move (snap_prepare); the reach
// written after a frame's snap, for a frame as long as that one, stands when it does not.
//
// The retail clock (the default since 3.2.0). A rate limit alone still lets a body follow the ground on every
// frame, and that is not what 30 FPS does at an edge. The cast sphere (radius 0.32) rounds every edge into a lip
// it can ride down, and the 30 FPS game samples that lip once per 1/30 s frame: the body is dragged down only as
// far as its last sample on the lip, and at the next it is in the air, one whole frame's move further out, at the
// height of that last sample. A body that checks every frame rides the lip to its very end first. Measured off
// the Firelink nest's edge (2026-11-26): dragged down 0.17 m at a walk, 0.075 m at a run and 0.07 m in a roll at
// 30 FPS, against 0.31, 0.17 and 0.18 m at 120 FPS with the reach rule alone, and 0.24 m lower 0.3 s later at a
// walk. So each body keeps the 30 FPS game's frame boundaries (a clock of its own), and at each boundary the
// game's own ground test (0xEBF940, run on a copy of the body so nothing of the body changes) is asked where
// the next boundary's move will put it, one retail frame ahead along this frame's movement:
//   * ground within reach there: the frames up to that boundary follow the ground with the retail reach, counted
//     from the height at the last boundary (0.4 per retail frame, the game's own rule and the same 12 m/s);
//   * none: the 30 FPS body would stay at this height for the whole frame and be in the air at its end. The
//     frames up to the boundary are held level (the snap only puts the lift back) and stay on the ground: their
//     cast sphere and reach are made large enough to keep touching the ground left behind. The boundary's frame
//     then runs the game's own test from that height.
// The boundary's frame itself ends a little off the point the test was asked about (the body's speed changes
// on a lip) and casts from where the frames in between left it, lower than the 30 FPS body would be. Where that
// makes it miss the last of a lip the test found, it lands on the test's ground: its cast is the held frames'
// large one and the snap puts it at the height found.
// The sphere's radius no longer follows a reduced reach (a stub at the radius's load, 0xEBF98C).
//
// The fall that follows is a 30 FPS one too. The velocity function (0xEC0BB0, once per body before its move)
// works in whole frames: on the ground the body's downward speed is one frame of gravity (0.33 m/s at 30 FPS,
// 0.08 at 120), and that is the speed a fall starts with; in the air it adds a frame of gravity and takes 5% off
// the horizontal speed, then moves the whole frame with the result, so a 30 FPS fall is ahead of the same fall
// in smaller steps by half a frame's gain in speed. Measured: 0.17 s after leaving the nest's edge at the same
// point the body was 0.29 m lower at 30 FPS and 0.21 m at 120. So with the clock a body's velocity is worked out
// as at 30 FPS: gravity, air damping, slope gravity and slide friction act once per retail frame, in the frame
// that opens it, with their 30 FPS amounts, and the frames up to the boundary keep that velocity; on the ground
// the downward speed is the 30 FPS frame's on every frame.
//
// The frame a body lands in is a whole 30 FPS frame too (3.2.0). The game decides that a body has landed after
// the frame's move: a falling or jumping body moves the whole frame at the speed it carries, its move sliding
// along the ground once it touches, and then stands. In smaller steps it stood from the step that touched, and
// the steps after it moved at the ground's speed (the landing's own, about none): the body stopped short by the
// rest of the 30 FPS frame, 0.13 m on average at the jump's 7.8 m/s and up to 0.26 m. A running jump on level
// ground has no fall to end it: its gravity comes back 0.3 s into the animation, the frame that reaches that
// moves on at the jump's speed and lands at its end. Measured from where the jump starts (2026-11-27): 2.56 m in
// the unmodded game, 2.35 m at 240 FPS and 2.41 m at 120. So a body that lands before its retail frame's end
// keeps the speed over the ground it landed with for the frames up to the boundary (the landing carry); and a
// jump starts a retail frame, as it does at 30 FPS where it can only start on one: the frame before the one its
// flags come on in is the frame's first (the animation starts there, a frame ahead of its events).
//
// A jump's held velocity is two frames old. Out of the air, a body in a jump ([+0x1CF]) takes the velocity kept at
// [+0xC0] and adds a frame of gravity (scaled by the jump's own gravity curve, [+0x1C4]); [+0xC0] is then set to
// the velocity the body has now, which is the one of the frame before. So the velocity of frame n is that of
// frame n-2 plus gravity: two chains that take turns, each gaining gravity every other frame, and a jump's fall
// builds up at half the rate one chain would (30 FPS, a jump down a slope: -0.05, -0.11, -0.22, -0.33, -0.49,
// -0.65 m/s over the six frames of the gravity curve). With the retail clock's gravity (once per retail frame,
// in the frame that opens it) the frames that open a retail frame are all on one chain at 60, 120 and 240 FPS:
// that chain took all the gravity and the other none, the body moved with them in turn, and when it left the
// ground it kept whichever was current (falling at 1.14 m/s at 120 FPS and at none at 240 where 30 FPS has
// 0.65; it landed a frame early at 120 and three late at 240). So the chains are kept per retail frame: the
// frames of a retail frame all move with the velocity its first frame was given, and that frame is given the
// velocity the body had at the end of the retail frame before the last.
//
// The pull is the part of the snap below the body's moved position: the snap minus the lift (the lift
// only puts back what was added before the move). The body's own movement down a slope is not a pull:
// the reach limits only how far the ground may fall away under a frame's move. Up to 1.7.0 the whole
// descent of the frame was counted, so on a slide, which carries the body down the slope with its own
// speed, the slide used up the reach. The reach fell to its floor, the small gap a sideways or downhill
// step opens on the slope was then out of reach, and the character was let go: airborne, its speed
// clamped to 6 u/s horizontally and the slide speed braked, so a steered slide crawled down the slope.
constexpr uint32_t kReachOffset = 0x208;

// Recent frames kept per body: one 1/30 s frame is 34 frames at 1000 FPS, and the history leaves room
// for frames shorter than the MaxFPS one. Up to 1.7.0 it held 8 frames, so above about 255 FPS the
// window covered less than 1/30 s and the snap could pull the body down faster than the retail rate.
constexpr unsigned kDropFrames = 64;

struct GroundState {
    const void* body = nullptr;
    float base = 0.0f;
    float written = -1.0f;
    float drop[kDropFrames] = {};     // the snap's pull per recent frame (>= 0), newest at (head - 1)
    float drop_dt[kDropFrames] = {};  // that frame's time
    unsigned head = 0;
    ULONGLONG last_ms = 0;
    // The retail clock (mode 1).
    float clock = 0.0f;        // time since the body's last 30 FPS frame boundary
    float since_tick = 0.0f;   // the snap's pull since then
    bool tick = false;         // the frame being moved closes a 30 FPS frame
    bool doomed = false;       // the 30 FPS frame under way ends in the air: hold level until its boundary
    float hold_reach = 0.0f;   // the reach (and sphere) of the held frames
    float start[3] = {};       // the body's position before the frame's move
    bool found = false;        // the last ground test ahead found ground: at found_at (x, z), height found_y
    float found_at[2] = {};
    float found_y = 0.0f;
    float found_normal[4] = {};  // ... with this ground normal ([body+0x170]) and steep-slope flag ([body+0x33])
    uint8_t found_steep = 0;
    bool landing = false;      // the frame being moved lands on that ground
    bool clocked = false;      // the velocity hook already advanced the clock for the frame being moved
    bool opened = true;        // the frame before closed a retail frame: this one opens the next
    // The landing carry.
    bool air = false;          // the frame being moved started with a carried velocity (in the air, in a jump)
    float air_v[2] = {};       // ... this fast over the ground (x, z)
    bool carry = false;        // landed before the retail frame's end: the frames up to the boundary keep carry_v
    float carry_v[2] = {};
    bool held = false;         // [body+0x1CF] at the frame before (its rise starts a retail frame)
    bool vel_seen = false;     // the velocity hook ran for the frame being moved, and found its velocity
    bool vel_carried = false;  // ... a carried one (the flags are the game's at that point, not after it)
    // The held velocity's two chains, per retail frame.
    bool frame_open = false;   // the frame being moved opens a retail frame
    float frame_v[4] = {};     // the velocity that frame was given (the retail frame's)
    float end_v[2][4] = {};    // the velocity at the end of the last retail frame [0] and of the one before [1]
    unsigned ends = 0;         // retail frames ended since the slot was taken
    bool air_open = false;     // the body was in the air ([+0x1CC]) when its retail frame opened
};
constexpr size_t kGroundSlots = 256;
GroundState g_ground[kGroundSlots];

GroundState* ground_slot(const void* body, ULONGLONG now) {
    const size_t start = ((reinterpret_cast<uintptr_t>(body) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 32; ++n) {
        GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        if (s.body == body) return &s;
        if (!s.body || now - s.last_ms > 60000) {
            s = GroundState();
            s.body = body;
            s.last_ms = now;
            return &s;
        }
    }
    return nullptr;
}

// A redone 1/30 s window (FixStepUp, stepup.cpp): the body's last frames are moved again as one 30 FPS frame from
// where the window started. The snap of that move is recorded as one frame of the window's length and the frames it
// replaces stop counting, so the reach is the retail one for it and for the frames after it.
struct Redo {
    const void* body = nullptr;
    float dt = 0.0f;
    unsigned replaced = 0;
};
Redo g_redo;

// 1 the retail clock (the default), 2 the rule of 2.0.0 to 3.1.0 (whole frames, tolerance 1.2), 3 the exact
// sliding window alone (2 and 3 for comparisons).
volatile long g_reach_mode = 1;
volatile long g_wrapped = 0;     // the controller's wrapper calls snap_frame_begin / snap_frame_end
volatile long g_lookaheads = 0;  // ground tests asked one retail frame ahead
volatile long g_dooms = 0;       // of those, the ones that found no ground
volatile long g_held = 0;        // frames held level
volatile long g_carry = 1;        // the landing carry and the jump's retail frame (RemoteControl landcarry)
volatile long g_carries = 0;      // landings carried to their boundary
volatile long g_carried = 0;      // frames moved at a landing's speed
volatile long g_jump_frames = 0;  // jumps that started a retail frame
volatile long g_carry_ended[3] = {};  // carries ended early: in the air again, on a ladder, other
volatile long g_air_deferred = 0;     // frames kept out of the air until their retail frame's end
// For the radius stub: the body being moved and the reach its cast sphere is made from.
const void* g_radius_body = nullptr;
float g_radius_reach = 0.4f;
const void* g_hold_body = nullptr;  // the body whose frame is held level
const void* g_land_body = nullptr;  // the body whose boundary frame lands at g_land_y
float g_land_y = 0.0f;
volatile long g_landed = 0;
constexpr float kFrame30 = 1.0f / 30.0f;
constexpr uint32_t kGroundSnap = 0x00EBF940;  // the ground test: ecx = body, eax = the moved, lifted position
constexpr uint32_t kRadiusSite = 0x00EBF98C;  // movss xmm0,[edi+0x208] (the cast sphere's radius = it * 0.8)
constexpr uint32_t kRadiusReturn = 0x00EBF994;
constexpr uint32_t kVelocityCall = 0x00EC3B92;   // call 0xEC0BB0 (edi = body; out, movement, step info)
constexpr uint32_t kVelocity = 0x00EC0BB0;
constexpr uint32_t kGravityDtSite = 0x00EC1916;  // movss xmm0,[ebx+8] (the time step gravity is multiplied by)
constexpr uint32_t kGravityDtReturn = 0x00EC191B;
volatile long g_velocity_hooked = 0;
float g_gravity_dt = kFrame30;  // what the patched load reads: set per body by velocity_begin

// Advances BODY's retail clock by one frame DT long: true when that frame closes a retail frame.
void clock_advance(GroundState* st, float dt) {
    if (!(dt < kFrame30 * 0.999f)) {
        st->clock = 0.0f;
        st->tick = true;
        return;
    }
    st->clock += dt;
    st->tick = st->clock >= kFrame30 - 0.5f * dt;
    if (st->tick) {
        st->clock -= kFrame30;
        if (st->clock > dt || st->clock < -dt) st->clock = 0.0f;
    }
}

// A velocity the function carries over from the frame before: in the air [+0x1CC], in a jump or a held fall
// [+0x1CF], [+0x55] without ground under it.
bool carried_velocity(const uint8_t* body) {
    return body[0x1CC] == 1 || body[0x1CF] != 0 || (body[0x55] != 0 && body[0x32] == 0);
}

// The local player's physics body ([[[[WorldChrMan] + 4]] + 0x28] + 0x1C), or nullptr.
const void* local_player_body() {
    __try {
        const uint32_t wcm = *reinterpret_cast<const uint32_t*>(0x0137DC70);
        if (!wcm) return nullptr;
        const uint32_t first = *reinterpret_cast<const uint32_t*>(wcm + 4);
        if (!first) return nullptr;
        const uint32_t chr = *reinterpret_cast<const uint32_t*>(first);
        if (!chr) return nullptr;
        const uint32_t ctrl = *reinterpret_cast<const uint32_t*>(chr + 0x28);
        if (!ctrl) return nullptr;
        return reinterpret_cast<const void*>(*reinterpret_cast<const uint32_t*>(ctrl + 0x1C));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The velocity rules below (the retail frame's gravity and per-frame terms, the air and the jump on the retail
// clock, the held velocity's chains, the landing carry) are for the local player's body. Every other body works its
// velocity out as the game does, each frame for itself (as up to 3.1.0), and keeps the ledge rules. The chains
// replace the velocity the game keeps at [+0xC0], which it takes as the body's velocity while [+0x1CF] is set. The
// game sets that flag for a jump, and also for a character another game moves (0xE69970: [chr+0x1FD] bit 0x40):
// every enemy in a co-op session has it at some point, and it stays set until the body lands (0xEC037E). For such a
// body the chains held the velocity of a copy that stood still, zero, and fed it back each frame, so the enemy never
// moved again in either game (its animations played on the spot; user report 2026-11-28, Prepare to Co-op 2.8.0
// test builds; the solo game was not affected). 2 (RemoteControl `npcvel`): every body as before (comparisons).
volatile long g_other_bodies = 0;

// Before a body's velocity is worked out (the stub in front of the call at 0xEC3B92).
void __cdecl velocity_begin(const uint8_t* body, const uint8_t* info) {
    float dt = 0.0f;
    std::memcpy(&dt, info + 8, sizeof(dt));
    g_gravity_dt = dt;
    if (!g_enabled || g_reach_mode != 1 || !g_wrapped || !(dt > 0.0f) || !(dt < kFrame30 * 0.999f)) {
        fixes_velocity_step(0);
        return;
    }
    GroundState* st = ground_slot(body, GetTickCount64());
    if (!st) {
        fixes_velocity_step(0);
        return;
    }
    if (g_other_bodies != 2 && body != local_player_body()) {
        st->vel_seen = false;
        st->carry = false;
        st->air = false;
        fixes_velocity_step(0);
        return;
    }
    // In the air from a retail frame's start. The character's update makes [+0x1CC] from what the last move
    // found (no ground: [+0x32] clear), one frame after it: the 30 FPS frame that loses the ground still moves
    // whole as it began, and the next one is the first in the air (its speed over the ground cut to 6 m/s an
    // axis and damped). In smaller steps that came a step after the ground was lost: a jump down a slope fell
    // to 6 m/s seven eighths of a 30 FPS frame early at 240 FPS (0.05 m of its length).
    if (g_carry && !st->opened && body[0x1CC] == 1 && !st->air_open) {
        const_cast<uint8_t*>(body)[0x1CC] = 0;
        InterlockedIncrement(&g_air_deferred);
    }
    if (st->opened) st->air_open = body[0x1CC] == 1;
    st->vel_seen = true;
    st->vel_carried = carried_velocity(body);
    // A jump starts a retail frame: its flags come on one frame after its animation started, so the frame before
    // this one was the retail frame's first. (Only from the ground and out of a held frame: a body an edge is
    // letting go of keeps the clock its release goes by.)
    const bool held = body[0x1CF] != 0;
    if (g_carry && held && !st->held && body[0x1CD] == 1 && !st->doomed && !st->carry) {
        st->clock = dt;
        st->opened = false;
        st->since_tick = 0.0f;
        st->found = false;
        InterlockedIncrement(&g_jump_frames);
    }
    st->held = held;
    const bool opens = st->opened;
    clock_advance(st, dt);
    st->clocked = true;
    st->opened = st->tick;
    fixes_velocity_step(opens ? 1 : 2);
    // A carried velocity adds a 30 FPS frame of gravity once per retail frame. One the function builds anew every
    // frame (on the ground) gets that frame of gravity every time, as at 30 FPS.
    g_gravity_dt = st->vel_carried ? (opens ? kFrame30 : 0.0f) : kFrame30;
    st->frame_open = opens;
    // A held velocity out of the air (the function takes [+0xC0] as it is): the retail frame's own on its later
    // frames, the one from the end of the retail frame before the last on its first.
    if (g_carry && st->vel_carried && body[0x1CC] != 1 && body[0x1D0] == 0 && body[0x1CE] == 0 && st->ends >= 2) {
        std::memcpy(const_cast<uint8_t*>(body) + 0xC0, opens ? st->end_v[1] : st->frame_v, sizeof(st->frame_v));
    }
}

// The reach for a frame DT long that follows the recorded ones: the retail reach minus the snap's pull over the
// 1/30 s that ends with that frame, less the frame itself.
float reach_allowed(const GroundState* state, float dt) {
    float recent = 0.0f;
    float tolerance = 1.0f;
    if (g_reach_mode == 2) {
        tolerance = 1.2f;
        if (dt > 0.0f) {
            const float span = 1.0f / 30.0f - 0.5f * dt;
            float covered = 0.0f;
            for (unsigned i = 0; i < kDropFrames; ++i) {
                const unsigned at = (state->head - 1 - i) % kDropFrames;
                covered += state->drop_dt[at];
                if (covered > span) break;
                recent += state->drop[at];
            }
        }
    } else if (dt > 0.0f) {
        const float window = 1.0f / 30.0f - dt;
        float covered = 0.0f;
        for (unsigned i = 0; i < kDropFrames && covered < window; ++i) {
            const unsigned at = (state->head - 1 - i) % kDropFrames;
            const float d = state->drop_dt[at];
            if (!(d > 0.0f)) continue;  // a frame a redone window replaced, or none yet
            if (covered + d <= window) {
                recent += state->drop[at];
            } else {
                recent += state->drop[at] * ((window - covered) / d);
            }
            covered += d;
        }
    }
    float allowed = state->base * tolerance - recent;
    if (allowed > state->base) allowed = state->base;
    const float floor_reach = state->base * 0.05f;
    if (allowed < floor_reach) allowed = floor_reach;
    return allowed;
}

void reach_write(GroundState* state, const void* body, float dt) {
    auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(body)) + kReachOffset);
    const float current = *reach;
    if (current != state->written) {
        state->base = current;  // the game (re)wrote it: that is the retail value
    }
    if (!(state->base > 0.0f) || state->base > 4.0f) return;  // not the value we expect
    state->written = reach_allowed(state, dt);
    *reach = state->written;
}

// `snap` is the vertical offset applied to the moved proxy, `lift` how far the proxy was raised before the
// move (0 when the lift was skipped).
void ground_reach_step(const void* body, float dt, float snap, float lift) {
    const ULONGLONG now = GetTickCount64();
    GroundState* state = ground_slot(body, now);
    if (!state) return;
    const float pull = -snap - lift;  // how far below the moved (unlifted) position the snap puts the body
    if (g_redo.body == body) {
        for (unsigned i = 0; i < g_redo.replaced && i < kDropFrames; ++i) {
            const unsigned at = (state->head - 1 - i) % kDropFrames;
            state->drop[at] = 0.0f;
            state->drop_dt[at] = 0.0f;
        }
        dt = g_redo.dt;
    }
    state->last_ms = now;
    state->drop[state->head % kDropFrames] = pull > 0.0f ? pull : 0.0f;
    state->drop_dt[state->head % kDropFrames] = dt;
    state->head++;
    if (pull > 0.0f) state->since_tick += pull;

    // The reach for a next frame as long as this one. With the controller's wrapper in place it is written again
    // before that frame's move, from the frame's own time step (snap_frame_begin).
    if (!(g_wrapped && g_reach_mode == 1)) reach_write(state, body, dt);
}

// The game's own ground test for BODY at the lifted position P, on a copy of the body: true when it would stand on
// ground there (within the retail reach BASE).
__declspec(noinline) bool ground_test_call(uint8_t* copy, const float* p) {
    const uint32_t fn = kGroundSnap;
    __asm {
        mov eax, p
        mov ecx, copy
        call fn
    }
    return copy[0x1CD] == 1;
}

// REACH is the reach the test allows, RADIUS_REACH the reach its cast sphere is made from (the retail one).
bool ground_ahead(const uint8_t* body, const float* p, float reach, float radius_reach, float* ground_y = nullptr,
                  float* normal = nullptr, uint8_t* steep = nullptr) {
    alignas(16) static uint8_t copy[0x300];
    alignas(16) float at[4] = {p[0], p[1], p[2], 1.0f};
    std::memcpy(copy, body, 0x260);
    std::memcpy(copy + kReachOffset, &reach, sizeof(reach));
    copy[0x1CD] = 0;
    const void* was_body = g_radius_body;
    const float was_reach = g_radius_reach;
    g_radius_body = copy;
    g_radius_reach = radius_reach;
    const bool on = ground_test_call(copy, at);
    g_radius_body = was_body;
    g_radius_reach = was_reach;
    if (on && ground_y) {
        float snap = 0.0f;
        std::memcpy(&snap, copy + 0xB4, sizeof(snap));
        *ground_y = p[1] + snap;
    }
    if (on && normal) std::memcpy(normal, copy + 0x170, sizeof(float) * 4);
    if (on && steep) *steep = copy[0x33];
    return on;
}

// With the fix switched off (Ctrl+6) the reach goes back to the game's value, so the comparison is with
// the game's own snap and not with whatever reach the fix last wrote.
void ground_reach_restore(const void* body) {
    const size_t start = ((reinterpret_cast<uintptr_t>(body) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 32; ++n) {
        GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        if (s.body != body) continue;
        auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(body)) + kReachOffset);
        if (s.written >= 0.0f && *reach == s.written) *reach = s.base;
        s.written = -1.0f;
        return;
    }
}

// Written by the lift stub (machine code): slot (body >> 4) & 0xFF holds the body pointer, and the
// height the body was lifted to.
uint32_t g_lifted[256] = {};
uint32_t g_lifted_y[256] = {};

struct Debug {
    const void* body = nullptr;
    float dy = 0.0f;
    float factor = 1.0f;
    int lifted = 0;
    unsigned calls = 0;
};
Debug g_debug[64];

Debug* debug_slot(const void* body) {
    return &g_debug[(reinterpret_cast<uintptr_t>(body) >> 4) & 63];
}

float __cdecl snap_factor(const void* body, float proxy_y, float start_y) {
    const uint32_t key = (reinterpret_cast<uint32_t>(body) >> 4) & 0xFF;
    const bool lifted = g_lifted[key] == reinterpret_cast<uint32_t>(body);
    float lifted_y = start_y;
    if (lifted) std::memcpy(&lifted_y, &g_lifted_y[key], sizeof(lifted_y));
    g_lifted[key] = 0;
    const bool found = static_cast<const uint8_t*>(body)[0x32] != 0;  // this frame's ground test found ground
    float result = 1.0f;
    if (g_enabled && !lifted && (!found || g_cap_found)) {
        const float dt = static_cast<float>(fixes_last_dt());
        const ULONGLONG now = GetTickCount64();
        Episode* slot = nullptr;
        Episode* stale = &g_episodes[0];
        for (auto& e : g_episodes) {
            if (e.body == body) {
                slot = &e;
                break;
            }
            if (e.last_ms < stale->last_ms) stale = &e;
        }
        if (!slot) {
            slot = stale;
            slot->body = body;
            slot->applied = 0.0f;
        }
        if (now - slot->last_ms > 250) slot->applied = 0.0f;
        slot->last_ms = now;
        float factor = dt * 30.0f;
        if (factor > 1.0f) factor = 1.0f;
        const float remaining = kCap - slot->applied;
        if (remaining <= 0.0f) {
            InterlockedIncrement(&g_capped);
            factor = 0.0f;
        } else {
            if (kStep * factor > remaining) factor = remaining / kStep;
            slot->applied += kStep * factor;
        }
        result = factor;
    } else if (lifted || found) {
        for (auto& e : g_episodes) {
            if (e.body == body) e.applied = 0.0f;  // balanced or on the ground: the next put-back run is a new episode
        }
    }
    const float b4 = *reinterpret_cast<const float*>(static_cast<const uint8_t*>(body) + 0xB4);
    float snap = b4 * result;
    if (g_enabled) {
        const float lift = lifted && lifted_y > start_y ? lifted_y - start_y : 0.0f;
        // A snap at or above the lifted height: the ground probe (a sphere cast down from just above the lifted body)
        // started inside a wall beside it and reported "ground" at its start, so the frame's lift is not put back and
        // the body ends a step higher. It keeps doing so while the wall is there: a thief of the Lower Undead Burg's
        // door ambush (event 11010130), pressed against the wall by its door, was carried up 0.31 m a frame, 1 m in
        // its few frames at 30 FPS and 12-16 m at 120 (user report 2026-11-22). Real ground below never gives this
        // (a step up leaves the snap between -lift and 0), so above 30 FPS such a frame puts the lift back as if it
        // had found no ground. Keeping the 30 FPS share of the rise per frame was tried first: the rise lasted longer
        // at 120, and the thief then climbed the wall's ledges onto the door frame (3.3 m up instead of 1 m and back
        // down). At 30 FPS and below the game's own behaviour stays.
        const float dt = static_cast<float>(fixes_last_dt());
        if (lifted && lift > 0.0f && snap > 0.0005f && dt > 0.0f && dt * 30.0f < 0.999f) {
            const long n = InterlockedIncrement(&g_wall_rise);
            SnapWallRise& e = g_wall_events[static_cast<unsigned long>(n + g_wall_seen_off - 1) & 63];
            e.body = body;
            std::memcpy(e.pos, static_cast<const uint8_t*>(body) + 0x10, sizeof(e.pos));
            e.snap = snap;  // the game's snap, before it is put back
            e.lift = lift;
            e.dt = dt;
            e.ms = GetTickCount64();
            snap = -lift;
        }
        // A held frame (the retail clock): the 30 FPS body stays at its height until its frame ends.
        if (g_hold_body == body && lifted && lift > 0.0f) {
            snap = -lift;
            InterlockedIncrement(&g_held);
        }
        // A boundary frame that lands on the ground the test ahead found.
        if (g_land_body == body && lifted && lift > 0.0f) {
            const float want = g_land_y - proxy_y;
            if (want <= -lift && want > -lift - 1.0f) {
                snap = want;
                InterlockedIncrement(&g_landed);
            }
        }
        ground_reach_step(body, dt, snap, lift);
    } else {
        ground_reach_restore(body);
        // Switched off (comparisons): still log the frames the rule would have put back (`wallrise`), not counted.
        const float lift = lifted && lifted_y > start_y ? lifted_y - start_y : 0.0f;
        const float dt = static_cast<float>(fixes_last_dt());
        if (lifted && lift > 0.0f && snap > 0.0005f && dt > 0.0f && dt * 30.0f < 0.999f) {
            const long n = InterlockedIncrement(&g_wall_seen_off);
            SnapWallRise& e = g_wall_events[static_cast<unsigned long>(g_wall_rise + n - 1) & 63];
            e.body = body;
            std::memcpy(e.pos, static_cast<const uint8_t*>(body) + 0x10, sizeof(e.pos));
            e.snap = snap;
            e.lift = lift;
            e.dt = -dt;  // negative: logged with the fix off
            e.ms = GetTickCount64();
        }
    }
    Debug* d = debug_slot(body);
    d->body = body;
    d->dy = proxy_y - start_y;
    d->factor = result;
    d->lifted = lifted ? 1 : 0;
    ++d->calls;
    return snap;
}

}  // namespace

bool snap_install() {
    auto* site = reinterpret_cast<uint8_t*>(kSite);
    static const uint8_t kExpected[8] = {0xF3, 0x0F, 0x10, 0x8B, 0xB4, 0x00, 0x00, 0x00};
    if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        LOG_ERROR("Snap site %08X does not match this build. Not patching.", kSite);
        return false;
    }
    auto* call = reinterpret_cast<uint8_t*>(kLiftCall);
    int32_t call_rel = 0;
    std::memcpy(&call_rel, call + 1, 4);
    if (call[0] != 0xE8 || static_cast<uint32_t>(kLiftCall + 5 + call_rel) != kSetPosition) {
        LOG_ERROR("Lift call at %08X is not a call to %08X. Not patching.", kLiftCall, kSetPosition);
        return false;
    }
    auto* cave = static_cast<uint8_t*>(VirtualAlloc(nullptr, 0x400, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!cave) {
        LOG_ERROR("Could not allocate the snap cave (Win32=%lu)", GetLastError());
        return false;
    }
    uint8_t* p = cave;
    auto emit = [&](std::initializer_list<uint8_t> bytes) {
        for (uint8_t b : bytes) *p++ = b;
    };
    auto emit32 = [&](uint32_t v) {
        std::memcpy(p, &v, 4);
        p += 4;
    };

    // Lift stub: note the body and the height it is lifted to, then continue into setPosition (thiscall,
    // one argument: the lifted position).
    uint8_t* lift_stub = p;
    emit({0x50});                                      // push eax
    emit({0x52});                                      // push edx
    emit({0x89, 0xD8});                                // mov eax,ebx
    emit({0xC1, 0xE8, 0x04});                          // shr eax,4
    emit({0x25, 0xFF, 0x00, 0x00, 0x00});              // and eax,0xFF
    emit({0x89, 0x1C, 0x85});                          // mov [g_lifted + eax*4], ebx
    emit32(reinterpret_cast<uint32_t>(g_lifted));
    emit({0x8B, 0x54, 0x24, 0x0C});                    // mov edx,[esp+0xC]   (the argument: edx, eax, return address)
    emit({0x8B, 0x52, 0x04});                          // mov edx,[edx+4]     (lifted y)
    emit({0x89, 0x14, 0x85});                          // mov [g_lifted_y + eax*4], edx
    emit32(reinterpret_cast<uint32_t>(g_lifted_y));
    emit({0x5A});                                      // pop edx
    emit({0x58});                                      // pop eax
    emit({0xE9});                                      // jmp setPosition
    emit32(kSetPosition - (reinterpret_cast<uint32_t>(p) + 4));

    // Snap stub: xmm1 = snap_factor(body, proxy y, body y), the snap to apply ([ebx+0xB4] times the episode factor,
    // or the wall rise's share)
    uint8_t* snap_stub = p;
    emit({0x9C});                                      // pushfd
    emit({0x60});                                      // pushad
    emit({0x83, 0xEC, 0x10});                          // sub esp,0x10
    emit({0x0F, 0x11, 0x04, 0x24});                    // movups [esp],xmm0
    emit({0xF3, 0x0F, 0x10, 0x44, 0x24, 0x48});        // movss xmm0,[esp+0x48]    (proxy y = original [esp+0x14])
    emit({0x83, 0xEC, 0x0C});                          // sub esp,0xC
    emit({0xF3, 0x0F, 0x11, 0x44, 0x24, 0x04});        // movss [esp+4],xmm0       (arg 2: proxy y)
    emit({0x8B, 0x43, 0x14});                          // mov eax,[ebx+0x14]       (body y, the frame-start height)
    emit({0x89, 0x44, 0x24, 0x08});                    // mov [esp+8],eax          (arg 3)
    emit({0x89, 0x1C, 0x24});                          // mov [esp],ebx            (arg 1: body)
    emit({0xB8});                                      // mov eax, snap_factor
    emit32(reinterpret_cast<uint32_t>(&snap_factor));
    emit({0xFF, 0xD0});                                // call eax
    emit({0xD9, 0x1C, 0x24});                          // fstp dword [esp]
    emit({0xF3, 0x0F, 0x10, 0x0C, 0x24});              // movss xmm1,[esp]         (factor)
    emit({0x83, 0xC4, 0x0C});                          // add esp,0xC
    emit({0x0F, 0x10, 0x04, 0x24});                    // movups xmm0,[esp]
    emit({0x83, 0xC4, 0x10});                          // add esp,0x10
    emit({0x61});                                      // popad
    emit({0x9D});                                      // popfd
    emit({0xE9});                                      // jmp back
    emit32(kReturn - (reinterpret_cast<uint32_t>(p) + 4));
    // Radius stub: the cast sphere of the body being moved is made from g_radius_reach (the retail reach, or a
    // held frame's) and not from a reach the fix reduced; any other body's from its own [edi+0x208]. The flags
    // are kept: a compare before this load is used after it.
    uint8_t* radius_stub = p;
    emit({0x9C});                                      // pushfd
    emit({0x3B, 0x3D});                                // cmp edi,[g_radius_body]
    emit32(reinterpret_cast<uint32_t>(&g_radius_body));
    emit({0x75, 0x0E});                                // jne own
    emit({0x9D});                                      // popfd
    emit({0xF3, 0x0F, 0x10, 0x05});                    // movss xmm0,[g_radius_reach]
    emit32(reinterpret_cast<uint32_t>(&g_radius_reach));
    emit({0xE9});                                      // jmp back
    emit32(kRadiusReturn - (reinterpret_cast<uint32_t>(p) + 4));
    emit({0x9D});                                      // own: popfd
    emit({0xF3, 0x0F, 0x10, 0x87, 0x08, 0x02, 0x00, 0x00});  // movss xmm0,[edi+0x208]
    emit({0xE9});                                      // jmp back
    emit32(kRadiusReturn - (reinterpret_cast<uint32_t>(p) + 4));
    // Velocity stub: velocity_begin(body, step info) in front of the velocity function, every register kept (the
    // function takes its body in edi, and the caller's xmm registers may hold values).
    uint8_t* velocity_stub = p;
    emit({0x9C});                                      // pushfd
    emit({0x60});                                      // pushad
    emit({0x81, 0xEC, 0x80, 0x00, 0x00, 0x00});        // sub esp,0x80
    for (uint8_t i = 0; i < 8; ++i) {
        emit({0x0F, 0x11, static_cast<uint8_t>(0x44 | (i << 3)), 0x24, static_cast<uint8_t>(16 * i)});  // movups [esp+16i],xmm<i>
    }
    emit({0x8B, 0x84, 0x24, 0xB0, 0x00, 0x00, 0x00});  // mov eax,[esp+0xB0]  (the third argument: step info)
    emit({0x50});                                      // push eax
    emit({0x57});                                      // push edi            (body)
    emit({0xB8});                                      // mov eax, velocity_begin
    emit32(reinterpret_cast<uint32_t>(&velocity_begin));
    emit({0xFF, 0xD0});                                // call eax
    emit({0x83, 0xC4, 0x08});                          // add esp,8
    for (uint8_t i = 0; i < 8; ++i) {
        emit({0x0F, 0x10, static_cast<uint8_t>(0x44 | (i << 3)), 0x24, static_cast<uint8_t>(16 * i)});  // movups xmm<i>,[esp+16i]
    }
    emit({0x81, 0xC4, 0x80, 0x00, 0x00, 0x00});        // add esp,0x80
    emit({0x61});                                      // popad
    emit({0x9D});                                      // popfd
    emit({0xE9});                                      // jmp the velocity function
    emit32(kVelocity - (reinterpret_cast<uint32_t>(p) + 4));
    // Gravity time step stub: movss xmm0,[g_gravity_dt] in place of [ebx+8].
    uint8_t* gravity_stub = p;
    emit({0xF3, 0x0F, 0x10, 0x05});
    emit32(reinterpret_cast<uint32_t>(&g_gravity_dt));
    emit({0xE9});
    emit32(kGravityDtReturn - (reinterpret_cast<uint32_t>(p) + 4));
    FlushInstructionCache(GetCurrentProcess(), cave, 0x400);

    DWORD old = 0;
    {
        auto* vcall = reinterpret_cast<uint8_t*>(kVelocityCall);
        auto* gsite = reinterpret_cast<uint8_t*>(kGravityDtSite);
        int32_t vrel = 0;
        std::memcpy(&vrel, vcall + 1, 4);
        static const uint8_t kGravityExpected[5] = {0xF3, 0x0F, 0x10, 0x43, 0x08};
        DWORD o1 = 0, o2 = 0, back = 0;
        if (vcall[0] == 0xE8 && static_cast<uint32_t>(kVelocityCall + 5 + vrel) == kVelocity &&
            std::memcmp(gsite, kGravityExpected, sizeof(kGravityExpected)) == 0 &&
            VirtualProtect(vcall, 5, PAGE_EXECUTE_READWRITE, &o1) &&
            VirtualProtect(gsite, 5, PAGE_EXECUTE_READWRITE, &o2)) {
            const int32_t to_v = static_cast<int32_t>(reinterpret_cast<uint32_t>(velocity_stub) - (kVelocityCall + 5));
            std::memcpy(vcall + 1, &to_v, 4);
            uint8_t jump[5] = {0xE9, 0, 0, 0, 0};
            const int32_t to_g = static_cast<int32_t>(reinterpret_cast<uint32_t>(gravity_stub) - (kGravityDtSite + 5));
            std::memcpy(jump + 1, &to_g, 4);
            std::memcpy(gsite, jump, 5);
            FlushInstructionCache(GetCurrentProcess(), vcall, 5);
            FlushInstructionCache(GetCurrentProcess(), gsite, 5);
            VirtualProtect(vcall, 5, o1, &back);
            VirtualProtect(gsite, 5, o2, &back);
            g_velocity_hooked = 1;
        } else {
            LOG_ERROR("Velocity call %08X or gravity step %08X does not match this build: falls keep the frame's "
                      "own time step.", kVelocityCall, kGravityDtSite);
        }
    }
    auto* radius_site = reinterpret_cast<uint8_t*>(kRadiusSite);
    static const uint8_t kRadiusExpected[8] = {0xF3, 0x0F, 0x10, 0x87, 0x08, 0x02, 0x00, 0x00};
    if (std::memcmp(radius_site, kRadiusExpected, sizeof(kRadiusExpected)) == 0 &&
        VirtualProtect(radius_site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        uint8_t jump[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
        const int32_t to = static_cast<int32_t>(reinterpret_cast<uint32_t>(radius_stub) - (kRadiusSite + 5));
        std::memcpy(jump + 1, &to, 4);
        std::memcpy(radius_site, jump, 8);
        FlushInstructionCache(GetCurrentProcess(), radius_site, 8);
        DWORD back = 0;
        VirtualProtect(radius_site, 8, old, &back);
    } else {
        LOG_ERROR("Ground probe radius site %08X does not match this build: the step-down rule stays the exact "
                  "1/30 s window.", kRadiusSite);
        g_reach_mode = 3;
    }
    if (!VirtualProtect(site, 8, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the snap site (Win32=%lu)", GetLastError());
        return false;
    }
    uint8_t patch[8] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const int32_t rel = static_cast<int32_t>(reinterpret_cast<uint32_t>(snap_stub) - (kSite + 5));
    std::memcpy(patch + 1, &rel, 4);
    std::memcpy(site, patch, 8);
    FlushInstructionCache(GetCurrentProcess(), site, 8);
    DWORD ignored = 0;
    VirtualProtect(site, 8, old, &ignored);

    if (!VirtualProtect(call + 1, 4, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("Could not unprotect the lift call (Win32=%lu)", GetLastError());
        return false;
    }
    const int32_t lift_rel = static_cast<int32_t>(reinterpret_cast<uint32_t>(lift_stub) - (kLiftCall + 5));
    std::memcpy(call + 1, &lift_rel, 4);
    FlushInstructionCache(GetCurrentProcess(), call, 5);
    VirtualProtect(call + 1, 4, old, &ignored);
    LOG_INFO("Ladder/ledge snap cap installed (snap %08X, lift call %08X, cave %p)", kSite, kLiftCall, cave);
    return true;
}

long snap_wall_rise_count() { return g_wall_rise; }

unsigned snap_wall_rise_events(SnapWallRise* out, unsigned max) {
    const long n = g_wall_rise + g_wall_seen_off;
    unsigned k = 0;
    for (long i = n - 1; i >= 0 && i >= n - 64 && k < max; --i) out[k++] = g_wall_events[static_cast<unsigned long>(i) & 63];
    return k;
}

void snap_redo_begin(const void* body, float window_dt, unsigned replaced) {
    g_redo.body = body;
    g_redo.dt = window_dt;
    g_redo.replaced = replaced;
    // A 30 FPS frame always has the full reach (no earlier frame falls inside its 1/30 s).
    if (!g_enabled) return;
    const size_t start = ((reinterpret_cast<uintptr_t>(body) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 32; ++n) {
        GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        if (s.body != body) continue;
        auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(body)) + kReachOffset);
        if (s.written >= 0.0f && *reach == s.written && s.base > 0.0f && s.base <= 4.0f) {
            *reach = s.base;
            s.written = s.base;
        }
        return;
    }
}

void snap_redo_end() { g_redo = Redo(); }

long snap_capped_count() {
    return g_capped;
}

void snap_set_enabled(bool on) {
    g_enabled = on ? 1 : 0;
}

void snap_set_mode(int mode) {
    g_enabled = mode != 0 ? 1 : 0;
    if (mode >= 1 && mode <= 3) g_reach_mode = mode;
}

int snap_mode() { return g_enabled ? static_cast<int>(g_reach_mode) : 0; }

void snap_frame_begin(const void* body, float dt, const float* pos) {
    g_wrapped = 1;
    g_radius_body = nullptr;
    g_hold_body = nullptr;
    g_land_body = nullptr;
    if (!g_enabled || !(dt > 0.0f)) return;
    GroundState* st = ground_slot(body, GetTickCount64());
    if (!st) return;
    auto* reach = reinterpret_cast<float*>(const_cast<uint8_t*>(static_cast<const uint8_t*>(body)) + kReachOffset);
    if (*reach != st->written) st->base = *reach;  // the game (re)wrote it: that is the retail value
    if (!(st->base > 0.0f) || st->base > 4.0f) return;
    if (g_reach_mode != 1) {
        st->written = reach_allowed(st, dt);
        *reach = st->written;
        return;
    }
    if (pos) std::memcpy(st->start, pos, sizeof(st->start));
    if (!st->clocked) {
        clock_advance(st, dt);
        st->opened = st->tick;
    }
    st->clocked = false;
    if (!(dt < kFrame30 * 0.999f)) {
        // 30 FPS or below: every frame is a retail frame.
        st->since_tick = 0.0f;
        st->doomed = false;
        st->carry = false;
        st->air = false;
        st->written = st->base;
        *reach = st->written;
        return;
    }
    if (g_other_bodies != 2 && body != local_player_body()) {
        // Not the local player's body: no landing carry (see velocity_begin).
        st->carry = false;
        st->air = false;
        st->vel_seen = false;
    } else {
        // The landing carry: the speed over the ground this frame moves with (the velocity function has set it).
        const auto* b = static_cast<const uint8_t*>(body);
        uint8_t* proxy = *reinterpret_cast<uint8_t* const*>(b + 0x38);
        const bool carried = st->vel_seen ? st->vel_carried : carried_velocity(b);
        if (st->vel_seen && st->frame_open && proxy) std::memcpy(st->frame_v, proxy + 0x40, sizeof(st->frame_v));
        st->vel_seen = false;
        if (st->carry) {
            if (!g_carry || carried || b[0x1D4] != 0 || !proxy) {
                st->carry = false;  // in the air again, or on a ladder: the game's own speed
                InterlockedIncrement(&g_carry_ended[carried ? 0 : b[0x1D4] != 0 ? 1 : 2]);
            } else {
                std::memcpy(proxy + 0x40, &st->carry_v[0], sizeof(float));
                std::memcpy(proxy + 0x48, &st->carry_v[1], sizeof(float));
                InterlockedIncrement(&g_carried);
                if (st->tick) st->carry = false;  // the retail frame's last
            }
        }
        st->air = g_carry && carried && proxy && b[0x1D4] == 0;
        if (st->air) {
            std::memcpy(&st->air_v[0], proxy + 0x40, sizeof(float));
            std::memcpy(&st->air_v[1], proxy + 0x48, sizeof(float));
        }
    }
    float use;
    bool large = false;
    if (!st->tick && st->doomed) {
        use = st->hold_reach;
        g_hold_body = body;
        large = true;
    } else {
        // The retail reach from the height at the last boundary.
        use = st->base - st->since_tick;
        const float floor_reach = st->base * 0.05f;
        if (use < floor_reach) use = floor_reach;
        if (st->tick && st->found && pos) {
            // Will this frame end at the point the test ahead was asked about, and miss the ground found there?
            const auto* b = static_cast<const uint8_t*>(body);
            const uint8_t* proxy = *reinterpret_cast<const uint8_t* const*>(b + 0x38);
            float v[3] = {0.0f, 0.0f, 0.0f}, step = 0.0f;
            if (proxy) std::memcpy(v, proxy + 0x40, sizeof(v));  // the speed set for this frame
            std::memcpy(&step, b + (b[0x54] ? 0xD8 : 0xD4), sizeof(step));
            const float end[3] = {pos[0] + v[0] * dt, pos[1] + step, pos[2] + v[2] * dt};
            const float dx = end[0] - st->found_at[0], dz = end[2] - st->found_at[1];
            const float speed = std::sqrt(v[0] * v[0] + v[2] * v[2]);
            // Asked a little further along and lower than the frame should end: at the very end of a lip the
            // frame's own cast and this one can differ by millimetres, and landing where it was not needed costs
            // nothing (the height is the retail body's either way).
            const float along = speed > 0.01f ? 0.015f / speed : 0.0f;
            const float probe[3] = {end[0] + v[0] * along, end[1] - 0.01f, end[2] + v[2] * along};
            if (proxy && step > 0.0f && step < 2.0f && dx * dx + dz * dz < 0.06f * 0.06f &&
                st->found_y < pos[1] + 0.001f && !ground_ahead(b, probe, use, st->base)) {
                float hold = (0.8f * st->base + speed * kFrame30 + 0.05f) / 0.8f;
                if (hold > 4.0f) hold = 4.0f;
                st->hold_reach = hold;
                use = hold;
                large = true;
                g_land_body = body;
                g_land_y = st->found_y;
                st->landing = true;
            }
        }
    }
    if (st->tick) st->found = false;  // used, or out of date
    g_radius_body = body;
    g_radius_reach = large ? st->hold_reach : st->base;
    st->written = use;
    *reach = use;
}

void snap_frame_end(const void* body_ptr, float dt, const float* pos) {
    const void* was_radius = g_radius_body;
    g_radius_body = nullptr;
    g_hold_body = nullptr;
    g_land_body = nullptr;
    if (!was_radius || !g_enabled || g_reach_mode != 1) return;
    const auto* body = static_cast<const uint8_t*>(body_ptr);
    GroundState* st = ground_slot(body, GetTickCount64());
    if (!st) return;
    const bool grounded = body[0x1CD] == 1;
    if (st->air) {
        // Landed in this frame, before its retail frame's end: the frames up to the boundary keep its speed.
        st->air = false;
        // ([+0x32]: the ground test took the ground under it as the body's. [+0x1CC] still says "in the air"
        // here: the character's update takes it back on the next frame.)
        if (grounded && !st->tick && body[0x32] != 0 && body[0x1CF] == 0 && body[0x1D4] == 0) {
            st->carry = true;
            st->carry_v[0] = st->air_v[0];
            st->carry_v[1] = st->air_v[1];
            InterlockedIncrement(&g_carries);
        }
    }
    if (st->tick) {
        // The velocity the retail frame ends with (after its move), for the held velocity two frames on.
        const uint8_t* proxy = *reinterpret_cast<const uint8_t* const*>(body + 0x38);
        if (proxy) {
            std::memcpy(st->end_v[1], st->end_v[0], sizeof(st->end_v[0]));
            std::memcpy(st->end_v[0], proxy + 0x40, sizeof(st->end_v[0]));
            if (st->ends < 2) ++st->ends;
        }
    }
    if (st->landing) {
        // Landed on the test's ground: the ground it stands on is the test's too (the frame's own large sphere
        // touched the lip at another angle, and the next retail frame's slope gravity goes by these).
        st->landing = false;
        if (grounded) {
            auto* b = const_cast<uint8_t*>(body);
            std::memcpy(b + 0x170, st->found_normal, sizeof(st->found_normal));
            b[0x33] = st->found_steep;
        }
    }
    if (!st->tick) {
        if (!grounded) st->doomed = false;  // it left the ground on its own
        return;
    }
    st->since_tick = 0.0f;
    st->doomed = false;
    if (!grounded || !pos || body[0x1D4] != 0) return;
    // Where the next boundary's move puts the lifted body: this frame's movement, kept up for the rest of the
    // retail frame.
    const float vx = (pos[0] - st->start[0]) / dt, vz = (pos[2] - st->start[2]) / dt;
    const float speed = std::sqrt(vx * vx + vz * vz);
    if (!(speed > 0.3f) || !(speed < 60.0f)) return;
    float step = 0.0f;
    std::memcpy(&step, body + (body[0x54] ? 0xD8 : 0xD4), sizeof(step));
    if (!(step > 0.0f) || step > 2.0f) return;
    const float ahead = kFrame30 - st->clock;
    const float p[3] = {pos[0] + vx * ahead, pos[1] + step, pos[2] + vz * ahead};
    InterlockedIncrement(&g_lookaheads);
    float ground_y = 0.0f;
    if (ground_ahead(body, p, st->base, st->base, &ground_y, st->found_normal, &st->found_steep)) {
        st->found = true;
        st->found_at[0] = p[0];
        st->found_at[1] = p[2];
        st->found_y = ground_y;
    } else {
        st->doomed = true;
        // Sphere radius (0.8 of the reach) = the retail one plus the retail frame's move and a margin.
        float hold = (0.8f * st->base + speed * kFrame30 + 0.05f) / 0.8f;
        if (hold > 4.0f) hold = 4.0f;
        st->hold_reach = hold;
        InterlockedIncrement(&g_dooms);
    }
}

void snap_clock_counts(long* lookaheads, long* dooms, long* held) {
    *lookaheads = g_lookaheads;
    *dooms = g_dooms;
    *held = g_held + g_landed;
}

void snap_set_carry(bool on) { g_carry = on ? 1 : 0; }

void snap_set_cap_found(bool on) { g_cap_found = on ? 1 : 0; }

void snap_set_other_bodies(int mode) { g_other_bodies = mode; }

int snap_other_bodies() { return static_cast<int>(g_other_bodies); }

bool snap_cap_found() { return g_cap_found != 0; }

void snap_carry_counts(long* landings, long* frames, long* jumps, long* ended, long* deferred) {
    *landings = g_carries;
    *frames = g_carried;
    *jumps = g_jump_frames;
    *ended = g_carry_ended[0] * 10000 + g_carry_ended[1] * 100 + g_carry_ended[2];
    *deferred = g_air_deferred;
}

bool snap_enabled() {
    return g_enabled != 0;
}

int snap_debug_state(const void* body, char* out, size_t size) {
    const size_t start = ((reinterpret_cast<uintptr_t>(body) >> 4) * 2654435761u) & (kGroundSlots - 1);
    for (size_t n = 0; n < 32; ++n) {
        const GroundState& s = g_ground[(start + n) & (kGroundSlots - 1)];
        if (s.body != body) continue;
        return std::snprintf(out, size,
                             "clock %.4f tick %d opened %d clocked %d doomed %d carry %d (%.2f %.2f) air %d held %d "
                             "vel_seen %d vel_carried %d frame_open %d ends %u air_open %d found %d base %.3f written "
                             "%.3f since %.3f frame_v %.2f %.2f %.2f end_v0 %.2f %.2f %.2f end_v1 %.2f %.2f %.2f age %llu ms",
                             s.clock, s.tick, s.opened, s.clocked, s.doomed, s.carry, s.carry_v[0], s.carry_v[1], s.air,
                             s.held, s.vel_seen, s.vel_carried, s.frame_open, s.ends, s.air_open, s.found, s.base,
                             s.written, s.since_tick, s.frame_v[0], s.frame_v[1], s.frame_v[2], s.end_v[0][0],
                             s.end_v[0][1], s.end_v[0][2], s.end_v[1][0], s.end_v[1][1], s.end_v[1][2],
                             static_cast<unsigned long long>(GetTickCount64() - s.last_ms));
    }
    return std::snprintf(out, size, "no retail clock record");
}

bool snap_debug(const void* body, float* dy, float* factor, int* lifted, unsigned* calls) {
    const Debug* d = debug_slot(body);
    if (d->body != body) return false;
    *dy = d->dy;
    *factor = d->factor;
    *lifted = d->lifted;
    *calls = d->calls;
    return true;
}
