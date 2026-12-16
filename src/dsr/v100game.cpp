// Dark Souls 1.0 rules: Remastered's side (v100game.h, src/common/v100.h). The routines and values are the Prepare to
// Die Edition's (src/ptde/v100game.cpp tells what each one is); the addresses are Remastered's.

#include "v100game.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>

#include "../common/livepatch.h"
#include "../common/log.h"
#include "../common/saferead.h"
#include "../common/v100.h"
#include "extension.h"

namespace {

uint8_t* image() { return reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)); }
uint8_t* rva(uint32_t r) { return image() + r; }

// ---------------------------------------------------------------- params
// The game's params: [RVA 0x1C7E000] + 0x10 + slot * 0x48 is the slot's count of loaded files, + 0x18 the first one's
// resource holder, whose +0x38 is the PARAM file (the slot getter 0x5322D0, the row getter 0x531AF0).
constexpr uint32_t kParamRepository = 0x1C7E000;

const uint8_t* param_file(int slot) {
    const uintptr_t rep = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(rva(kParamRepository)));
    if (!rep || slot < 0 || slot >= 39) return nullptr;
    if (safe_value<int32_t>(rep + 0x10 + slot * 0x48) <= 0) return nullptr;
    const uintptr_t cap = safe_value<uintptr_t>(rep + 0x18 + slot * 0x48);
    if (!cap) return nullptr;
    return reinterpret_cast<const uint8_t*>(safe_value<uintptr_t>(cap + 0x38));
}

// ---------------------------------------------------------------- the code
// Max equip load (0x2E19B0): Endurance (+0x50) x [0x1A2B354] + [0x1A2B264], 40 in the final game, 34 in 1.00.
constexpr uint32_t kEquipBase = 0x1A2B264;

// The weight class (0x2E1A10; the routine with the effect loop, 0x4040A0, ends in it): ratio in xmm0 after the
// divide, the Dark Wood Grain Ring's byte in r8b. Its "overloaded" jump (ja -> jae) and the rest rewritten.
constexpr uint32_t kClassFlip = 0x2E1A20;
constexpr uint32_t kClassBlock = 0x2E1A22;
const uint8_t kFlipFinal[] = {0x77};
const uint8_t kFlipV100[] = {0x73};
// comiss xmm0,[0.5] ; jbe ; mov eax,3 ; ret ; comiss xmm0,[0.25] ; jbe ; mov eax,2 ; ret ; xor eax,eax ;
// test r8b,r8b ; sete al ; ret
const uint8_t kClassFinal[39] = {0x0F, 0x2F, 0x05, 0x1B, 0x9A, 0x74, 0x01, 0x76, 0x06, 0xB8, 0x03, 0x00, 0x00,
                                 0x00, 0xC3, 0x0F, 0x2F, 0x05, 0x48, 0x9B, 0x74, 0x01, 0x76, 0x06, 0xB8, 0x02,
                                 0x00, 0x00, 0x00, 0xC3, 0x33, 0xC0, 0x45, 0x84, 0xC0, 0x0F, 0x94, 0xC0, 0xC3};
// comiss xmm0,[0.5] ; jb L ; mov eax,3 ; ret ; L: xor eax,eax ; test r8b,r8b ; sete al (the ring: 0, else 1) ;
// comiss xmm0,[0.25] ; jb E ; add eax,eax (25% to 50%: the ring 0, else 2) ; E: ret. The same constants, the second
// one's displacement 8 less (its instruction 8 bytes on).
const uint8_t kClassV100[39] = {0x0F, 0x2F, 0x05, 0x1B, 0x9A, 0x74, 0x01, 0x72, 0x06, 0xB8, 0x03, 0x00, 0x00,
                                0x00, 0xC3, 0x33, 0xC0, 0x45, 0x84, 0xC0, 0x0F, 0x94, 0xC0, 0x0F, 0x2F, 0x05,
                                0x40, 0x9B, 0x74, 0x01, 0x72, 0x02, 0x01, 0xC0, 0xC3, 0xCC, 0xCC, 0xCC, 0xCC};

// Item discovery from humanity (0x2E2920), in floats here: the first band's end (also the second band's start), its
// slope and start, the second band's end and slope are pointed at our own values (a page near the game: the operands
// are rip-relative).
struct Operand {
    uint32_t insn;    // movss/mulss/addss xmmN,[rip+disp32]: the displacement at +4, the next instruction at +8
    uint32_t target;  // the game's constant (RVA)
    float v100;
};
const Operand kOperands[] = {
    {0x2E295F, 0x12DDCCC, 15.0f},       // the first band's end (final 5)
    {0x2E2973, 0x1315980, 0.0428571f},  // its slope (0.075)
    {0x2E297B, 0x12C1F88, 1.2f},        // its start (1.5)
    {0x2E2996, 0x12B2328, 30.0f},       // the second band's end (10)
    {0x2E29AA, 0x131597C, 0.02f},       // its slope (0.06)
};
constexpr int kOperandCount = static_cast<int>(sizeof(kOperands) / sizeof(kOperands[0]));
float* g_cells = nullptr;  // our values, one per operand

