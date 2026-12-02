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
// The send test is the bundled mod's, as on PTDE (Prepare to Co-op's netrate.cpp, a hook on 0x3978D8 like PTDE's
// send_test at 0xE1DDE4): it holds the counter at netsample_floor() or above, so a game drawing fewer frames a second
// than the rate sends every frame and builds up no debt (with the `add` reload the counter otherwise sinks further
// below zero at every send).
//
// From any thread; quick (one lock, at most four bytes of code written).

// Sends `per_second` updates a second: 6 or less is the game's own (10 frames). False when the reload is neither the
// game's `mov` nor FixGhosts' `add` (logged once).
bool netsample_set_rate(int per_second);
// The rate the reload holds through netsample_set_rate (0: never set).
int netsample_rate();
// True when the counter runs in FixGhosts' units of real time (its `add` reload); false in the game's frames.
bool netsample_real_time();
// The send counter's floor: minus one reload, in the units the reload holds now (INT32_MIN when the reload is neither
// form). Read it at every test: FixGhosts' patch changes the units.
int netsample_floor();
