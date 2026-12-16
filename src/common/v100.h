#pragma once

#include <cstddef>
#include <cstdint>

// Dark Souls 1.0 (DarkSouls10): the game's rules as they were on the 1.00 disc, the version before every patch.
//
// Worked out from the 1.00 PlayStation 3 disc against the final game (Prepare to Co-op's docs/DARK-SOULS-1.0.md tells
// how, and what was left out: 1.0's bugs and data mistakes stay fixed). Nothing of the disc is carried: the mod holds
// its own table of numbers (v100_table.inc: which field of which param row, the final value and the 1.0 value) and a
// few code changes of its own, and applies them in memory to the game's own data.
//
// Phase 1 (this): the params (souls, humanity, enemy toughness and AI, weapons, armour, spells, drops, prices, the
// Demon Ruins and Lost Izalith rushes) and three rules in the game's code: the equip load base (34 + Endurance), the
// weight classes (at 25% / 50% / 100% exactly, and the Dark Wood Grain Ring's flip up to 50%) and the item discovery
// humanity gives. Map, event and script changes follow in later phases.
//
// It can be switched at any time, both ways. Values are written over the game's own and written back when it is
// switched off: a value that holds neither the final nor the 1.0 value (another mod's, a cheat's) is left alone. What
// the game copies when it loads a character (an enemy's HP, souls and AI) takes the new rules at the next load: a
// rest at a bonfire, a warp, a death or a quit to the title screen.
//
// Who decides: the FPS Unlock's own setting (DarkSouls10 in its INI, the "Game rules" page) when it runs alone; a
// bundled mod (Prepare to Co-op) instead, through set_bundled: there the host of a session decides for everyone in it.

namespace v100 {

// The game's side (src/ptde/v100game.cpp, src/dsr/v100game.cpp).
struct GameOps {
    int game = 0;  // the column of the table's field places: 0 Prepare to Die Edition, 1 Remastered
    const char* name = "";
    // The loaded PARAM file of the game's param slot SLOT, nullptr while there is none. Any thread.
    const uint8_t* (*param_file)(int slot) = nullptr;
    // The code changes on (true) or off. Returns false when they could not be made (another build, other bytes).
    bool (*code)(bool on) = nullptr;
    // The code changes as they are now in the game: 1 on, 0 off, -1 neither (bytes of someone else's). For the
    // watch on Remastered's protection, which can put original bytes back.
    int (*code_state)() = nullptr;
    // False while the rules may not apply in this run (Remastered alone: the game went online). Null: always.
    bool (*may_apply)() = nullptr;
};

// Once, at start-up: the game's side, and the FPS Unlock's own setting. Starts the upkeep thread, which applies the
// rules as soon as the game's params are loaded and whenever what is wanted changes.
void install(const GameOps& ops, bool own_setting);

// The FPS Unlock's own setting changed (its settings page, live). Any thread.
void set_own(bool on);
bool own();
// Something the game side's may_apply depends on changed: the upkeep looks again at once.
void wake();

// A bundled mod decides instead of the own setting: 1 the 1.0 rules, 0 the final game's, -1 back to the own setting.
// WHY goes to the log when it changes. Any thread.
void set_bundled(int state, const char* why);

// What is wanted now, and whether the game is at it.
bool wanted();
bool applied();
// Applied, or not wanted: nothing is pending (for a bundled mod that waits before telling others).
bool settled();

// The rules' version, for a bundled mod's handshake: games with the same version apply the same table.
constexpr uint16_t kRulesVersion = 1;

// What the last apply did, for a status line: values written, already right, left alone (someone else's), rows the
// game does not have.
struct Counts {
    int written = 0;
    int already = 0;
    int foreign = 0;
    int missing = 0;
};
Counts last_counts();

// Diagnostics: `v100 status|on|off|own` from a remote command.
bool command(const char* line);

}  // namespace v100
