#include "sfxexposure.h"

#include "fpsu_buildcfg.h"
#include "log.h"
#include "saferead.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

// SfxExposurePtde: effects follow the scene's exposure as in the original game.
//
// The original game (Prepare to Die Edition) multiplies everything it draws by the scene's adapted exposure, effects
// included: grayKey / the scene's average luminance, clamped by the area's ToneMapBank to [key / maxAdaptedLum,
// key / minAdaptedLum] (1.58 at Firelink's bonfire, 1.8 in the Tomb of the Giants, where the clamp holds). Remastered
// exposes the world the same way, but takes the exposure back out of the effects: its effect shaders multiply by the
// adapted luminance / key before the tone map multiplies by key / luminance, so an effect ends up at the area's fixed
// gain (DrawParam inverseToneMapMul: 3.0 in most areas, 1.5 in the Catacombs and the Tomb, 4.5 in the Painted World
// and Blighttown, 2.5 in the Asylum and the Kiln) whatever the scene. With the PTDE effects mod that left explosions in
// the Tomb at about half the light of the original game's.
//
// Remastered's path (2022 Steam executable):
//   * fn 0x1402D4600, each frame, interpolates the area's ToneMapBank rows and hands the tone map its key and limits
//     (0x140452330) and the effects theirs through fn 0x1401D26B0(key, minLum, maxLum, inverseToneMapMul), which
//     queues render command 0x801D. Its handler (0x1401D4270) stores them at +0x2E4/+0x2E8/+0x2EC/+0x2F0 of the draw
//     state, which the sprite effects copy into pixel register c30 (gFC_AdaptParam, 0x140500860) and the effect
//     models into theirs (0x1402162D0, 0x1402200D0). Nothing else reads them.
//   * The effect pixel shaders (FRPG_SfxPBL, FRPG_Sfx_* of FRPG_FlverPBL): colour^2.2 x c30.y x (clamp(L, c30.z, c30.w)
//     + 0.0001) / c30.x, L the adapted luminance target. The tone map (FRPG_Fil_HDR_PBL_ColAdj): x key / (clamp(L,
//     min, max) + 0.0001) from the same target. So an effect shows at colour^2.2 x c30.y: c30.y is its gain alone.
//   * The adapted luminance (the log average of the linear scene, eased toward by adaptSpeed) lives on the GPU in one
//     of two 1x1 targets used in turn: handles at [0x141C6D598]+0x134 / +0x130 (the byte at 0x141C7AD35 says which),
//     bound to slot 5 of the tone-map pass by its setup, fn 0x140458080(hdr, render context, targets).
//
// This hooks them. The tone-map setup copies that frame's luminance target into a small ring of staging textures, read
// in Present three frames later (nothing waits on the GPU; the value changes slowly, by adaptSpeed). The frame's
// tone-map update gives the two ToneMapBank rows it blends (and the weight); the command's sender then replaces the
// area's effect gain with the original game's rule, from the original game's own rows for those two:
//
//     gain = kCalibGain x (E / kCalibExposure) ^ 2.2,   E = key / (clamp(Lp, minLum, maxLum) + 0.001),
//     Lp = (L / kLumScale) ^ (1 / kLumPower)
//
// E is the original game's exposure (its CalcAdaptedLum: key / clamped luminance + 0.001), with its key and limits
// (QLOC changed them in about a fifth of the rows, all of area 10's: Firelink 0.2 / 0.1..0.25 became 0.18 / 0.04..0.08).
// Lp is the luminance the original game would measure in that scene, from Remastered's: the original game averages
// its display-space picture, Remastered its linear-light scene, which is darker in the dark and brighter in the light.
// kLumScale and kLumPower were fitted to the two games' readings at the same ten places and views (2026-11-28: Firelink
// twice, the Tomb, the Depths, Undead Burg, Blighttown, Sen's Fortress, Anor Londo, the Painted World, New Londo; the
// original game's exposure from its pixel constant c135.x): eight within 6% of the original game's exposure, Blighttown
// 23% over and New Londo 18% under. kCalibGain and kCalibExposure tie the rule to where the effects mod's colours were
// fitted: Firelink's bonfire, where the original game's exposure was 1.579 and Remastered's effect gain is 3.0. The
// display-space exposure becomes a linear-light gain by its 2.2 power: 4.0 where the original game's exposure is at
// its 1.8 limit (the Tomb, the Depths, Anor Londo), 1.5 to 2 in bright views. Remastered's shaders still take their own
// exposure out exactly, so the only lag is the readback's few frames.
namespace {

constexpr uint32_t kUpdateRva = 0x2D4600;      // fn(self, ?, short* bankA, short* bankB, float t): the frame's tone map
constexpr uint32_t kSendRva = 0x1D26B0;        // fn(key, minLum, maxLum, inverseToneMapMul): queues command 0x801D
constexpr uint32_t kToneMapRva = 0x458080;     // fn(hdr, render context, targets): the tone-map pass's setup
constexpr uint32_t kLumGlobalsRva = 0x1C6D598; // pointer to the renderer's targets; +0x134 / +0x130 the luminance pair
constexpr uint32_t kLumFlipRva = 0x1C7AD35;    // byte: 0 -> +0x134 is the one the tone map reads, else +0x130

// mov rax,rsp ; mov [rax+10h],rbx ; push rbp ; push rsi ; push rdi ; push r14 ; push r15
constexpr uint8_t kUpdatePrologue[14] = {0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x10, 0x55, 0x56, 0x57, 0x41, 0x56, 0x41, 0x57};
// sub rsp,78h ; movaps [rsp+60h],xmm6
constexpr uint8_t kSendPrologue[9] = {0x48, 0x83, 0xEC, 0x78, 0x0F, 0x29, 0x74, 0x24, 0x60};
// push rbx ; push rbp ; push rsi ; push rdi ; push r13 ; push r14 ; push r15
constexpr uint8_t kToneMapPrologue[11] = {0x40, 0x53, 0x55, 0x56, 0x57, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57};

constexpr float kCalibGain = 3.0f;         // Remastered's effect gain where the effects mod was fitted
constexpr float kCalibExposure = 1.579f;   // the original game's exposure there (pixel constant c135.x at Firelink)
constexpr float kLumScale = 190.0f;        // Remastered's luminance -> the original game's (see above)
constexpr float kLumPower = 4.35f;
constexpr float kPtdeMinLum = 0.1f;        // rows not in the table: the original game's usual minAdaptedLum as a floor
constexpr float kMinRowLum = 0.02f;        // a row with a lower limit below this is a placeholder (see ptde_row)
constexpr float kMaxExposure = 3.0f;       // sanity limits on the estimated exposure (the original game's rows reach
constexpr float kMinExposure = 0.4f;       // 0.46..5.4; nearly all 0.7..1.8)

#include "sfxexposure_ptde.inc"

uint8_t* g_image = nullptr;
std::atomic<int> g_installed{0};
std::atomic<int> g_mode{0};
// The rule's constants (diagnostics can change them; see sfx_exposure_set).
std::atomic<float> g_scale{kLumScale};
std::atomic<float> g_power{kLumPower};
std::atomic<float> g_calib_gain{kCalibGain};
std::atomic<float> g_calib_exposure{kCalibExposure};
std::atomic<float> g_fixed{0.0f};       // > 0: this gain everywhere (tests)

// Latest values (written by one thread each, read by the diagnostics).
std::atomic<float> g_lum{-1.0f};
std::atomic<unsigned long long> g_reads{0};
std::atomic<unsigned long long> g_misses{0};
std::atomic<unsigned> g_format{0};
std::atomic<float> g_key{0.0f}, g_min{0.0f}, g_max{0.0f}, g_gain_in{0.0f}, g_gain_out{0.0f}, g_exposure{0.0f};
std::atomic<int> g_bank_a{-1}, g_bank_b{-1};   // the two ToneMapBank rows blended this frame ((set << 8) | row)
std::atomic<float> g_bank_t{0.0f};               // and the weight of the second


using UpdateFn = void (*)(void* self, uint32_t arg, const int16_t* bank_a, const int16_t* bank_b, float t);
UpdateFn g_update = nullptr;
using SendFn = void (*)(float key, float min_lum, float max_lum, float gain);
using ToneMapFn = void (*)(void* hdr, uint8_t* ctx, void* targets);
SendFn g_send = nullptr;
ToneMapFn g_tone_map = nullptr;

// The original game's key and limits for a ToneMapBank row ((set << 8) | row); false when it has none.
bool ptde_row(int bank, float out[3]) {
    if (bank < 0) return false;
    const int set = (bank >> 8) & 0x7F, row = bank & 0xFF;
    if (set >= kPtdeToneMapSets || row >= kPtdeToneMapRows) return false;
    for (int i = 0; i < 3; ++i) out[i] = kPtdeToneMap[set][row][i];
    // A few rows are placeholders (zeros, or no lower limit at all): not used.
    return out[0] > 0.0f && out[1] >= kMinRowLum && out[2] >= out[1] && out[2] <= 2.0f;
}

float ptde_gain(float key, float min_lum, float max_lum, float gain) {
    g_exposure.store(0.0f, std::memory_order_relaxed);
    const float fixed = g_fixed.load(std::memory_order_relaxed);
    if (fixed > 0.0f) return fixed;
    const float lum = g_lum.load(std::memory_order_relaxed);
    if (!(lum > 0.0f)) return gain;  // no reading yet: Remastered's gain
    // The original game's key and limits, blended as the game blends this frame's two rows; Remastered's (with the
    // original game's usual lower limit as a floor) for rows it has none for.
    float a[3], b[3], p[3];
    const bool have_a = ptde_row(g_bank_a.load(std::memory_order_relaxed), a);
    const bool have_b = ptde_row(g_bank_b.load(std::memory_order_relaxed), b);
    if (have_a && have_b) {
        const float t = std::fmin(std::fmax(g_bank_t.load(std::memory_order_relaxed), 0.0f), 1.0f);
        for (int i = 0; i < 3; ++i) p[i] = a[i] + (b[i] - a[i]) * t;
    } else {
        p[0] = key;
        p[1] = std::fmax(min_lum, kPtdeMinLum);
        p[2] = max_lum;
    }
    if (!(p[0] > 0.0f)) return gain;
    p[2] = std::fmax(p[1], p[2]);
    const float scale = g_scale.load(std::memory_order_relaxed);
    const float power = g_power.load(std::memory_order_relaxed);
    const float lp = std::pow(lum / (scale > 0.0f ? scale : 1.0f), 1.0f / (power > 0.0f ? power : 2.2f));
    const float exposure =
        std::fmin(std::fmax(p[0] / (std::fmin(std::fmax(lp, p[1]), p[2]) + 0.001f), kMinExposure), kMaxExposure);
    g_exposure.store(exposure, std::memory_order_relaxed);
    return g_calib_gain.load(std::memory_order_relaxed) *
           std::pow(exposure / g_calib_exposure.load(std::memory_order_relaxed), 2.2f);
}

void hook_update(void* self, uint32_t arg, const int16_t* bank_a, const int16_t* bank_b, float t) {
    int a = -1, b = -1;
    __try {
        a = bank_a ? *bank_a : -1;
        b = bank_b ? *bank_b : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_bank_a.store(a, std::memory_order_relaxed);
    g_bank_b.store(b, std::memory_order_relaxed);
    g_bank_t.store(t, std::memory_order_relaxed);
    g_update(self, arg, bank_a, bank_b, t);
}

void hook_send(float key, float min_lum, float max_lum, float gain) {
    float out = gain;
    if (g_mode.load(std::memory_order_relaxed) == 1) out = ptde_gain(key, min_lum, max_lum, gain);
    g_key.store(key, std::memory_order_relaxed);
    g_min.store(min_lum, std::memory_order_relaxed);
    g_max.store(max_lum, std::memory_order_relaxed);
    g_gain_in.store(gain, std::memory_order_relaxed);
    g_gain_out.store(out, std::memory_order_relaxed);
    g_send(key, min_lum, max_lum, out);
}

// ---------------------------------------------------------------- luminance readback (render thread)

constexpr int kRing = 4;
// The staging copies: made once by the tone-map pass's thread (which records into a deferred context: the copy runs
// when the game executes that frame's commands), read in Present on the render thread, the one that owns the
// immediate context (sfx_exposure_present).
ID3D11Texture2D* g_staging[kRing] = {};
D3D11_TEXTURE2D_DESC g_staging_desc{};
ID3D11DeviceContext* g_immediate = nullptr;
std::atomic<int> g_staging_ready{0};
std::atomic<unsigned long long> g_copies{0};
bool g_readback_off = false;   // gave up (logged once)
bool g_logged_first = false;

// The tone map's luminance target and the device context the pass records into (game pointers, no references).
// Read through safe_read (saferead.h): a fault would reach other modules' vectored handlers first.
bool find_lum(uint8_t* ctx, ID3D11ShaderResourceView** srv, ID3D11DeviceContext** dc) {
    const uintptr_t image = reinterpret_cast<uintptr_t>(g_image);
    const uintptr_t c = reinterpret_cast<uintptr_t>(ctx);
    uint8_t flip = 0;
    if (!safe_get(image + kLumFlipRva, &flip)) return false;
    const uintptr_t globals = safe_value<uintptr_t>(image + kLumGlobalsRva);
    if (!globals) return false;
    int handle = 0;
    if (!safe_get(globals + (flip ? 0x130 : 0x134), &handle) || handle >= 0) return false;
    const uintptr_t mgr = safe_value<uintptr_t>(c + 0x80);
    const uintptr_t list = mgr ? safe_value<uintptr_t>(mgr + 0x30) : 0;
    const uintptr_t table = list ? safe_value<uintptr_t>(list + 8) : 0;
    const uintptr_t obj = table ? safe_value<uintptr_t>(table + 8 * static_cast<uintptr_t>(handle & 0xFFFFFF)) : 0;
    if (!obj) return false;
    const uintptr_t vtable = safe_value<uintptr_t>(obj);
    using GetFn = uint8_t* (*)(uint8_t*);
    const GetFn get = vtable ? reinterpret_cast<GetFn>(safe_value<uintptr_t>(vtable + 0x48)) : nullptr;
    if (!get) return false;
    uintptr_t tex = 0;
    __try {
        tex = reinterpret_cast<uintptr_t>(get(reinterpret_cast<uint8_t*>(obj)));  // the game's own method
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!tex) return false;
    const uintptr_t device = safe_value<uintptr_t>(c + 0x90);
    *srv = reinterpret_cast<ID3D11ShaderResourceView*>(safe_value<uintptr_t>(tex + 0x30));
    *dc = device ? reinterpret_cast<ID3D11DeviceContext*>(safe_value<uintptr_t>(device + 0x20)) : nullptr;
    return *srv != nullptr && *dc != nullptr;
}

float half_to_float(uint16_t h) {
    const uint32_t sign = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    float v;
    if (exp == 0) {
        v = std::ldexp(static_cast<float>(man), -24);
    } else if (exp == 31) {
        v = man ? NAN : INFINITY;
    } else {
        v = std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
    }
    return sign ? -v : v;
}

bool decode(const void* p, DXGI_FORMAT f, float* out) {
    switch (f) {
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
            std::memcpy(out, p, 4);
            return true;
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            uint16_t h = 0;
            std::memcpy(&h, p, 2);
            *out = half_to_float(h);
            return true;
        }
        default:
            return false;
    }
}

// Tone-map pass (its own thread): makes the staging textures the first time, then records this frame's copy.
void copy_lum(uint8_t* ctx) {
    ID3D11ShaderResourceView* srv = nullptr;
    ID3D11DeviceContext* dc = nullptr;
    if (!find_lum(ctx, &srv, &dc)) {
        g_misses.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ID3D11Resource* res = nullptr;
    srv->GetResource(&res);
    if (!res) return;
    ID3D11Texture2D* tex = nullptr;
    const bool is_2d = SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex)));
    res->Release();
    if (!is_2d || !tex) {
        g_readback_off = true;
        LOG_ERROR("SfxExposurePtde: the luminance target is not a 2D texture; effects keep Remastered's gain");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    tex->GetDesc(&desc);
    if (!g_staging_ready.load(std::memory_order_acquire)) {
        float probe = 0.0f;
        const uint8_t zero[16] = {};
        ID3D11Device* dev = nullptr;
        tex->GetDevice(&dev);
        D3D11_TEXTURE2D_DESC s = desc;
        s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        s.MiscFlags = 0;
        bool ok = dev != nullptr && decode(zero, desc.Format, &probe);
        for (int i = 0; ok && i < kRing; ++i) ok = SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &g_staging[i]));
        if (ok) dev->GetImmediateContext(&g_immediate);
        if (dev) dev->Release();
        if (!ok || !g_immediate) {
            tex->Release();
            g_readback_off = true;
            LOG_ERROR("SfxExposurePtde: could not read the luminance back (format %u); effects keep Remastered's gain",
                      static_cast<unsigned>(desc.Format));
            return;
        }
        g_staging_desc = desc;
        g_format.store(static_cast<unsigned>(desc.Format), std::memory_order_relaxed);
        LOG_INFO("SfxExposurePtde: reading the adapted luminance back (%ux%u, format %u, %s context)", desc.Width,
                 desc.Height, static_cast<unsigned>(desc.Format),
                 dc->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE ? "immediate" : "deferred");
        g_staging_ready.store(1, std::memory_order_release);
    } else if (desc.Width != g_staging_desc.Width || desc.Height != g_staging_desc.Height ||
               desc.Format != g_staging_desc.Format || desc.MipLevels != g_staging_desc.MipLevels ||
               desc.ArraySize != g_staging_desc.ArraySize) {
        tex->Release();
        return;  // another target than the first: not copied
    }
    const unsigned long long n = g_copies.load(std::memory_order_relaxed);
    dc->CopyResource(g_staging[n % kRing], tex);
    tex->Release();
    g_copies.store(n + 1, std::memory_order_release);
}

}  // namespace

