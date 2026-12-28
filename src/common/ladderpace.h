#pragma once

#include <cmath>
#include <cstdint>

// How fast the segments of a ladder slide play (INI FixLadderSlide, both games; src/ptde/ladder.cpp has the whole story).
//
// A slide is a chain of segments (animations 7001 and 7005 in turn) of 0.1 s and 0.5 m each. A segment played at speed k lasts
// floor(0.1 / (k dt)) + 1 frames: its last frame plays the sliver that float rounding leaves. At the original game's 30 FPS that is
// 4 frames, 0.133 s. Remastered follows the original here as well: at its own 60 FPS a segment lasts 7 frames, 0.117 s, and the
// slide is 14% faster.
//
// Each segment is given the whole number of frames that is no shorter than the original's 4/30 s, and what it was longer goes off
// the next one. So the whole slide ends on the frame on which the original's would have, or the first one after: never sooner.
// (Up to 3.8.0 each segment had the nearest whole number by itself: 1.1% faster at 144 FPS. Beyond that a whole slide measured
// 0.01 to 0.03 s shorter than the original's, in its start or its end, so the first segment gets one native frame more.)
class LadderPace {
public:
    // A frame of `dt` seconds in which segment `animation` plays: its speed. 1 at the original's frame rate and below.
    float speed(uint32_t animation, double dt) {
        if (!(dt > 0.0) || dt >= kNative * 0.98) {
            leave();
            return 1.0f;
        }
        if (animation != animation_) {
            owed_ = animation_ ? std::fmin(std::fmax(owed_ + kLasts - spent_, -kNative), kNative) : kNative;
            animation_ = animation;
            spent_ = 0.0;
        }
        spent_ += dt;
        const double fewest = std::floor(kSegment / dt) + 1.0;  // at speed 1
        const double frames = std::fmax(std::ceil((kLasts + owed_) / dt - 0.01), fewest);
        return static_cast<float>(std::fmin(kSegment / ((frames - 0.5) * dt), 1.0));  // half a frame clear of the rounding
    }
    // The slide is over.
    void leave() {
        animation_ = 0;
        owed_ = spent_ = 0.0;
    }

private:
    static constexpr double kNative = 1.0 / 30.0, kSegment = 0.1, kLasts = 4.0 / 30.0;
    uint32_t animation_ = 0;
    double owed_ = 0.0;   // seconds that the slide is ahead of the original's
    double spent_ = 0.0;  // in this segment so far
};
