#include "ladderpace.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

// A ladder slide as both games play it: segments of 0.1 s, each ending on the first frame after its time is over (float
// rounding leaves a whole number of frames just short of it), the next one starting then. A new speed takes effect one frame
// after the segment began. `waver`: by how much of itself a frame is longer or shorter.
namespace {

int g_failed = 0;

double slide(double fps, double waver, int segments, bool mend, double* longest_frame) {
    LadderPace pace;
    unsigned seed = 1;
    double clock = 0.0;
    float speed = 1.0f;
    for (int i = 0; i < segments; ++i) {
        const uint32_t animation = i % 2 ? 7005 : 7001;
        float played = 0.0f;
        do {
            seed = seed * 1103515245u + 12345u;
            const float dt = static_cast<float>((1.0 + waver * (((seed >> 16) & 0x7FFF) / 16383.5 - 1.0)) / fps);
            clock += dt;
            *longest_frame = std::fmax(*longest_frame, static_cast<double>(dt));
            const float next = mend ? pace.speed(animation, dt) : 1.0f;
            played += dt * speed;  // (the frame in which the segment begins still has the last one's speed)
            speed = next;
        } while (played < 0.1f + 1e-6f);
    }
    return clock;
}

}  // namespace

int main() {
    for (int segments : {3, 9, 18, 60}) {
        double unused = 0.0;
        const double original = slide(30.0, 0.0, segments, false, &unused) + 1.0 / 30.0;  // (see ladderpace.h)
        for (double fps : {40.0, 50.0, 60.0, 72.0, 75.0, 90.0, 100.0, 120.0, 144.0, 165.0, 200.0, 240.0, 300.0, 360.0}) {
            for (double waver : {0.0, 0.003, 0.03, 0.1}) {
                double frame = 0.0;
                const double ours = slide(fps, waver, segments, true, &frame);
                // Never sooner, but for what the uneven frames of the last segment take off it: nothing after it makes up for them.
                const bool ok = ours > original - 0.0005 - 2.0 * waver * frame && ours < original + 2.0 * frame;
                if (!ok) {
                    ++g_failed;
                    std::printf("FAILED: %d segments at %g FPS, frames off by %g: %.1f ms, the original %.1f\n", segments, fps, waver,
                                ours * 1000.0, original * 1000.0);
                }
                if (segments == 18 && waver == 0.0) {
                    std::printf("%g FPS: %.1f ms, without %.1f (the original %.1f)\n", fps, ours * 1000.0,
                                slide(fps, 0.0, segments, false, &unused) * 1000.0, original * 1000.0);
                }
            }
        }
        for (double fps : {20.0, 30.0}) {  // the game alone
            if (std::fabs(slide(fps, 0.0, segments, true, &unused) - slide(fps, 0.0, segments, false, &unused)) > 1e-9) {
                ++g_failed;
                std::printf("FAILED: something changed at %g FPS\n", fps);
            }
        }
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
