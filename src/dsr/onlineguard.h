#pragma once

// Online play in Remastered (StartOffline = false).
//
// Remastered's executable is protected by Arxan. Besides putting some changed code back, its guards report changed
// game code to the player status the game sends FromSoftware's server: measured 2026-12-14, the camera fixes and the
// stamina tick at the first area load (code 0x1770, the tamper mark) and the soul counter at a pickup (0x177A). The
// FPS Unlock changes the game's code, so online it would be reported as tampering.
//
// With StartOffline = false the run takes the protection over. Arxan is switched off with dearxan (tremwil,
// MIT OR Apache-2.0, third_party/dearxan) before the game starts, as PvP Overhaul switches it off its own way, so the
// FPS Unlock's changes are not reported. In return this guard closes the game when anything else changes the game's
// code (its two code sections and its read-only data, method tables included) or a debugger is attached, so the
// switched-off protection cannot be used to play online with a cheat unreported. The game's own checks of a
// character's data, which FromSoftware's server makes, are not touched.
//
// The reference is the executable on disk (fixed base, nothing to relocate). Allowed differences: what the game holds
// at its entry point, before any of its code has run (Arxan's start-up and dearxan's changes), and what this DLL
// writes later: every VirtualProtect this DLL makes on the game's image is recorded (its own import of VirtualProtect
// is pointed at the recorder; dearxan, linked into this DLL, goes through it too), and the bytes changed under it
// become the expected ones. The game's import table (.idata) is writable data and not compared, so an overlay that
// hooks the game's imports is not taken for a cheat.
//
// None of it runs with StartOffline = true (the game stays offline, the protection stays as the game has it), beside
// PvP Overhaul (its d3d11.dll and d3d11_mod.ini in the game folder: it switches the protection off and guards on its
// own terms), when a bundled mod has taken the protection over (Prepare to Co-op, extension.h), or once Seamless Co-op
// (ds1sc.dll, its own networking) is loaded.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace onlineguard {

enum class Outcome {
    NotTaken,  // StartOffline, PvP Overhaul, or not started: nothing was done
    On,        // Arxan switched off at the entry point, the guard running
    Failed,    // dearxan or the reference failed: the caller keeps this run offline
};

// DllMain (attach), before anything else changes the game: takes the protection over when the INI's StartOffline is
// false and PvP Overhaul is not installed. Then this DLL's writes to the game's image are recorded from here on, dearxan
// is started, and `early` runs from its callback at the game's entry point. False: nothing was done, run `early`.
bool attach(HMODULE self, const wchar_t* dll_path, void (*early)());

// The worker thread, once its log is open: waits for dearxan's callback and logs the outcome.
Outcome wait();

}  // namespace onlineguard
