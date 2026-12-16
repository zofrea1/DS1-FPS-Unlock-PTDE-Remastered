// Dark Souls 1.0 rules: the maps' layout (see v100.h, msb_patch).
//
// The game reads each map's MSB file once, when the map loads, and keeps its own copy: enemies are made from that copy
// at the load and again at every rest, a generator reads its interval from it each time it re-arms, messages are made
// from it once. The game side hooks the loader's one call and hands us the file's bytes before the loader reads them,
// so the whole map takes the 1.0 values from the start, in the file's own format (positions, rotations in degrees,
// offsets within the file). Nothing is changed in the size or the layout of the file: only values in place.
//
// MSB1 (both games alike, little-endian): sections {i32 0, i32 name offset, i32 count}, count-1 i32 file offsets of
// the entries, then the next section's offset (0 ends the chain): MODEL_PARAM_ST, EVENT_PARAM_ST, POINT_PARAM_ST,
// PARTS_PARAM_ST. Offsets inside an entry are from the entry's start.
// - Part: +0 name, +4 type (2 enemy, 5 collision), +0x14 position, +0x20 rotation (degrees), +0x5C its type data.
//   Enemy type data +0x1C: its collision, an index into the whole parts list.
// - Event: +0 name, +8 type (5 generator, 6 message), +0x10 its base data (+4 region index, +8 entity), +0x14 its type
//   data. Generator: +8 MinInterval, +0xC MaxInterval. Message: +0 MessageID (i16), +4 Hidden (u8).
// - Region (POINT_PARAM_ST): +0x10 position, +0x1C rotation (degrees).

#include "v100.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>

#include "log.h"

