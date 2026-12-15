#pragma once

// AllowHotkeys (PTDE). The game sets up its DirectInput keyboard (DLUID::KeyboardDevice, 0x644A20: SetDataFormat,
// then SetCooperativeLevel at 0x644B5B) as non-exclusive, in the foreground or the background, and adds DISCL_NOWINKEY
// (0x10) while the input manager's byte +0x137 reads 0 (0x644B3E). The manager starts with 1 (0x581B0F); the game's
// start-up (0xF72930) sets it to 0 through 0x581130, which also sets each device up again. Windows' DirectInput keeps
// the Windows key from Windows by registering such a keyboard's raw input with RIDEV_NOHOTKEYS (SysWOW64 dinput8.dll,
// read 2026-12-14: its raw input table holds a keyboard entry with that flag alone, for a non-exclusive keyboard
// asking for no Windows key), and that flag holds back every hotkey any program registered (RegisterHotKey) while the
// game's window is in front. The user's SoundSwitch hotkey Ctrl+F10 did nothing in PTDE while it worked in
// Remastered, whose keyboard asks for no such thing. With AllowHotkeys the jump at 0x644B42, which leaves the flag out
// when the byte reads 1, always jumps: the keyboard never asks for DISCL_NOWINKEY.
bool hotkeys_install(bool allow);
