// Dark Souls 1.0 rules: the Prepare to Die Edition's side (v100game.h, src/common/v100.h).

#include "v100game.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstring>

#include "../common/livepatch.h"
#include "../common/log.h"
#include "../common/saferead.h"
#include "../common/v100.h"

namespace {

// ---------------------------------------------------------------- params
// The game's params (0xD1BCC0 makes the holder): [0x13785B4] + 8 + slot * 0x24 is the slot's count of loaded files,
// + 0xC the first one's resource holder, whose +0x20 is the PARAM file itself (the row getters, e.g. 0x1004AE0).
constexpr uint32_t kParamMan = 0x013785B4;

const uint8_t* param_file(int slot) {
    const uint32_t man = safe_value<uint32_t>(kParamMan);
    if (!man || slot < 0 || slot >= 36) return nullptr;
    if (safe_value<int32_t>(man + 8 + slot * 0x24) <= 0) return nullptr;
    const uint32_t cap = safe_value<uint32_t>(man + 0xC + slot * 0x24);
    if (!cap) return nullptr;
    return reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(safe_value<uint32_t>(cap + 0x20)));
}

// ---------------------------------------------------------------- the code
// Max equip load (0xEAA4C0 and two copies): Endurance x [0x12DF75C] (1.0) + [0x12DF51C], a writable value: 40 in the
// final game, 34 on the 1.00 disc (its 0x197B49C). A debug option can set it to 1e8; any value but 40 or 34 is left.
constexpr uint32_t kEquipBase = 0x012DF51C;

// The weight class (0xEA3660, and 0xDBF530 after its effect loop): from load / max load, 4 overloaded, 3 heavy,
// 2 medium, 1 light, 0 the Dark Wood Grain Ring's flip (its byte argument). Final: above 100%, above 50%, above 25%,
// and the ring's flip at 25% or less (1.06's note). 1.00 (PS3 0x3671B8): at 100% or more, at 50% or more, at 25% or
// more, and the ring flips up to 50%. Each routine: its "overloaded" jump (jbe -> jb), and the rest rewritten.
constexpr uint32_t kClassAFlip = 0x00EA367E;
constexpr uint32_t kClassABlock = 0x00EA3686;
constexpr uint32_t kClassBFlip = 0x00DBF595;
constexpr uint32_t kClassBBlock = 0x00DBF5B7;
const uint8_t kFlipFinal[] = {0x76};
const uint8_t kFlipV100[] = {0x72};
// movss xmm2,[0.5] ; cvtss2sd xmm1,xmm0 ; cvtps2pd xmm2,xmm2 ; comisd xmm1,xmm2 ; jbe ; mov eax,3 ; ret ;
// comiss xmm0,[0.25] ; jbe ; mov eax,2 ; ret ; xor eax,eax ; cmp [esp+4],al ; sete al ; ret
const uint8_t kClassAFinal[52] = {
    0xF3, 0x0F, 0x10, 0x15, 0x60, 0xF7, 0x2D, 0x01, 0xF3, 0x0F, 0x5A, 0xC8, 0x0F, 0x5A, 0xD2, 0x66, 0x0F, 0x2F,
    0xCA, 0x76, 0x06, 0xB8, 0x03, 0x00, 0x00, 0x00, 0xC3, 0x0F, 0x2F, 0x05, 0x64, 0xF7, 0x2D, 0x01, 0x76, 0x06,
    0xB8, 0x02, 0x00, 0x00, 0x00, 0xC3, 0x33, 0xC0, 0x38, 0x44, 0x24, 0x04, 0x0F, 0x94, 0xC0, 0xC3};
