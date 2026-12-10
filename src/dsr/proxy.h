#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Forwards DirectInput8Create to the system DLL and scales the system mouse
// once the high-refresh scheduler is active. The game imports only this symbol.
extern "C" __declspec(dllexport) HRESULT WINAPI DirectInput8Create(
    HINSTANCE instance, DWORD version, const GUID* interface_id, void** output, void* outer);

// FPS Unlock Settings: a key of the system keyboard as the game last read it (DirectInput key code), and whether
// the game gets no keyboard or mouse input (while the page is open).
bool proxy_key(int dik);
void proxy_set_blank(bool on);
// ChainDll: loads the other mod's renamed dinput8.dll named in the INI (once; also at the game's first
// DirectInput8Create) and says in the log what happened. Call after the log is open.
void proxy_chain_load();
