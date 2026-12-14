#pragma once

#include <cstddef>
#include <string>

// Remote control for development (diagnostics builds; a release build has none), as the PTDE FPS Unlock's
// (src/ptde/remote.h): lets a script drive and inspect the running game without the PC's keyboard or mouse.
//
// Commands are lines written to fpsu-cmd.txt beside DarkSoulsRemastered.exe (fpsu-dsr-cmd.txt, the older name, is read
// as well). A thread of its own takes the file every 100 ms, so commands work at the title, in menus and while the
// game's own threads are stuck. Each command's answer goes to the log and is appended to fpsu-remote.txt there: a line
// "> COMMAND", then the answer's lines. Answers that come later (a picture saved, a game-thread command) are appended
// when they come.
//   say TEXT                   echo TEXT (a marker for the script)
//   fps N                      frame rate cap N
//   pad BUTTONS MS [LT RT]     hold buttons on controller slot 0 for MS ms (A B X Y START BACK LB RB LS RS UP DOWN LEFT
//                              RIGHT, joined with +; or none), the triggers 0-255
//   stick LX LY RX RY MS       hold both sticks (-32768..32767) for MS ms; stick LX LY MS: the left stick (-1..1)
//   pos                        the player's position
//   tp X Y Z [FACING], face F  put the player there / turn the player
//   warp AREA BLOCK POINT      as the scripts' WarpNextStage
//   flag ID, setflag ID 0|1    an event flag, read or set on the game thread
//   shot NAME                  the next picture as NAME.bmp in the game folder ("shot NAME: saved" once written);
//                              shots NAME N MS: N of them, MS ms apart
//   peek ADDR [N]              N qwords (an address below the image's size is an offset in the game)
//   stacks                     every thread's call stack (game+RVA, module+offset): what a stuck game is doing
//   open 0|1, rate, fakefocus 0|1, footik ..., sfx ..., camrec ..., landcarry, stepdown, snapcap, sfxexp, mark TEXT,
//   screens, pcprobe, pcreport: see settingsmenu.cpp
// A line none of these knows goes to the bundled mod's extension (remote_set_extension), then "unknown".
void remote_start(const wchar_t* dll_path);
bool remote_enabled();
// Commands run as if read from fpsu-cmd.txt, separated by ';'.
void remote_queue(const std::string& commands);
// Commands of a mod built together with this one (Prepare to Co-op's diagnostics): a line this file does not know
// goes to `fn`, which writes its answer to `reply` (at most `size` bytes, lines separated by '\n') and returns true when
// it knew the command. Called on the remote control's thread (set flags there; act on the game thread).
using RemoteExtension = bool (*)(const char* line, char* reply, size_t size);
void remote_set_extension(RemoteExtension fn);
// A line for fpsu-remote.txt (and the log) from any thread: answers that come after their command.
void remote_note(const char* fmt, ...);
// From the game thread's update (the simulation hook): runs the commands that touch game state (flag, setflag).
void remote_game_frame();
// Diagnostics, FPSUnlock = false with RemoteControl on (the anti-cheat baseline): with no simulation hook, the overlay's
// frame callback runs those commands instead (remote_present_frame), once remote_frames_from_present() was called.
void remote_frames_from_present();
void remote_present_frame();