void sfx_exposure_present() {
    if (!g_staging_ready.load(std::memory_order_acquire)) return;
    const unsigned long long n = g_copies.load(std::memory_order_acquire);
    if (n < kRing) return;
    // The copy recorded kRing - 1 frames before the latest (the latest's slot is n - 1; n % kRing is the next one).
    ID3D11Texture2D* old = g_staging[(n + 1) % kRing];
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(g_immediate->Map(old, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m)) || !m.pData) return;
    float v = 0.0f;
    const bool ok = decode(m.pData, g_staging_desc.Format, &v);
    g_immediate->Unmap(old, 0);
    if (!ok || !std::isfinite(v) || v < 0.0f) return;
    g_lum.store(v, std::memory_order_relaxed);
    g_reads.fetch_add(1, std::memory_order_relaxed);
    if (!g_logged_first) {
        g_logged_first = true;
        LOG_INFO("SfxExposurePtde: first adapted luminance read: %.5f", v);
    }
}

namespace {

void hook_tone_map(void* hdr, uint8_t* ctx, void* targets) {
    g_tone_map(hdr, ctx, targets);
    if (!g_readback_off && (FPSU_DIAGNOSTICS || g_mode.load(std::memory_order_relaxed) == 1)) copy_lum(ctx);
}

// ---------------------------------------------------------------- install

void* alloc_near(uint8_t* site) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const uintptr_t gran = info.dwAllocationGranularity;
    const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_image);
    const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS64*>(g_image + dos->e_lfanew);
    uintptr_t cursor = (reinterpret_cast<uintptr_t>(g_image) + nt->OptionalHeader.SizeOfImage + gran - 1) & ~(gran - 1);
    const uintptr_t limit = reinterpret_cast<uintptr_t>(site) + 0x70000000ull;
    for (; cursor < limit; cursor += gran) {
        void* page = VirtualAlloc(reinterpret_cast<void*>(cursor), 0x1000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (page) return page;
    }
    return nullptr;
}

