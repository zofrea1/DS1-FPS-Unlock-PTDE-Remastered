#pragma once

// Online play in Remastered.
//
// Remastered's executable is protected by Arxan. Besides putting some changed code back, its guards report changed
// game code to the player status the game sends FromSoftware's server: measured 2026-12-14, the camera fixes and the
// stamina tick at the first area load (code 0x1770, the tamper mark) and the soul counter at a pickup (0x177A). The
// FPS Unlock changes the game's code, so online it would be reported as tampering. Arxan can only be switched off
// before the game's own code starts, so this is decided at the start, for a Log In later too.
//
// Every run takes the protection over. Arxan is switched off with dearxan (tremwil, MIT OR Apache-2.0,
// third_party/dearxan) before the game starts, as PvP Overhaul switches it off its own way, so the FPS Unlock's
// changes are not reported. In return this guard keeps the game offline, or closes it, when anything else changes the
// game's code (its two code sections and its read-only data, method tables included) or a debugger is attached, so the
// switched-off protection cannot be used to play online with a cheat unreported. The game's own checks of a
// character's data, which FromSoftware's server makes, are not touched.
//
// - StartOffline = false: the game logs in at the start, and the guard watches from the start: any such change or a
//   debugger closes the game, with a message.
// - StartOffline = true: the game starts offline, where anything goes (a trainer, a debugger). The title menu's Log In
//   (patches.cpp, the login step) asks allow_login(): the whole compared image is checked at once; when only this DLL
//   changed it and no debugger is attached, the game goes online and the guard watches from then on, as with false.
//   Otherwise the game stays offline and a message says why.
//
// The reference is the executable on disk (fixed base, nothing to relocate). Allowed differences: what the game holds
// at its entry point, before any of its code has run (Arxan's start-up and dearxan's changes), and what this DLL
// writes later: every VirtualProtect this DLL makes on the game's image is recorded (its own import of VirtualProtect
// is pointed at the recorder; dearxan, linked into this DLL, goes through it too), and the bytes changed under it
// become the expected ones. The game's import table (.idata) is writable data and not compared, so an overlay that
// hooks the game's imports is not taken for a cheat.
//
// None of it runs beside PvP Overhaul (its d3d11.dll and d3d11_mod.ini in the game folder: it switches the protection
// off and guards on its own terms), when a bundled mod has taken the protection over (Prepare to Co-op, extension.h),
// when Seamless Co-op's launcher (or ModEngine 2's) started the game, or once Seamless Co-op (ds1sc.dll, its own
// networking and its own Arxan switch) is loaded. A run where ChainDll loads another mod keeps the protection off and
// the guard stands aside (stand_aside): whoever chains mods is trusted with what they change.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

namespace onlineguard {

enum class Outcome {
    NotTaken,  // PvP Overhaul, Seamless Co-op, or not started: nothing was done
    On,        // Arxan switched off at the entry point, the guard running
    Failed,    // dearxan or the reference failed: the caller keeps this run offline
};

// DllMain (attach), before anything else changes the game: takes the protection over unless PvP Overhaul is installed
// or Seamless Co-op's launcher started the game. Then this DLL's writes to the game's image are recorded from here on,
// dearxan is started, and `early` runs from its callback at the game's entry point. False: nothing was done, run
// `early`.
bool attach(HMODULE self, const wchar_t* dll_path, void (*early)());

// The worker thread, once its log is open: waits for dearxan's callback and logs the outcome.
Outcome wait();

// The login step: true when the game may go online now (the guard watches from then on). False keeps it offline: the
// protection is on in this run, or something else changed the game's code (a message says so).
bool allow_login();

// ChainDll is about to load another mod (proxy.cpp): no checks from here on, nothing closes the game, and allow_login
// is true while the protection is off. Nothing when the guard was not taken.
void stand_aside(const char* why);

// The guard watches from now on, offline too: StartOffline could not hold the login (patches.cpp), so the game may go
// online without asking allow_login().
void enforce_now(const char* why);

}  // namespace onlineguard
