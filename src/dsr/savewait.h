#pragma once

// The online guard is about to end the game (onlineguard.cpp), and the game saves often, on a thread of its own, into the player's
// DRAKS0005.sl2. Ended within that, the file could stay half written. So the end waits until no save runs, and holds the file from
// then on, so that none begins.

namespace savewait {

// Waits while a file `folder`\*\`name` is being written: somebody has it open, or its last writing is less than a second ago (a
// save may open it more than once). `limit_ms` at most. True: none is, and all of them are held now (the handles are never closed:
// the process ends). With no save about it takes no time. Opens for reading only, and never while a save may be under way.
bool until_saved(const wchar_t* folder, const wchar_t* name, unsigned limit_ms);

// The game's own: Documents\NBGI\DARK SOULS REMASTERED, DRAKS0005.sl2, three seconds.
void before_the_end();

}  // namespace savewait