// Entry hook: SITE's first N bytes (PROLOGUE) jump to HOOK; returns the trampoline that runs them and goes on.
void* hook_entry(uint32_t rva, const uint8_t* prologue, size_t n, void* hook, const char* what) {
    uint8_t* site = g_image + rva;
    if (std::memcmp(site, prologue, n) != 0) {
        LOG_ERROR("SfxExposurePtde: %s does not match this build", what);
        return nullptr;
    }
    auto* page = static_cast<uint8_t*>(alloc_near(site));
    if (!page) {
        LOG_ERROR("SfxExposurePtde: could not allocate the %s stub (Win32=%lu)", what, GetLastError());
        return nullptr;
    }
    // page+0: jmp [rip+0] ; hook      page+16: the stolen bytes, then jmp [rip+0] ; site+n
    const uint64_t to = reinterpret_cast<uint64_t>(hook);
    const uint64_t resume = reinterpret_cast<uint64_t>(site + n);
    page[0] = 0xFF;
    page[1] = 0x25;
    std::memset(page + 2, 0, 4);
    std::memcpy(page + 6, &to, 8);
    std::memcpy(page + 16, site, n);
    uint8_t* back = page + 16 + n;
    back[0] = 0xFF;
    back[1] = 0x25;
    std::memset(back + 2, 0, 4);
    std::memcpy(back + 6, &resume, 8);
    DWORD old = 0;
    if (!VirtualProtect(page, 0x1000, PAGE_EXECUTE_READ, &old)) {
        LOG_ERROR("SfxExposurePtde: could not make the %s stub executable (Win32=%lu)", what, GetLastError());
        return nullptr;
    }
    FlushInstructionCache(GetCurrentProcess(), page, 64);
    const intptr_t rel = reinterpret_cast<intptr_t>(page) - reinterpret_cast<intptr_t>(site + 5);
    if (rel < static_cast<intptr_t>(INT32_MIN) || rel > static_cast<intptr_t>(INT32_MAX)) {
        LOG_ERROR("SfxExposurePtde: the %s stub is out of range", what);
        return nullptr;
    }
    uint8_t jump[16];
    std::memset(jump, 0x90, sizeof(jump));
    jump[0] = 0xE9;
    const auto value = static_cast<int32_t>(rel);
    std::memcpy(jump + 1, &value, 4);
    if (!VirtualProtect(site, n, PAGE_EXECUTE_READWRITE, &old)) {
        LOG_ERROR("SfxExposurePtde: could not patch the %s", what);
        return nullptr;
    }
    std::memcpy(site, jump, n);
    FlushInstructionCache(GetCurrentProcess(), site, n);
    DWORD ignored = 0;
    VirtualProtect(site, n, old, &ignored);
    return page + 16;
}

}  // namespace

