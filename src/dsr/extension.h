#pragma once

// Another mod built into the same dinput8.dll on top of this one (Prepare to Co-op Edition for Remastered is). Such a
// build compiles this mod's sources (src\dsr\sources.txt) and its own definition of dsr_extension(); the FPS Unlock on
// its own links extension_none.cpp, which has none. The calls come at fixed points of this mod's own start-up, so the
// bundled mod needs no other hooks into it. With no extension every one of them is skipped and this mod behaves as on
// its own.
//
// Arxan: Remastered's executable is protected by Arxan, whose start-up code checks the game's code before the game
// runs and whose guards later put back some patched instructions (FixCamera's calls, FixStaminaTick). A bundled mod may
// neuter it (Prepare to Co-op does, with dearxan, and only behind its own safety checks): `attach` then holds this
// mod's DllMain changes until that is done, and `wait_patching` holds its patches.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct IDXGISwapChain;

struct DsrExtension {
    // For the log, e.g. "Prepare to Co-op Edition v2.8.0".
    const char* name;
    // DllMain (process attach), before this mod changes anything in the game. `early` is this mod's own DllMain work
    // on the game (the watch on its DXGI factory). Returns true when the bundled mod calls `early` itself, once the
    // game may be changed (Prepare to Co-op: from dearxan's callback, after Arxan is neutered and before the game's
    // entry point runs), on whatever thread that is; false to have it run now, as on its own.
    bool (*attach)(HMODULE dll, void (*early)());
    // The start-up thread, before this mod changes the game there (its settings page, its patches, SkipIntro and
    // StartOffline): blocks until the game may be patched. Returns true when Arxan is neutered (patches then stay
    // in), false when it runs as usual. Left out (nullptr): no wait.
    bool (*wait_patching)();
    // The start-up thread, after the settings are logged, after FPS Unlock Settings is installed (so the bundled mod
    // can add its page) and before this mod patches the game. With FPSUnlock off it is called all the same.
    void (*start)(HMODULE dll);
    // True: the watch on the game's DXGI factory and the swap chain's Present hook go in even when FPSUnlock or
    // SettingsMenu is off (the bundled mod draws in the game's frame). Asked from DllMain (or `early`).
    bool (*wants_present)();
    // Each swap chain the game makes (its Direct3D 11 device: GetDevice), on the thread that made it.
    void (*swap_chain_created)(IDXGISwapChain* swap_chain);
    // Each Present of the game's swap chain (the render thread), before this mod's own pictures are drawn.
    void (*present)(IDXGISwapChain* swap_chain);
    // True when the bundled mod hooks the game's Steam imports itself (SteamAPI_RunCallbacks and the interfaces).
    // Remastered's FPS Unlock hooks none of them today; a later one asks this first, as the PTDE one does
    // (src\ptde\extension.h). Left out (nullptr): the bundled mod hooks them.
    bool (*hooks_steam_imports)();
    // True once Arxan is neutered (so far as the bundled mod knows), at any time; false before and when it is not.
    bool (*arxan_neutered)();
    // True when the bundled mod runs the game's networking itself (Prepare to Co-op: online play goes through its own
    // sessions, with FromSoftware's servers cut off): StartOffline then leaves the launch setting as it is, as it
    // does for Seamless Co-op (ds1sc.dll). Left out (nullptr) or false: StartOffline as on its own.
    bool (*runs_networking)();
};

// nullptr when nothing is bundled.
const DsrExtension* dsr_extension();

// This mod's Remastered version, for a bundled mod's log and title.
const char* dsr_fps_unlock_version();
