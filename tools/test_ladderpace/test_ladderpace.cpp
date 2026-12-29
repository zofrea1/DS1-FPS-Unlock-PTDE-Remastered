#include "ladderpace.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

// A ladder slide as both games play it: segments of 0.1 s, each ending on the first frame that finds more than that gone, the next one
// starting then. (Prepare to Die Edition in the game with the original's step, 2026-12-28: 18 segments in 1.801 s.) Whether the
// frame that starts a segment already plays it, with the last one's speed (`late`), or the next one does, is tried both ways.
// `waver`: by how much of itself a frame is longer or shorter.
namespace {

int g_failed = 0;
const float kThirtieth = 1.0f / 30.0f;  // the original's step, 0x3D088889

double slide(double step, double waver, int segments, bool mend, bool late = true) {
    LadderPace pace;
    unsigned seed = 1;
    double clock = 0.0;
    float speed = 1.0f;
    for (int i = 0; i < segments; ++i) {
        const uint32_t animation = i % 2 ? 7005 : 7001;
        float played = 0.0f;
        do {
            seed = seed * 1103515245u + 12345u;
            const float dt = static_cast<float>((1.0 + waver * (((seed >> 16) & 0x7FFF) / 16383.5 - 1.0)) * step);
            clock += dt;
            const float next = mend ? pace.speed(animation, dt) : 1.0f;
            if (!late) speed = next;
            played += dt * speed;
            speed = next;
        } while (played <= 0.1f);
    }
    return clock;
}

}  // namespace

int main() {
    for (const int segments : {1, 3, 9, 18, 60}) {
        const double original = slide(kThirtieth, 0.0, segments, false);
        if (std::fabs(original - 0.1 * segments) > 1e-5) ++g_failed, std::printf("FAILED: the original's %d segments last %f s\n", segments, original);
        for (int fps = 34; fps <= 360; ++fps) {
            for (const double hair : {0.0, 2e-6}) {  // (a step a hair shorter: Remastered's, by the clock)
                for (const double waver : {0.0, 0.003, 0.03, 0.1}) {
                    for (const bool late : {true, false}) {
                        const double step = (1.0 - hair) / fps, ours = slide(step, waver, segments, true, late);
                        // Never sooner, but for what the uneven frames of the last segment take off it.
                        if (ours > original - 0.0005 - 2.0 * waver * step && ours < original + (waver > 0.05 ? 2.5 : 1.5) * step) continue;
                        if (++g_failed < 20) {
                            std::printf("FAILED: %d segments at %d FPS, frames off by %g, %s: %.1f ms, the original %.1f\n", segments, fps, waver,
                                        late ? "late" : "at once", ours * 1000.0, original * 1000.0);
                        }
                    }
                }
            }
        }
        for (const double step : {1.0 / 20.0, static_cast<double>(kThirtieth)}) {  // the game alone
            if (slide(step, 0.0, segments, true) != slide(step, 0.0, segments, false)) ++g_failed, std::printf("FAILED: something changed at %g s a frame\n", step);
        }
    }
    for (const int fps : {60, 72, 75, 90, 120, 144, 165, 240, 360}) {
        std::printf("%3d FPS: a segment of 0.1 s lasts %.1f ms, without %.1f (a step a hair shorter: %.1f)\n", fps, slide(1.0 / fps, 0.0, 60, true) / 0.06,
                    slide(1.0 / fps, 0.0, 60, false) / 0.06, slide((1.0 - 2e-6) / fps, 0.0, 60, false) / 0.06);
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