// The bonfire warp list (0x1A325C0, as the Prepare to Die Edition's 0x12DE888): 21 entries of {its warp flag 200-220,
// the bonfire's entity, its name's text}. Flags 214-219 (the Depths, the Undead Parish, the Painted World, the Tomb of
// the Giants, the Duke's Archives, the Crystal Cave) are the ones 1.06 added; Remastered's own 220 comes after them, so
// the walk cannot just stop early. The menu's list (0x6ED7E0) and the count that offers "Warp" (0x6ED260) read each
// entry's flag through 0x4F57A0 (rcx the flag manager, edx the flag): under the 1.0 rules both calls go through a
// small routine of ours that answers "not set" for 214-219 and passes every other flag on.
constexpr uint32_t kFlagGet = 0x4F57A0;
constexpr uint32_t kWarpCalls[2] = {0x6ED291, 0x6ED7EB};
uint8_t* g_warp_thunk = nullptr;

// The 1.0 rules' code pieces that are routines of ours: a page of executable memory near the game.
uint8_t* g_code_page = nullptr;

std::atomic<int> g_boot_flow{0};
std::atomic<int> g_login_hooked{0};
std::atomic<int> g_logged_in{0};

// A read/write page within reach of a rip-relative operand at SITE (above the image, as patches.cpp's alloc_near).
void* alloc_near(uint8_t* site) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uintptr_t gran = info.dwAllocationGranularity;
    const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(image());
    const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(image() + dos->e_lfanew);
    uintptr_t cursor = (reinterpret_cast<uintptr_t>(image()) + nt->OptionalHeader.SizeOfImage + gran - 1) & ~(gran - 1);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(site) + 0x70000000ull;
    for (; cursor < limit; cursor += gran) {
        if (void* p = VirtualAlloc(reinterpret_cast<void*>(cursor), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
            return p;
        }
    }
    return nullptr;
}

int32_t disp_to(uint32_t insn, const void* target) {
    return static_cast<int32_t>(static_cast<const uint8_t*>(target) - (rva(insn) + 8));
}

