#pragma once

// HideMouseCursor: the game never hides the mouse pointer (it only sets the arrow as its window class cursor), so a
// controller player has it sitting on the screen. Over the game window the pointer is hidden once the mouse has not
// moved for two seconds, and comes back as soon as it moves (menus that take the mouse keep working).
//
// A thread waits for the game window and subclasses it; the hiding itself happens on the window's own thread
// (WM_SETCURSOR, and a timer the subclass starts there).
//
// The same subclass notes the keys the window is told about (WM_KEYDOWN / WM_KEYUP), for FPS Unlock Settings: its
// keys come from the game's DirectInput keyboard reads, and a mod that takes those from the game (DSfix 3.0's DDTM
// Controller Fix reads the keyboard itself and gives the game none) left the page without its key. The window's
// messages are a second source that does not pass through the game's input.
// hide: HideMouseCursor. The subclass is made either way.
bool cursor_start(bool hide);

// A key as the game window was last told (a virtual key code); false while the window is not in front.
bool window_key(int vk);
