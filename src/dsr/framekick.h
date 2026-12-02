#pragma once

// The game's low frame rate kick ("Framerate is insufficient for Online play. Returning to the Title menu."), as in
// Prepare to Die Edition (src/ptde/framekick.h). MoveMapStep keeps a frame rate meter at +0x140 (PTDE +0xF0), built
// by 0x1B5F50 and fed every frame by 0x1B5FA0 (from the step update, at 0x250C4D) unless a menu or a load holds the
// clock: it spreads the real time since the last frame over one-second buckets and keeps the last 30. Once it has 30
// seconds, it stores their average at meter+8 and, at 15 FPS or less, sets meter+0xC (MoveMapStep+0x14C) at 0x1B61A3.
// While online (0x2CB0E0, GameMan+0xB7D), the step's network checks (0x251FF0, reading +0x14C at 0x252073) then call
// the Lua handler OnFpsDisconnection (0x485C30, from 0x252121) and set GameMan+0xB7C (0x2CB100, PTDE GameMan+0xB4C),
// which keeps the game offline until it is restarted.
// A single pause is enough: the game frozen for about 20 seconds (a debugger, a stuck driver) leaves too few frames in
// the last 30 seconds.
// With FixFramerateKick the flag write is left out; the meter still measures (meter+8), nothing reads it. Applies
// whether or not FPSUnlock is on. Needs the supported executable (recognized before this is called).
bool framekick_install(bool fix);
