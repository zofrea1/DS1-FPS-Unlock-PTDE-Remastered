#pragma once

#include <string>

// Diagnostics: what Remastered's own cheat detection would report about this game, read offline.
//
// Before each player status report to FromSoftware's server the game collects a list of codes from its protection
// (0x1520d0, into the status object's list at +0x340) and sends it as the status member AntiCheatFlags (id 0x64).
// 0x1770 in that list is the protection's tampering mark; the other codes are what every game reports (PvP Overhaul
// strips 0x1770 and lets only those through). Offline the status is never sent, so these commands ask the protection
// for the list themselves, on the game thread, into a scratch list:
//   acflags   the codes now (and the status object's own lists), each 0x1770 and unknown code marked
//   acold     replays FPS Unlock 3.2.0's three patches inside functions the protection checks (the sprint stamina
//             store at 0x31FD7F and the follow camera's two calls at 0x23518C / 0x23527A), as calls into stubs that do
//             what the original code did, so only the bytes differ; PatchWatch sees whether they are put back
//   acpad N [x|w]  N blocks above the image the way the hooks' stub pages are placed (x executable, w read/write/
//             execute), nothing pointing at them: whether the allocations alone are noticed
//   acrestore MASK  FixGhosts' former sites with their bit set get the game's bytes back (FixGhosts up to 3.6.0
//             patched them; it now wraps the functions' vtable slots and leaves them alone)
// With FPSUnlock = false and RemoteControl on, a diagnostics build still runs the page and the remote control (the
// commands then run from the swap chain's Present), so the same commands measure the game with none of the fixes.
//
// Measured 2026-12-13 (offline, Steam 1.03.1): the game alone reports 0x0 0x37A 0x3DE 0xAF0 0xE74 0x29D6 0x13C5E
// 0x1895C 0x4C4EBA at the title, then 0x1 0x317 0xA8F (0x3E7 later) in the world. FixGhosts' patches in the ghost
// replay code (0x395800..0x39AED0, any of its three groups) add 0x2332 within seconds to a few minutes; no other fix
// does, nor 3.2.0's three patches (the protection puts those back without a code), and 0x1770 never appeared.
// FixGhosts was reworked to leave that code alone (patches.cpp, patch_ghosts).
// Release builds leave all of it out.

// The commands above (remote control, game thread); false for any other line.
bool acprobe_command(const std::string& line);
// Whether LINE is one of them (it then waits for the game thread).
bool acprobe_is_command(const std::string& line);
