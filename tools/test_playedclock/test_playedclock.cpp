#include "playedclock.h"

#include <cmath>
#include <cstdio>
#include <initializer_list>

namespace {

int g_failed = 0;

void check(bool ok, const char* what, double fps, double ms) {
    if (ok) return;
    ++g_failed;
    std::printf("FAILED: %s (%g FPS, %.2f ms a second)\n", what, fps, ms);
}

// Milliseconds counted in a second, over two minutes. `waver`: by how much of itself a frame is longer or shorter.
double counted(double rate, double fps, double waver) {
    double clock = 0, left = 0, sum = 0;
    unsigned seed = 1;
    while (clock < 120.0) {
        seed = seed * 1103515245u + 12345u;
        const double dt = (1.0 + waver * (((seed >> 16) & 0x7FFF) / 16383.5 - 1.0)) / fps;
        clock += dt;
        sum += played_ms(static_cast<double>(static_cast<float>(dt)) * 1000.0, rate, left);
    }
    return sum / clock;
}

}  // namespace

int main() {
    for (double rate : {30.0, 60.0}) {
        const double native = 1000.0 / rate, own = std::floor(native) * rate;  // 990 and 960
        for (double fps : {60.0, 72.0, 75.0, 90.0, 120.0, 144.0, 165.0, 240.0, 360.0})
            for (double waver : {0.0, 0.004, 0.1})
                if (fps > rate * 1.15) {
                    const double ms = counted(rate, fps, waver);
                    check(std::fabs(ms - own) < 1.0, "above the native rate", fps, ms);
                }
        double left = 0;
        check(played_ms(native, rate, left) == static_cast<int>(native) && left == 0, "the native frame is the game's own", rate, 0);
        check(played_ms(400.0, rate, left) == 400 && left == 0, "a hitch counts in full", 2.5, 0);
        check(played_ms(0.0, rate, left) == 0 && played_ms(-1.0, rate, left) == -1 && left == 0, "no time, or less than none", 0, 0);
        std::printf("native %g FPS: %.0f ms a second; at 144 FPS %.0f, before %.0f\n", rate, own, counted(rate, 144, 0.004), 144 * std::floor(1000.0 / 144));
    }
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
