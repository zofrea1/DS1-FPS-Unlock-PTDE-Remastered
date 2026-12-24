#pragma once

// FasterLoads: the game works a load off in steps, one after the other, a frame each, so while the loading screen is up
// a frame that waits (for the frame rate cap, or for the display with vertical sync on) only makes the load longer.
// Both editions ask this once a frame whether to wait, and it writes to the log how long each loading screen was up.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>

#include "log.h"

// The rate behind a loading screen: the highest MaxFPS can be. (No cap at all would hand the game steps shorter than the
// shortest one it is given anywhere, and count its clocks too fast.)
constexpr int kLoadFps = 1000;

inline std::atomic<bool> g_faster_loads{true};  // FasterLoads
inline std::atomic<bool> g_load_fast{false};    // now: frames do not wait
inline std::atomic<bool> g_test_vsync{false};   // diagnostics: presents as with vertical sync on (Remastered)

class LoadWatch {
public:
    // Once a frame. `state` is the game's own for its loading screen (FrpgMenuMan): 0 none, 1 fading in, 2 up, 3 fading
    // out, 4 gone (the dialog still open). Behind the first two the world is not to be seen, and it stands still.
    void frame(int state) {
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (!freq_) {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            freq_ = f.QuadPart;
        }
        const bool fast = (state == 1 || state == 2) && g_faster_loads.load(std::memory_order_relaxed);
        g_load_fast.store(fast, std::memory_order_relaxed);
        const bool screen = state >= 1 && state <= 3;
        if (screen && !screen_) {
            start_ = now.QuadPart;
            full_ = 0;
            frames_ = 0;
            longest_ = 0;
            was_fast_ = false;
        } else if (screen || screen_) {
            ++frames_;
            if (now.QuadPart - last_ > longest_) longest_ = now.QuadPart - last_;
            if (state_ == 2) full_ += now.QuadPart - last_;
        }
        if (fast) was_fast_ = true;
        if (!screen && screen_) {
            const double took = seconds(now.QuadPart - start_);
            LOG_INFO("Loading screen: %.2f s, %.2f of them fully up; %d frames (%.0f a second, the longest %.0f ms)%s", took,
                     seconds(full_), frames_, took > 0 ? frames_ / took : 0.0, seconds(longest_) * 1000.0,
                     was_fast_ ? ", not held back (FasterLoads)" : "");
        }
        screen_ = screen;
        state_ = state;
        last_ = now.QuadPart;
    }

private:
    double seconds(LONGLONG t) const { return static_cast<double>(t) / static_cast<double>(freq_); }
    LONGLONG freq_ = 0, start_ = 0, full_ = 0, last_ = 0, longest_ = 0;
    int frames_ = 0, state_ = 0;
    bool screen_ = false, was_fast_ = false;
};
