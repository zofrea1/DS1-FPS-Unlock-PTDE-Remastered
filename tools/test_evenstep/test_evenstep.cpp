// EvenStep (src/common/evenstep.h) offline: a loop that waits for the cap's schedule as Remastered's does, with frames that begin
// late by an uneven while, frames that take too long, rates below the cap, and a cap changed on the way.
#include "evenstep.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

static int g_failed = 0;
static void check(bool ok, const char* what, double fps, double got) {
    if (!ok) ++g_failed, std::printf("FAILED at %.0f: %s (%.6f)\n", fps, what, got);
}

int main() {
    constexpr int64_t kFreq = 10000000;
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> u(0.0, 1.0);
    for (const int cap : {30, 40, 60, 75, 90, 100, 120, 144, 165, 180, 240, 300, 360}) {
        const double period = static_cast<double>(kFreq) / cap;
        const float whole = 1.0f / static_cast<float>(cap);
        // A held cap: each frame begins up to a quarter of a frame (2 ms at most) after its place.
        {
            EvenStep e;
            const double wander = std::fmin(0.25 * period, 20000.0);
            int64_t first = 0, last = 0;
            double sum = 0;
            int exact = 0;
            for (int i = 1; i <= 5000; ++i) {
                const int64_t due = 1000000 + static_cast<int64_t>(i * period), now = due + static_cast<int64_t>(u(rng) * wander);
                const float dt = e.step(now, due, kFreq, cap);
                if (i == 1) first = now;
                else sum += dt;
                last = now;
                if (i > 2) check(std::memcmp(&dt, &whole, 4) == 0, "a held cap: the step is 1/cap to the last bit", cap, dt);
                exact += e.exact();
            }
            check(exact >= 4998, "a held cap: every frame by the schedule", cap, exact);
            check(std::fabs(sum - static_cast<double>(last - first) / kFreq) < 0.004, "a held cap: no time lost", cap, sum);
            // What ends on a whole number of frames ends on it (the game's sum of steps against the time).
            float t = 0;
            int n = 0;
            for (const float end = static_cast<float>(cap % 30 == 0 ? 3 : 0) / 30.0f; end > 0 && t < end; ++n) t += whole;
            if (cap == 30 || cap == 60) check(n == cap / 10, "0.1 s is over after its whole frames", cap, n);
        }
        // One frame in forty takes two to six frames' time; the loop is not told to catch up, it goes on at the next place.
        {
            EvenStep e;
            double sum = 0, clock = 1e6;
            int64_t first = 0, last = 0;
            for (int i = 1; i <= 5000; ++i) {
                clock += i % 40 == 0 ? period * (2 + 4 * u(rng)) : period * 0.4;
                const double place = std::ceil((clock - 1e6) / period) * period + 1e6;  // waits for its place
                const bool late = i % 40 == 0;
                if (!late) clock = place;
                const int64_t due = static_cast<int64_t>(late ? place - period * 3 : place), now = static_cast<int64_t>(clock) + 300;
                const float dt = e.step(now, due, kFreq, cap);
                if (i > 1) check(dt > 0, "a step is never 0", cap, dt);
                if (i == 1) first = now;
                else sum += dt;
                last = now;
            }
            check(std::fabs(sum - static_cast<double>(last - first) / kFreq) < period / kFreq, "long frames: no time lost", cap, sum);
        }
        // The game does not hold the cap (a tenth slower): by the clock, frame for frame.
        {
            EvenStep e;
            int64_t was = 0;
            for (int i = 1; i <= 2000; ++i) {
                const int64_t now = 1000000 + static_cast<int64_t>(i * period * 1.1), due = 1000000 + static_cast<int64_t>(i * period);
                const float dt = e.step(now, due, kFreq, cap);
                if (i > 20) check(!e.exact() && std::fabs(dt - static_cast<double>(now - was) / kFreq) < 1e-7, "below the cap: the clock", cap, dt);
                was = now;
            }
        }
        // No place (a loading screen, no cap): the clock.
        {
            EvenStep e;
            e.step(1000000, 0, kFreq, cap);
            const float dt = e.step(1050000, 0, kFreq, cap);
            check(std::fabs(dt - 0.005f) < 1e-7f && !e.exact(), "no place: the clock", cap, dt);
        }
    }
    // The cap changes from 240 to 60 on the way.
    {
        EvenStep e;
        int64_t now = 1000000;
        double sum = 0;
        for (int i = 0; i < 200; ++i) {
            const int cap = i < 100 ? 240 : 60;
            now += kFreq / cap;
            const float dt = e.step(now + 500, now, kFreq, cap);
            if (i) sum += dt;
            if (i == 199) check(dt == 1.0f / 60.0f, "after a change of the cap: 1/60", 60, dt);
        }
        check(std::fabs(sum - (99.0 / 240 + 100.0 / 60)) < 0.002, "after a change of the cap: no time lost", 60, sum);
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed != 0;
}