// comiss xmm0,[0.5] ; jb L ; mov eax,3 ; ret ; L: xor eax,eax ; cmp [esp+4],al ; sete al (the ring: 0, else 1) ;
// comiss xmm0,[0.25] ; jb E ; add eax,eax (25% to 50%: the ring 0, else 2) ; E: ret
const uint8_t kClassAV100[52] = {
    0x0F, 0x2F, 0x05, 0x60, 0xF7, 0x2D, 0x01, 0x72, 0x06, 0xB8, 0x03, 0x00, 0x00, 0x00, 0xC3, 0x33, 0xC0, 0x38,
    0x44, 0x24, 0x04, 0x0F, 0x94, 0xC0, 0x0F, 0x2F, 0x05, 0x64, 0xF7, 0x2D, 0x01, 0x72, 0x02, 0x01, 0xC0, 0xC3,
    0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC};
// The same with ret 10h and the ring byte at [esp+0Ch].
const uint8_t kClassBFinal[58] = {
    0xF3, 0x0F, 0x10, 0x15, 0x60, 0xF7, 0x2D, 0x01, 0xF3, 0x0F, 0x5A, 0xC8, 0x0F, 0x5A, 0xD2, 0x66, 0x0F, 0x2F, 0xCA, 0x76,
    0x08, 0xB8, 0x03, 0x00, 0x00, 0x00, 0xC2, 0x10, 0x00, 0x0F, 0x2F, 0x05, 0x64, 0xF7, 0x2D, 0x01, 0x76, 0x08, 0xB8,
    0x02, 0x00, 0x00, 0x00, 0xC2, 0x10, 0x00, 0x33, 0xC0, 0x38, 0x44, 0x24, 0x0C, 0x0F, 0x94, 0xC0, 0xC2, 0x10, 0x00};
const uint8_t kClassBV100[58] = {
    0x0F, 0x2F, 0x05, 0x60, 0xF7, 0x2D, 0x01, 0x72, 0x08, 0xB8, 0x03, 0x00, 0x00, 0x00, 0xC2, 0x10, 0x00, 0x33, 0xC0,
    0x38, 0x44, 0x24, 0x0C, 0x0F, 0x94, 0xC0, 0x0F, 0x2F, 0x05, 0x64, 0xF7, 0x2D, 0x01, 0x72, 0x02, 0x01, 0xC0, 0xC2,
    0x10, 0x00, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC,
    0xCC};

// Item discovery from humanity (0xEA51E0, and a copy inlined at 0xC641BB for the status screen). Final: 1.5 +
// (h - 1) x 0.075 below 5, then 1.8 + (h - 5) x 0.06 below 10, then 2.1. 1.00 (PS3 0x364730): 1.2 + (h - 1) x
// 0.0428571 below 15, then 1.8 + (h - 15) x 0.02 below 30, then 2.1. The constants are shared with other code, so the
// curve's operands are pointed at these instead (the rest, 1.0, 1.8 and 2.1, is the same in both).
struct Curve {
    float a;        // the first band's end
    double k1;      // its slope
    double b1;      // its start
    float b;        // the second band's end
    double a_sub;   // the second band's start (the first's end again, as a double)
    double k2;      // its slope
};
const Curve kCurve = {15.0f, 0.0428571, 1.2, 30.0f, 15.0, 0.02};
struct Operand {
    uint32_t insn;      // the instruction; its absolute operand is at +4
    uint32_t original;  // the game's constant
    const void* v100;
};
const Operand kOperands[] = {
    {0x00EA5214, 0x0115F58C, &kCurve.a},     {0x00EA522D, 0x011E80F8, &kCurve.k1}, {0x00EA5235, 0x011E7CA8, &kCurve.b1},
    {0x00EA5251, 0x01160798, &kCurve.b},     {0x00EA5262, 0x011E7E10, &kCurve.a_sub},
    {0x00EA526A, 0x011E80F0, &kCurve.k2},    {0x00C641CD, 0x0115F58C, &kCurve.a},  {0x00C641E6, 0x011E80F8, &kCurve.k1},
    {0x00C641EE, 0x011E7CA8, &kCurve.b1},    {0x00C641FC, 0x01160798, &kCurve.b},
    {0x00C6420D, 0x011E7E10, &kCurve.a_sub}, {0x00C64215, 0x011E80F0, &kCurve.k2},
};
constexpr int kOperandCount = static_cast<int>(sizeof(kOperands) / sizeof(kOperands[0]));

