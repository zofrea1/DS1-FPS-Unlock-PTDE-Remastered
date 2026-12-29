#pragma once

#include <cmath>
#include <cstdint>

// How fast the segments of a ladder slide play (INI FixLadderSlide, both games; src/ptde/ladder.cpp has the whole story).
//
// A slide is a chain of segments (animations 7001 and 7005 in turn) of 0.1 s and 0.5 m each, and the next one starts on the first
// frame that finds more than 0.1 s gone. The original game's step at 30 FPS is the float 0.0333333351: three of them are a hair
// more, so a segment lasts 0.1 s there and the slide goes 5 m/s. Six of 1/60 s end on 0.1 s to the bit, so it takes a seventh frame
// there (117 ms), a tenth at 90 FPS (111), an eighth at 75 (107), a fifteenth at 144 (104).
//
// Each segment is given the whole number of frames that is no shorter than 0.1 s, and what it was longer goes off the next one. So
// the whole slide ends on the frame on which the original's would have, or the first one after: never sooner.
class LadderPace {
public:
    // A frame of `dt` seconds in which segment `animation` plays: its speed. 1 at the original's frame rate and below.
    float speed(uint32_t animation, double dt) {
        if (!(dt > 0.0) || dt >= kNative * 0.98) {
            leave();
            return 1.0f;
        }
        if (animation != animation_) {
            owed_ = animation_ ? std::fmin(std::fmax(owed_ + kSegment - spent_, -kNative), kNative) : 0.0;
            animation_ = animation;
            spent_ = 0.0;
        }
        spent_ += dt;
        const double frames = std::fmax(std::ceil((kSegment + owed_) / dt - 0.01), 1.0);
        return static_cast<float>(kSegment / ((frames - kClear) * dt));
    }
    // The slide is over.
    void leave() {
        animation_ = 0;
        owed_ = spent_ = 0.0;
    }

private:
    static constexpr double kNative = 1.0 / 30.0, kSegment = 0.1;
    static constexpr double kClear = 0.35;  // of a frame: clear of the rounding, of uneven frames, and of the first frame's speed
    uint32_t animation_ = 0;
    double owed_ = 0.0;   // seconds that the slide is ahead of the original's
    double spent_ = 0.0;  // in this segment so far
};
