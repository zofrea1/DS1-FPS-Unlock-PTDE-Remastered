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

// The bonfire warp list (0x12DE888): 20 entries of {its warp flag 200-219, the bonfire's entity, its name's text}. The
// last six (flags 214-219: the Depths, the Undead Parish, the Painted World, the Tomb of the Giants, the Duke's Archives
// and the Crystal Cave) are the ones 1.06 added; the 1.00 disc had none of them. The menu's list (0xC40A48) and the
// count that offers "Warp" at all (0xC406D0) walk the table to its end: under the 1.0 rules they stop after the first
// fourteen. The flags themselves are still set at those bonfires (0xC40650), so they are warpable again at once when
// the final rules come back.
constexpr uint32_t kWarpListEnd = 0x00C40A7A;   // cmp ebx, 0x12DE978 (the flags' end)
constexpr uint32_t kWarpCountEnd = 0x00C40700;  // cmp esi, 0x12DE97C (the entities' end)
const uint8_t kWarpListFinal[4] = {0x78, 0xE9, 0x2D, 0x01};
const uint8_t kWarpListV100[4] = {0x30, 0xE9, 0x2D, 0x01};   // 0x12DE930: 14 entries
const uint8_t kWarpCountFinal[4] = {0x7C, 0xE9, 0x2D, 0x01};
const uint8_t kWarpCountV100[4] = {0x34, 0xE9, 0x2D, 0x01};  // 0x12DE934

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
    count(same(kWarpListEnd, kWarpListV100, 4), same(kWarpListEnd, kWarpListFinal, 4));
    count(same(kWarpCountEnd, kWarpCountV100, 4), same(kWarpCountEnd, kWarpCountFinal, 4));
    for (const Operand& o : kOperands) {
        const uint32_t now = safe_value<uint32_t>(o.insn + 4);
        count(now == reinterpret_cast<uintptr_t>(o.v100), now == o.original);
    }
    const int total = 6 + kOperandCount;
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
                  (same(kClassBBlock, kClassBV100, 58) || same(kClassBBlock, kClassBFinal, 58)) &&
                  (same(kWarpListEnd, kWarpListV100, 4) || same(kWarpListEnd, kWarpListFinal, 4)) &&
                  (same(kWarpCountEnd, kWarpCountV100, 4) || same(kWarpCountEnd, kWarpCountFinal, 4));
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
    LiveWrite w[6 + kOperandCount];
    int n = 0;
    w[n++] = {at(kClassAFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {at(kClassABlock), on ? kClassAV100 : kClassAFinal, sizeof(kClassAV100)};
    w[n++] = {at(kClassBFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {at(kClassBBlock), on ? kClassBV100 : kClassBFinal, sizeof(kClassBV100)};
    w[n++] = {at(kWarpListEnd), on ? kWarpListV100 : kWarpListFinal, 4};
    w[n++] = {at(kWarpCountEnd), on ? kWarpCountV100 : kWarpCountFinal, 4};
    for (int i = 0; i < kOperandCount; ++i) {
        operand_bytes[i] = on ? static_cast<uint32_t>(reinterpret_cast<uintptr_t>(kOperands[i].v100)) : kOperands[i].original;
        w[n++] = {at(kOperands[i].insn + 4), reinterpret_cast<const uint8_t*>(&operand_bytes[i]), 4};
    }
    return live_patch(w, n, "Dark Souls 1.0");
}

// ---------------------------------------------------------------- map events
// The EMEVD dispatcher (0xBC3AB0, the event in eax) has one caller, the event update 0xBBF3B0, at 0xBBF468: that call
// goes through ours, which runs the 1.0 rules' swap around it (v100::event_pre/event_post). Prepare to Co-op hooks the
// dispatcher's own first bytes, so the two stand one inside the other. FrpgEventIns: +0x28 the id, +0x74 the script's
// holder (its +4 the file), +0x78 the instruction, +0x7C the arguments with the parameters put in (made by 0xBC3D50
// when the event moves on to a line, freed when it leaves it; the args getter 0x528B30 takes them before the file's).
constexpr uint32_t kDispatchCall = 0x00BBF468;
constexpr uint32_t kDispatch = 0x00BC3AB0;
uint32_t g_dispatch = kDispatch;

void __stdcall dispatch_pre(uint32_t ev) { v100::event_pre(ev); }
void __stdcall dispatch_post() { v100::event_post(); }

__declspec(naked) void hk_dispatch() {
    __asm {
        pushad
        push eax
        call dispatch_pre
        popad
        call dword ptr [g_dispatch]
        pushad
        call dispatch_post
        popad
        ret
    }
}

bool event_hook() {
    uint8_t cur[5];
    if (!safe_read(at(kDispatchCall), cur, 5) || cur[0] != 0xE8) {
        LOG_ERROR("Dark Souls 1.0: no call at the event dispatcher's call site %08X (another build?)", kDispatchCall);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    if (kDispatchCall + 5 + rel == reinterpret_cast<uintptr_t>(&hk_dispatch)) return true;  // in already
    if (kDispatchCall + 5 + rel != kDispatch) {
        LOG_ERROR("Dark Souls 1.0: the event dispatcher's call goes elsewhere (%08X, another mod's hook?); no event rules",
                  kDispatchCall + 5 + rel);
        return false;
    }
    static int32_t to_ours = 0;
    to_ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&hk_dispatch) - (kDispatchCall + 5));
    LiveWrite w = {at(kDispatchCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 events");
}

// Set Event State (2003[08], 0xBC1DD5 -> 0xF9D9A0: ecx the event manager, edx the slot, then the id and 1 to restart)
// finds the event in the manager's two lists (+0, +4; FrpgEventIns+0x4C the next, +0x28 the id, +0x2C the slot), then
// calls its finish (vtable +0x14, 0x528C50: thiscall, push 1 to restart), its iterator (vtable +0xC, 0xAFEDA0: ev+0x60)
// and the step to the first line (0xBC3D50: esi the iterator, push a scratch pointer; ret 4). We make those three
// calls on the event we found. The finish's done mark (0xBBEEB0: the flag "id + slot" set straight in the store, on a
// restart too) skips an event whose slot is below 0, and so does Prepare to Co-op's hook on it, which shares a door's
// end flag: the slot reads -1 for the finish's length. Called from v100::events_frame, on the main thread before the
// events' update.
constexpr uint32_t kEventVtable = 0x011DCDA8;
constexpr uint32_t kEventFinish = 0x00528C50;
constexpr uint8_t kEventFinishHead[] = {0x80, 0x7C, 0x24, 0x04, 0x00, 0x56, 0x8B, 0xF1};
constexpr uint32_t kEventIterator = 0x00AFEDA0;
constexpr uint8_t kEventIteratorHead[] = {0x8D, 0x41, 0x60, 0xC3};
constexpr uint32_t kEventStep = 0x00BC3D50;
constexpr uint8_t kEventStepHead[] = {0x83, 0xEC, 0x0C, 0x8B, 0x46, 0x20, 0x53, 0x33};
constexpr uint32_t kEventSlot = 0x2C;

bool event_restart(uintptr_t ev, int32_t id) {
    if (!ev || safe_value<uint32_t>(ev) != kEventVtable ||
        safe_value<uint32_t>(kEventVtable + 0x14) != kEventFinish ||
        safe_value<uint32_t>(kEventVtable + 0xC) != kEventIterator ||
        !same(kEventFinish, kEventFinishHead, sizeof(kEventFinishHead)) ||
        !same(kEventIterator, kEventIteratorHead, sizeof(kEventIteratorHead)) ||
        !same(kEventStep, kEventStepHead, sizeof(kEventStepHead))) {
        return false;
    }
    const uint32_t e = static_cast<uint32_t>(ev);
    int16_t* slot = reinterpret_cast<int16_t*>(ev + kEventSlot);
    const int16_t was = *slot;
    *slot = -1;
    __asm {
        mov ecx, e
        push 1
        mov eax, kEventFinish
        call eax
    }
    *slot = was;
    uint32_t it = 0;
    __asm {
        mov ecx, e
        mov eax, kEventIterator
        call eax
        mov it, eax
    }
    if (it) {
        int32_t scratch = id;  // Set Event State hands the step its own argument's place
        __asm {
            push esi
            lea eax, scratch
            push eax
            mov esi, it
            mov eax, kEventStep
            call eax
            pop esi
        }
    }
    return true;
}

// The events' frame (0xF9EA20, cdecl, the frame time on the stack) updates every event of the event manager
// ([0x1378718]: its lists at +0, +4) through 0xF9DBA0, the new ones added first. The game's step calls it once a frame,
// at 0xD78E43; that call goes through ours, which hands v100::events_frame the manager first (a switch's restarts,
// before any event's step). Prepare to Co-op leaves this call alone.
constexpr uint32_t kEventsFrameCall = 0x00D78E43;
constexpr uint32_t kEventsFrame = 0x00F9EA20;
constexpr uint32_t kEventManager = 0x01378718;
using EventsFrameFn = uint32_t(__cdecl*)(float dt);

uint32_t __cdecl hk_events_frame(float dt) {
    uint32_t manager = 0;
    __try {
        manager = *reinterpret_cast<const volatile uint32_t*>(static_cast<uintptr_t>(kEventManager));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        manager = 0;
    }
    v100::events_frame(manager);
    return reinterpret_cast<EventsFrameFn>(static_cast<uintptr_t>(kEventsFrame))(dt);
}

bool frame_hook() {
    uint8_t cur[5];
    if (!safe_read(at(kEventsFrameCall), cur, 5) || cur[0] != 0xE8) {
        LOG_ERROR("Dark Souls 1.0: no call at the events' frame call site %08X (another build?)", kEventsFrameCall);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    const uint32_t ours = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&hk_events_frame));
    if (kEventsFrameCall + 5 + rel == ours) return true;
    if (kEventsFrameCall + 5 + rel != kEventsFrame) {
        LOG_ERROR("Dark Souls 1.0: the events' frame call goes elsewhere (%08X, another mod's hook?); no restarts at a "
                  "switch", kEventsFrameCall + 5 + rel);
        return false;
    }
    static int32_t to_ours = 0;
    to_ours = static_cast<int32_t>(ours - (kEventsFrameCall + 5));
    LiveWrite w = {at(kEventsFrameCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 events' frame");
}

// ---------------------------------------------------------------- maps' layout
// The MSB loader (0xD24460: ecx the size, then the MsbResCap and the file bytes on the stack; it cleans 8) has one
// caller, 0xD25720, at 0xD257A3, reached only when the map is not resident already. That call goes through ours, which
// hands the file bytes to v100::msb_patch before the loader copies them. The MsbResCap's +4 is the map's name (wide).
// Prepare to Co-op hooks the loader's own first bytes (Firelink's vagrant spots): ours jumps there, so the two stand
// one before the other.
constexpr uint32_t kMsbLoadCall = 0x00D257A3;
constexpr uint32_t kMsbLoad = 0x00D24460;
uint32_t g_msb_load = kMsbLoad;

void __stdcall msb_pre(uint32_t rescap, uint8_t* bytes, uint32_t size) {
    uint32_t name = 0;
    if (safe_read(rescap + 4, &name, 4) && name) v100::msb_patch(reinterpret_cast<const wchar_t*>(name), bytes, size);
}

__declspec(naked) void hk_msb_load() {
    __asm {
        pushad
        // [esp+0x18] the saved ecx (the size), [esp+0x20] the return, [esp+0x24] the MsbResCap, [esp+0x28] the bytes
        push dword ptr [esp + 0x18]
        push dword ptr [esp + 0x2C]
        push dword ptr [esp + 0x2C]
        call msb_pre
        popad
        jmp dword ptr [g_msb_load]
    }
}

bool msb_hook() {
    uint8_t cur[5];
    if (!safe_read(at(kMsbLoadCall), cur, 5) || cur[0] != 0xE8) {
        LOG_ERROR("Dark Souls 1.0: no call at the MSB loader's call site %08X (another build?)", kMsbLoadCall);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    const uint32_t to = kMsbLoadCall + 5 + rel;
    if (to == reinterpret_cast<uintptr_t>(&hk_msb_load)) return true;
    if (to != kMsbLoad) {
        LOG_ERROR("Dark Souls 1.0: the MSB loader's call goes elsewhere (%08X, another mod's hook?); no map layout", to);
        return false;
    }
    static int32_t to_ours = 0;
    to_ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&hk_msb_load) - (kMsbLoadCall + 5));
    LiveWrite w = {at(kMsbLoadCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 maps");
}

// ---------------------------------------------------------------- AI scripts
// luaL_loadbuffer (0x65CB30, cdecl: L, the chunk's bytes, its size, its name) takes every Lua chunk the game runs; an
// area's AI runs its enemies' chunks through it each time the area's AI is made. Its first two instructions
// (sub esp,8 ; mov eax,[esp+0x10]) make way for a jmp to ours, which hands the chunk to v100::lua_chunk (that may put
// our patched copy in the arguments), runs the two and goes on at 0x65CB37.
constexpr uint32_t kLuaLoad = 0x0065CB30;
constexpr uint8_t kLuaLoadHead[7] = {0x83, 0xEC, 0x08, 0x8B, 0x44, 0x24, 0x10};
uint32_t g_lua_back = kLuaLoad + 7;

// Set while this thread makes our own test load, which goes through untouched. In a TlsAlloc slot rather than a
// thread_local variable, so the DLL has no static TLS section (as sfx.cpp; package_release.bat checks it).
DWORD g_lua_test_slot = TlsAlloc();

// v100::LuaTest. Lua 5.0's lua_State (32-bit): +8 top, +0xC base, +0x18 stack_last, +0x1C stack, +0x20 stacksize, with
// stack_last = stack + (stacksize - 6) values; checked before anything is called. The load leaves one value on the
// stack (the function, or the message): the top goes back to where it was, by index (the load may move the stack).
int lua_test(void* ctx, const uint8_t* buf, size_t size, const char* name, int* code) {
    const uint32_t L = reinterpret_cast<uintptr_t>(ctx);
    uint32_t s[7] = {};
    if (!L || !safe_read(L + 8, s, sizeof(s))) return -1;
    const uint32_t top = s[0], base = s[1], last = s[4], stack = s[5];
    const int32_t n = static_cast<int32_t>(s[6]);
    if (!stack || stack > base || base > top || top > last || n <= 6 || (last - stack) % (n - 6) != 0) return -1;
    const uint32_t obj = (last - stack) / (n - 6);
    if ((obj != 8 && obj != 16) || (top - stack) % obj != 0) return -1;
    const uint32_t index = (top - stack) / obj;
    using LoadFn = int(__cdecl*)(uint32_t, const uint8_t*, uint32_t, const char*);
    if (g_lua_test_slot == TLS_OUT_OF_INDEXES || !TlsSetValue(g_lua_test_slot, &g_lua_test_slot)) return -1;
    const int r = reinterpret_cast<LoadFn>(kLuaLoad)(L, buf, static_cast<uint32_t>(size), name);
    TlsSetValue(g_lua_test_slot, nullptr);
    uint32_t after[6] = {};
    if (!safe_read(L + 8, after, sizeof(after))) return -1;
    const uint32_t new_stack = after[5];
    if (after[0] == new_stack + (index + 1) * obj) {
        *reinterpret_cast<uint32_t*>(L + 8) = new_stack + index * obj;
    } else {
        LOG_ERROR("Dark Souls 1.0: the test load of an AI script left the Lua stack at %u values, not %u: left so",
                  (after[0] - new_stack) / obj, index + 1);
    }
    *code = r;
    return r == 0 ? 1 : 0;
}

void __stdcall lua_pre(uint32_t* frame) {
    // frame: [0] the return, [1] L, [2] the bytes, [3] the size, [4] the name
    const DWORD error = GetLastError();  // TlsGetValue clears the thread's last error; the game's code keeps its own
    const bool testing = g_lua_test_slot != TLS_OUT_OF_INDEXES && TlsGetValue(g_lua_test_slot) != nullptr;
    SetLastError(error);
    if (testing) return;
    v100::lua_chunk(reinterpret_cast<const char*>(frame[4]), reinterpret_cast<const uint8_t**>(&frame[2]),
                    reinterpret_cast<size_t*>(&frame[3]), lua_test, reinterpret_cast<void*>(frame[1]));
}

__declspec(naked) void hk_lua_load() {
    __asm {
        pushad
        lea eax, [esp + 0x20]
        push eax
        call lua_pre
        popad
        sub esp, 8
        mov eax, dword ptr [esp + 0x10]
        jmp dword ptr [g_lua_back]
    }
}

bool lua_hook() {
    uint8_t cur[7];
    if (!safe_read(at(kLuaLoad), cur, 7)) return false;
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    if (cur[0] == 0xE9 && kLuaLoad + 5 + rel == reinterpret_cast<uintptr_t>(&hk_lua_load)) return true;
    if (std::memcmp(cur, kLuaLoadHead, 7) != 0) {
        LOG_ERROR("Dark Souls 1.0: luaL_loadbuffer (%08X) does not start as the game's (another mod's hook?); no 1.0 AI "
                  "scripts", kLuaLoad);
        return false;
    }
    static uint8_t jmp[7] = {0xE9, 0, 0, 0, 0, 0x90, 0x90};
    const int32_t to_ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&hk_lua_load) - (kLuaLoad + 5));
    std::memcpy(jmp + 1, &to_ours, 4);
    LiveWrite w = {at(kLuaLoad), jmp, 7};
    return live_patch(&w, 1, "Dark Souls 1.0 AI scripts");
}

// ---------------------------------------------------------------- talk scripts
// A talk script bundle's onLoad (0xFB8140) registers each .esd at 0xFB829E (0xD195E0, stdcall: the name, the file's
// bytes, its size; it gives the EsdResCap, whose +0x18 is the resident project: the file from 0x6C on, its offsets
// made pointers, the bytecode as in the file). That call goes through ours, which hands the project to
// v100::esd_loaded after the game has made it (or found it made).
constexpr uint32_t kEsdRegisterCall = 0x00FB829E;
constexpr uint32_t kEsdRegister = 0x00D195E0;
uint32_t g_esd_register = kEsdRegister;

void __stdcall esd_post(uint32_t rc, const wchar_t* name, uint32_t size) {
    uint32_t project = 0;
    if (rc && name && safe_read(rc + 0x18, &project, 4) && project) {
        v100::esd_loaded(name, reinterpret_cast<uint8_t*>(project), size);
    }
}

__declspec(naked) void hk_esd_register() {
    __asm {
        // [esp+4] the name, [esp+8] the bytes, [esp+0xC] the size; ecx as the caller left it
        push dword ptr [esp + 0xC]
        push dword ptr [esp + 0xC]
        push dword ptr [esp + 0xC]
        call dword ptr [g_esd_register]
        pushad
        mov ecx, esp
        push dword ptr [ecx + 0x2C]
        push dword ptr [ecx + 0x24]
        push eax
        call esd_post
        popad
        ret 0xC
    }
}

bool esd_hook() {
    uint8_t cur[5];
    if (!safe_read(at(kEsdRegisterCall), cur, 5) || cur[0] != 0xE8) {
        LOG_ERROR("Dark Souls 1.0: no call at the talk script register's call site %08X (another build?)", kEsdRegisterCall);
        return false;
    }
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    const uint32_t to = kEsdRegisterCall + 5 + rel;
    if (to == reinterpret_cast<uintptr_t>(&hk_esd_register)) return true;
    if (to != kEsdRegister) {
        LOG_ERROR("Dark Souls 1.0: the talk script register's call goes elsewhere (%08X, another mod's hook?); no 1.0 "
                  "talk scripts", to);
        return false;
    }
    static int32_t to_ours = 0;
    to_ours = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&hk_esd_register) - (kEsdRegisterCall + 5));
    LiveWrite w = {at(kEsdRegisterCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 talk scripts");
}

// ---------------------------------------------------------------- the player's actions, loaded talk scripts
// The game's resource repositories, each a hash table (the bucket count at +8, the buckets at +0xC; a node's name, wide,
// at +4, the next node at +8): [0x13785CC] the EzState projects (EsdResCap, vtable 0x11A7284: the project at +0x18;
// the talk scripts by their name, "t101637"), [0x13785A8] the animation bundles (AnibndResCap, vtable 0x11A65D4: +0x28
// its HvkAnim, vtable 0x1195B68, whose +0x1C is the TaeDat, vtable 0x1195C70: TAE n at +4 + 4n; the player's is named
// "c0000" and stays loaded through warps). The local PlayerIns: [0x137D644] + 0x3C, none during a load and at the
// title screen.
constexpr uint32_t kEsdRepository = 0x013785CC;
constexpr uint32_t kAnibndRepository = 0x013785A8;
constexpr uint32_t kEsdResCapVt = 0x011A7284;
constexpr uint32_t kAnibndResCapVt = 0x011A65D4;
constexpr uint32_t kHvkAnimVt = 0x01195B68;
constexpr uint32_t kTaeDatVt = 0x01195C70;
constexpr uint32_t kWorldChrMan = 0x0137D644;

// NODE is of VTABLE and named NAME (exactly, or NAME and an extension).
bool named(uint32_t node, uint32_t vtable, const wchar_t* name) {
    if (!node || safe_value<uint32_t>(node) != vtable) return false;
    const uint32_t at = safe_value<uint32_t>(node + 4);
    if (!at) return false;
    size_t i = 0;
    for (; name[i]; ++i) {
        if (safe_value<wchar_t>(at + 2 * i) != name[i]) return false;
    }
    const wchar_t end = safe_value<wchar_t>(at + 2 * i);
    return end == 0 || end == L'.';
}

// The node named NAME in the repository at [GLOBAL]; CACHE (if any) keeps the last one found (looked at first).
uint32_t find_named(uint32_t global, uint32_t vtable, const wchar_t* name, uint32_t* cache) {
    if (cache && named(*cache, vtable, name)) return *cache;
    if (cache) *cache = 0;
    const uint32_t r = safe_value<uint32_t>(global);
    if (!r) return 0;
    const uint32_t n = safe_value<uint32_t>(r + 8);
    const uint32_t buckets = safe_value<uint32_t>(r + 0xC);
    if (!buckets || n == 0 || n > 0x10000) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t node = safe_value<uint32_t>(buckets + 4 * i);
        for (int guard = 0; node && guard < 4096; ++guard) {
            if (named(node, vtable, name)) {
                if (cache) *cache = node;
                return node;
            }
            node = safe_value<uint32_t>(node + 8);
        }
    }
    return 0;
}

uintptr_t esd_project(const wchar_t* name) {
    const uint32_t rc = name ? find_named(kEsdRepository, kEsdResCapVt, name, nullptr) : 0;
    return rc ? safe_value<uint32_t>(rc + 0x18) : 0;
}

uint32_t g_anibnd_node = 0;

bool player_data(v100::GameOps::PlayerData* out) {
    const uint32_t anibnd = find_named(kAnibndRepository, kAnibndResCapVt, L"c0000", &g_anibnd_node);
    if (!anibnd) return false;
    const uint32_t hvk = safe_value<uint32_t>(anibnd + 0x28);
    if (!hvk || safe_value<uint32_t>(hvk) != kHvkAnimVt) return false;
    const uint32_t tae_dat = safe_value<uint32_t>(hvk + 0x1C);
    if (!tae_dat || safe_value<uint32_t>(tae_dat) != kTaeDatVt) return false;
    uint32_t taes[33] = {};
    if (!safe_read(tae_dat + 4, taes, sizeof(taes))) return false;
    for (int i = 0; i < 33; ++i) out->tae[i] = taes[i];
    return true;
}

bool player_present() {
    const uint32_t wcm = safe_value<uint32_t>(kWorldChrMan);
    return wcm && safe_value<uint32_t>(wcm + 0x3C) != 0;
}

}  // namespace

void v100game_install(bool own) {
    v100::GameOps ops;
    ops.game = 0;
    ops.name = "Prepare to Die Edition";
    ops.param_file = param_file;
    ops.code = code;
    ops.code_state = code_state;
    ops.events.id = 0x28;
    ops.events.instr = 0x78;
    ops.events.args = 0x7C;
    ops.events.holder = 0x74;
    ops.events.holder_file = 0x4;
    ops.events.slot = 0x2C;
    ops.events.next = 0x4C;
    ops.event_restart = event_restart;
    ops.frame_hook = frame_hook;
    ops.event_hook = event_hook;
    ops.msb_hook = msb_hook;
    ops.lua_hook = lua_hook;
    ops.esd_hook = esd_hook;
    ops.esd_project = esd_project;
    ops.player_present = player_present;
    ops.player_data = player_data;
    v100::install(ops, own);
}
