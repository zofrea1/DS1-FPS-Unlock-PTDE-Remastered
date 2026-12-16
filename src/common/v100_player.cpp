// Dark Souls 1.0 rules: the player's actions (see v100.h, player_tick).
//
// Five of 1.0's rules for the player's body live in two files: c0000.anibnd's TAE (when in an animation each window
// opens: chained attacks, cancels) and c0000.esd (the state machine every character with that body runs). The game
// keeps both resident from the first load on and reads them as it plays: a TAE copy holds each event's start and end
// as floats (read every frame), the EzState project is the file from 0x6C on with its offsets made pointers. The 1.0
// values are written there in place, every place checked first, and written back the same way.
//  1 The greatswords' two-handed R1 chain (a25 4000-4002): 1.0's cancel and chain windows.
//  2 The great axes' two-handed R1 (a32 4000/4001; 4002 imports 4001): the same.
//  3 A parry that misses (a00 110): its attack cancel from frame 15 (final 17).
//  4 Walking while casting a sorcery (the cast states S158/S160/S162): 1.0's upper-body cast instead of the whole body's.
//    A state's entry and exit commands go in pairs (final's stops the legs and starts them again), so this one changes
//    only while no character can be in those states: while there is no local player (a load, the title screen).
//  5 The guard: 1.0's lists for 16 guard states, and the cancel windows final added to the idle and guard animations
//    switched off (FlagType 0, "do nothing", as the game's own c0000 fix-ups do it). Both halves together or neither.
// Items 1-3 and 5 change at any frame: a list or a window takes effect at its next read.

#include "v100.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstdio>
#include <cstring>

#include "log.h"
#include "saferead.h"

