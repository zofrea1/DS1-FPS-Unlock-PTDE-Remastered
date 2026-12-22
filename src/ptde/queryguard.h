#pragma once

// The game's two visibility counts, the lens flare's (0xFD3A20) and the scene brightness's (0xF3FE30), each ask an
// occlusion query kept at +0x10 of an object; a second object of 8 bytes ({vtable 0x10DA974, the first}) hears of the
// device's resets for it. When the display device is lost (a remote desktop closed, a display switched off, a
// full-screen change) the game releases them (0x590CA0, which leaves a null) and makes them again after the reset
// (0x590CC0, which does not look whether that worked). Both counts use what is there without a
// test: a frame in between, or a query that could not be made, ended the game (2026-12-03, 0xF3FE4A, reading 0).
// With the guard a stand-in takes the place of the missing query. It answers "device lost", which both counts already
// take as "no count this time", until the game makes a real one at its next reset.
bool queryguard_install();
