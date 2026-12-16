// Dark Souls 1.0 rules: the player's actions (see v100.h, player_tick).
//
// Three of 1.0's rules for the player's body live in c0000.anibnd's TAE (when in an animation each window opens:
// chained attacks, cancels). The game keeps it resident from the first load on and reads it as it plays: a TAE copy
// holds each event's start and end as floats, read every frame. The 1.0 values are written there in place, every place
// checked first, and written back the same way; a window takes effect at its next read, so each item changes at any
// frame.
//  1 The greatswords' two-handed R1 chain (a25 4000-4002): 1.0's cancel and chain windows.
//  2 The great axes' two-handed R1 (a32 4000/4001; 4002 imports 4001): the same.
//  3 A parry that misses (a00 110): its attack cancel from frame 15 (final 17).
// 1.0's walking while casting (its upper-body cast) and its guard (stricter lists and fewer cancel windows) are not
// taken: the final game's stay (2026-12-16).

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

#include "v100_player.inc"

constexpr int kItems = 4;  // 1-3
const char* const kItemName[kItems] = {"", "greatswords' two-handed R1", "great axes' two-handed R1", "missed parry"};

// What an item's places hold.
enum Stand { kNone = -1, kFinal = 0, kV100 = 1, kMixed = 2, kForeign = 3, kUnread = 4 };

int g_stand[kItems] = {kNone, kNone, kNone, kNone};  // as last seen (kNone: not looked yet)
GameOps::PlayerData g_seen{};  // the copies last looked at
bool g_looked = false;         // g_seen holds a look
bool g_dirty = false;          // a place may hold 1.0's: keep looking while not wanted
int g_told_foreign = 0;        // items told about (bit per item)
bool g_told_wait = false;

// Every TAE the table writes to is there.
bool taes_loaded(const GameOps::PlayerData& d) {
    for (const V100PlayerTae& t : kV100PlayerTae) {
        if (!d.tae[t.tae]) return false;
    }
    return true;
}

// One place: 0 final, 1 1.0, 3 neither, 4 unreadable.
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
}

bool put(uintptr_t at, uint32_t v) {
    __try {
        *reinterpret_cast<volatile uint32_t*>(at) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Writes ITEM one way, each place only where it is not already so. A write that faults ends the item there: the places
// after it stay as they were.
int write_item(int item, bool v100, const GameOps::PlayerData& d, int g) {
    int written = 0;
    for (const V100PlayerTae& t : kV100PlayerTae) {
        if (t.item != item || !d.tae[t.tae]) continue;
        const uint32_t to = v100 ? t.v100 : t.final_v;
        const uintptr_t at = d.tae[t.tae] + t.off[g];
        uint32_t cur = 0;
        if (!safe_read(at, &cur, 4) || cur == to) continue;
        if (!put(at, to)) break;
        ++written;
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
    for (int i = 1; i < kItems; ++i) {
        if (g_stand[i] == kForeign) continue;  // left alone
        if (g_stand[i] != kFinal && g_stand[i] != kV100) return false;
        for (const V100PlayerTae& t : kV100PlayerTae) {
            if (t.item != i) continue;
            if (tae_place(t, d, g) != g_stand[i]) return false;
            break;
        }
    }
    return true;
}

}  // namespace

void player_tick(const GameOps& ops, bool want, const char* why) {
    if (!ops.player_data) return;
    if (!want && !g_dirty) return;
    GameOps::PlayerData d{};
    if (!ops.player_data(&d) || !taes_loaded(d)) {
        if (want && !g_told_wait) {
            g_told_wait = true;
            LOG_INFO("Dark Souls 1.0: the player's actions wait for the game to load c0000's animations");
        }
        return;
    }
    const int g = ops.game;
    if (g_looked && std::memcmp(&d, &g_seen, sizeof(d)) == 0) {
        // Steady: every item as wanted (or left alone), the copies where they were.
        bool steady = true;
        for (int i = 1; i < kItems; ++i) steady &= g_stand[i] == (want ? kV100 : kFinal) || g_stand[i] == kForeign;
        if (steady && quick_same(d, g)) return;
    } else if (g_looked) {
        LOG_INFO("Dark Souls 1.0: the game loaded c0000's animations again (%s)", why);
    }
    g_seen = d;
    g_looked = true;
    int stand[kItems];
    look(d, g, stand);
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
        const int w = write_item(i, want, d, g);
        int now[kItems];
        look(d, g, now);
        g_stand[i] = now[i];
        const size_t len = std::strlen(done);
        std::snprintf(done + len, sizeof(done) - len, "%s%s (%d places%s)", len ? ", " : "", kItemName[i], w,
                      now[i] == (want ? kV100 : kFinal) ? "" : ", NOT all");
    }
    if (done[0]) {
        LOG_INFO("Dark Souls 1.0: the player's actions now %s (%s): %s", want ? "1.0's" : "the final game's", why, done);
    }
    g_dirty = false;
    for (int i = 1; i < kItems; ++i) g_dirty |= g_stand[i] == kV100 || g_stand[i] == kMixed;
}

void player_status(char* out, size_t n) {
    std::snprintf(out, n, "player: R1 greatsword %s, great axe %s, parry %s", stand_name(g_stand[1]),
                  stand_name(g_stand[2]), stand_name(g_stand[3]));
}

}  // namespace v100
