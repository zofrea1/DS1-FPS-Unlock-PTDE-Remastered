#pragma once

// The player's network sample (D6 of Prepare to Co-op's Remastered port: its NetworkTickRate shares this mod's patch).
// The player's character sends its update (packet type 1) when the PadManipulator's counter [+0x238] runs out. The
// update 0x3976E0 counts the counter down (0x3976FE), tests it (0x3978D8: `cmp [rsi+238h], r13d`, r13d = 0, then
// `jg` past the send) and reloads it once it is at 0 or below (0x397AB9). The game reloads with `mov` 10 frames (a sixth
// of a second at 60 FPS). FixGhosts leaves that code as it is and wraps the update (patches.cpp, patch_ghosts): the
// counter counts the frame's whole 1/60 s ticks and a reload keeps what went past zero, so the rate holds at any frame
// rate, still in 60 FPS frames. These functions are the one writer of the reload's value (the only byte of the game's
// code there this mod changes, and only when a rate is asked for; FixGhosts takes the reload with any value). They
// work with FPSUnlock or FixGhosts off as well (the counter then counts one a frame).
//
// The send test is the bundled mod's, as on PTDE (Prepare to Co-op's netrate.cpp, a hook on 0x3978D8 like PTDE's
// send_test at 0xE1DDE4): it holds the counter at netsample_floor() or above. With FixGhosts a game drawing fewer
// frames a second than the rate sends every frame and builds up no debt either way (a reload keeps at least 1).
//
// From any thread; quick (one lock, at most four bytes of code written).

// Sends `per_second` updates a second: 6 or less is the game's own (10 frames). False when the reload is not the
// game's `mov` (logged once).
bool netsample_set_rate(int per_second);
// The rate the reload holds through netsample_set_rate (0: never set).
int netsample_rate();
// True when the counter counts real time (FixGhosts' wrapper: whole 1/60 s ticks); false one a frame.
bool netsample_real_time();
// The send counter's floor: minus one reload, in 60 FPS frames (INT32_MIN when the reload is not the game's `mov`).
int netsample_floor();
