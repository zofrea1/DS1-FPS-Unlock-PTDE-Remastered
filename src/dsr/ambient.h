#pragma once

#include <string>

// FixAmbientSound (Remastered): an area's ambient sound that stays silent until the game is loaded again.
//
// Every map has one looped background sound (the event y<area><block>00000 of the sound bank frpg_xm<area>), beside the
// sounds placed in the map. While the player walks, MoveMapStep's main state asks for the map the player stands on
// (0x44ADD0, from 0x25092F), and the sound update (0x449BB0, every frame) hands that to 0x44AE00 on the sound manager
// [0x1C7A8D8]:
//   +1A1 asked for in this frame   +1A2, +1A3 the area and block asked for   +1A4 on   +1A5, +1A6 the current ones
//   +1A8 the sound's handle        +1D8 the one fading out                    +1E0 its volume
//   +1E4 the current sound's id    +1E8 the fading one's                      +1EC a cross-fade runs
// Prepare to Die Edition (0xD8A3F0) starts the sound in every frame that finds it stopped. Remastered, which added the
// cross-fade between areas, starts one only when the id asked for is not the id in +1E4, and never looks whether it
// plays. So the area stays silent when
//   - nothing asked for it in a frame: 0x44AE00 stops the sound and keeps the id. Each move to another place without the
//     title menu (a death, a warp, a summon, the way home) has such frames, and back in the same map the id is the same;
//   - the sound could not be made: a bank still loading does not know the event, the game gets an empty handle
//     (0x102BAB0, 0x101D5D0) and notes the id all the same;
//   - the sound ended some other way.
// Only another map's id, or a load from the title menu (0x44B190, from LoadGameStep), starts a sound again.
//
// The fix: when the current area's sound was wanted and stopped for half a second, with no cross-fade running, the id
// in +1E4 becomes -1, as the load from the title menu leaves it, and the game starts the sound itself in its next
// update. When it still cannot (the bank is not there yet, or has no such sound: m12_01, m18_01), the same again half a
// second later, as the original game does in every frame.
//
// Goes in at the call 0x44A1D3, on the game's thread. Independent of FPSUnlock. Needs the supported executable
// (recognized before this is called).
bool ambient_install(bool fix);

// Diagnostics: `ambient` (the state after the last sound update and what was counted, in the log; reads only),
// `ambientfix 0|1` (the fix off and on while playing).
bool ambient_command(const std::string& cmd);