namespace v100 {
namespace {

struct V100PlayerTae {
    uint8_t item;
    uint8_t tae;      // c0000.anibnd's TAE number (a00 = 0)
    uint32_t off[2];  // in the TAE copy: Prepare to Die Edition, Remastered
    uint32_t final_v;
    uint32_t v100;
};
struct V100PlayerEsd {
    uint8_t item;
    uint8_t count;   // a list's count: shortened first, lengthened last
    uint32_t off;    // in the .esd file (the project holds it from 0x6C on)
    uint16_t len;
    uint32_t ptrs;   // bit n: the pointer-sized word n holds a project offset (a pointer in the game: project + it)
    const char* final_b;
    const char* v100_b;
};

#include "v100_player.inc"

constexpr uint32_t kEsdHeader = 0x6C;
constexpr int kItems = 6;  // 1-5
const char* const kItemName[kItems] = {"", "greatswords' two-handed R1", "great axes' two-handed R1", "missed parry",
                                       "walking while casting", "guard"};
constexpr int kMaxPlace = 128;

const V100PlayerEsd* esd_rows(int g, int* n) {
    if (g == 0) {
        *n = static_cast<int>(sizeof(kV100PlayerEsdPtde) / sizeof(kV100PlayerEsdPtde[0]));
        return kV100PlayerEsdPtde;
    }
    *n = static_cast<int>(sizeof(kV100PlayerEsdDsr) / sizeof(kV100PlayerEsdDsr[0]));
    return kV100PlayerEsdDsr;
}

// What an item's places hold.
enum Stand { kNone = -1, kFinal = 0, kV100 = 1, kMixed = 2, kForeign = 3, kUnread = 4 };

int g_stand[kItems] = {kNone, kNone, kNone, kNone, kNone, kNone};  // as last seen (kNone: not looked yet)
GameOps::PlayerData g_seen{};       // the copies last looked at
bool g_dirty = false;               // a place may hold 1.0's: keep looking while not wanted
int g_told_foreign = 0;             // items told about (bit per item)
bool g_told_wait = false;
bool g_told_pending = false;

// Every TAE the table writes to is there.
bool taes_loaded(const GameOps::PlayerData& d) {
    for (const V100PlayerTae& t : kV100PlayerTae) {
        if (!d.tae[t.tae]) return false;
    }
    return true;
}

// The bytes PLACE holds in state V100 for a project at PROJECT.
void image(const V100PlayerEsd& p, bool v100, uintptr_t project, uint8_t* out) {
    std::memcpy(out, v100 ? p.v100_b : p.final_b, p.len);
    for (int w = 0; w < 32; ++w) {
        if (!(p.ptrs >> w & 1)) continue;
        uintptr_t v = 0;
        std::memcpy(&v, out + w * sizeof(uintptr_t), sizeof(uintptr_t));
        v += project;
        std::memcpy(out + w * sizeof(uintptr_t), &v, sizeof(uintptr_t));
    }
}

// One place: 0 final, 1 1.0, 3 neither, 4 unreadable.
int esd_place(const V100PlayerEsd& p, uintptr_t project) {
    uint8_t cur[kMaxPlace], want[kMaxPlace];
    if (p.len > kMaxPlace || !safe_read(project + p.off - kEsdHeader, cur, p.len)) return kUnread;
    image(p, true, project, want);
    if (std::memcmp(cur, want, p.len) == 0) return kV100;
    image(p, false, project, want);
    if (std::memcmp(cur, want, p.len) == 0) return kFinal;
    return kForeign;
}

int tae_place(const V100PlayerTae& t, const GameOps::PlayerData& d, int g) {
    uint32_t v = 0;
    if (!d.tae[t.tae] || !safe_read(d.tae[t.tae] + t.off[g], &v, 4)) return kUnread;
    return v == t.v100 ? kV100 : v == t.final_v ? kFinal : kForeign;
}

int merge(int stand, int place) {
    if (place == kUnread || stand == kUnread) return kUnread;
    if (place == kForeign || stand == kForeign) return kForeign;
    if (stand == kNone) return place;
    return stand == place ? stand : kMixed;
}

// Every item's stand.
void look(const GameOps::PlayerData& d, int g, int* stand) {
    for (int i = 0; i < kItems; ++i) stand[i] = kNone;
    for (const V100PlayerTae& t : kV100PlayerTae) stand[t.item] = merge(stand[t.item], tae_place(t, d, g));
    int n = 0;
    const V100PlayerEsd* rows = esd_rows(g, &n);
    for (int k = 0; k < n; ++k) stand[rows[k].item] = merge(stand[rows[k].item], esd_place(rows[k], d.esd));
}

// Writes N bytes at AT a whole aligned word at a time (a pointer or a count is never seen half written).
bool put(uintptr_t at, const uint8_t* bytes, size_t n) {
    __try {
        while (n) {
            if (sizeof(uintptr_t) == 8 && at % 8 == 0 && n >= 8) {
                uint64_t v;
                std::memcpy(&v, bytes, 8);
                *reinterpret_cast<volatile uint64_t*>(at) = v;
                at += 8, bytes += 8, n -= 8;
            } else if (at % 4 == 0 && n >= 4) {
                uint32_t v;
                std::memcpy(&v, bytes, 4);
                *reinterpret_cast<volatile uint32_t*>(at) = v;
                at += 4, bytes += 4, n -= 4;
            } else {
                *reinterpret_cast<volatile uint8_t*>(at) = *bytes;
                at += 1, bytes += 1, n -= 1;
            }
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Writes ITEM one way, its places in the safe order: to 1.0, the lists' counts first (1.0 shortens them), then the
// entries and the TAE; to final, the reverse. Each place is written only where it is not already so.
int write_item(int item, bool v100, const GameOps::PlayerData& d, int g) {
    int written = 0;
    int n = 0;
    const V100PlayerEsd* rows = esd_rows(g, &n);
    uint8_t want[kMaxPlace];
    // A write that faults ends the item there: the places after it stay as they were.
    bool failed = false;
    auto esd = [&](const V100PlayerEsd& p) {
        if (failed || p.item != item || esd_place(p, d.esd) == (v100 ? kV100 : kFinal)) return;
        image(p, v100, d.esd, want);
        if (put(d.esd + p.off - kEsdHeader, want, p.len)) {
            ++written;
        } else {
            failed = true;
        }
    };
    auto tae = [&]() {
        for (const V100PlayerTae& t : kV100PlayerTae) {
            if (failed) return;
            if (t.item != item || !d.tae[t.tae]) continue;
            const uint32_t to = v100 ? t.v100 : t.final_v;
            const uintptr_t at = d.tae[t.tae] + t.off[g];
            uint32_t cur = 0;
            if (!safe_read(at, &cur, 4) || cur == to) continue;
            if (put(at, reinterpret_cast<const uint8_t*>(&to), 4)) {
                ++written;
            } else {
                failed = true;
            }
        }
    };
    if (v100) {
        for (int k = 0; k < n; ++k) {
            if (rows[k].count) esd(rows[k]);
        }
        for (int k = 0; k < n; ++k) {
            if (!rows[k].count) esd(rows[k]);
        }
        tae();
    } else {
        tae();
        for (int k = n - 1; k >= 0; --k) {
            if (!rows[k].count) esd(rows[k]);
        }
        for (int k = n - 1; k >= 0; --k) {
            if (rows[k].count) esd(rows[k]);
        }
    }
    return written;
}

const char* stand_name(int s) {
    switch (s) {
    case kFinal: return "final";
    case kV100: return "1.0";
    case kMixed: return "part 1.0";
    case kForeign: return "someone else's";
    case kUnread: return "not readable";
    default: return "none";
    }
}

// Each item's first place still as last seen (the copies at the same addresses): nothing to look at again.
bool quick_same(const GameOps::PlayerData& d, int g) {
    int n = 0;
    const V100PlayerEsd* rows = esd_rows(g, &n);
    for (int i = 1; i < kItems; ++i) {
        if (g_stand[i] == kForeign) continue;  // left alone
        if (g_stand[i] != kFinal && g_stand[i] != kV100) return false;
        int s = kNone;
        for (const V100PlayerTae& t : kV100PlayerTae) {
            if (t.item == i) {
                s = tae_place(t, d, g);
                break;
            }
        }
        for (int k = 0; s == kNone && k < n; ++k) {
            if (rows[k].item == i) s = esd_place(rows[k], d.esd);
        }
        if (s != g_stand[i]) return false;
    }
    return true;
}

}  // namespace

bool player_tick(const GameOps& ops, bool want, const char* why) {
    if (!ops.player_data) return false;
    if (!want && !g_dirty) return false;
    GameOps::PlayerData d{};
    if (!ops.player_data(&d) || !d.esd || !taes_loaded(d)) {
        if (want && !g_told_wait) {
            g_told_wait = true;
            LOG_INFO("Dark Souls 1.0: the player's actions wait for the game to load c0000's animations and state machine");
        }
        return want;
    }
    const int g = ops.game;
    const bool present = !ops.player_present || ops.player_present();
    const bool moved = std::memcmp(&d, &g_seen, sizeof(d)) != 0;
    if (!moved) {
        // Steady: every item as wanted, or walking while casting waiting for a load that has not come.
        bool steady = true;
        for (int i = 1; i < kItems; ++i) {
            steady &= g_stand[i] == (want ? kV100 : kFinal) || g_stand[i] == kForeign || (i == 4 && present);
        }
        if (steady && quick_same(d, g)) {
            return g_stand[4] != (want ? kV100 : kFinal) && g_stand[4] != kForeign && g_stand[4] != kUnread;
        }
    } else if (g_seen.esd) {
        LOG_INFO("Dark Souls 1.0: the game loaded c0000's animations or state machine again (%s)", why);
    }
    g_seen = d;
    int stand[kItems];
    look(d, g, stand);
    bool pending = false;
    char done[256] = "";
    for (int i = 1; i < kItems; ++i) {
        const int s = stand[i];
        if (s == kForeign || s == kUnread) {
            if (!(g_told_foreign >> i & 1)) {
                g_told_foreign |= 1 << i;
                LOG_ERROR("Dark Souls 1.0: the player's %s: c0000's data is %s here (another mod's or another version?); "
                          "left as it is", kItemName[i], stand_name(s));
            }
            g_stand[i] = s;
            continue;
        }
        if (s == (want ? kV100 : kFinal)) {
            g_stand[i] = s;
            continue;
        }
        // Asked again just before the writes: a player that appeared since the first look may already be casting.
        if (i == 4 && (present || (ops.player_present && ops.player_present()))) {
            // Not while a character may be casting: at the next load.
            pending = true;
            g_stand[i] = s;
            continue;
        }
        const int w = write_item(i, want, d, g);
        int now[kItems];
        look(d, g, now);
        g_stand[i] = now[i];
        const size_t len = std::strlen(done);
        std::snprintf(done + len, sizeof(done) - len, "%s%s (%d places%s)", len ? ", " : "", kItemName[i], w,
                      now[i] == (want ? kV100 : kFinal) ? "" : ", NOT all");
    }
    if (done[0]) {
        LOG_INFO("Dark Souls 1.0: the player's actions now %s (%s): %s%s", want ? "1.0's" : "the final game's", why, done,
                 pending ? "; walking while casting at the next load" : "");
    } else if (pending && !g_told_pending) {
        LOG_INFO("Dark Souls 1.0: the player's walking while casting changes at the next load (%s)", why);
    }
    g_told_pending = pending;
    g_dirty = false;
    for (int i = 1; i < kItems; ++i) g_dirty |= g_stand[i] == kV100 || g_stand[i] == kMixed;
    return pending;
}

void player_status(char* out, size_t n) {
    std::snprintf(out, n, "player: R1 greatsword %s, great axe %s, parry %s, cast walk %s, guard %s",
                  stand_name(g_stand[1]), stand_name(g_stand[2]), stand_name(g_stand[3]), stand_name(g_stand[4]),
                  stand_name(g_stand[5]));
}

}  // namespace v100
