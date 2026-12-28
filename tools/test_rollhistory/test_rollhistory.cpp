#include "rollhistory.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

// How long before the roll button the stick may be let go and still give the roll its direction (INI FixRollDirection): the mean
// over many rolls, each beginning somewhere else between two native frames, against the game's own walk at its native rate.
namespace {

int g_failed = 0;
unsigned g_seed = 1;

double chance() {  // 0 to 1
    g_seed = g_seed * 1103515245u + 12345u;
    const unsigned high = (g_seed >> 16) & 0x7FFF;
    g_seed = g_seed * 1103515245u + 12345u;
    return (high * 32768.0 + ((g_seed >> 16) & 0x7FFF)) / 1073741824.0;
}

struct Pad {
    alignas(16) uint8_t bytes[0x400];
};
constexpr uint32_t kRingY = 0x250, kRingX = 0x2A0, kIndex = 0x2F0;
constexpr int kSize = 6;

Pad g_pad;           // one pad for all, as in the game
int g_index = 0;

// Where the roll goes when the stick was held forward, let go at 0 s and the button comes at `button`: the forward share.
// From `side_from` on the stick is pushed to the side.
float roll(double fps, double waver, double gone, double button, float* side, double side_from) {
    float out[4] = {};
    for (double clock = -(5.0 + 2.0 * chance()) / 30.0;;) {
        const double dt = (1.0 + waver * (2.0 * chance() - 1.0)) / fps;
        clock += dt;
        g_index = (g_index + 1) % kSize;
        const float y = clock <= gone ? 1.0f : 0.0f, x = clock > side_from ? 1.0f : 0.0f;
        std::memcpy(g_pad.bytes + kRingY + 4 * g_index, &y, 4);
        std::memcpy(g_pad.bytes + kRingX + 4 * g_index, &x, 4);
        std::memcpy(g_pad.bytes + kIndex, &g_index, 4);
        rollhistory_compute(g_pad.bytes, static_cast<float>(dt), out);
        if (clock >= button) break;
    }
    *side = out[1];
    return out[0];
}

// The mean, to about 0.1 ms. A stick let go 2 native frames before the button always counts, 5.5 never do: only the gaps between
// them are tried, and the share of those that count gives the rest.
double memory_ms(double rate, double fps, double waver) {
    constexpr int kRolls = 40000;
    const double from = 2.0 / rate, to = 5.5 / rate;
    int counted = 0;
    for (int i = 0; i < kRolls; ++i) {
        float side = 0.0f;
        if (roll(fps, waver, 0.0, from + (i + chance()) / kRolls * (to - from), &side, 1e9) > 0.0f) ++counted;
    }
    return (from + (to - from) * counted / kRolls) * 1000.0;
}

}  // namespace

int main() {
    RollHistoryLayout layout;
    layout.ring_y = kRingY;
    layout.ring_x = kRingX;
    layout.index = kIndex;
    for (double rate : {30.0, 60.0}) {
        rollhistory_configure(layout, &kSize, rate);
        const double native = 3500.0 / rate, own = memory_ms(rate, rate, 0.0);
        std::printf("the game at %g FPS: %.1f ms\n", rate, own);
        if (std::fabs(own - native) > 0.5) {
            ++g_failed;
            std::printf("FAILED: not the 3.5 frames it should be\n");
        }
        for (double fps : {45.0, 60.0, 75.0, 90.0, 100.0, 120.0, 144.0, 165.0, 240.0, 360.0}) {
            if (fps < rate * 1.26) continue;
            for (double waver : {0.0, 0.03}) {
                const double ours = memory_ms(rate, fps, waver);
                if (ours > native || ours < native - 1.5) {
                    ++g_failed;
                    std::printf("FAILED: %g FPS, frames off by %g: %.1f ms\n", fps, waver, ours);
                }
                if (waver > 0.0) std::printf("  %g FPS: %.1f ms\n", fps, ours);
            }
        }
        // A push to the side held for less than a native frame when the button comes wins over forward let go before it, and
        // forward still held stays as strong as it is.
        for (double fps : {rate, 144.0, 240.0}) {
            float side = 0.0f;
            const float forward = roll(fps, 0.0, -0.4 / rate, 0.6 / rate, &side, -0.4 / rate);
            if (!(side == 1.0f && forward > 0.8f && forward <= 0.9f + 1e-6f)) {
                ++g_failed;
                std::printf("FAILED: a push to the side at %g FPS: forward %.3f, side %.3f\n", fps, forward, side);
            }
            if (roll(fps, 0.0, 1.0, 0.0, &side, 1e9) != 1.0f) {
                ++g_failed;
                std::printf("FAILED: a stick held forward at %g FPS\n", fps);
            }
        }
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