bool sfx_exposure_install(int mode) {
    if (g_installed.load()) {
        g_mode.store(mode);
        return true;
    }
    g_image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    if (!g_image) return false;
    g_mode.store(mode);
    void* tone = hook_entry(kToneMapRva, kToneMapPrologue, sizeof(kToneMapPrologue),
                            reinterpret_cast<void*>(&hook_tone_map), "tone-map setup");
    if (!tone) return false;
    g_tone_map = reinterpret_cast<ToneMapFn>(tone);
    void* send = hook_entry(kSendRva, kSendPrologue, sizeof(kSendPrologue), reinterpret_cast<void*>(&hook_send),
                            "effect tone-map sender");
    if (!send) return false;  // the readback alone changes nothing
    g_send = reinterpret_cast<SendFn>(send);
    void* update = hook_entry(kUpdateRva, kUpdatePrologue, sizeof(kUpdatePrologue),
                              reinterpret_cast<void*>(&hook_update), "tone-map update");
    if (update) g_update = reinterpret_cast<UpdateFn>(update);
    g_installed.store(1);
    LOG_INFO("SfxExposurePtde: %s", mode == 1 ? "effects follow the scene's exposure as in the original game"
                                              : "off (Remastered's fixed effect gain per area); readings only");
    return true;
}

