#include "ladder.h"

#include "ladderpace.h"
#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdint>
#include <cstring>

// FixLadderSlide. A slide down a ladder is a chain of short animations: 7000 (the start), then 7001 and 7005 in turn,
// each 0.1 s that moves the body 0.5 m (5 m/s), and 7002 at the bottom. The character's script starts the next one on the
// first frame that finds more than 0.1 s gone. The original game's step is the float 0.0333333351 (0x3D088889): three of
// them are a hair more, so a segment lasts 100 ms at 30 FPS. Measured in the lower Undead Burg (ladder o1215) with the game's own
// clock (VariableFrameTime = false) on 2026-12-28: three slides of 18 segments, 100.0 ms each.
// Elsewhere a segment takes the next whole frame, and one more where whole frames end on 0.1 s to the bit. Measured without
// this fix: 111 ms at 45 FPS, 117 at 60, 107 at 75, 111 at 90, 104 at 144, 100 at 240. With it 100 at all of them.
//
// (Up to 3.8.0 this file held each segment at 4/30 s, a third too long. The 4 frames were counted on 2026-11-19 with our own
// step at a 30 cap, which was a hair short of 1/30 s until 8545f9f of 2026-11-27.)
//
// While the player plays one of the two segments, its animation set's speed ([ChrCtrl + 0x14] + 0x64, the one the
// co-op mod sets to 0 to hold a pose; 1 otherwise) is set so that a segment lasts n frames, with n frames as long as 0.1 s on
// the mean (src/common/ladderpace.h): k = 0.1 / ((n - 0.35) dt), clear of the rounding. At 30 FPS and below k is 1 and nothing
// changes. The value is only written while it is the game's 1 (a pose held by the co-op mod or anything else is left alone)
// and put back to 1 afterwards.
namespace {

constexpr uint32_t kWorldChrMan = 0x0137DC70;  // [[[+0] + 4]] = the local player's ChrIns (as the remote control)
constexpr uint32_t kChrCtrl = 0x28;            // ChrIns -> ChrCtrl
constexpr uint32_t kCtrlAnim = 0x370;          // ChrCtrl: the animation it plays
constexpr uint32_t kCtrlAnimSet = 0x14;        // ChrCtrl -> animation set
constexpr uint32_t kSetSpeed = 0x64;           // animation set: its speed (float, 1 = normal)

bool g_on = false;
LadderPace g_pace;
uint32_t g_set = 0;        // the animation set whose speed we changed
float g_written = 0.0f;    // what we wrote there

bool read32(uint32_t a, uint32_t* out) {
    __try {
        *out = *reinterpret_cast<const uint32_t*>(a);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool write_float(uint32_t a, float v) {
    __try {
        *reinterpret_cast<float*>(a) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

float read_float(uint32_t a) {
    uint32_t bits = 0;
    float f = -1.0f;
    if (read32(a, &bits)) std::memcpy(&f, &bits, 4);
    return f;
}

// Give the speed back if it is still ours.
void release() {
    if (g_set && read_float(g_set + kSetSpeed) == g_written) write_float(g_set + kSetSpeed, 1.0f);
    g_set = 0;
}

}  // namespace

void ladder_configure(bool on) {
    g_on = on;
    if (on) {
        LOG_INFO("FixLadderSlide: a slide down a ladder takes as long as at 30 FPS (5 m/s)");
    }
}

void ladder_update(double dt) {
    if (!g_on) return;
    uint32_t wcm = 0, first = 0, chr = 0, ctrl = 0, anim = 0, set = 0;
    const bool ok = read32(kWorldChrMan, &wcm) && wcm && read32(wcm + 4, &first) && first && read32(first, &chr) &&
                    chr && read32(chr + kChrCtrl, &ctrl) && ctrl >= 0x10000 && read32(ctrl + kCtrlAnim, &anim) &&
                    read32(ctrl + kCtrlAnimSet, &set) && set >= 0x10000;
    const bool segment = ok && (anim == 7001 || anim == 7005);
    if (!segment) {
        g_pace.leave();
        if (g_set) release();
        return;
    }
    if (g_set && g_set != set) release();
    const float k = g_pace.speed(anim, dt);
    const float now = read_float(set + kSetSpeed);
    // Ours from the last frame, or the game's own 1: anything else is someone else's (a held pose).
    if (now != 1.0f && !(g_set == set && now == g_written)) return;
    if (now != k && write_float(set + kSetSpeed, k)) {
        g_set = set;
        g_written = k;
    } else if (now == k) {
        g_set = set;
        g_written = k;
    }
}
