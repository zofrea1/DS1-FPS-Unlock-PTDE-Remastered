#include "effectlife.h"

#include <cmath>
#include <cstdio>
#include <random>

namespace {

int g_failed = 0;
#define CHECK(ok, ...) ((ok) ? (void)0 : (void)(++g_failed, std::printf("FAILED: " __VA_ARGS__), std::printf("\n")))

struct Frames {  // the length of one after the other: `fps` give or take `uneven`, or the original's exact step (uneven < 0)
    double fps, uneven;
    std::mt19937 rng{5};
    float next() {
        if (uneven < 0) return static_cast<float>(1.0 / fps);
        return static_cast<float>((1.0 + std::uniform_real_distribution<double>(-uneven, uneven)(rng)) / fps);
    }
};

// The seconds between two hits in an area that stays (the record is counted down first, then the hit test: the manager's order).
double hits(float record, double rate, Frames f, bool mended) {
    double clock = 0, first = 0, last = 0;
    int n = 0;
    float left = -1.0f;
    while (clock < 60.0) {
        const float dt = f.next();
        clock += dt;
        left -= dt;
        if (left > 0.0f) continue;
        (n++ ? last : first) = clock;
        left = mended ? hitrecord_adjust(record, dt, rate) : record;
    }
    return (last - first) / (n - 1);
}

// How often one shot of `life` seconds hits: its life is counted down before the hit test, already in its first frame.
int hits_of_one(float record, float life, double rate, Frames f) {
    int n = 0;
    float left = -1.0f;
    for (;;) {
        const float dt = f.next();
        left -= dt;
        life -= dt;
        if (life <= 0.0f) return n;
        if (left > 0.0f) continue;
        ++n;
        left = hitrecord_adjust(record, dt, rate);
    }
}

// The seconds between two rounds of an effect that is put on again in the frame that finds the last one run out (a swamp).
double rounds(float life, double rate, Frames f, bool mended) {
    double clock = 0, first = 0, last = 0;
    int n = 0;
    float left = 0.0f;
    while (clock < 60.0) {
        const float dt = f.next();
        clock += dt;
        if (left <= 0.0f) {
            (n++ ? last : first) = clock;
            left = mended ? effectlife_adjust(life, dt, rate) : life;
        } else {
            left -= dt;
        }
    }
    return (last - first) / (n - 1);
}

}  // namespace

int main() {
    for (const double rate : {30.0, 60.0}) {
        const Frames own{rate, -1};
        for (const double fps : {30.0, 33.0, 36.0, 40.0, 45.0, 60.0, 61.0, 65.0, 72.0, 75.0, 90.0, 120.0, 144.0, 165.0, 240.0, 360.0}) {
            if (fps < rate) continue;
            for (const double uneven : {0.004, 0.03}) {
                const Frames now{fps, uneven};
                for (const float record : {0.1f, 0.15f, 0.2f, 0.3f, 0.4f, 0.5f, 1.0f, 1.5f, 2.0f}) {
                    // One wait can be off by half a frame, not more.
                    const double meant = hits(record, rate, own, false), is = hits(record, rate, now, true);
                    CHECK(std::fabs(is - meant) < 0.56 / fps, "record %g at %g of %g FPS: again after %.4f s, meant %.4f", record, fps, rate, is, meant);
                }
                for (const float life : {0.06f, 0.1f, 0.2f, 0.5f}) {
                    const double meant = rounds(life, rate, own, false), is = rounds(life, rate, now, true);
                    CHECK(std::fabs(is - meant) < 0.56 / fps, "life %g at %g of %g FPS: a round of %.4f s, meant %.4f", life, fps, rate, is, meant);
                }
                for (const float both : {0.5f, 1.0f, 2.0f})  // one that hits (or heals) once must never do it twice
                    for (unsigned seed = 1; seed < 200; ++seed) {
                        Frames f{fps, uneven};
                        f.rng.seed(seed);
                        const int n = hits_of_one(both, both, rate, f);
                        if (n != 1) { CHECK(false, "a shot of %g s with a record of %g s hit %d times at %g of %g FPS", both, both, n, fps, rate); break; }
                    }
            }
        }
        // Below the native rate the game's own values stay.
        CHECK(hitrecord_adjust(0.2f, 1.2 / rate, rate) == 0.2f && effectlife_adjust(0.2f, 1.2 / rate, rate) == 0.2f, "below the native rate");
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
