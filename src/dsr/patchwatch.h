#pragma once

#include <string>

// Diagnostics (PatchWatch): which of this mod's writes into the game's image the game takes back.
//
// Remastered's protection (Arxan) puts the original bytes back over some patched code a while into play, and the fix
// that patch carried stops working without a word. Every write this DLL makes into DarkSoulsRemastered.exe goes
// through VirtualProtect, so with [Diagnostics] PatchWatch the DLL's own import of it is pointed at a recorder from the
// start of DllMain (a bundled mod's writes included): the bytes before the write and after it give each patched run,
// its original bytes and the code that wrote it. The runs are checked four times a second; each change is logged (the
// original bytes back, or other bytes), with the time and the writer, and fpsu-patchwatch.txt in the game folder
// lists every run. With PatchWatch off nothing of it goes in; release builds leave all of it out.

// DllMain, with PatchWatch on, before anything else: start recording this DLL's writes into the game's image.
void patchwatch_record_start(void* self_module);
// The worker, with PatchWatch on: start checking the recorded runs. DIR ends with a backslash.
void patchwatch_start(const std::wstring& dir);
// "pw": the summary in the log (runs, how many are as written, original back, other bytes) and the file now.
bool patchwatch_command(const std::string& cmd);
