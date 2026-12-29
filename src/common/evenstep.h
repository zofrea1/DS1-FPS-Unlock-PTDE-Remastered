#pragma once

#include <cstdint>

// The game's step at a frame rate cap. By the clock at the simulation's call a step carries what the frame before it did
// with its time, so at a cap the game holds, steps of 1/60 s come out a little short or long, and an animation event or a
// countdown that ends on a whole frame (0.1 s, six frames) ends a frame later whenever their sum is a hair short. The games'
// own step is a constant. Here a frame that came on the cap's schedule counts from its place there, and between two such
// frames the step is 1/cap to the last bit. A frame half a step late or more, or without a place (no cap held, a loading
// screen), counts by the clock; so the game keeps real time either way.
class EvenStep {
public:
    // now: the clock; due: the frame's place on the schedule, 0 with none; freq: ticks a second. 0 on the first frame.
    float step(int64_t now, int64_t due, int64_t freq, int cap) {
        const double period = cap > 0 ? static_cast<double>(freq) / cap : 0.0;
        const double late = static_cast<double>(now - due);
        const bool on = due != 0 && cap > 0 && late > -0.1 * period && late < 0.5 * period && due > last_;
        const int64_t clock = on ? due : now;
        const double way = static_cast<double>(clock - last_), off = way - period;
        exact_ = on && was_on_ && off > -kRounding && off < kRounding;
        const bool first = last_ == 0;
        last_ = clock;
        was_on_ = on;
        if (first || way <= 0) return first ? 0.0f : 1e-6f;
        return exact_ ? 1.0f / static_cast<float>(cap) : static_cast<float>(way / static_cast<double>(freq));
    }
    bool exact() const { return exact_; }

private:
    static constexpr double kRounding = 4.0;  // ticks: a place on the schedule is a whole number of them
    int64_t last_ = 0;
    bool was_on_ = false, exact_ = false;
};
