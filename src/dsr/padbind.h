#pragma once

#include <string>

// FixController (Remastered): a controller that the game reads but never answers to.
//
// The game's input manager (QInputMgrWindowsFantasy, the global at 0x1CB5490) holds the devices: keyboard, mouse, four
// XInput slots (type 3, connected at +0xC) and four DirectInput pads. What a button does comes from another list, the
// binding manager's (QBindingInfoMgrWindowsFantasy, 0x1CB5420), which has an XInput entry (kind 1) only when its sync
// (method +0x60, 0xC96330) has run while a slot was connected. The input update (method +0x18, 0x1808D0) runs that sync
// when the manager's "devices changed" byte (+0x81) is set, and only three places set it: the manager's start (0x180660)
// and the window's WM_DEVICECHANGE arrival and removal (0xC930A0, 0xC93110; HID devices only). Each looks at the slots
// at that moment. The game also looks at the slots every 5 seconds (0xC93A29), but that sets +0xC alone: a controller
// first seen there is read every frame, and every action looks its button up in an empty list, so nothing happens in
// the game until Windows reports some HID device coming or going. That is a controller that was not ready yet when the
// game started or when Windows announced it (a wireless one; Steam Input's, which is no Windows device and is never
// announced). FPS Unlock Settings reads the same XInputGetState calls, so its page answers to that controller while
// the game does not, as three players reported on the mod's page (2026-12-02 to 12-24). Prepare to Die Edition has
// other input code and its own FixController (src/ptde/controller.cpp).
//
// The fix: after each input update, the game's own sync runs when a slot is connected and there is no XInput entry; it
// makes the bindings as at the start, the player's own settings included. After the update, not before the next: the 5
// second look and the first read of the new controller are in the same update, and a button prompt drawn in that frame
// takes the first XInput entry without looking whether there is one (0x54C4C9: the game crashes).
// Independent of FPSUnlock. Needs the supported executable (recognized before this is called).
bool padbind_install(bool fix);

// Diagnostics: `padbind` (the devices and the bindings, in the log), `padfix 0|1` (the fix off and on while playing).
bool padbind_command(const std::string& cmd);