bool sfx_exposure_state(SfxExposureState* out) {
    if (!out) return false;
    out->installed = g_installed.load();
    out->mode = g_mode.load();
    out->lum = g_lum.load();
    out->reads = g_reads.load();
    out->misses = g_misses.load();
    out->format = g_format.load();
    out->key = g_key.load();
    out->min_lum = g_min.load();
    out->max_lum = g_max.load();
    out->gain_in = g_gain_in.load();
    out->gain_out = g_gain_out.load();
    out->exposure = g_exposure.load();
    out->bank_a = g_bank_a.load();
    out->bank_b = g_bank_b.load();
    out->bank_t = g_bank_t.load();
    return out->installed != 0;
}

bool sfx_exposure_set(const char* name, float value) {
    if (!name) return false;
    if (std::strcmp(name, "mode") == 0) {
        g_mode.store(static_cast<int>(value));
    } else if (std::strcmp(name, "scale") == 0) {
        g_scale.store(value);
    } else if (std::strcmp(name, "power") == 0) {
        g_power.store(value);
    } else if (std::strcmp(name, "gain") == 0) {
        g_calib_gain.store(value);
    } else if (std::strcmp(name, "calib") == 0) {
        g_calib_exposure.store(value);
    } else if (std::strcmp(name, "fixed") == 0) {
        g_fixed.store(value);
    } else {
        return false;
    }
    return true;
}
