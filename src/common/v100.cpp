// Dark Souls 1.0 rules: the table and its upkeep (see v100.h).

#include "v100.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "log.h"
#include "saferead.h"

namespace v100 {
namespace {

enum class V100Kind : uint8_t { U8, S8, U16, S16, U32, S32, F32, BITS };
struct V100Param {
    uint8_t slot;      // the game's param slot (both games number these alike)
    const char* type;  // the PARAM file's type name, checked before anything is written
};
struct V100Field {
    uint8_t param;  // index into kV100Params
    V100Kind kind;
    uint16_t off[2];  // the field's place in the row: Prepare to Die Edition, Remastered
    uint8_t bit[2];   // BITS: the lowest bit of the field in its unit
    uint8_t unit[2];  // BITS: the unit's size in bytes (1, 2 or 4)
    uint8_t width;    // BITS: the field's bits
};
struct V100Value {
    uint16_t field;  // index into kV100Fields
    int32_t row;
    uint32_t final_v;  // the final game's value (a float's bits for F32)
    uint32_t v100;     // the 1.00 disc's value
};

#include "v100_table.inc"

constexpr int kParams = static_cast<int>(sizeof(kV100Params) / sizeof(kV100Params[0]));

// ---------------------------------------------------------------- map events (phase 2)
// One instruction of the final game's scripts, matched by its content (the event, -1 any; bank, id and its arguments
// as they run, the event's parameters put in), and what the 1.0 rules run in its place for that step.
constexpr int kEventArgsCap = 48;
struct V100EventRule {
    int32_t event;
    int16_t bank, id;
    uint8_t len;
    uint8_t args[kEventArgsCap];
    int16_t new_bank, new_id;
    uint8_t new_len;
    uint8_t new_args[kEventArgsCap];
    uint8_t needs;  // 1: only while the AI script hook is in (the firebomb giant's lanes)
    const char* what;
};
// An event a switch restarts while it waits behind a rule's conditions (rules version 8): the line it stands at while
// it waits under the final rules (the one after its MAIN condition) and under the 1.0 rules (length 0: the same; the
// rules can move its MAIN condition), its first line (a start) and a blocker (length 0: none): an instruction after
// whose run a second run of its first lines would change something, so the event is left until it starts again.
struct V100EventRestart {
    int32_t event;
    int16_t bank, id;
    uint8_t len;
    uint8_t args[kEventArgsCap];
    int16_t v100_bank, v100_id;
    uint8_t v100_len;
    uint8_t v100_args[kEventArgsCap];
    int16_t first_bank, first_id;
    uint8_t first_len;
    uint8_t first_args[kEventArgsCap];
    int16_t block_bank, block_id;
    uint8_t block_len;
    uint8_t block_args[kEventArgsCap];
    const char* what;
};

#include "v100_events.inc"

static_assert(kV100EventArgsMax <= kEventArgsCap, "v100_events.inc: an instruction's arguments are longer than ours");
constexpr int kEventRules = static_cast<int>(sizeof(kV100EventRules) / sizeof(kV100EventRules[0]));
constexpr int kEventRestarts = static_cast<int>(sizeof(kV100EventRestarts) / sizeof(kV100EventRestarts[0]));

GameOps g_ops;
std::atomic<bool> g_installed{false};
std::atomic<int> g_own{0};
std::atomic<int> g_bundled{-1};
std::atomic<int> g_applied{0};      // the game's params hold the 1.0 values
std::atomic<int> g_code_on{0};      // the code changes are in
std::mutex g_lock;                  // one apply at a time; the counts
Counts g_counts;
const uint8_t* g_files[kParams] = {};  // the PARAM files the last apply wrote to
HANDLE g_event = nullptr;
std::atomic<int> g_event_hook{0};  // 0 not tried, 1 in place (ours or a bundled mod's), -1 failed
std::atomic<int> g_msb_hook{0};    // the same for the MSB loader's call
std::atomic<int> g_lua_hook{0};    // the same for the AI scripts' loader (luaL_loadbuffer)
std::atomic<int> g_esd_hook{0};    // the same for the talk scripts' loader
// The Sen's Fortress firebomb giant's AI script as the game last loaded it: 1 ours (1.0's), 0 the final game's, -1 not
// yet loaded. Its animations' bombs (BehaviorParam) and its lane events go with it.
std::atomic<int> g_giant_ai{-1};

// The swaps in force, one per dispatch on the main thread's stack (a dispatch inside a dispatch gets its own).
constexpr int kSwapDepth = 8;
struct Swap {
    uintptr_t ev;
    uintptr_t instr;  // the game's
    uintptr_t args;   // the game's (0: none)
    bool on;
};
Swap g_swaps[kSwapDepth];
int g_depth = 0;
alignas(16) uint8_t g_instr_copy[kSwapDepth][0x18];
alignas(16) uint8_t g_args_copy[kSwapDepth][kEventArgsCap];
std::atomic<uint32_t> g_rule_runs[kEventRules];
std::atomic<uint32_t> g_event_swaps{0};
// The (bank, id) pairs the rules swap: every other instruction is let through at once.
uint32_t g_pairs[16];
int g_pair_count = 0;
// The same for the restarts' first lines and blockers (the events with a blocker are followed from their start).
uint32_t g_track_pairs[8];
int g_track_pair_count = 0;

uint32_t pair_key(int bank, int id) { return static_cast<uint32_t>(bank) << 16 | static_cast<uint16_t>(id); }

void add_pair(uint32_t* pairs, int* count, int cap, uint32_t key) {
    for (int i = 0; i < *count; ++i) {
        if (pairs[i] == key) return;
    }
    if (*count < cap) pairs[(*count)++] = key;
}

void note_pairs() {
    for (const V100EventRule& r : kV100EventRules) add_pair(g_pairs, &g_pair_count, 16, pair_key(r.bank, r.id));
    for (const V100EventRestart& r : kV100EventRestarts) {
        if (!r.block_len) continue;
        add_pair(g_track_pairs, &g_track_pair_count, 8, pair_key(r.first_bank, r.first_id));
        add_pair(g_track_pairs, &g_track_pair_count, 8, pair_key(r.block_bank, r.block_id));
    }
}

// The restarts a switch asks for (rules version 8): each switch counts one up, and the next events' frame (the main
// thread, before the events' update) looks through the event manager once and restarts the events of
// kV100EventRestarts that wait where they stand.
std::atomic<uint32_t> g_restart_serial{0};
std::atomic<int> g_restart_to{0};  // the rules they read again: 1 the 1.0 rules, 0 the final game's
uint32_t g_restart_seen = 0;       // main thread only: the switch the last look was for
std::atomic<int> g_frame_hook{0};  // 0 not tried, 1 in place, -1 failed
// The events with a blocker, followed from their start (main thread only): started once their first line ran in our
// sight, blocked once the blocker ran since. One not followed from its start is never restarted.
struct Followed {
    uintptr_t ev = 0;
    bool started = false;
    bool blocked = false;
};
Followed g_followed[8];
int g_followed_next = 0;

// ---------------------------------------------------------------- the game's PARAM files
// DS1's PARAM: +0x0A the row count (u16), +0x0C the type name, rows from +0x30 (id, data offset, name offset: 12 bytes
// in both games).
struct File {
    const uint8_t* base = nullptr;
    int rows = 0;
};

bool open_file(int p, File* out) {
    const uint8_t* f = g_ops.param_file ? g_ops.param_file(kV100Params[p].slot) : nullptr;
    if (!f) return false;
    uint8_t head[0x30];
    if (!safe_read(f, head, sizeof(head))) return false;
    char type[33] = {};
    std::memcpy(type, head + 0x0C, 32);
    if (std::strcmp(type, kV100Params[p].type) != 0) return false;
    uint16_t rows = 0;
    std::memcpy(&rows, head + 0x0A, 2);
    if (rows == 0) return false;
    // The row table must be readable whole.
    uint8_t probe[12];
    if (!safe_read(f + 0x30 + (rows - 1) * 12, probe, sizeof(probe))) return false;
    out->base = f;
    out->rows = rows;
    return true;
}

// The row's data, nullptr when the file has no such row. Rows are sorted by id; a file that is not is searched whole.
uint8_t* find_row(const File& f, int32_t id) {
    const uint8_t* table = f.base + 0x30;
    auto id_at = [&](int i) {
        int32_t v;
        std::memcpy(&v, table + i * 12, 4);
        return v;
    };
    int lo = 0, hi = f.rows - 1;
    while (lo <= hi) {
        const int mid = (lo + hi) / 2;
        const int32_t v = id_at(mid);
        if (v == id) {
            uint32_t off;
            std::memcpy(&off, table + mid * 12 + 4, 4);
            return const_cast<uint8_t*>(f.base) + off;
        }
        if (v < id) lo = mid + 1;
        else hi = mid - 1;
    }
    for (int i = 0; i < f.rows; ++i) {
        if (id_at(i) == id) {
            uint32_t off;
            std::memcpy(&off, table + i * 12 + 4, 4);
            return const_cast<uint8_t*>(f.base) + off;
        }
    }
    return nullptr;
}

uint32_t unit_mask(int bytes) { return bytes >= 4 ? 0xFFFFFFFFu : ((1u << (bytes * 8)) - 1); }

uint32_t read_field(const uint8_t* row, const V100Field& fd, int g) {
    const uint8_t* a = row + fd.off[g];
    uint32_t v = 0;
    switch (fd.kind) {
    case V100Kind::U8:
    case V100Kind::S8: return *a;
    case V100Kind::U16:
    case V100Kind::S16: std::memcpy(&v, a, 2); return v;
    case V100Kind::U32:
    case V100Kind::S32:
    case V100Kind::F32: std::memcpy(&v, a, 4); return v;
    case V100Kind::BITS:
        std::memcpy(&v, a, fd.unit[g]);
        return (v & unit_mask(fd.unit[g])) >> fd.bit[g] & ((1u << fd.width) - 1);
    }
    return 0;
}

bool write_field(uint8_t* row, const V100Field& fd, int g, uint32_t value) {
    uint8_t* a = row + fd.off[g];
    __try {
        switch (fd.kind) {
        case V100Kind::U8:
        case V100Kind::S8: *reinterpret_cast<volatile uint8_t*>(a) = static_cast<uint8_t>(value); break;
        case V100Kind::U16:
        case V100Kind::S16: *reinterpret_cast<volatile uint16_t*>(a) = static_cast<uint16_t>(value); break;
        case V100Kind::U32:
        case V100Kind::S32:
        case V100Kind::F32: *reinterpret_cast<volatile uint32_t*>(a) = value; break;
        case V100Kind::BITS: {
            const uint32_t mask = ((1u << fd.width) - 1) << fd.bit[g];
            if (fd.unit[g] == 1) {
                volatile uint8_t* p = a;
                *p = static_cast<uint8_t>((*p & ~mask) | (value << fd.bit[g] & mask));
            } else if (fd.unit[g] == 2) {
                volatile uint16_t* p = reinterpret_cast<volatile uint16_t*>(a);
                *p = static_cast<uint16_t>((*p & ~mask) | (value << fd.bit[g] & mask));
            } else {
                volatile uint32_t* p = reinterpret_cast<volatile uint32_t*>(a);
                *p = (*p & ~mask) | (value << fd.bit[g] & mask);
            }
            break;
        }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------- applying
// The setting (or the bundled mod's word) alone.
bool want_set() {
    const int b = g_bundled.load();
    return b >= 0 ? b == 1 : g_own.load() != 0;
}

bool want_now() { return want_set() && (!g_ops.may_apply || g_ops.may_apply()); }

// Every param of the table is loaded. FILES gets them.
bool files_ready(File* files) {
    for (int p = 0; p < kParams; ++p) {
        if (!open_file(p, &files[p])) return false;
    }
    return true;
}

// The table's BehaviorParam rows (slot 12; only the Sen's Fortress firebomb giant's three throws differ) give its
// animations their own bombs back, and the event rules marked "needs" keep final's lane events from starting: both go
// with its 1.0 AI script (one without the other throws twice, or never). They follow the script the game last loaded
// (a switch in Sen's Fortress takes them at its next load, with the AI); before it has loaded, the rules (ON) with the
// AI script hook in.
bool needs_ai(const V100Value& v) { return kV100Params[kV100Fields[v.field].param].slot == 12; }
bool giant_1v0(bool on) {
    const int a = g_giant_ai.load(std::memory_order_relaxed);
    return a == 1 || (a == -1 && on && g_lua_hook.load(std::memory_order_relaxed) == 1);
}

// The table's own drops for the enemies whose drop their script hands out in the final game (NpcParam, slot 6): 1.0's
// only while the event dispatcher's hook is in, as it is the event rules that take the scripts' award away. Without
// them the enemy would drop its lot and its script award it too.
bool ground_value(const V100Value& v) {
    return kV100Params[kV100Fields[v.field].param].slot == 6 && ground_lot(static_cast<int32_t>(v.v100));
}

// Writes the table one way. Under g_lock.
Counts apply_params(const File* files, bool on) {
    Counts c;
    const int g = g_ops.game;
    for (const V100Value& v : kV100Values) {
        const V100Field& fd = kV100Fields[v.field];
        uint8_t* row = find_row(files[fd.param], v.row);
        if (!row) {
            ++c.missing;
            continue;
        }
        const bool v100 = needs_ai(v)       ? giant_1v0(on)
                          : ground_value(v) ? on && g_event_hook.load(std::memory_order_relaxed) == 1
                                            : on;
        const uint32_t from = v100 ? v.final_v : v.v100;
        const uint32_t to = v100 ? v.v100 : v.final_v;
        const uint32_t cur = read_field(row, fd, g);
        if (cur == to) {
            ++c.already;
        } else if (cur == from && write_field(row, fd, g, to)) {
            ++c.written;
        } else {
            ++c.foreign;
        }
    }
    return c;
}

// The hooks the rules need, put in the first time they are wanted and left in (each lets everything through while the
// final rules apply): the event dispatcher's, the MSB loader's, the AI and talk scripts' loaders. Under g_lock.
void hooks() {
    if (g_ops.event_hook && g_event_hook.load() == 0) {
        const bool hooked = g_ops.event_hook();
        g_event_hook.store(hooked ? 1 : -1);
        LOG_INFO("Dark Souls 1.0: map events: %d rules (%d ground-drop lots), %s", kEventRules,
                 static_cast<int>(sizeof(kV100GroundLots) / sizeof(kV100GroundLots[0])),
                 hooked ? "the hook on the event dispatcher is in"
                        : "the hook on the event dispatcher could not go in (the enemies' drops stay the final game's)");
    }
    if (g_ops.frame_hook && g_ops.event_restart && g_event_hook.load() == 1 && g_frame_hook.load() == 0) {
        const bool hooked = g_ops.frame_hook();
        g_frame_hook.store(hooked ? 1 : -1);
        LOG_INFO("Dark Souls 1.0: map events: %s", hooked ? "the hook on the events' frame is in (a switch restarts "
                                                            "the events waiting behind its rules)"
                                                          : "the hook on the events' frame could not go in (a switch "
                                                            "reaches the events waiting behind its rules at the next "
                                                            "load)");
    }
    if (g_ops.msb_hook && g_msb_hook.load() == 0) {
        const bool hooked = g_ops.msb_hook();
        g_msb_hook.store(hooked ? 1 : -1);
        LOG_INFO("Dark Souls 1.0: maps' layout: %s; a map takes it at its next load",
                 hooked ? "the hook on the MSB loader is in" : "the hook on the MSB loader could not go in");
    }
    if (g_ops.lua_hook && g_lua_hook.load() == 0) {
        const bool hooked = g_ops.lua_hook();
        g_lua_hook.store(hooked ? 1 : -1);
        LOG_INFO("Dark Souls 1.0: AI scripts: %s; an area's AI takes them at its next load",
                 hooked ? "the hook on the Lua loader is in" : "the hook on the Lua loader could not go in");
    }
    if (g_ops.esd_hook && g_esd_hook.load() == 0) {
        const bool hooked = g_ops.esd_hook();
        g_esd_hook.store(hooked ? 1 : -1);
        LOG_INFO("Dark Souls 1.0: talk scripts: %s; the ones already loaded change at once",
                 hooked ? "the hook on the talk script loader is in" : "the hook on the talk script loader could not go in");
    }
}

void apply(bool on, const File* files, const char* why) {
    std::lock_guard<std::mutex> lock(g_lock);
    if (on) hooks();
    const Counts c = apply_params(files, on);
    g_counts = c;
    for (int p = 0; p < kParams; ++p) g_files[p] = files[p].base;
    bool code_ok = true;
    if (g_ops.code) code_ok = g_ops.code(on);
    g_code_on.store(on && code_ok ? 1 : 0);
    g_applied.store(on ? 1 : 0);
    // The events waiting behind a rule's conditions read them again (events_frame, the next frame). Remastered's
    // protection can put the frame's call back to the game's: ours again first.
    if (g_frame_hook.load() == 1 && g_event_hook.load() == 1) {
        if (!g_ops.frame_hook()) {
            g_frame_hook.store(-1);
            LOG_INFO("Dark Souls 1.0: the hook on the events' frame is gone; the events waiting behind the rules take "
                     "this switch at the next load");
        } else {
            g_restart_to.store(on ? 1 : 0);
            g_restart_serial.fetch_add(1);
        }
    }
    const int total = static_cast<int>(sizeof(kV100Values) / sizeof(kV100Values[0]));
    LOG_INFO("Dark Souls 1.0: %s (%s). The table's %d values: %d written, %d already so, %d left alone (neither the "
             "final nor the 1.0 value: another mod's), %d rows not in this game. Code (equip load, weight classes, item "
             "discovery): %s.",
             on ? "the 1.0 rules" : "the final game's rules", why, total, c.written, c.already, c.foreign, c.missing,
             code_ok ? (on ? "1.0" : "final") : "could not be changed, see above");
    talk_tick(g_ops, on, why);
    player_tick(g_ops, on, why);
}

DWORD WINAPI upkeep(void*) {
    bool told_wait = false;
    for (;;) {
        WaitForSingleObject(g_event, 250);
        File files[kParams];
        if (!files_ready(files)) {
            if (want_set() && !told_wait) {
                told_wait = true;
                LOG_INFO("Dark Souls 1.0: waiting for the game's params to load");
            }
            continue;
        }
        const bool want = want_now();
        bool moved = false;
        for (int p = 0; p < kParams; ++p) moved |= g_applied.load() && files[p].base != g_files[p];
        if (moved) {
            // The game loaded its params again (they hold the final values now).
            LOG_INFO("Dark Souls 1.0: the game's params were loaded again");
            g_applied.store(0);
        }
        if (want != (g_applied.load() != 0)) {
            const int b = g_bundled.load();
            apply(want, files, b >= 0 ? "decided by the bundled mod" : "the DarkSouls10 setting");
            continue;
        }
        // Remastered's protection can put a patched routine's original bytes back: the changes go in again.
        if (want && g_event_hook.load() == 1 && !g_ops.event_hook()) {
            // The scripts award the enemies' drops again: their own go back to final's.
            std::lock_guard<std::mutex> lock(g_lock);
            g_event_hook.store(-1);
            LOG_INFO("Dark Souls 1.0: the hook on the event dispatcher is gone; the map events and the enemies' drops "
                     "are the final game's");
            apply_params(files, true);
        }
        if (want && g_msb_hook.load() == 1 && !g_ops.msb_hook()) g_msb_hook.store(-1);
        if (want && g_esd_hook.load() == 1 && !g_ops.esd_hook()) g_esd_hook.store(-1);
        if (want && g_lua_hook.load() == 1 && !g_ops.lua_hook()) {
            // The firebomb giant's bombs go back to final's with its lane events.
            std::lock_guard<std::mutex> lock(g_lock);
            g_lua_hook.store(-1);
            g_giant_ai.store(0);
            LOG_INFO("Dark Souls 1.0: the AI scripts' hook is gone; the firebomb giant throws by final's lanes");
            apply_params(files, true);
        }
        // It can put back some of the sites alone (a mix, -1), so anything but all of ours is looked at; code() leaves a
        // site that holds neither the final nor the 1.0 bytes, and says so.
        const int code_now = want && g_ops.code_state && g_code_on.load() ? g_ops.code_state() : 1;
        if (code_now != 1) {
            std::lock_guard<std::mutex> lock(g_lock);
            LOG_INFO("Dark Souls 1.0: %s; changing it again",
                     code_now == 0 ? "the game's code was put back to the final rules"
                                   : "some of the game's code was put back to the final rules");
            if (!g_ops.code(true)) g_code_on.store(0);
        }
        // The talk scripts a switch during a load could not reach, and c0000's data loaded again.
        {
            std::lock_guard<std::mutex> lock(g_lock);
            const int b = g_bundled.load();
            const char* why = b >= 0 ? "decided by the bundled mod" : "the DarkSouls10 setting";
            talk_tick(g_ops, want, why);
            player_tick(g_ops, want, why);
        }
    }
}

}  // namespace

void wake() {
    if (g_event) SetEvent(g_event);
}

void install(const GameOps& ops, bool own_setting) {
    if (g_installed.exchange(true)) return;
    g_ops = ops;
    note_pairs();
    g_own.store(own_setting ? 1 : 0);
    g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const int total = static_cast<int>(sizeof(kV100Values) / sizeof(kV100Values[0]));
    LOG_INFO("Dark Souls 1.0 (DarkSouls10): %s; table of %d values in %d params (%s)", own_setting ? "true" : "false",
             total, kParams, ops.name);
    if (HANDLE t = CreateThread(nullptr, 0, upkeep, nullptr, 0, nullptr)) CloseHandle(t);
}

void set_own(bool on) {
    if (g_own.exchange(on ? 1 : 0) != (on ? 1 : 0)) {
        LOG_INFO("Dark Souls 1.0: DarkSouls10 = %s%s", on ? "true" : "false",
                 g_bundled.load() >= 0 ? " (the bundled mod decides for now)" : "");
        wake();
    }
}

bool own() { return g_own.load() != 0; }

void set_bundled(int state, const char* why) {
    if (state < -1 || state > 1) state = -1;
    const int was = g_bundled.exchange(state);
    if (was != state) {
        LOG_INFO("Dark Souls 1.0: %s (%s)",
                 state < 0 ? "back to this game's own setting" : state ? "the 1.0 rules" : "the final game's rules",
                 why ? why : "");
        wake();
    }
}

// ---------------------------------------------------------------- map events
namespace {

// The rule for the instruction EV is about to run, or -1. Reads the game's event as the dispatcher is about to.
int find_rule(uintptr_t ev, uintptr_t* instr_out, uintptr_t* args_field) {
    const GameOps::EventLayout& L = g_ops.events;
    const uintptr_t instr = *reinterpret_cast<const uintptr_t*>(ev + L.instr);
    if (!instr) return -1;
    const int32_t bank = *reinterpret_cast<const int32_t*>(instr);
    const int32_t id = *reinterpret_cast<const int32_t*>(instr + 4);
    const uint32_t key = static_cast<uint32_t>(bank) << 16 | static_cast<uint16_t>(id);
    bool ours = false;
    for (int i = 0; i < g_pair_count && !ours; ++i) ours = g_pairs[i] == key;
    if (!ours) return -1;
    const uint32_t len = *reinterpret_cast<const uint32_t*>(instr + 8);
    if (len == 0 || len > kEventArgsCap) return -1;
    const uintptr_t own_args = *reinterpret_cast<const uintptr_t*>(ev + L.args);
    const uint8_t* args = reinterpret_cast<const uint8_t*>(own_args);
    if (!args) {
        const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(ev + L.holder);
        if (!holder) return -1;
        const uintptr_t file = *reinterpret_cast<const uintptr_t*>(holder + L.holder_file);
        if (!file) return -1;
        const uint32_t base = *reinterpret_cast<const uint32_t*>(file + 0x44);
        if (base == 0xFFFFFFFFu) return -1;
        args = reinterpret_cast<const uint8_t*>(file + base + *reinterpret_cast<const uint32_t*>(instr + 0xC));
    }
    const int32_t event_id = *reinterpret_cast<const int32_t*>(ev + L.id);
    for (int i = 0; i < kEventRules; ++i) {
        const V100EventRule& r = kV100EventRules[i];
        if (r.bank != bank || r.id != id || r.len != len) continue;
        if (r.event >= 0 && r.event != event_id) continue;
        if (r.needs && !giant_1v0(true)) continue;
        if (std::memcmp(args, r.args, len) != 0) continue;
        *instr_out = instr;
        *args_field = own_args;
        return i;
    }
    return -1;
}

// Swaps the instruction for rule R at depth D. The game's instruction record is copied (its layer and other fields
// stay) with the rule's bank, id and length; the arguments are ours.
void swap_in(uintptr_t ev, int d, int r, uintptr_t instr, uintptr_t args) {
    const GameOps::EventLayout& L = g_ops.events;
    const V100EventRule& rule = kV100EventRules[r];
    std::memcpy(g_instr_copy[d], reinterpret_cast<const void*>(instr), sizeof(g_instr_copy[d]));
    const int32_t bank = rule.new_bank, id = rule.new_id;
    const uint32_t len = rule.new_len;
    std::memcpy(g_instr_copy[d], &bank, 4);
    std::memcpy(g_instr_copy[d] + 4, &id, 4);
    std::memcpy(g_instr_copy[d] + 8, &len, 4);
    std::memcpy(g_args_copy[d], rule.new_args, sizeof(g_args_copy[d]));
    g_swaps[d] = {ev, instr, args, true};
    *reinterpret_cast<uintptr_t*>(ev + L.instr) = reinterpret_cast<uintptr_t>(g_instr_copy[d]);
    *reinterpret_cast<uintptr_t*>(ev + L.args) = reinterpret_cast<uintptr_t>(g_args_copy[d]);
    g_event_swaps.fetch_add(1, std::memory_order_relaxed);
    if (g_rule_runs[r].fetch_add(1, std::memory_order_relaxed) == 0) {
        LOG_INFO("Dark Souls 1.0: event %d: %s", *reinterpret_cast<const int32_t*>(ev + L.id), rule.what);
    }
}

// ---------------------------------------------------------------- restarts after a switch (rules version 8)
bool same_line(int32_t bank, int32_t id, uint32_t len, const uint8_t* args, int16_t rb, int16_t ri, uint8_t rl,
               const uint8_t* ra) {
    return bank == rb && id == ri && len == rl && std::memcmp(args, ra, rl) == 0;
}

// The arguments of the line EV stands at (INSTR its record): the event's own, or the script file's; null when neither.
// Plain reads: EV is the event the game hands the dispatcher (the caller's structured guard catches the rest).
const uint8_t* plain_args(uintptr_t ev, uintptr_t instr) {
    const GameOps::EventLayout& L = g_ops.events;
    const uintptr_t own_args = *reinterpret_cast<const uintptr_t*>(ev + L.args);
    if (own_args) return reinterpret_cast<const uint8_t*>(own_args);
    const uintptr_t holder = *reinterpret_cast<const uintptr_t*>(ev + L.holder);
    if (!holder) return nullptr;
    const uintptr_t file = *reinterpret_cast<const uintptr_t*>(holder + L.holder_file);
    if (!file) return nullptr;
    const uint32_t base = *reinterpret_cast<const uint32_t*>(file + 0x44);
    if (base == 0xFFFFFFFFu) return nullptr;
    return reinterpret_cast<const uint8_t*>(file + base + *reinterpret_cast<const uint32_t*>(instr + 0xC));
}

Followed* followed(uintptr_t ev, bool make) {
    for (Followed& f : g_followed) {
        if (f.ev == ev) return &f;
    }
    if (!make) return nullptr;
    Followed& f = g_followed[g_followed_next];
    g_followed_next = (g_followed_next + 1) % static_cast<int>(sizeof(g_followed) / sizeof(g_followed[0]));
    f = Followed{};
    f.ev = ev;
    return &f;
}

// Each step, whatever the rules: an event with a blocker that runs its first line has started in our sight; one that
// runs its blocker since is blocked. Under the caller's structured guard.
void follow_step(uintptr_t ev) {
    const GameOps::EventLayout& L = g_ops.events;
    const uintptr_t instr = *reinterpret_cast<const uintptr_t*>(ev + L.instr);
    if (!instr) return;
    const int32_t bank = *reinterpret_cast<const int32_t*>(instr);
    const int32_t id = *reinterpret_cast<const int32_t*>(instr + 4);
    const uint32_t key = pair_key(bank, id);
    bool ours = false;
    for (int i = 0; i < g_track_pair_count && !ours; ++i) ours = g_track_pairs[i] == key;
    if (!ours) return;
    const uint32_t len = *reinterpret_cast<const uint32_t*>(instr + 8);
    if (len == 0 || len > kEventArgsCap) return;
    const int32_t event_id = *reinterpret_cast<const int32_t*>(ev + L.id);
    for (const V100EventRestart& r : kV100EventRestarts) {
        if (!r.block_len || r.event != event_id) continue;
        const uint8_t* args = plain_args(ev, instr);
        if (!args) return;
        if (same_line(bank, id, len, args, r.first_bank, r.first_id, r.first_len, r.first_args)) {
            Followed* f = followed(ev, true);
            f->started = true;
            f->blocked = false;
        } else if (same_line(bank, id, len, args, r.block_bank, r.block_id, r.block_len, r.block_args)) {
            followed(ev, true)->blocked = true;  // one not seen starting stays not started
        }
        return;
    }
}

// The line an event of a manager's list stands at (safe reads: these are not events the game handed us).
bool safe_line(uintptr_t ev, int32_t* bank, int32_t* id, uint32_t* len, uint8_t* args) {
    const GameOps::EventLayout& L = g_ops.events;
    const uintptr_t instr = safe_value<uintptr_t>(ev + L.instr);
    uint32_t head[3] = {};
    if (!instr || !safe_read(instr, head, sizeof(head))) return false;
    *bank = static_cast<int32_t>(head[0]);
    *id = static_cast<int32_t>(head[1]);
    *len = head[2];
    if (*len > kEventArgsCap) return false;
    if (*len == 0) return true;
    uintptr_t from = safe_value<uintptr_t>(ev + L.args);
    if (!from) {
        const uintptr_t holder = safe_value<uintptr_t>(ev + L.holder);
        const uintptr_t file = holder ? safe_value<uintptr_t>(holder + L.holder_file) : 0;
        uint32_t base = 0, off = 0;
        if (!file || !safe_get(file + 0x44, &base) || base == 0xFFFFFFFFu || !safe_get(instr + 0xC, &off)) return false;
        from = file + base + off;
    }
    return safe_read(from, args, *len);
}

// EV (an event of the manager's lists, R's) is restarted if it waits where it stands while it waits behind its rules.
void restart_one(uintptr_t ev, const V100EventRestart& r, int to) {
    const GameOps::EventLayout& L = g_ops.events;
    if (g_depth != 0) {  // the frame comes before the events' update: no step runs; never inside one
        LOG_INFO("Dark Souls 1.0: event %d (%s): an event step runs now: left as it is", r.event, r.what);
        return;
    }
    int32_t bank = 0, id = 0;
    uint32_t len = 0;
    uint8_t args[kEventArgsCap] = {};
    if (!safe_line(ev, &bank, &id, &len, args)) {
        LOG_INFO("Dark Souls 1.0: event %d (%s): its line could not be read: left as it is", r.event, r.what);
        return;
    }
    // It waits as the rules it started under have it: the final game's at a switch to 1.0, 1.0's at a switch back.
    const bool stands = to || !r.v100_len ? same_line(bank, id, len, args, r.bank, r.id, r.len, r.args)
                                          : same_line(bank, id, len, args, r.v100_bank, r.v100_id, r.v100_len, r.v100_args);
    if (!stands) {
        LOG_INFO("Dark Souls 1.0: event %d (%s) does not wait behind the %s rules (it stands at %d[%02d]): left as it is",
                 r.event, r.what, to ? "final game's" : "1.0", bank, id);
        return;
    }
    if (r.block_len) {
        const Followed* f = followed(ev, false);
        if (!f || !f->started || f->blocked) {
            LOG_INFO("Dark Souls 1.0: event %d (%s) waits behind its rules, but %s: left until it starts again", r.event,
                     r.what, !f || !f->started ? "it was not followed from its start"
                                               : "a second run of its first lines would change something");
            return;
        }
    }
    const int16_t slot = safe_value<int16_t>(ev + L.slot);
    const bool ok = g_ops.event_restart(ev, r.event);
    LOG_INFO("Dark Souls 1.0: event %d (%s, slot %d) waited behind its rules: %s", r.event, r.what, slot,
             ok ? (to ? "restarted, it reads the 1.0 rules now" : "restarted, it reads the final game's rules now")
                : "not the game's event class or routines (left as it is)");
}

// The first frame after a switch: the manager's two lists looked through once.
void restart_waiting(uintptr_t manager) {
    const GameOps::EventLayout& L = g_ops.events;
    const int to = g_restart_to.load();
    int events = 0, found = 0;
    for (int list = 0; list < 2; ++list) {
        uintptr_t p = safe_value<uintptr_t>(manager + list * sizeof(uintptr_t));
        for (int n = 0; p && n < 8192; ++n, ++events) {
            const uintptr_t next = safe_value<uintptr_t>(p + L.next);  // before a restart moves it
            const int32_t id = safe_value<int32_t>(p + L.id);
            for (const V100EventRestart& r : kV100EventRestarts) {
                if (r.event != id) continue;
                ++found;
                restart_one(p, r, to);
            }
            p = next;
        }
    }
    LOG_INFO("Dark Souls 1.0: the switch to %s: %d events looked through, %d of the %d that wait behind rules are here",
             to ? "the 1.0 rules" : "the final game's rules", events, found, kEventRestarts);
}

}  // namespace

void event_pre(uintptr_t ev) {
    const int d = g_depth++;
    if (d >= kSwapDepth) return;
    g_swaps[d].on = false;
    if (!ev) return;
    if (g_track_pair_count) {
        __try {
            follow_step(ev);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    // Not either once the hook counts as gone while something still calls it: the enemies' drops are final's then, and
    // so is their scripts' award.
    if (!g_applied.load(std::memory_order_relaxed) || g_event_hook.load(std::memory_order_relaxed) != 1) return;
    uintptr_t instr = 0, args = 0;
    int r = -1;
    __try {
        r = find_rule(ev, &instr, &args);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r = -1;
    }
    if (r >= 0) swap_in(ev, d, r, instr, args);
}

void event_post() {
    const int d = --g_depth;
    if (d < 0) {
        g_depth = 0;
        return;
    }
    if (d >= kSwapDepth || !g_swaps[d].on) return;
    Swap& s = g_swaps[d];
    s.on = false;
    const GameOps::EventLayout& L = g_ops.events;
    // Put back what is still ours: the game moves an event on by its line number (the record and arguments are worked
    // out again for the next line), and frees the arguments it made for the line it leaves.
    uintptr_t* instr = reinterpret_cast<uintptr_t*>(s.ev + L.instr);
    uintptr_t* args = reinterpret_cast<uintptr_t*>(s.ev + L.args);
    if (*instr == reinterpret_cast<uintptr_t>(g_instr_copy[d])) *instr = s.instr;
    if (*args == reinterpret_cast<uintptr_t>(g_args_copy[d])) *args = s.args;
}

void events_frame(uintptr_t manager) {
    const uint32_t serial = g_restart_serial.load(std::memory_order_acquire);
    if (serial == g_restart_seen) return;
    g_restart_seen = serial;
    if (!manager) {
        LOG_INFO("Dark Souls 1.0: the switch to %s: no map events now (they start with the rules at the next load)",
                 g_restart_to.load() ? "the 1.0 rules" : "the final game's rules");
        return;
    }
    restart_waiting(manager);
}

bool ground_lot(int32_t lot) {
    if (lot <= 0) return false;
    for (int32_t l : kV100GroundLots) {
        if (l == lot) return true;
    }
    return false;
}

bool ground_drop_lot(int32_t lot) {
    return g_applied.load(std::memory_order_relaxed) && g_event_hook.load(std::memory_order_relaxed) == 1 &&
           ground_lot(lot);
}

bool wanted() { return want_now(); }

void giant_ai(bool ours) {
    if (g_giant_ai.exchange(ours ? 1 : 0) == (ours ? 1 : 0)) return;
    std::lock_guard<std::mutex> lock(g_lock);
    File files[kParams];
    if (!files_ready(files)) return;
    const Counts c = apply_params(files, g_applied.load() != 0);
    LOG_INFO("Dark Souls 1.0: the firebomb giant's AI script is %s: its bombs and lanes are too (%d values written)",
             ours ? "1.0's" : "the final game's", c.written);
}
int game() { return g_ops.game; }
bool applied() { return g_applied.load() != 0; }
bool settled() { return applied() == wanted(); }

Counts last_counts() {
    std::lock_guard<std::mutex> lock(g_lock);
    return g_counts;
}

bool command(const char* line) {
    if (std::strncmp(line, "v100", 4) != 0) return false;
    const char* arg = line + 4;
    while (*arg == ' ') ++arg;
    if (std::strcmp(arg, "on") == 0) set_bundled(1, "remote command");
    else if (std::strcmp(arg, "off") == 0) set_bundled(0, "remote command");
    else if (std::strcmp(arg, "own") == 0) set_bundled(-1, "remote command");
    // The own setting, as the settings page's row switches it (the INI is not written): a co-op host's live switch.
    else if (std::strcmp(arg, "setting on") == 0) set_own(true);
    else if (std::strcmp(arg, "setting off") == 0) set_own(false);
    const Counts c = last_counts();
    char player[160], talk[200];
    {
        std::lock_guard<std::mutex> lock(g_lock);
        player_status(player, sizeof(player));
        talk_status(g_ops, talk, sizeof(talk));
    }
    LOG_INFO("[cmd] v100: wanted %d, applied %d, code %d (state %d), own %d, bundled %d; last apply %d written, %d "
             "already, %d left alone, %d missing; event hook %d, %u swaps; %s; %s",
             wanted() ? 1 : 0, applied() ? 1 : 0, g_code_on.load(), g_ops.code_state ? g_ops.code_state() : -2,
             own() ? 1 : 0, g_bundled.load(), c.written, c.already, c.foreign, c.missing, g_event_hook.load(),
             g_event_swaps.load(), player, talk);
    for (int i = 0; i < kEventRules; ++i) {
        const uint32_t n = g_rule_runs[i].load();
        if (n) LOG_INFO("[cmd] v100: %5u x %s", n, kV100EventRules[i].what);
    }
    return true;
}

}  // namespace v100
