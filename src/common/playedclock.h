#pragma once

#include <cmath>

// The time played, in the save and on the menus (INI FixTimers).
//
// Once a frame the game adds the frame's milliseconds to it, cut to a whole number (PTDE fn 0xC02F50, Remastered
// 0x758C59). So each frame loses up to a millisecond, and how many it loses hangs on the frame rate: the original's
// 1/30 s gave 990 ms a second and Remastered's 1/60 s 960; at 144 FPS it is 864 and at 360 it is 720. In frames shorter
// than the native one the native share is counted now, and what a whole number cuts off is kept for the next frame. Both
// editions take the original's 30 FPS as the native rate.
inline int played_ms(double ms, double rate, double& left) {
    const double native = 1000.0 / rate;
    if (!(ms > 0.0) || ms > 0.97 * native) return static_cast<int>(ms);  // the native rate and below: the game's own
    left += ms * std::floor(native) / native;
    const int whole = static_cast<int>(left);
    left -= whole;
    return whole;
}
