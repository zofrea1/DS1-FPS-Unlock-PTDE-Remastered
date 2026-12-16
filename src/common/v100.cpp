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
        const uint32_t from = on ? v.final_v : v.v100;
        const uint32_t to = on ? v.v100 : v.final_v;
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

void apply(bool on, const File* files, const char* why) {
    std::lock_guard<std::mutex> lock(g_lock);
    const Counts c = apply_params(files, on);
    g_counts = c;
    for (int p = 0; p < kParams; ++p) g_files[p] = files[p].base;
    bool code_ok = true;
    if (g_ops.code) code_ok = g_ops.code(on);
    g_code_on.store(on && code_ok ? 1 : 0);
    g_applied.store(on ? 1 : 0);
    const int total = static_cast<int>(sizeof(kV100Values) / sizeof(kV100Values[0]));
    LOG_INFO("Dark Souls 1.0: %s (%s). The table's %d values: %d written, %d already so, %d left alone (neither the "
             "final nor the 1.0 value: another mod's), %d rows not in this game. Code (equip load, weight classes, item "
             "discovery): %s.",
             on ? "the 1.0 rules" : "the final game's rules", why, total, c.written, c.already, c.foreign, c.missing,
             code_ok ? (on ? "1.0" : "final") : "could not be changed, see above");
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
        if (want && g_ops.code_state && g_code_on.load() && g_ops.code_state() == 0) {
            std::lock_guard<std::mutex> lock(g_lock);
            LOG_INFO("Dark Souls 1.0: the game's code was put back to the final rules; changing it again");
            if (!g_ops.code(true)) g_code_on.store(0);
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

bool wanted() { return want_now(); }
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
    const Counts c = last_counts();
    LOG_INFO("[cmd] v100: wanted %d, applied %d, code %d (state %d), own %d, bundled %d; last apply %d written, %d "
             "already, %d left alone, %d missing",
             wanted() ? 1 : 0, applied() ? 1 : 0, g_code_on.load(), g_ops.code_state ? g_ops.code_state() : -2,
             own() ? 1 : 0, g_bundled.load(), c.written, c.already, c.foreign, c.missing);
    return true;
}

}  // namespace v100
