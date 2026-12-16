// Dark Souls 1.0 rules: the AI and talk scripts (see v100.h, lua_chunk and esd_loaded).
//
// AI (Lua 5.0 chunks, one per enemy brain): Gwyn without his strafes and with 1.0's turning angles, the Four Kings
// without their walks, Seath's 45 s, the Sen's Fortress firebomb giant choosing its throw by where its target stands.
// The game keeps each chunk's file bytes and loads them (luaL_loadbuffer) whenever an area's AI is made: the game side
// hooks that and we hand over a patched copy of ours instead, made once from the game's own (every final word checked
// first; one that is not there leaves the whole chunk as it is).
//
// Talk (EzState projects, one per NPC's talk script): Oswald's absolution 2000 souls a level, Solaire and the Sunlight
// Altar asking for more than 50 Sunlight Medals, Vamos without "Purchase Item". The game keeps each project resident
// with its bytecode as in the file (from the file's 0x6C on, the offsets turned into pointers) and reads it at every
// evaluation: the bytes are written in place when the game side's hook sees the project registered, and when the rules
// switch while it is loaded (talk_tick, which finds it by name), and put back the same way.

#include "v100.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "log.h"

namespace v100 {
namespace {

struct V100LuaWord {
    uint32_t off[2];  // in the chunk: Prepare to Die Edition, Remastered
    uint32_t old_w;
    uint32_t new_w;
};
struct V100LuaChunk {
    const char* name;  // the chunk's base name
    uint32_t size[2];
    const V100LuaWord* words;
    int count;
    const char* what;
};
struct V100EsdBytes {
    const char* talk;
    uint32_t size[2];  // the .esd file's size
    uint32_t off[2];   // in the .esd file
    uint8_t len;
    uint8_t old_b[5];
    uint8_t new_b[5];
    const char* what;
};
struct V100EsdVamos {
    const char* talk;
    uint32_t size[2];
    uint32_t list[2];   // the state's entry command list
    uint32_t fifth[2];  // its fifth record, "Purchase Item" (AddTalkListData 7)
    uint32_t count[2];  // the list's count
    uint32_t rec[2];    // a command record's size
};

#include "v100_scripts.inc"

constexpr int kChunks = static_cast<int>(sizeof(kV100LuaChunks) / sizeof(kV100LuaChunks[0]));
constexpr uint32_t kEsdHeader = 0x6C;  // the .esd file's header, not kept in the project

// ---------------------------------------------------------------- AI
struct LuaCopy {
    uint8_t* original = nullptr;  // the game's bytes our copy was made from
    uint8_t* patched = nullptr;   // ours (kept: the game reads it after we return)
    size_t size = 0;
    int verdict = -1;             // the game's loader on ours: 1 takes it, 0 refuses it, -1 not known
};
LuaCopy g_lua[kChunks];
std::mutex g_lua_lock;
std::atomic<int> g_lua_told[kChunks];
std::atomic<int> g_lua_selftest{0};

// NAME's first characters, readable or not.
void name_copy(const char* name, char* out, size_t n) {
    out[0] = 0;
    if (!name) return;
    __try {
        size_t i = 0;
        for (; i + 1 < n && name[i]; ++i) out[i] = name[i];
        out[i] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out[0] = 0;
    }
}

// NAME as the game gives it ("537000_battle", or with a path, a '@', an extension): its base name is WANT.
bool lua_name_is(const char* name, const char* want) {
    const char* b = name;
    for (const char* p = name; *p; ++p) {
        if (*p == '/' || *p == '\\' || *p == '@' || *p == '=') b = p + 1;
    }
    const size_t n = std::strlen(want);
    return _strnicmp(b, want, n) == 0 && (b[n] == 0 || b[n] == '.');
}

bool lua_name_guarded(const char* name, const char* want) {
    __try {
        return lua_name_is(name, want);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// 1 every word final, 0 one is not (another mod's, another version), -1 unreadable.
int lua_words_final(const V100LuaChunk& c, int g, const uint8_t* buf) {
    __try {
        for (int i = 0; i < c.count; ++i) {
            uint32_t w = 0;
            std::memcpy(&w, buf + c.words[i].off[g], 4);
            if (w != c.words[i].old_w) return 0;
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool copy_guarded(uint8_t* to, const uint8_t* from, size_t n) {
    __try {
        std::memcpy(to, from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool same_guarded(const uint8_t* a, const uint8_t* b, size_t n) {
    __try {
        return std::memcmp(a, b, n) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// ---------------------------------------------------------------- talk
// NAME (wide, "t101637" or "t101637.esd") is TALK.
bool talk_name_is(const wchar_t* name, const char* talk) {
    size_t i = 0;
    for (; talk[i]; ++i) {
        if (name[i] != static_cast<wchar_t>(talk[i])) return false;
    }
    return name[i] == 0 || name[i] == L'.';
}

bool talk_name_guarded(const wchar_t* name, const char* talk) {
    __try {
        return talk_name_is(name, talk);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct TalkResult {
    int written = 0;
    int already = 0;
    int foreign = 0;
};

// The byte edits of TALK in PROJECT, all or none: to 1.0's when ON, else back to final's.
bool esd_bytes(const char* talk, uint8_t* project, size_t file_size, bool on, int g, TalkResult& r) {
    bool any = false;
    // First every place must hold one of the two values; then the writes.
    for (int pass = 0; pass < 2; ++pass) {
        for (const V100EsdBytes& e : kV100EsdBytes) {
            if (std::strcmp(e.talk, talk) != 0) continue;
            any = true;
            if (file_size != e.size[g]) {
                if (pass == 0) ++r.foreign;
                return pass == 1;
            }
            uint8_t* at = project + e.off[g] - kEsdHeader;
            const uint8_t* from = on ? e.old_b : e.new_b;
            const uint8_t* to = on ? e.new_b : e.old_b;
            if (pass == 0) {
                if (std::memcmp(at, to, e.len) != 0 && std::memcmp(at, from, e.len) != 0) {
                    ++r.foreign;
                    return false;
                }
            } else if (std::memcmp(at, to, e.len) == 0) {
                ++r.already;
            } else {
                std::memcpy(at, to, e.len);
                ++r.written;
            }
        }
        if (!any) return false;
    }
    return true;
}

// Vamos's menu: the fifth command of the list ("Purchase Item") out (the three after it move up one, the list counts
// 7), or back. The records keep their argument pointers (into the same project), so they move whole. The fifth record
// taken out is kept for its project, to put it back.
struct VamosKept {
    uint8_t* project;
    uint8_t rec[24];
};
VamosKept g_vamos[4];
int g_vamos_next = 0;

bool vamos(uint8_t* project, size_t file_size, bool on, int g, TalkResult& r) {
    const V100EsdVamos& v = kV100Vamos;
    if (file_size != v.size[g]) {
        ++r.foreign;
        return false;
    }
    const size_t rec = v.rec[g];
    uint8_t* fifth = project + v.fifth[g] - kEsdHeader;
    uint8_t* count = project + v.count[g] - kEsdHeader;  // 4 bytes, or 8 on Remastered (the high half 0)
    int32_t n = 0;
    std::memcpy(&n, count, 4);
    auto bank_id = [&](int i, int32_t bank, int32_t id) {
        int32_t b = 0, d = 0;
        std::memcpy(&b, fifth + i * rec, 4);
        std::memcpy(&d, fifth + i * rec + 4, 4);
        return b == bank && d == id;
    };
    VamosKept* kept = nullptr;
    for (VamosKept& k : g_vamos) {
        if (k.project == project) kept = &k;
    }
    if (on) {
        if (n == 7 && kept) {
            ++r.already;
            return true;
        }
        if (n != 8 || !bank_id(0, 1, 0x13) || !bank_id(1, 1, 0x13) || !bank_id(2, 1, 0x13) || !bank_id(3, 1, 0x0A)) {
            ++r.foreign;
            return false;
        }
        if (!kept) {
            kept = &g_vamos[g_vamos_next];
            g_vamos_next = (g_vamos_next + 1) % 4;
        }
        kept->project = project;
        std::memcpy(kept->rec, fifth, rec);
        std::memmove(fifth, fifth + rec, 3 * rec);
        n = 7;
        std::memcpy(count, &n, 4);
        ++r.written;
        return true;
    }
    if (n == 8) {
        ++r.already;
        return true;
    }
    // Ours, as we left it: the list counts 7, the old last record still behind the moved ones.
    if (n != 7 || !kept || !bank_id(2, 1, 0x0A) || !bank_id(3, 1, 0x0A) || std::memcmp(fifth + 2 * rec, fifth + 3 * rec, rec) != 0) {
        ++r.foreign;
        return false;
    }
    std::memmove(fifth + rec, fifth, 3 * rec);
    std::memcpy(fifth, kept->rec, rec);
    n = 8;
    std::memcpy(count, &n, 4);
    kept->project = nullptr;
    ++r.written;
    return true;
}

// 1 done (R says what), 0 not ours, -1 a fault.
int esd_guarded(const char* talk, bool is_vamos, uint8_t* project, size_t file_size, bool on, int g, TalkResult* r) {
    __try {
        if (is_vamos) {
            vamos(project, file_size, on, g, *r);
        } else {
            esd_bytes(talk, project, file_size, on, g, *r);
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

std::mutex g_esd_lock;

// The talk scripts of the table: each one's name, whether it is Vamos's, the file size it was last registered with (0:
// not seen: a switch then goes by the bytes alone, which are checked all the same) and how it stood after our last
// look (-1 not loaded or not looked at, 0 final, 1 1.0, 3 someone else's). Under g_esd_lock.
struct TalkKnown {
    const char* talk;
    bool is_vamos;
    size_t size;
    int stand;
};
constexpr int kTalksMax = 8;
TalkKnown g_talks[kTalksMax];
int g_talk_count = 0;
int g_talk_done = -1;  // the rules the loaded talk scripts were last brought to (-1: none yet). Under the upkeep's lock.

void note_talks() {
    if (g_talk_count) return;
    auto add = [](const char* talk, bool is_vamos) {
        for (int i = 0; i < g_talk_count; ++i) {
            if (std::strcmp(g_talks[i].talk, talk) == 0) return;
        }
        if (g_talk_count < kTalksMax) g_talks[g_talk_count++] = {talk, is_vamos, 0, -1};
    };
    for (const V100EsdBytes& e : kV100EsdBytes) add(e.talk, false);
    add(kV100Vamos.talk, true);
}

// The file's size the table was made from, for a talk script not seen registered.
size_t table_size(const TalkKnown& t, int g) {
    if (t.is_vamos) return kV100Vamos.size[g];
    for (const V100EsdBytes& e : kV100EsdBytes) {
        if (std::strcmp(e.talk, t.talk) == 0) return e.size[g];
    }
    return 0;
}

// Brings talk script K (its project at PROJECT, its file FILE_SIZE bytes) to the 1.0 rules (ON) or the final game's;
// WHEN goes to the log. Under g_esd_lock.
void talk_apply(int k, uint8_t* project, size_t file_size, bool on, const char* when) {
    TalkKnown& t = g_talks[k];
    TalkResult r;
    const int got = esd_guarded(t.talk, t.is_vamos, project, file_size, on, game(), &r);
    if (got < 0) {
        t.stand = -1;
        LOG_ERROR("Dark Souls 1.0: talk script %s could not be read (a fault); left as it is", t.talk);
        return;
    }
    t.stand = r.foreign ? 3 : on ? 1 : 0;
    if (r.written || r.foreign) {
        LOG_INFO("Dark Souls 1.0: talk script %s (%s): %s (%d places written, %d already so%s)", t.talk, when,
                 on ? "1.0's" : "the final game's", r.written, r.already,
                 r.foreign ? "; not the final game's bytes (another mod's?): left as it is" : "");
    }
}


// 1 BUF/SIZE now our copy, 0 left as the game's. Under g_lua_lock.
int lua_swap(int i, int g, const char* name, const uint8_t** buf, size_t* size, LuaTest test, void* ctx) {
    const V100LuaChunk& c = kV100LuaChunks[i];
    LuaCopy& copy = g_lua[i];
    if (copy.patched && copy.size == *size && same_guarded(copy.original, *buf, *size)) {
        if (copy.verdict == 0) return 0;
        *buf = copy.patched;
        return 1;
    }
    const int final_words = lua_words_final(c, g, *buf);
    if (final_words != 1) {
        if (g_lua_told[i].exchange(3) != 3) {
            LOG_ERROR("Dark Souls 1.0: AI script %s (%s): %s; left as it is", c.name, c.what,
                      final_words < 0 ? "could not be read" : "not the final game's words (another mod's?)");
        }
        return 0;
    }
    // A new copy (the old one, if any, is kept: another thread may still be reading it).
    auto* original = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, *size));
    auto* patched = static_cast<uint8_t*>(HeapAlloc(GetProcessHeap(), 0, *size));
    if (!original || !patched || !copy_guarded(original, *buf, *size)) {
        if (original) HeapFree(GetProcessHeap(), 0, original);
        if (patched) HeapFree(GetProcessHeap(), 0, patched);
        return 0;
    }
    std::memcpy(patched, original, *size);
    for (int k = 0; k < c.count; ++k) std::memcpy(patched + c.words[k].off[g], &c.words[k].new_w, 4);
    // The game's own loader checks ours once (a refused chunk would leave its enemies without their AI).
    int code = 0;
    const int verdict = test ? test(ctx, patched, *size, name, &code) : -1;
    copy = {original, patched, *size, verdict};
    if (verdict == 0) {
        LOG_ERROR("Dark Souls 1.0: AI script %s (%s): the game's Lua loader refuses our copy (%d); the final game's runs",
                  c.name, c.what, code);
        return 0;
    }
    if (g_lua_told[i].exchange(1) != 1) {
        LOG_INFO("Dark Souls 1.0: AI script %s (%s): 1.0's (%d words; %s)", c.name, c.what, c.count,
                 verdict == 1 ? "the game's Lua loader takes it" : "not checked by the game's loader here");
    }
    *buf = patched;
    return 1;
}

}  // namespace

void lua_chunk(const char* name, const uint8_t** buf, size_t* size, LuaTest test, void* ctx) {
    if (!buf || !size || !*buf) return;
    const int g = game();
    // Once: the first chunk through the hook while the rules are wanted, as the game gave it, loaded once more by the
    // test (it shows the hook reads the game's arguments and the test works in this game, before a script of ours).
    if (g_lua_selftest.load(std::memory_order_relaxed) == 0 && wanted() && g_lua_selftest.exchange(1) == 0) {
        char seen[48];
        name_copy(name, seen, sizeof(seen));
        int code = 0;
        const int v = test ? test(ctx, *buf, *size, name, &code) : -1;
        LOG_INFO("Dark Souls 1.0: AI scripts: the first chunk through the hook: %s (%zu bytes); a test load of it: %s (%d)",
                 seen[0] ? seen : "(no name)", *size, v == 1 ? "taken" : v == 0 ? "refused" : "not possible here", code);
    }
    for (int i = 0; i < kChunks; ++i) {
        const V100LuaChunk& c = kV100LuaChunks[i];
        // By its name; or, a name we do not know, by its size (and its words, below).
        const bool named = name && lua_name_guarded(name, c.name);
        if (!named && *size != c.size[g]) continue;
        if (!named && lua_words_final(c, g, *buf) != 1) continue;
        int ours = 0;
        if (*size != c.size[g]) {
            if (g_lua_told[i].exchange(2) != 2) {
                LOG_ERROR("Dark Souls 1.0: AI script %s (%s) is %zu bytes, not the final game's %u: left as it is", c.name,
                          c.what, *size, c.size[g]);
            }
        } else if (wanted()) {
            std::lock_guard<std::mutex> lock(g_lua_lock);
            ours = lua_swap(i, g, name, buf, size, test, ctx);
        }
        if (std::strcmp(c.name, "286000_battle") == 0) giant_ai(ours == 1);
        return;
    }
}

void esd_loaded(const wchar_t* name, uint8_t* project, size_t file_size) {
    if (!name || !project) return;
    std::lock_guard<std::mutex> lock(g_esd_lock);
    note_talks();
    for (int k = 0; k < g_talk_count; ++k) {
        if (!talk_name_guarded(name, g_talks[k].talk)) continue;
        g_talks[k].size = file_size;
        talk_apply(k, project, file_size, wanted(), "loaded");
        return;
    }
}

void talk_tick(const GameOps& ops, bool want, const char* why) {
    if (!ops.esd_project) return;
    const int to = want ? 1 : 0;
    if (g_talk_done == to) return;
    if (g_talk_done == -1 && !want) {
        // Never wanted yet: every talk script holds the game's own bytes.
        g_talk_done = 0;
        return;
    }
    // Not during a load (talk scripts coming and going): at the next look.
    if (ops.player_present && !ops.player_present()) return;
    std::lock_guard<std::mutex> lock(g_esd_lock);
    note_talks();
    const int g = game();
    for (int k = 0; k < g_talk_count; ++k) {
        wchar_t name[16] = {};
        for (int i = 0; i < 15 && g_talks[k].talk[i]; ++i) name[i] = static_cast<wchar_t>(g_talks[k].talk[i]);
        const uintptr_t project = ops.esd_project(name);
        if (!project) {
            g_talks[k].stand = -1;
            continue;
        }
        const size_t size = g_talks[k].size ? g_talks[k].size : table_size(g_talks[k], g);
        talk_apply(k, reinterpret_cast<uint8_t*>(project), size, want, why);
    }
    g_talk_done = to;
}

void talk_status(const GameOps& ops, char* out, size_t n) {
    std::lock_guard<std::mutex> lock(g_esd_lock);
    note_talks();
    int len = std::snprintf(out, n, "talk:");
    for (int k = 0; k < g_talk_count && len > 0 && static_cast<size_t>(len) < n; ++k) {
        const int s = g_talks[k].stand;
        len += std::snprintf(out + len, n - len, " %s %s", g_talks[k].talk,
                             s == 0 ? "final" : s == 1 ? "1.0" : s == 3 ? "someone else's" : "-");
    }
    if (!ops.esd_project && len > 0 && static_cast<size_t>(len) < n) {
        std::snprintf(out + len, n - len, " (no live switch in this game)");
    }
}

}  // namespace v100