// An executable page near the game (once), for our routines that a call's rel32 must reach.
uint8_t* code_page() {
    if (g_code_page) return g_code_page;
    auto* p = static_cast<uint8_t*>(alloc_near(rva(kWarpCalls[0])));
    if (!p) return nullptr;
    DWORD old = 0;
    if (!VirtualProtect(p, 0x1000, PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    g_code_page = p;
    return p;
}

// cmp edx,214 ; jb pass ; cmp edx,219 ; ja pass ; xor eax,eax ; ret ; pass: jmp [rip+0] -> the flag getter.
bool make_warp_thunk() {
    if (g_warp_thunk) return true;
    uint8_t* page = code_page();
    if (!page) return false;
    uint8_t code[33] = {0x81, 0xFA, 0xD6, 0x00, 0x00, 0x00, 0x72, 0x0B, 0x81, 0xFA, 0xDB, 0x00, 0x00, 0x00, 0x77, 0x03,
                        0x31, 0xC0, 0xC3, 0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
    const uint64_t target = reinterpret_cast<uint64_t>(rva(kFlagGet));
    std::memcpy(code + 25, &target, 8);
    std::memcpy(page, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), page, sizeof(code));
    g_warp_thunk = page;
    return true;
}

int32_t call_rel(uint32_t site, const void* target) {
    return static_cast<int32_t>(static_cast<const uint8_t*>(target) - (rva(site) + 5));
}

// A warp call: 1 through ours, 0 the game's, -1 other.
int warp_state(int i) {
    uint8_t cur[5];
    if (!safe_read(rva(kWarpCalls[i]), cur, 5) || cur[0] != 0xE8) return -1;
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    if (rel == call_rel(kWarpCalls[i], rva(kFlagGet))) return 0;
    if (g_warp_thunk && rel == call_rel(kWarpCalls[i], g_warp_thunk)) return 1;
    return -1;
}

bool same(uint8_t* p, const uint8_t* bytes, size_t n) {
    uint8_t buf[64];
    return n <= sizeof(buf) && safe_read(p, buf, n) && std::memcmp(buf, bytes, n) == 0;
}

// Each operand: 1 ours, 0 the game's, -1 other.
int operand_state(int i) {
    const int32_t now = safe_value<int32_t>(reinterpret_cast<uintptr_t>(rva(kOperands[i].insn + 4)));
    if (now == disp_to(kOperands[i].insn, rva(kOperands[i].target))) return 0;
    if (g_cells && now == disp_to(kOperands[i].insn, &g_cells[i])) return 1;
    return -1;
}

int code_state() {
    int on = 0, off = 0, other = 0;
    auto count = [&](int s) {
        on += s == 1;
        off += s == 0;
        other += s < 0;
    };
    count(same(rva(kClassFlip), kFlipV100, 1) ? 1 : same(rva(kClassFlip), kFlipFinal, 1) ? 0 : -1);
    count(same(rva(kClassBlock), kClassV100, 39) ? 1 : same(rva(kClassBlock), kClassFinal, 39) ? 0 : -1);
    for (int i = 0; i < kOperandCount; ++i) count(operand_state(i));
    for (int i = 0; i < 2; ++i) count(warp_state(i));
    const int total = 4 + kOperandCount;
    return on == total ? 1 : off == total ? 0 : -1;
}

bool code(bool on) {
    const uintptr_t base_at = reinterpret_cast<uintptr_t>(rva(kEquipBase));
    const float base = safe_value<float>(base_at);
    const float from = on ? 40.0f : 34.0f, to = on ? 34.0f : 40.0f;
    if (base == from) {
        safe_set<float>(base_at, to);
    } else if (base != to) {
        LOG_INFO("Dark Souls 1.0: the equip load base is %g (a debug option's?), left as it is", base);
    }
    if (!g_cells) {
        g_cells = static_cast<float*>(alloc_near(rva(kOperands[0].insn)));
        if (!g_cells) {
            LOG_ERROR("Dark Souls 1.0: no page near the game for the item discovery values (Win32=%lu)", GetLastError());
            return false;
        }
        for (int i = 0; i < kOperandCount; ++i) g_cells[i] = kOperands[i].v100;
    }
    if (!make_warp_thunk()) {
        LOG_ERROR("Dark Souls 1.0: no page near the game for the warp list's routine (Win32=%lu)", GetLastError());
        return false;
    }
    const int state = code_state();
    if (state == (on ? 1 : 0)) return true;
    // Each part must be the final or the 1.0 one; anything else is someone else's and is left.
    bool ok = (same(rva(kClassFlip), kFlipV100, 1) || same(rva(kClassFlip), kFlipFinal, 1)) &&
              (same(rva(kClassBlock), kClassV100, 39) || same(rva(kClassBlock), kClassFinal, 39));
    for (int i = 0; i < kOperandCount; ++i) ok = ok && operand_state(i) >= 0;
    for (int i = 0; i < 2; ++i) ok = ok && warp_state(i) >= 0;
    if (!ok) {
        LOG_ERROR("Dark Souls 1.0: the weight class, item discovery or warp list code is not the game's (another build "
                  "or mod?); left unchanged");
        return false;
    }
    static int32_t disps[kOperandCount];
    static int32_t warp_rels[2];
    LiveWrite w[4 + kOperandCount];
    int n = 0;
    w[n++] = {rva(kClassFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {rva(kClassBlock), on ? kClassV100 : kClassFinal, sizeof(kClassV100)};
    for (int i = 0; i < kOperandCount; ++i) {
        disps[i] = on ? disp_to(kOperands[i].insn, &g_cells[i]) : disp_to(kOperands[i].insn, rva(kOperands[i].target));
        w[n++] = {rva(kOperands[i].insn + 4), reinterpret_cast<const uint8_t*>(&disps[i]), 4};
    }
    for (int i = 0; i < 2; ++i) {
        warp_rels[i] = call_rel(kWarpCalls[i], on ? static_cast<const void*>(g_warp_thunk) : rva(kFlagGet));
        w[n++] = {rva(kWarpCalls[i] + 1), reinterpret_cast<const uint8_t*>(&warp_rels[i]), 4};
    }
    return live_patch(w, n, "Dark Souls 1.0");
}

// A mod built into this DLL runs the online play (Prepare to Co-op on): it decides the rules (v100::set_bundled).
bool bundled_networking() {
    const DsrExtension* ext = dsr_extension();
    return ext && ext->runs_networking && ext->runs_networking();
}

bool seamless_loaded() { return GetModuleHandleW(L"ds1sc.dll") != nullptr; }

// Otherwise (the FPS Unlock alone, or a bundled mod switched off) the rules only in a run that is held offline (it
// starts offline with them on). Without StartOffline's hold on the login step this run may be online, and they wait
// for the next start. Beside Seamless Co-op, whose sessions are the final game's, they stay off.
bool may_apply() {
    if (bundled_networking()) return true;
    if (seamless_loaded()) {
        static std::atomic<int> said{0};
        if (v100::own() && said.exchange(1) == 0) {
            LOG_INFO("Dark Souls 1.0: Seamless Co-op (ds1sc.dll) is loaded and its sessions play the final game's "
                     "rules, so the 1.0 rules stay off");
        }
        return false;
    }
    if (!g_boot_flow.load()) return false;  // not known yet (patches.cpp install_boot_flow)
    if (!g_login_hooked.load()) {
        static std::atomic<int> said{0};
        if (v100::own() && said.exchange(1) == 0) {
            LOG_INFO("Dark Souls 1.0: this run may be online (it did not start with DarkSouls10 or StartOffline on), so "
                     "the 1.0 rules come in at the next start, which is offline");
        }
        return false;
    }
    return !g_logged_in.load();
}

// ---------------------------------------------------------------- map events
// The EMEVD dispatcher (0x7CDCE0: rcx, xmm1 the frame time, r8 the event; PTDE 0xBC3AB0) has one caller, the event
// update's call at 0x7D414A. Prepare to Co-op takes that call for its own hook and runs the 1.0 rules' swap from it
// (v100game_events_external); without it, ours does. FrpgEventIns: +0x30 the id, +0xA8 the script's holder (its +8
// the file), +0xB0 the instruction, +0xB8 the arguments with the parameters put in.
constexpr uint32_t kDispatchCall = 0x7D414A;
constexpr uint32_t kDispatch = 0x7CDCE0;
using DispatchFn = uintptr_t (*)(uintptr_t self, float dt, uintptr_t ev, uintptr_t d);
std::mutex g_event_lock;
bool g_events_external = false;
bool g_event_hooked = false;   // the call goes through ours
uint8_t* g_event_stub = nullptr;  // jmp [rip+0] -> hk_dispatch, within the call's reach

uintptr_t hk_dispatch(uintptr_t self, float dt, uintptr_t ev, uintptr_t d) {
    v100::event_pre(ev);
    const uintptr_t done = reinterpret_cast<DispatchFn>(rva(kDispatch))(self, dt, ev, d);
    v100::event_post();
    return done;
}

// The rel32 of the call at SITE; 0 when it is not a call.
int32_t call_now(uint32_t site) {
    uint8_t cur[5];
    if (!safe_read(rva(site), cur, 5) || cur[0] != 0xE8) return 0;
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    return rel;
}

bool event_hook() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    if (g_events_external) return true;  // Prepare to Co-op's hook calls the rules
    if (g_event_hooked) return true;
    if (call_now(kDispatchCall) != call_rel(kDispatchCall, rva(kDispatch))) {
        LOG_ERROR("Dark Souls 1.0: the event dispatcher's call at %X does not go to it (another mod's hook?); no event "
                  "rules", kDispatchCall);
        return false;
    }
    if (!g_event_stub) {
        uint8_t* page = code_page();
        if (!page) return false;
        uint8_t* stub = page + 0x40;
        uint8_t code[14] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        const uint64_t target = reinterpret_cast<uint64_t>(&hk_dispatch);
        std::memcpy(code + 6, &target, 8);
        std::memcpy(stub, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
        g_event_stub = stub;
    }
    static int32_t to_ours = 0;
    to_ours = call_rel(kDispatchCall, g_event_stub);
    LiveWrite w = {rva(kDispatchCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    if (!live_patch(&w, 1, "Dark Souls 1.0 events")) return false;
    g_event_hooked = true;
    return true;
}

// Set Event State (2003[08], 0x7D0C29 -> 0x7CB090: rcx the event manager, edx the id, r8d the slot, r9b 1 to restart)
// finds the event in the manager's two lists (+0, +8; FrpgEventIns+0x68 the next, +0x30 the id, +0x34 the slot), then
// calls its finish (vtable +0x28, 0x7D4230: rcx the event, dl 1 to restart), its iterator (vtable +0x18, 0x7D4B80:
// ev+0x80) and the step to the first line (0x811610: rcx the iterator, rdx a scratch pointer); PTDE 0xF9D9A0. We make
// those three calls on the event we found. The finish's done mark (the flag "id + slot" through the flag setter
// 0x4F5780, on a restart too) skips an event whose slot is below 0: the slot reads -1 for the finish's length.
// Prepare to Co-op detours the finish (a jmp over its first five bytes, install_event_done): the call goes through it,
// as the game's own restart does. Called from v100::events_frame, on the main thread before the events' update.
constexpr uint32_t kEventVtable = 0x13FABF8;
constexpr uint32_t kEventFinish = 0x7D4230;
constexpr uint8_t kEventFinishHead[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x33, 0xDB};
constexpr uint32_t kEventIterator = 0x7D4B80;
constexpr uint8_t kEventIteratorHead[] = {0x48, 0x8D, 0x81, 0x80, 0x00, 0x00, 0x00, 0xC3};
constexpr uint32_t kEventStep = 0x811610;
constexpr uint8_t kEventStepHead[] = {0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18};
constexpr uint32_t kEventSlot = 0x34;

// The finish as the game has it, or detoured: a jmp in place of its first five bytes, the rest as the game has it.
bool finish_is_the_games() {
    uint8_t* f = static_cast<uint8_t*>(rva(kEventFinish));
    if (same(f, kEventFinishHead, sizeof(kEventFinishHead))) return true;
    return safe_value<uint8_t>(reinterpret_cast<uintptr_t>(f)) == 0xE9 &&
           same(f + 5, kEventFinishHead + 5, sizeof(kEventFinishHead) - 5);
}

bool event_restart(uintptr_t ev, int32_t id) {
    const uintptr_t vt = reinterpret_cast<uintptr_t>(rva(kEventVtable));
    if (!ev || safe_value<uintptr_t>(ev) != vt ||
        safe_value<uintptr_t>(vt + 0x28) != reinterpret_cast<uintptr_t>(rva(kEventFinish)) ||
        safe_value<uintptr_t>(vt + 0x18) != reinterpret_cast<uintptr_t>(rva(kEventIterator)) ||
        !finish_is_the_games() ||
        !same(rva(kEventIterator), kEventIteratorHead, sizeof(kEventIteratorHead)) ||
        !same(rva(kEventStep), kEventStepHead, sizeof(kEventStepHead))) {
        return false;
    }
    int16_t* slot = reinterpret_cast<int16_t*>(ev + kEventSlot);
    const int16_t was = *slot;
    *slot = -1;
    reinterpret_cast<void (*)(uintptr_t, bool)>(rva(kEventFinish))(ev, true);
    *slot = was;
    const uintptr_t it = reinterpret_cast<uintptr_t (*)(uintptr_t)>(rva(kEventIterator))(ev);
    if (it) {
        uint64_t scratch = static_cast<uint32_t>(id);  // Set Event State hands the step a place of its own frame
        reinterpret_cast<void (*)(uintptr_t, uint64_t*)>(rva(kEventStep))(it, &scratch);
    }
    return true;
}

// The events' update (0x7CAC90: rcx the event manager ([0x1C8ADC0]), xmm1 the frame time; PTDE 0xF9DBA0) adds the
// events made since to the manager's list, then updates each once. Its one caller, the events' frame 0x7CC300, calls
// it at 0x7CC380 every frame there is a manager; that call goes through ours, which hands v100::events_frame the
// manager first (a switch's restarts, before any event's step). Prepare to Co-op leaves this call alone.
constexpr uint32_t kEventsUpdateCall = 0x7CC380;
constexpr uint32_t kEventsUpdate = 0x7CAC90;
using EventsUpdateFn = uintptr_t (*)(uintptr_t manager, float dt);
bool g_frame_hooked = false;
uint8_t* g_frame_stub = nullptr;  // jmp [rip+0] -> hk_events_update, within the call's reach

uintptr_t hk_events_update(uintptr_t manager, float dt) {
    v100::events_frame(manager);
    return reinterpret_cast<EventsUpdateFn>(rva(kEventsUpdate))(manager, dt);
}

bool frame_hook() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    if (!g_frame_stub) {
        uint8_t* page = code_page();
        if (!page) return false;
        uint8_t* stub = page + 0x140;
        uint8_t code[14] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        const uint64_t target = reinterpret_cast<uint64_t>(&hk_events_update);
        std::memcpy(code + 6, &target, 8);
        std::memcpy(stub, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
        g_frame_stub = stub;
    }
    const int32_t now = call_now(kEventsUpdateCall);
    if (now == call_rel(kEventsUpdateCall, g_frame_stub)) return true;
    if (now != call_rel(kEventsUpdateCall, rva(kEventsUpdate))) {
        LOG_ERROR("Dark Souls 1.0: the events' update call at %X does not go to it (another mod's hook?); no restarts "
                  "at a switch", kEventsUpdateCall);
        return false;
    }
    if (g_frame_hooked) LOG_INFO("Dark Souls 1.0: the events' frame call was put back to the game's; ours again");
    static int32_t to_ours = 0;
    to_ours = call_rel(kEventsUpdateCall, g_frame_stub);
    LiveWrite w = {rva(kEventsUpdateCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    if (!live_patch(&w, 1, "Dark Souls 1.0 events' frame")) return false;
    g_frame_hooked = true;
    return true;
}

// ---------------------------------------------------------------- maps' layout
// The MSB loader (0x51E040: rcx the MsbResCap, rdx the file bytes, r8 the size; PTDE 0xD24460) has one caller,
// 0x51D9C0, at 0x51DA3C, reached only when the map is not resident already. That call goes through ours, which hands
// the file bytes to v100::msb_patch before the loader copies them. The MsbResCap's +8 is the map's name (wide).
// Prepare to Co-op detours the loader's own first bytes (Firelink's vagrant spots): ours calls it, so the two stand
// one before the other. The site is ordinary code; the upkeep looks at the call again in case the protection puts
// it back.
constexpr uint32_t kMsbLoadCall = 0x51DA3C;
constexpr uint32_t kMsbLoad = 0x51E040;
using MsbLoadFn = uintptr_t (*)(uintptr_t rescap, uint8_t* bytes, uint64_t size);
uint8_t* g_msb_stub = nullptr;  // jmp [rip+0] -> hk_msb_load, within the call's reach

uintptr_t hk_msb_load(uintptr_t rescap, uint8_t* bytes, uint64_t size) {
    uintptr_t name = 0;
    if (safe_read(rescap + 8, &name, 8) && name) {
        v100::msb_patch(reinterpret_cast<const wchar_t*>(name), bytes, static_cast<size_t>(size));
    }
    return reinterpret_cast<MsbLoadFn>(rva(kMsbLoad))(rescap, bytes, size);
}

int32_t msb_call_now() {
    uint8_t cur[5];
    if (!safe_read(rva(kMsbLoadCall), cur, 5) || cur[0] != 0xE8) return 0;
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    return rel;
}

bool msb_hook() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    const int32_t now = msb_call_now();
    if (g_msb_stub && now == call_rel(kMsbLoadCall, g_msb_stub)) return true;
    if (now != call_rel(kMsbLoadCall, rva(kMsbLoad))) {
        LOG_ERROR("Dark Souls 1.0: the MSB loader's call at %X does not go to it (another mod's hook?); no map layout",
                  kMsbLoadCall);
        return false;
    }
    if (!g_msb_stub) {
        uint8_t* page = code_page();
        if (!page) return false;
        uint8_t* stub = page + 0x80;
        uint8_t code[14] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        const uint64_t target = reinterpret_cast<uint64_t>(&hk_msb_load);
        std::memcpy(code + 6, &target, 8);
        std::memcpy(stub, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
        g_msb_stub = stub;
    } else {
        LOG_INFO("Dark Souls 1.0: the MSB loader's call was put back to the game's; ours again");
    }
    static int32_t to_ours = 0;
    to_ours = call_rel(kMsbLoadCall, g_msb_stub);
    LiveWrite w = {rva(kMsbLoadCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 maps");
}

// ---------------------------------------------------------------- AI scripts
// luaL_loadbuffer (0xDCAEA0: rcx L, rdx the chunk's bytes, r8 its size, r9 its name; PTDE 0x65CB30) takes every Lua
// chunk the game runs; an area's AI runs its enemies' chunks through it each time the area's AI is made. Its first two
// instructions (sub rsp,38h ; mov [rsp+20h],rdx: neither depends on where it runs) make way for a jmp to our stub,
// which hands the chunk to v100::lua_chunk (that may put our patched copy in rdx and r8), runs the two and goes on at
// 0xDCAEA9. The upkeep looks at the jmp again in case the protection puts the bytes back.
constexpr uint32_t kLuaLoad = 0xDCAEA0;
constexpr uint8_t kLuaLoadHead[9] = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x89, 0x54, 0x24, 0x20};
uint8_t* g_lua_stub = nullptr;

thread_local int t_lua_test = 0;  // our own test load goes through untouched

// v100::LuaTest (src/ptde/v100game.cpp's): Lua 5.0's lua_State (64-bit): +0x10 top, +0x18 base, +0x30 stack_last,
// +0x38 stack, +0x40 stacksize.
int lua_test(void* ctx, const uint8_t* buf, size_t size, const char* name, int* code) {
    const uintptr_t L = reinterpret_cast<uintptr_t>(ctx);
    uintptr_t s[7] = {};
    if (!L || !safe_read(L + 0x10, s, sizeof(s))) return -1;
    const uintptr_t top = s[0], base = s[1], last = s[4], stack = s[5];
    const int64_t n = static_cast<int32_t>(s[6] & 0xFFFFFFFF);
    if (!stack || stack > base || base > top || top > last || n <= 6 || (last - stack) % (n - 6) != 0) return -1;
    const uintptr_t obj = (last - stack) / (n - 6);
    if ((obj != 16 && obj != 24) || (top - stack) % obj != 0) return -1;
    const uintptr_t index = (top - stack) / obj;
    using LoadFn = int (*)(uintptr_t, const uint8_t*, size_t, const char*);
    t_lua_test = 1;
    const int r = reinterpret_cast<LoadFn>(rva(kLuaLoad))(L, buf, size, name);
    t_lua_test = 0;
    uintptr_t after[6] = {};
    if (!safe_read(L + 0x10, after, sizeof(after))) return -1;
    const uintptr_t new_stack = after[5];
    if (after[0] == new_stack + (index + 1) * obj) {
        *reinterpret_cast<uintptr_t*>(L + 0x10) = new_stack + index * obj;
    } else {
        LOG_ERROR("Dark Souls 1.0: the test load of an AI script left the Lua stack at %llu values, not %llu: left so",
                  static_cast<unsigned long long>((after[0] - new_stack) / obj),
                  static_cast<unsigned long long>(index + 1));
    }
    *code = r;
    return r == 0 ? 1 : 0;
}

// regs: the stub's saved r9 (the name), r8 (the size), rdx (the bytes), rcx (L); the stub loads r8 and rdx back.
void lua_pre(uint64_t* regs) {
    if (t_lua_test) return;
    v100::lua_chunk(reinterpret_cast<const char*>(regs[0]), reinterpret_cast<const uint8_t**>(&regs[2]),
                    reinterpret_cast<size_t*>(&regs[1]), lua_test, reinterpret_cast<void*>(regs[3]));
}

bool lua_hook() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    uint8_t cur[9];
    if (!safe_read(rva(kLuaLoad), cur, 9)) return false;
    if (g_lua_stub && cur[0] == 0xE9) {
        int32_t rel = 0;
        std::memcpy(&rel, cur + 1, 4);
        if (rva(kLuaLoad) + 5 + rel == g_lua_stub) return true;
    }
    if (std::memcmp(cur, kLuaLoadHead, 9) != 0) {
        LOG_ERROR("Dark Souls 1.0: luaL_loadbuffer (%X) does not start as the game's (another mod's hook?); no 1.0 AI "
                  "scripts", kLuaLoad);
        return false;
    }
    if (!g_lua_stub) {
        uint8_t* page = code_page();
        if (!page) return false;
        uint8_t* stub = page + 0x100;
        // push rcx ; push rdx ; push r8 ; push r9 ; rcx = rsp (the four) ; sub rsp,28h ; call lua_pre ;
        // add rsp,28h ; pop r9 ; pop r8 ; pop rdx ; pop rcx ; sub rsp,38h ; mov [rsp+20h],rdx ;
        // jmp [rip+0] -> luaL_loadbuffer+9. (Entered with rsp 8 past a multiple of 16: four pushes and 28h leave it
        // at one for the call.)
        uint8_t code[] = {0x51, 0x52, 0x41, 0x50, 0x41, 0x51,                  // pushes
                          0x48, 0x89, 0xE1,                                    // mov rcx, rsp
                          0x48, 0x83, 0xEC, 0x28,                              // sub rsp, 28h
                          0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,                  // mov rax, lua_pre
                          0xFF, 0xD0,                                          // call rax
                          0x48, 0x83, 0xC4, 0x28,                              // add rsp, 28h
                          0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,                  // pop r9 ; pop r8 ; pop rdx ; pop rcx
                          0x48, 0x83, 0xEC, 0x38, 0x48, 0x89, 0x54, 0x24, 0x20,  // the game's two
                          0xFF, 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};     // jmp [rip+0]
        const uint64_t pre = reinterpret_cast<uint64_t>(&lua_pre);
        const uint64_t back = reinterpret_cast<uint64_t>(rva(kLuaLoad + 9));
        std::memcpy(code + 15, &pre, 8);
        std::memcpy(code + sizeof(code) - 8, &back, 8);
        static_assert(sizeof(code) <= 0x40, "the stub fits its place on the page (the events' frame stub is at +0x140)");
        std::memcpy(stub, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
        g_lua_stub = stub;
    } else {
        LOG_INFO("Dark Souls 1.0: luaL_loadbuffer's first bytes were put back to the game's; ours again");
    }
    static uint8_t jmp[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    const int32_t to_stub = static_cast<int32_t>(g_lua_stub - (rva(kLuaLoad) + 5));
    std::memcpy(jmp + 1, &to_stub, 4);
    LiveWrite w = {rva(kLuaLoad), jmp, 9};
    return live_patch(&w, 1, "Dark Souls 1.0 AI scripts");
}

// ---------------------------------------------------------------- talk scripts
// A talk script bundle's onLoad (0x5AA010) registers each .esd at 0x5AA175 (0x537B60: rcx the name, rdx the file's
// bytes, r8 its size; it gives the EsdResCap, whose +0x28 is the resident project: the file from 0x6C on, its offsets
// made pointers, the bytecode as in the file; PTDE 0xFB829E). That call goes through ours, which hands the project to
// v100::esd_loaded after the game has made it (or found it made).
constexpr uint32_t kEsdRegisterCall = 0x5AA175;
constexpr uint32_t kEsdRegister = 0x537B60;
using EsdRegisterFn = uintptr_t (*)(const wchar_t* name, uint8_t* bytes, uint64_t size);
uint8_t* g_esd_stub = nullptr;  // jmp [rip+0] -> hk_esd_register, within the call's reach

uintptr_t hk_esd_register(const wchar_t* name, uint8_t* bytes, uint64_t size) {
    const uintptr_t rc = reinterpret_cast<EsdRegisterFn>(rva(kEsdRegister))(name, bytes, size);
    uintptr_t project = 0;
    if (rc && name && safe_read(rc + 0x28, &project, 8) && project) {
        v100::esd_loaded(name, reinterpret_cast<uint8_t*>(project), static_cast<size_t>(size));
    }
    return rc;
}

int32_t esd_call_now() {
    uint8_t cur[5];
    if (!safe_read(rva(kEsdRegisterCall), cur, 5) || cur[0] != 0xE8) return 0;
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    return rel;
}

bool esd_hook() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    const int32_t now = esd_call_now();
    if (g_esd_stub && now == call_rel(kEsdRegisterCall, g_esd_stub)) return true;
    if (now != call_rel(kEsdRegisterCall, rva(kEsdRegister))) {
        LOG_ERROR("Dark Souls 1.0: the talk script register's call at %X does not go to it (another mod's hook?); no "
                  "1.0 talk scripts", kEsdRegisterCall);
        return false;
    }
    if (!g_esd_stub) {
        uint8_t* page = code_page();
        if (!page) return false;
        uint8_t* stub = page + 0xC0;
        uint8_t code[14] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
        const uint64_t target = reinterpret_cast<uint64_t>(&hk_esd_register);
        std::memcpy(code + 6, &target, 8);
        std::memcpy(stub, code, sizeof(code));
        FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));
        g_esd_stub = stub;
    } else {
        LOG_INFO("Dark Souls 1.0: the talk script register's call was put back to the game's; ours again");
    }
    static int32_t to_ours = 0;
    to_ours = call_rel(kEsdRegisterCall, g_esd_stub);
    LiveWrite w = {rva(kEsdRegisterCall + 1), reinterpret_cast<const uint8_t*>(&to_ours), 4};
    return live_patch(&w, 1, "Dark Souls 1.0 talk scripts");
}

// ---------------------------------------------------------------- the player's actions, loaded talk scripts
// The game's resource repositories (PTDE's 0x13785CC and 0x13785A8), each a hash table at +8 (the bucket count at +0xC,
// the buckets at +0x10; a node's name, wide, at +8, the next node at +0x10; the lookup 0x518A10): [0x1C7E1F0] the
// EzState projects (EsdResCap, vtable 0x1373588: the project at +0x28; the talk scripts by their name, "t101637"),
// [0x1C7DC38] the animation bundles (AnibndResCap, vtable 0x1371620: +0x48 its animation object, vtable 0x1346278,
// whose +0x38 is the TaeDat: TAE n at +8 + 8n; the player's is named "c0000"). The local PlayerIns: [0x1C77E50] +
// 0x68.
constexpr uint32_t kEsdRepository = 0x1C7E1F0;
constexpr uint32_t kAnibndRepository = 0x1C7DC38;
constexpr uint32_t kEsdResCapVt = 0x1373588;
constexpr uint32_t kAnibndResCapVt = 0x1371620;
constexpr uint32_t kAnimObjVt = 0x1346278;
constexpr uint32_t kWorldChrMan = 0x1C77E50;

// NODE is of VTABLE and named NAME (exactly, or NAME and an extension).
bool named(uintptr_t node, uint32_t vtable, const wchar_t* name) {
    if (!node || safe_value<uintptr_t>(node) != reinterpret_cast<uintptr_t>(rva(vtable))) return false;
    const uintptr_t at = safe_value<uintptr_t>(node + 8);
    if (!at) return false;
    size_t i = 0;
    for (; name[i]; ++i) {
        if (safe_value<wchar_t>(at + 2 * i) != name[i]) return false;
    }
    const wchar_t end = safe_value<wchar_t>(at + 2 * i);
    return end == 0 || end == L'.';
}

// The node named NAME in the repository at [GLOBAL]; CACHE (if any) keeps the last one found (looked at first).
uintptr_t find_named(uint32_t global, uint32_t vtable, const wchar_t* name, uintptr_t* cache) {
    if (cache && named(*cache, vtable, name)) return *cache;
    if (cache) *cache = 0;
    const uintptr_t r = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(rva(global)));
    if (!r) return 0;
    const uint32_t n = safe_value<uint32_t>(r + 0xC);
    const uintptr_t buckets = safe_value<uintptr_t>(r + 0x10);
    if (!buckets || n == 0 || n > 0x10000) return 0;
    for (uint32_t i = 0; i < n; ++i) {
        uintptr_t node = safe_value<uintptr_t>(buckets + 8 * i);
        for (int guard = 0; node && guard < 4096; ++guard) {
            if (named(node, vtable, name)) {
                if (cache) *cache = node;
                return node;
            }
            node = safe_value<uintptr_t>(node + 0x10);
        }
    }
    return 0;
}

uintptr_t esd_project(const wchar_t* name) {
    const uintptr_t rc = name ? find_named(kEsdRepository, kEsdResCapVt, name, nullptr) : 0;
    return rc ? safe_value<uintptr_t>(rc + 0x28) : 0;
}

uintptr_t g_anibnd_node = 0;

bool player_data(v100::GameOps::PlayerData* out) {
    const uintptr_t anibnd = find_named(kAnibndRepository, kAnibndResCapVt, L"c0000", &g_anibnd_node);
    if (!anibnd) return false;
    const uintptr_t obj = safe_value<uintptr_t>(anibnd + 0x48);
    if (!obj || safe_value<uintptr_t>(obj) != reinterpret_cast<uintptr_t>(rva(kAnimObjVt))) return false;
    const uintptr_t tae_dat = safe_value<uintptr_t>(obj + 0x38);
    if (!tae_dat) return false;
    uintptr_t taes[33] = {};
    if (!safe_read(tae_dat + 8, taes, sizeof(taes))) return false;
    for (int i = 0; i < 33; ++i) out->tae[i] = taes[i];
    return true;
}

bool player_present() {
    const uintptr_t wcm = safe_value<uintptr_t>(reinterpret_cast<uintptr_t>(rva(kWorldChrMan)));
    return wcm && safe_value<uintptr_t>(wcm + 0x68) != 0;
}

}  // namespace

void v100game_events_external() {
    std::lock_guard<std::mutex> lock(g_event_lock);
    g_events_external = true;
    if (!g_event_hooked) return;
    // Ours went in first: the call goes back to the dispatcher for Prepare to Co-op's hook to take.
    static int32_t to_game = 0;
    to_game = call_rel(kDispatchCall, rva(kDispatch));
    LiveWrite w = {rva(kDispatchCall + 1), reinterpret_cast<const uint8_t*>(&to_game), 4};
    if (live_patch(&w, 1, "Dark Souls 1.0 events")) {
        g_event_hooked = false;
        LOG_INFO("Dark Souls 1.0: the event rules now run from Prepare to Co-op's hook");
    }
}

void v100game_install(bool own) {
    v100::GameOps ops;
    ops.game = 1;
    ops.name = "Remastered";
    ops.param_file = param_file;
    ops.code = code;
    ops.code_state = code_state;
    ops.may_apply = may_apply;
    ops.events.id = 0x30;
    ops.events.instr = 0xB0;
    ops.events.args = 0xB8;
    ops.events.holder = 0xA8;
    ops.events.holder_file = 0x8;
    ops.events.slot = 0x34;
    ops.events.next = 0x68;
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

bool v100game_holds_offline() { return v100::own() && !bundled_networking() && !seamless_loaded(); }

void v100game_note_boot_flow() {
    g_boot_flow.store(1);
    v100::wake();
}

void v100game_note_login_hooked() { g_login_hooked.store(1); }

void v100game_note_login() {
    if (g_logged_in.exchange(1) == 0 && !bundled_networking()) {
        LOG_INFO("Dark Souls 1.0: this run went online, so the 1.0 rules wait for a run that stays offline%s",
                 v100::own() ? " (DarkSouls10 is on: the next start is offline)" : "");
    }
}
