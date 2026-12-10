#pragma once

#include <windows.h>

// On a DARKSOULS.exe this mod does not support (patches_supported_build) nothing of the game is changed, and the
// player would only learn why from the log. This puts a few lines of text at the top of the screen for the game's
// first 60 seconds (its logos, notices and the title screen), drawn with Direct3D 9 right before each frame is presented.
// It uses no address of the game: the import of Direct3DCreate9 is found by name, and CreateDevice and Present are
// hooked on the objects the game is handed. `mod` names what is not running (a mod built into this one, or nullptr
// for DS1 FPS Unlock). Called from DllMain, before the game calls Direct3DCreate9.
void buildnotice_install(const char* mod);
