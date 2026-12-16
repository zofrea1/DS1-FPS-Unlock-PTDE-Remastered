#pragma once

#include <cstddef>
#include <cstdint>

// Changing the game's code while it runs (the Dark Souls 1.0 rules switch at any time, v100.h). A few bytes of a
// routine are rewritten while every other thread of the game is paused and none of them is inside one of the changed
// runs, so no thread ever runs half of the old code and half of the new. A thread found inside one is let go and the
// write tried again a moment later.
//
// The pages are made writable before the threads are paused and put back after, so nothing that could wait on a
// paused thread (a lock in a hook of VirtualProtect, the heap) runs while they are.

struct LiveWrite {
    uint8_t* at;
    const uint8_t* bytes;
    size_t size;
};

// Writes every run of WRITES, all together. False when the pages could not be made writable or the threads kept
// being inside the runs (nothing is written then); WHAT goes to the log with the reason.
bool live_patch(const LiveWrite* writes, int count, const char* what);