uint8_t* at(uint32_t a) { return reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(a)); }

bool same(uint32_t a, const uint8_t* bytes, size_t n) {
    uint8_t buf[64];
    return n <= sizeof(buf) && safe_read(at(a), buf, n) && std::memcmp(buf, bytes, n) == 0;
}

// 1 every change in, 0 none, -1 a mix or other bytes.
int code_state() {
    int on = 0, off = 0;
    auto count = [&](bool is_on, bool is_off) {
        on += is_on;
        off += is_off;
    };
    count(same(kClassAFlip, kFlipV100, 1), same(kClassAFlip, kFlipFinal, 1));
    count(same(kClassABlock, kClassAV100, sizeof(kClassAV100)), same(kClassABlock, kClassAFinal, sizeof(kClassAFinal)));
    count(same(kClassBFlip, kFlipV100, 1), same(kClassBFlip, kFlipFinal, 1));
    count(same(kClassBBlock, kClassBV100, sizeof(kClassBV100)), same(kClassBBlock, kClassBFinal, sizeof(kClassBFinal)));
    for (const Operand& o : kOperands) {
        const uint32_t now = safe_value<uint32_t>(o.insn + 4);
        count(now == reinterpret_cast<uintptr_t>(o.v100), now == o.original);
    }
    const int total = 4 + kOperandCount;
    return on == total ? 1 : off == total ? 0 : -1;
}

bool code(bool on) {
    // The equip load base: a plain value.
    const float base = safe_value<float>(kEquipBase);
    const float from = on ? 40.0f : 34.0f, to = on ? 34.0f : 40.0f;
    if (base == from) {
        safe_set<float>(kEquipBase, to);
    } else if (base != to) {
        LOG_INFO("Dark Souls 1.0: the equip load base is %g (a debug option's?), left as it is", base);
    }
    const int state = code_state();
    if (state == (on ? 1 : 0)) return true;
    if (state < 0) {
        // Each part must hold the final or the 1.0 bytes; anything else is another mod's and is left.
        bool ok = (same(kClassAFlip, kFlipV100, 1) || same(kClassAFlip, kFlipFinal, 1)) &&
                  (same(kClassABlock, kClassAV100, 52) || same(kClassABlock, kClassAFinal, 52)) &&
                  (same(kClassBFlip, kFlipV100, 1) || same(kClassBFlip, kFlipFinal, 1)) &&
                  (same(kClassBBlock, kClassBV100, 58) || same(kClassBBlock, kClassBFinal, 58));
        for (const Operand& o : kOperands) {
            const uint32_t now = safe_value<uint32_t>(o.insn + 4);
            ok = ok && (now == reinterpret_cast<uintptr_t>(o.v100) || now == o.original);
        }
        if (!ok) {
            LOG_ERROR("Dark Souls 1.0: the weight class or item discovery code is not the game's (another mod's?); "
                      "left unchanged");
            return false;
        }
    }
    static uint32_t operand_bytes[kOperandCount];
    LiveWrite w[4 + kOperandCount];
    int n = 0;
    w[n++] = {at(kClassAFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {at(kClassABlock), on ? kClassAV100 : kClassAFinal, sizeof(kClassAV100)};
    w[n++] = {at(kClassBFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {at(kClassBBlock), on ? kClassBV100 : kClassBFinal, sizeof(kClassBV100)};
    for (int i = 0; i < kOperandCount; ++i) {
        operand_bytes[i] = on ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(kOperands[i].v100)) : kOperands[i].original;
        w[n++] = {at(kOperands[i].insn + 4), reinterpret_cast<const uint8_t*>(&operand_bytes[i]), 4};
    }
    return live_patch(w, n, "Dark Souls 1.0");
}

}  // namespace

void v100game_install(bool own) {
    v100::GameOps ops;
    ops.game = 0;
    ops.name = "Prepare to Die Edition";
    ops.param_file = param_file;
    ops.code = code;
    ops.code_state = code_state;
    v100::install(ops, own);
}
