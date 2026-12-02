#pragma once

// The player's network sample (D6 of Prepare to Co-op's Remastered port: its NetworkTickRate shares this mod's patch).
// The player's character sends its update (packet type 1) when the PadManipulator's counter [+0x238] runs out. The
// update 0x3976E0 counts the counter down (0x3976FE), tests it (0x3978D8: `cmp [rsi+238h], r13d`, r13d = 0, then
// `jg` past the send) and reloads it once it is at 0 or below (0x397AB9). The game reloads with `mov` 10 frames (a sixth
// of a second at 60 FPS); FixGhosts makes that an `add` of 10 << 16 and counts 1/65536 of a 60 FPS frame, so the rate
// holds at any frame rate (patches.cpp, patch_ghosts). These functions are the one writer of the reload: a rate asked
// for before FixGhosts' patch goes in is carried over when it does, and FixGhosts' own check takes the reload with any
// value. They work with FPSUnlock or FixGhosts off as well (the reload then stays in frames).
//
// The send test's stub mirrors PTDE's (Prepare to Co-op's src/coop/netrate.cpp, send_test at 0xE1DDE4). It holds the
// counter at minus one reload or above, so a game drawing fewer frames a second than the rate sends every frame and
// builds up no debt (with the `add` reload the counter otherwise sinks further below zero at every send). It also
// counts the sends. The game's own `mov` reload never goes below zero, so there the floor changes nothing.
//
// From any thread; quick (one lock, at most four bytes of code written).

// Puts in the send test's stub (once; later calls return the same answer). False when the update's code is not this
// build's (logged once).
bool netsample_install();
// Sends `per_second` updates a second: 6 or less is the game's own (10 frames). False when the reload is neither the
// game's `mov` nor FixGhosts' `add` (logged once).
bool netsample_set_rate(int per_second);
// The rate the reload holds through netsample_set_rate (0: never set).
int netsample_rate();
// True when the counter runs in FixGhosts' units of real time (its `add` reload); false in the game's frames.
bool netsample_real_time();
// The sends the stub has counted since it went in (0 without it). Wraps at 2^32.
unsigned long netsample_sends();
