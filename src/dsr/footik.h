#pragma once

// Foot placement for the other players' characters (Prepare to Co-op's FootIkPlayers), the twin of the PTDE FPS
// Unlock's footik_set_players / footik_players (src/ptde/footik.h). FootIkNpcs' patch (patches.cpp,
// patch_foot_ik_npcs, always in place) asks this too: another player's character (WorldChrMan's player set past
// entry 0, ours) has its feet placed on stairs and slopes when this is on, and keeps its animation's feet (the game's
// own) when it is off. Off unless a bundled mod sets it (the FPS Unlock alone has no INI key for it, as on PTDE). Live,
// from any thread.
void footik_set_players(bool on);
// On, and FootIkNpcs' patch is in place.
bool footik_players();
