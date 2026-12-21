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
// Phase 1: the params (souls, humanity, enemy toughness and AI, weapons, armour, spells, drops, prices, the Demon Ruins
// and Lost Izalith rushes) and three rules in the game's code: the equip load base (34 + Endurance), the weight classes
// (at 25% / 50% / 100% exactly, and the Dark Wood Grain Ring's flip up to 50%) and the item discovery humanity gives.
// Phase 2: the map scripts (v100_events.inc: single instructions swapped while they run, see event_pre) and the
// bonfire warp list (six bonfires only 1.06 made warpable). Phase 3: the maps' layout, the AI and talk scripts.
// Phase 4: the player's actions (v100_player.cpp: the greatswords' and great axes' two-handed R1).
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
    // Map events (FrpgEventIns): where an event keeps its id (int), the instruction that runs (a pointer to its record
    // in the script file: bank, id, the arguments' length and offset), those arguments with the event's parameters
    // put in (a pointer, null when it has none: then the script file's, [holder] + holder_file -> the file, whose
    // +0x44 is where the arguments start). Its slot (a short), and `next`, the link of the event manager's two lists
    // (at the manager's +0 and the pointer after).
    struct EventLayout {
        uint32_t id = 0;
        uint32_t instr = 0;
        uint32_t args = 0;
        uint32_t holder = 0;
        uint32_t holder_file = 0;
        uint32_t slot = 0;
        uint32_t next = 0;
    } events;
    // Restarts EV (an event of the manager's lists, ID its id) as a script's Set Event State (2003[08], Restart) does
    // once it has found it: the event's finish (restart) and a step to its first line, the game's own calls. Its done
    // mark is left out: every finish sets the flag "id + slot" (for the Chaos Servant door that is the door's open
    // flag, and Prepare to Co-op shares a door's end flag with the others), so the slot reads -1 for the finish's
    // length, as the game's done mark skips an event without one. Only on the main thread, from events_frame. False
    // when the event is not of the game's event class or the routines' bytes are not the game's. Null: no restarts.
    bool (*event_restart)(uintptr_t ev, int32_t id) = nullptr;
    // Puts this game's hook on the events' frame (the one call that updates every event once a frame): it calls
    // events_frame with the event manager before the update. Puts it back when the game's protection restored the
    // call; true while it is in. Called with event_hook, and again at each switch. Null: no restarts in this game.
    bool (*frame_hook)() = nullptr;
    // Puts this game's hook on the event dispatcher (around its one call) unless a bundled mod's hook calls
    // event_pre/event_post, or puts it back when the game's protection restored the call; true while it is in. Called
    // the first time the 1.0 rules apply, then by the upkeep while they are wanted. Null: no event rules in this game.
    bool (*event_hook)() = nullptr;
    // Puts this game's hook on the MSB loader's one call (it calls msb_patch), or puts it back when the game's
    // protection restored the call; true while it is in. Called the first time the 1.0 rules apply, then by the
    // upkeep while they are wanted. Null: no map layout changes in this game.
    bool (*msb_hook)() = nullptr;
    // The same for the AI scripts' loader (luaL_loadbuffer's entry: it calls lua_chunk) and the talk scripts' (after a
    // talk script is registered: it calls esd_loaded). Null: none in this game.
    bool (*lua_hook)() = nullptr;
    bool (*esd_hook)() = nullptr;
    // The resident EzState project (the .esd file from 0x6C on) of the talk script NAME (L"t101637"), found by name in
    // the game's EzState repository; 0 while none is loaded. For a switch while a talk script is loaded. Any thread.
    uintptr_t (*esd_project)(const wchar_t* name) = nullptr;
    // Whether there is a local player: none during a load and at the title screen (the maps' talk scripts may be
    // coming or going then).
    bool (*player_present)() = nullptr;
    // The player's actions (phase 4, v100_player.cpp): c0000.anibnd's TAE copies as the game holds them now (false
    // while not loaded). Null: not in this game.
    struct PlayerData {
        uintptr_t tae[33] = {};  // TAE n (a00 to a32), 0 where there is none
    };
    bool (*player_data)(PlayerData* out) = nullptr;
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

// The rules' version, for a bundled mod's handshake: games with the same version apply the same tables. 2: phase 2's
// table, event rules and warp list. 3: the shops' rows, the maps' layout. 4: the AI and talk scripts. 5: the player's
// actions. 6: the decisions of 2026-12-16 (the guard, walking while casting and Homing Soulmass final, Grant's 1.0
// attack, every shop row final added hidden but Oswald's Indictment price, the Chaos Servant door's message from both
// sides). 7: the missed parry final too. 8: a switch restarts the events waiting behind a rule's conditions.
constexpr uint16_t kRulesVersion = 8;