namespace v100 {
namespace {

struct V100MsbPart {
    const wchar_t* map;
    const char* name;
    float fin[4];  // x y z, the Y rotation
    float old[4];
    const char* fin_coll;  // nullptr: the collision does not change
    const char* old_coll;
};
struct V100MsbGenerator {
    const wchar_t* map;
    int32_t entity;
    float fin[2];  // MinInterval, MaxInterval
    float old[2];
};
struct V100MsbMessage {
    const wchar_t* map;
    int16_t message;
    uint8_t fin_hidden;
    uint8_t old_hidden;
    float fin[4];  // its region: x y z, the Y rotation
    float old[4];
};

#include "v100_msb.inc"

constexpr int kSections = 4;
const char* const kSectionNames[kSections] = {"MODEL_PARAM_ST", "EVENT_PARAM_ST", "POINT_PARAM_ST", "PARTS_PARAM_ST"};
enum { kModel, kEvent, kPoint, kParts };

struct File {
    uint8_t* d;
    size_t n;
    uint32_t first[kSections];  // file offset of the section's first entry offset
    int32_t count[kSections];   // its entries
};

bool in(const File& f, size_t off, size_t len) { return off <= f.n && len <= f.n - off; }

bool i32(const File& f, size_t off, int32_t* v) {
    if (!in(f, off, 4)) return false;
    std::memcpy(v, f.d + off, 4);
    return true;
}

// The file offset of entry I of section S, 0 when out of the file.
size_t entry(const File& f, int s, int i) {
    int32_t off = 0;
    if (i < 0 || i >= f.count[s] || !i32(f, f.first[s] + 4u * static_cast<uint32_t>(i), &off) || off <= 0 ||
        !in(f, static_cast<size_t>(off), 0x60)) {
        return 0;
    }
    return static_cast<size_t>(off);
}

// A field of an entry reached through one of its offsets (+0 name, +0x5C a part's type data...), 0 when out of the file.
size_t through(const File& f, size_t e, uint32_t at, size_t len) {
    int32_t rel = 0;
    if (!i32(f, e + at, &rel) || rel <= 0) return 0;
    const size_t off = e + static_cast<size_t>(rel);
    return in(f, off, len) ? off : 0;
}

bool name_is(const File& f, size_t e, const char* name) {
    const size_t at = through(f, e, 0, 1);
    if (!at) return false;
    const size_t len = std::strlen(name);
    return in(f, at, len + 1) && std::memcmp(f.d + at, name, len) == 0 && f.d[at + len] == 0;
}

bool sections(File& f) {
    for (int s = 0; s < kSections; ++s) f.count[s] = -1;
    size_t off = 0;
    for (int k = 0; k < 16; ++k) {
        int32_t name_off = 0, n = 0;
        if (!i32(f, off + 4, &name_off) || !i32(f, off + 8, &n) || n < 1 || n > 100000 || name_off <= 0 ||
            !in(f, off + 12, 4u * static_cast<size_t>(n))) {
            return false;
        }
        for (int s = 0; s < kSections; ++s) {
            const size_t len = std::strlen(kSectionNames[s]);
            if (in(f, static_cast<size_t>(name_off), len + 1) &&
                std::memcmp(f.d + name_off, kSectionNames[s], len) == 0 && f.d[name_off + len] == 0) {
                f.first[s] = static_cast<uint32_t>(off + 12);
                f.count[s] = n - 1;
            }
        }
        int32_t next = 0;
        if (!i32(f, off + 12 + 4u * static_cast<size_t>(n - 1), &next)) return false;
        if (next == 0) break;
        if (next < 0 || static_cast<size_t>(next) <= off) return false;
        off = static_cast<size_t>(next);
    }
    for (int s = 0; s < kSections; ++s) {
        if (f.count[s] < 0) return false;
    }
    return true;
}

int part_index(const File& f, const char* name, int32_t type) {
    for (int i = 0; i < f.count[kParts]; ++i) {
        const size_t e = entry(f, kParts, i);
        int32_t t = 0;
        if (e && i32(f, e + 4, &t) && t == type && name_is(f, e, name)) return i;
    }
    return -1;
}

float fget(const File& f, size_t at) {
    float v = 0;
    std::memcpy(&v, f.d + at, 4);
    return v;
}
void fput(File& f, size_t at, float v) { std::memcpy(f.d + at, &v, 4); }

bool near4(const File& f, size_t pos, size_t rot_y, const float* want) {
    return std::fabs(fget(f, pos) - want[0]) <= 0.01f && std::fabs(fget(f, pos + 4) - want[1]) <= 0.01f &&
           std::fabs(fget(f, pos + 8) - want[2]) <= 0.01f && std::fabs(fget(f, rot_y) - want[3]) <= 0.01f;
}
void put4(File& f, size_t pos, size_t rot_y, const float* v) {
    fput(f, pos, v[0]);
    fput(f, pos + 4, v[1]);
    fput(f, pos + 8, v[2]);
    fput(f, rot_y, v[3]);
}

struct Result {
    int written = 0;
    int already = 0;
    int foreign = 0;  // neither value (another mod's): left alone
    int missing = 0;  // not in this file
    int collisions = 0;
    char foreign_names[160] = {};
};

void note_foreign(Result& r, const char* what) {
    ++r.foreign;
    const size_t len = std::strlen(r.foreign_names);
    if (len + std::strlen(what) + 3 < sizeof(r.foreign_names)) {
        std::snprintf(r.foreign_names + len, sizeof(r.foreign_names) - len, "%s%s", len ? ", " : "", what);
    }
}

bool same_map(const wchar_t* a, const wchar_t* b) { return std::wcsncmp(a, b, 12) == 0; }

void patch_parts(File& f, const wchar_t* map, Result& r) {
    for (const V100MsbPart& p : kV100MsbParts) {
        if (!same_map(map, p.map)) continue;
        int idx = -1;
        for (int i = 0; i < f.count[kParts] && idx < 0; ++i) {
            const size_t e = entry(f, kParts, i);
            int32_t t = 0;
            if (e && i32(f, e + 4, &t) && t == 2 && name_is(f, e, p.name)) idx = i;
        }
        const size_t e = idx >= 0 ? entry(f, kParts, idx) : 0;
        const size_t td = e ? through(f, e, 0x5C, 0x20) : 0;
        if (!e || !td) {
            ++r.missing;
            continue;
        }
        const size_t pos = e + 0x14, rot_y = e + 0x24;
        int32_t coll_fin = -1, coll_old = -1, coll = -1;
        if (p.fin_coll) {
            coll_fin = part_index(f, p.fin_coll, 5);
            coll_old = part_index(f, p.old_coll, 5);
            i32(f, td + 0x1C, &coll);
            if (coll_fin < 0 || coll_old < 0) {
                ++r.missing;
                continue;
            }
        }
        const bool coll_is_old = !p.fin_coll || coll == coll_old;
        const bool coll_is_fin = !p.fin_coll || coll == coll_fin;
        if (near4(f, pos, rot_y, p.old) && coll_is_old) {
            ++r.already;
        } else if (near4(f, pos, rot_y, p.fin) && coll_is_fin) {
            put4(f, pos, rot_y, p.old);
            if (p.fin_coll) {
                std::memcpy(f.d + td + 0x1C, &coll_old, 4);
                ++r.collisions;
            }
            ++r.written;
        } else {
            note_foreign(r, p.name);
        }
    }
}

// Event I of type TYPE: its entry, base data and type data (0 when out of the file).
bool event_of(const File& f, int i, int32_t type, size_t* e, size_t* base, size_t* td) {
    *e = entry(f, kEvent, i);
    int32_t t = 0;
    if (!*e || !i32(f, *e + 8, &t) || t != type) return false;
    *base = through(f, *e, 0x10, 0xC);
    *td = through(f, *e, 0x14, 0x10);
    return *base && *td;
}

void patch_generators(File& f, const wchar_t* map, Result& r) {
    for (const V100MsbGenerator& g : kV100MsbGenerators) {
        if (!same_map(map, g.map)) continue;
        bool found = false;
        for (int i = 0; i < f.count[kEvent] && !found; ++i) {
            size_t e = 0, base = 0, td = 0;
            int32_t ent = 0;
            if (!event_of(f, i, 5, &e, &base, &td) || !i32(f, base + 8, &ent) || ent != g.entity) continue;
            found = true;
            const float mn = fget(f, td + 8), mx = fget(f, td + 0xC);
            if (std::fabs(mn - g.old[0]) <= 0.01f && std::fabs(mx - g.old[1]) <= 0.01f) {
                ++r.already;
            } else if (std::fabs(mn - g.fin[0]) <= 0.01f && std::fabs(mx - g.fin[1]) <= 0.01f) {
                fput(f, td + 8, g.old[0]);
                fput(f, td + 0xC, g.old[1]);
                ++r.written;
            } else {
                note_foreign(r, "a generator");
            }
        }
        if (!found) ++r.missing;
    }
}

void patch_messages(File& f, const wchar_t* map, Result& r) {
    for (const V100MsbMessage& m : kV100MsbMessages) {
        if (!same_map(map, m.map)) continue;
        bool found = false;
        for (int i = 0; i < f.count[kEvent] && !found; ++i) {
            size_t e = 0, base = 0, td = 0;
            if (!event_of(f, i, 6, &e, &base, &td)) continue;
            int16_t id = 0;
            std::memcpy(&id, f.d + td, 2);
            if (id != m.message) continue;
            found = true;
            int32_t region = -1;
            const size_t pe = i32(f, base + 4, &region) ? entry(f, kPoint, region) : 0;
            if (!pe || !in(f, pe + 0x10, 0x18)) {
                ++r.missing;
                continue;
            }
            const size_t pos = pe + 0x10, rot_y = pe + 0x20;
            const uint8_t hidden = f.d[td + 4];
            if (hidden == m.old_hidden && near4(f, pos, rot_y, m.old)) {
                ++r.already;
            } else if (hidden == m.fin_hidden && near4(f, pos, rot_y, m.fin)) {
                f.d[td + 4] = m.old_hidden;
                put4(f, pos, rot_y, m.old);
                ++r.written;
            } else {
                note_foreign(r, "a message");
            }
        }
        if (!found) ++r.missing;
    }
}

bool ours(const wchar_t* map) {
    for (const V100MsbPart& p : kV100MsbParts) {
        if (same_map(map, p.map)) return true;
    }
    for (const V100MsbGenerator& g : kV100MsbGenerators) {
        if (same_map(map, g.map)) return true;
    }
    for (const V100MsbMessage& m : kV100MsbMessages) {
        if (same_map(map, m.map)) return true;
    }
    return false;
}

// 1 patched (R says what), 0 not a map of ours or not an MSB we can read, -1 a fault while reading.
int patch_guarded(const wchar_t* map, uint8_t* bytes, size_t size, Result* r) {
    __try {
        if (!ours(map)) return 0;
        File f{bytes, size, {}, {}};
        if (!sections(f)) return 0;
        patch_parts(f, map, *r);
        patch_generators(f, map, *r);
        patch_messages(f, map, *r);
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

bool readable_name(const wchar_t* map, wchar_t* out) {
    __try {
        for (int i = 0; i < 12; ++i) out[i] = map[i];
        out[12] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace

void msb_patch(const wchar_t* map_name, uint8_t* bytes, size_t size) {
    wchar_t map[13] = {};
    if (!map_name || !bytes || size < 0x40 || !readable_name(map_name, map) || !wanted()) return;
    Result r;
    const int got = patch_guarded(map, bytes, size, &r);
    if (got == 0) return;
    char name[13] = {};
    for (int i = 0; i < 12; ++i) name[i] = static_cast<char>(map[i] < 0x80 ? map[i] : '?');
    if (got < 0) {
        LOG_ERROR("Dark Souls 1.0: %s's map layout could not be read (a fault); it loads as it is", name);
        return;
    }
    LOG_INFO("Dark Souls 1.0: %s loads with 1.0's layout: %d changed (%d enemies' collision with them), %d already so, "
             "%d left alone (another mod's%s%s), %d not in this file",
             name, r.written, r.collisions, r.already, r.foreign, r.foreign ? ": " : "", r.foreign_names, r.missing);
}

}  // namespace v100
