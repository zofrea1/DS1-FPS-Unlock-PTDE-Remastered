// Dark Souls 1.0 rules: Remastered's side (v100game.h, src/common/v100.h). The routines and values are the Prepare to
// Die Edition's (src/ptde/v100game.cpp tells what each one is); the addresses are Remastered's.

#include "v100game.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <cstring>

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
    const int total = 2 + kOperandCount;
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
    const int state = code_state();
    if (state == (on ? 1 : 0)) return true;
    // Each part must be the final or the 1.0 one; anything else is someone else's and is left.
    bool ok = (same(rva(kClassFlip), kFlipV100, 1) || same(rva(kClassFlip), kFlipFinal, 1)) &&
              (same(rva(kClassBlock), kClassV100, 39) || same(rva(kClassBlock), kClassFinal, 39));
    for (int i = 0; i < kOperandCount; ++i) ok = ok && operand_state(i) >= 0;
    if (!ok) {
        LOG_ERROR("Dark Souls 1.0: the weight class or item discovery code is not the game's (another build or mod?); "
                  "left unchanged");
        return false;
    }
    static int32_t disps[kOperandCount];
    LiveWrite w[2 + kOperandCount];
    int n = 0;
    w[n++] = {rva(kClassFlip), on ? kFlipV100 : kFlipFinal, 1};
    w[n++] = {rva(kClassBlock), on ? kClassV100 : kClassFinal, sizeof(kClassV100)};
    for (int i = 0; i < kOperandCount; ++i) {
        disps[i] = on ? disp_to(kOperands[i].insn, &g_cells[i]) : disp_to(kOperands[i].insn, rva(kOperands[i].target));
        w[n++] = {rva(kOperands[i].insn + 4), reinterpret_cast<const uint8_t*>(&disps[i]), 4};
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

}  // namespace

void v100game_install(bool own) {
    v100::GameOps ops;
    ops.game = 1;
    ops.name = "Remastered";
    ops.param_file = param_file;
    ops.code = code;
    ops.code_state = code_state;
    ops.may_apply = may_apply;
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