// Map events: the dispatcher's hook calls these around each instruction an event runs (the game's main thread). While
// the 1.0 rules apply, an instruction of v100_events.inc is swapped for that one step: the event points at our copy of
// the instruction and our arguments, and back at the game's right after. Nothing of the script itself is written, so
// a switch takes effect at the next instruction. The game reads an IF line once per run and keeps the conditions it
// made while the event waits, so the events that wait behind a rule's conditions (the Chaos Servant door's two, the
// Hellkite's two, Firelink's bonfire) are restarted by a switch, only while they stand at that wait (see
// kV100EventRestarts): they read the rules again, as at a load.
void event_pre(uintptr_t ev);
void event_post();
// Once a frame on the main thread, before the events' update (the game side's frame hook), with the event manager
// (0 while there is none): after a switch, restarts the events waiting behind a rule's conditions (kRulesVersion 8).
void events_frame(uintptr_t manager);
// The maps' layout (v100_msb.inc: the enemies the patches moved, the Four Kings' interval, the Crystal Cave hints):
// the game side's hook hands each map's MSB file bytes (MAP is its name, L"m14_01_00_00") before the game reads them;
// while the 1.0 rules are wanted, the final values in them become 1.0's. A map already loaded keeps its layout until
// it loads again (a warp, a death, a quit), so a switch takes effect there; a rest keeps it. Any thread.
void msb_patch(const wchar_t* map, uint8_t* bytes, size_t size);

// The scripts (v100_scripts.inc). AI: the game side's hook at luaL_loadbuffer's entry hands each chunk (NAME as the
// game gives it, its bytes and size); while the 1.0 rules are wanted and it is one of ours with every final word in
// place, BUF and SIZE come back as our patched copy (the game's own copy is never written). An area's AI takes them at
// its next load. Talk: the hook after a talk script is registered hands its name (L"t101637"), its resident EzState
// project and its file's size; the 1.0 bytes are written in place while the rules are wanted, the final ones put
// back while not (talk_tick does the same for the talk scripts already loaded when the rules switch). Any thread.
// TEST (the game side's): loads BUF once with the game's own luaL_loadbuffer on CTX (the lua_State at hand) and takes
// the result off its stack again: 1 the game takes it, 0 it refuses it (CODE its answer), -1 not known (that state is
// not laid out as we know it). A patched copy the game refuses is never handed over: the final script runs.
using LuaTest = int (*)(void* ctx, const uint8_t* buf, size_t size, const char* name, int* code);
void lua_chunk(const char* name, const uint8_t** buf, size_t* size, LuaTest test, void* ctx);
void esd_loaded(const wchar_t* name, uint8_t* project, size_t file_size);
// The Sen's Fortress firebomb giant's AI script was loaded: ours (1.0's) or the final game's. Its bombs and lane events
// follow (v100.cpp, giant_1v0).
void giant_ai(bool ours);
// The table's column for this game: 0 Prepare to Die Edition, 1 Remastered.
int game();

// The talk scripts already loaded (v100_scripts.cpp), from the upkeep under its lock: brings them to the 1.0 rules
// (WANT) or the final game's, at once, so a switch shows at the next talk (Vamos's menu, Oswald's price); one loaded
// later takes them from the hook. Not while there is no local player (a load): at the upkeep's next look.
void talk_tick(const GameOps& ops, bool want, const char* why);
// How each talk script of the table stands, for the status line.
void talk_status(const GameOps& ops, char* out, size_t n);

// The player's actions (v100_player.cpp), from the upkeep under its lock: brings c0000's data to the 1.0 rules (WANT)
// or the final game's, each item whole or not at all; WHY goes to the log.
void player_tick(const GameOps& ops, bool want, const char* why);
// How each item stands, for the status line.
void player_status(char* out, size_t n);

// A lot that the 1.0 rules give back to an enemy (its NpcParam drop): it falls where the enemy dies instead of being
// handed out by a script. False while the final rules apply, or while the event rules that take the script's award away
// are not in (the enemy keeps the final game's drop then).
bool ground_drop_lot(int32_t lot);
// Whether LOT is such a lot, whatever the rules now: its drop comes one way or the other.
bool ground_lot(int32_t lot);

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
