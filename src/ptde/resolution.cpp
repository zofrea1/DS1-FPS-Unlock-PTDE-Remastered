#include "resolution.h"

#include "log.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>

#include "aspect.h"
#include "layout.h"
#include "shaders/area_reduce_ps.h"
#include "shaders/area_reduce_side_ps.h"
#include "shaders/area_reduce2_h_ps.h"
#include "shaders/area_reduce2_v_ps.h"
#include "shaders/copy_rgb_ps.h"
#include "shaders/dof_near_rate2_h_ps.h"
#include "shaders/dof_near_rate2_v_ps.h"
#include "shaders/dof_composite_ps.h"
#include "shaders/dof_composite_side_ps.h"
#include "shaders/dof_near_rate_ps.h"
#include "shaders/dof_hr_blur_ps.h"
#include "shaders/dof_hr_composite_ps.h"
#include "shaders/dof_hr_composite_side_ps.h"
#include "shaders/dof_hr_composite_sharp_ps.h"
#include "shaders/dof_hr_down_ps.h"
#include "shaders/dof_hr_down_side_ps.h"
#include "shaders/dof_hr_vs.h"
#include "shaders/effects_composite_ps.h"
#include "shaders/hdr_coladj_ps.h"
#include "shaders/present_lut_ps.h"
#include "shaders/present_reduce_ps.h"
#include "shaders/present_reduce_vs.h"

#include <cstdint>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <intrin.h>
#include <emmintrin.h>
#pragma intrinsic(_ReturnAddress)

namespace {

// Where RenderTargetManImp's constructor (0x100A1E0..0x100BB81) writes its target sizes: the address of each 32-bit
// immediate (a push or a mov into a seed) and the value it holds in this build.
struct Imm {
    uint32_t at;
    uint32_t value;
};
constexpr Imm kSizes[] = {
    {0x0100A5AC, 720}, {0x0100A5B1, 1024}, {0x0100A69D, 1024}, {0x0100A6A4, 720},  {0x0100A745, 720},
    {0x0100A74A, 1024}, {0x0100A7D3, 720}, {0x0100A7D8, 1024}, {0x0100A8C7, 1024}, {0x0100A8CE, 720},
    {0x0100A999, 1024}, {0x0100A9A0, 720}, {0x0100AAF1, 1024}, {0x0100AAF8, 720},  {0x0100ABC3, 1024},
    {0x0100ABCA, 720},  {0x0100AC59, 1024}, {0x0100AC60, 720}, {0x0100AD38, 1024}, {0x0100AD3F, 720},
    {0x0100AE0A, 1024}, {0x0100AE11, 720}, {0x0100AF66, 1024}, {0x0100AF6D, 720},  {0x0100B010, 1024},
    {0x0100B017, 720},  {0x0100B0DD, 720}, {0x0100B0E2, 1024}, {0x0100B17B, 1024}, {0x0100B182, 720},
    {0x0100B1ED, 720},  {0x0100B1F2, 1024}, {0x0100B28B, 1024}, {0x0100B292, 720}, {0x0100B39E, 512},
    {0x0100B3A5, 360},  {0x0100B508, 512}, {0x0100B50F, 360},  {0x0100B5DA, 512},  {0x0100B5E1, 360},
    {0x0100B703, 256},  {0x0100B70A, 180}, {0x0100B83E, 256},  {0x0100B845, 180},  {0x0100B98E, 128},
    {0x0100B995, 90},
    // The frame buffer (CoreGraphics init, 0xF90C30): the composite and HUD target, 1280x720.
    {0x00F90D6C, 1280}, {0x00F90D77, 720},
};

bool g_scale_post = false;
int g_frame_w = 0, g_frame_h = 0;  // the frame buffer's size (its original 1280x720)

uint32_t scaled(uint32_t original, int width, int height) {
    switch (original) {
        case 1024: return static_cast<uint32_t>(width);
        case 720: return static_cast<uint32_t>(height);
        // The post-processing targets keep their original sizes (g_scale_post: the experiment with them scaled).
        case 512: return g_scale_post ? static_cast<uint32_t>(width / 2) : original;
        case 360: return g_scale_post ? static_cast<uint32_t>(height / 2) : original;
        case 256: return g_scale_post ? static_cast<uint32_t>(width / 4) : original;
        case 180: return g_scale_post ? static_cast<uint32_t>(height / 4) : original;
        case 128: return g_scale_post ? static_cast<uint32_t>(width / 8) : original;
        case 90: return g_scale_post ? static_cast<uint32_t>(height / 8) : original;
        case 1280: return static_cast<uint32_t>(width);
        default: return original;
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// The post-processing targets keep their original sizes, so the passes that copy the full scene into one of them
// (FRPG_Fil_Dof_DownSample: a single bilinear read, an exact 2x2 average from 1024x720 into 512x360) would read one
// 2x2 spot out of every 7.5x6 at 4K and let detail and highlights shimmer and flicker in the blur and the glare. Such
// a copy is drawn with our shader instead (shaders/area_reduce.hlsl): each target pixel the exact average of all the
// scene pixels it covers. (The driver's filtered StretchRect is no help here: it is bilinear too. Shrinking 3840 to
// 1024 lines one pixel wide every fourth column, a flat 25% grey, it gave 0-87% across a row; halved to 1920 first,
// 3-47%.)
namespace {

// The copy shader's instructions (comments left out): ps_3_0; dcl_texcoord1 v0.xy; dcl_2d s0;
// texld_pp oC0, v0, s0; end.
constexpr DWORD kCopyShader[] = {0xFFFF0300, 0x0200001F, 0x80010005, 0x90030000, 0x0200001F, 0x90000000,
                                 0xA00F0800, 0x03000042, 0x802F0800, 0x90E40000, 0xA0E40800, 0x0000FFFF};
constexpr UINT kOriginalWidth = 1024;

using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
CreateTextureFn o_create_texture = nullptr;
// DSfix in between (the game holds DSfix's device wrapper): its dofOverrideResolution enlarges every 512x360 and
// 256x180 texture, whatever its use, and those targets keep their original sizes here. They are made on the device
// under the wrapper instead, so DSfix never sees them (it only wraps the device; textures pass through it as they
// are). That takes the depth textures as well as the colour targets: the effects' 512x360 depth (T64) and the water
// reflection's 256x180 one. Enlarged beside a 512x360 colour target, the effects' depth no longer matched what
// EffectsResolution and WaterResolution look for, so the game's own 512x360 effects stayed, laid over the scene with a
// depth of another size: outlines in fog came out stair-stepped on the 512x360 grid (issue #12).
bool g_bypass_dsfix = false;
volatile LONG g_bypassed = 0;
volatile LONG g_bypassed_depth = 0;
using CreatePSFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
using SetPSFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DPixelShader9*);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using DrawUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
CreatePSFn o_create_ps = nullptr;
SetPSFn o_set_ps = nullptr;
SetTextureFn o_set_texture = nullptr;
DrawUPFn o_draw_up = nullptr;

std::mutex g_lock;
// hk_set_ps's answer per shader without the lock: a direct-mapped table (4096 slots) of the shader, the sets' generation and its
// classification (bit 0 copy, bits 1-2 camera blur pass, bit 3 bilateral, bits 4-6 the game's shader index + 1), one
// aligned 8-byte word each (read and written whole). Every insert into the sets below bumps the generation, so an entry
// made before it no longer matches. 2026-11-18, Demon Ruins: the lock and the eight set lookups per SetPixelShader were
// 0.9% of the render thread.
volatile LONG g_ps_gen = 1;
__declspec(align(64)) uint64_t g_ps_cache[4096];
inline uint32_t shader_slot(uint32_t key) { return (key * 2654435761u) >> 20; }  // 12 bits of a Fibonacci hash
inline void ps_sets_changed() { InterlockedIncrement(&g_ps_gen); }
std::unordered_set<void*> g_copy_shaders;
std::unordered_set<void*> g_cam_power_shaders, g_cam_blur_shaders;
volatile LONG g_cam_bound = 0;   // 1 the camera blur's depth pass bound, 2 the blur
bool g_cam_off = false;          // the blur's weights were all 0 when it was last drawn (render thread)
bool g_cam_skipped = false;      // this frame's depth pass was skipped (render thread)
IDirect3DPixelShader9* g_cam_copy_ps = nullptr;
IDirect3DDevice9* g_cam_copy_dev = nullptr;
bool g_cam_logged = false;
volatile bool g_copy_bound = false;
IDirect3DBaseTexture9* volatile g_tex0 = nullptr;
// Our averaging shader, once per device (a pixel shader outlives a reset).
IDirect3DPixelShader9* g_area_ps = nullptr;
IDirect3DPixelShader9* g_area_side_ps = nullptr;  // the same with the scene's alpha from ours (HighPrecisionColor 10bit)
IDirect3DDevice9* g_area_device = nullptr;
bool g_logged = false;

// The depth of field's composite (FRPG_Fil_Dof.fx, ps_7a60a0da): the sharp scene (s0) mixed with three 512x360 blur
// levels (s1-s3) by a weight from the scene's alpha and the 256x180 near blur mask (s4), c66/c67. Its instructions,
// comments left out.
constexpr DWORD kDofComposite[] = {
    0xFFFF0300, 0x0200001F, 0x80010005, 0x90030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000,
    0xA00F0801, 0x0200001F, 0x90000000, 0xA00F0802, 0x0200001F, 0x90000000, 0xA00F0803, 0x0200001F, 0x90000000,
    0xA00F0804, 0x03000042, 0x802F0000, 0x90E40000, 0xA0E40804, 0x03000042, 0x802F0001, 0x90E40000, 0xA0E40800,
    0x0300000B, 0x80210002, 0x80FF0001, 0x80FF0000, 0x02000001, 0x800F0000, 0xA0E40042, 0x04000004, 0x803F0000,
    0x80000002, 0x80E40000, 0xA0E40043, 0x03000042, 0x802F0002, 0x90E40000, 0xA0E40801, 0x03000002, 0x802E0000,
    0x81900000, 0x80E40000, 0x03000005, 0x802F0002, 0x80550000, 0x80E40002, 0x04000004, 0x802F0001, 0x80E40001,
    0x80000000, 0x80E40002, 0x03000042, 0x802F0002, 0x90E40000, 0xA0E40802, 0x04000004, 0x802F0001, 0x80E40002,
    0x80AA0000, 0x80E40001, 0x03000042, 0x802F0002, 0x90E40000, 0xA0E40803, 0x04000004, 0x802F0800, 0x80E40002,
    0x80FF0000, 0x80E40001, 0x0000FFFF};

// The depth of field's near blur mask (FRPG_Fil_Dof_NearRate.fx, ps_d7491115): one read of the packed depth (s1) at
// the centre of each 256x180 mask pixel, turned into a near blur rate by c8 and c10, with the colour of s0. Its
// instructions, comments left out.
constexpr DWORD kDofNearRate[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B7F0000, 0x377F0000, 0x00000000, 0x0200001F, 0x80000005,
    0x90030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000, 0xA00F0801, 0x03000042, 0x800F0000,
    0x90E40000, 0xA0E40801, 0x03000008, 0x80010000, 0x80E40000, 0xA0E40000, 0x04000012, 0x80010001, 0x80000000,
    0xA0000008, 0xA0550008, 0x02000006, 0x80010000, 0x80000001, 0x02000006, 0x80020000, 0xA0550008, 0x03000005,
    0x80040000, 0x80550000, 0xA000000A, 0x04000004, 0x80020000, 0xA055000A, 0x80550000, 0x81AA0000, 0x04000004,
    0x80010000, 0xA0000008, 0x80000000, 0x81AA0000, 0x02000006, 0x80020000, 0x80550000, 0x03000005, 0x80110000,
    0x80550000, 0x80000000, 0x03000005, 0x80280800, 0x80000000, 0xA0AA000A, 0x03000042, 0x802F0000, 0x90E40000,
    0xA0E40800, 0x02000001, 0x80270800, 0x80E40000, 0x0000FFFF};

// True when the shader's instructions (its comment blocks left out) are exactly `want`.
bool same_instructions(const DWORD* code, const DWORD* want, size_t n) {
    if (!code || code[0] != want[0]) return false;
    size_t k = 1;
    for (size_t i = 1; i < 4096; ++i) {
        const DWORD op = code[i];
        if ((op & 0xFFFF) == 0xFFFE) {  // comment block
            i += (op >> 16) & 0x7FFF;
            continue;
        }
        if (k >= n || op != want[k]) return false;
        if (op == 0x0000FFFF) return k == n - 1;
        ++k;
    }
    return false;
}

// The game's camera blur (FRPG_Fil_CameraBlur): FRPG_Fil_CameraBlurPower (ps_61939c9a) writes the view depth / 32
// into the depth of field's output's alpha alone (from the packed depth, s0), then FRPG_Fil_CameraBlur (ps_da76a458)
// draws that target (s0) into the scene with nine reads along the camera's motion, each weighted by c38.y..w and
// c39.x..w (where its depth is behind the centre's), the centre's colour taking the rest. While the camera blur is off
// (those weights 0: c38 = (1, 0, 0, 0), c39 = 0 at Firelink, 2026-11-17) the result is the centre texel as it is: the
// depth pass is not needed at all and the blur is a copy. Then the depth pass is skipped (when the blur was off in the
// frame before: its weights are set after the depth pass is drawn) and the blur drawn with one read (copy_rgb.hlsl),
// also in the frame the camera starts moving (its depth was not written: one frame without the blur).
// Firelink 4K (RemoteControl gputime): the depth pass 0.106 ms, the blur 0.103 ms a frame. RemoteControl
// `swapoff 0x200` draws them as the game does. Their instructions, comment blocks left out:
constexpr DWORD kCameraBlurPower[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B7F0000, 0x377F0000, 0x3D000000, 0x0200001F, 0x80010005,
    0x90030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x03000042, 0x800F0000, 0x90E40000, 0xA0E40800, 0x03000008,
    0x80010000, 0x80E40000, 0xA0E40000, 0x04000004, 0x80010000, 0x80000000, 0xA0AA0008, 0xA0550008, 0x02000006,
    0x80010000, 0x80000000, 0x03000005, 0x80010000, 0x80000000, 0xA0FF0008, 0x03000005, 0x802F0800, 0x80000000,
    0xA0FF0000, 0x0000FFFF,
};
constexpr DWORD kCameraBlur[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B7F0000, 0x377F0000, 0xBEFEFF19, 0x05000051, 0xA00F0001,
    0x3E000000, 0x3E800000, 0x3EC00000, 0x3F000000, 0x05000051, 0xA00F0002, 0x3F200000, 0x3F400000, 0x00000000,
    0x00000000, 0x05000051, 0xA00F0003, 0x3F800000, 0x00000000, 0x40000000, 0x3F600000, 0x0200001F, 0x80010005,
    0x90030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000, 0xA00F0801, 0x0200001F, 0x90000000,
    0xA00F0802, 0x03000042, 0x800F0000, 0x90E40000, 0xA0E40801, 0x03000008, 0x80040000, 0x80E40000, 0xA0E40000,
    0x04000004, 0x800B0000, 0x90240000, 0xA0600003, 0xA0250003, 0x03000009, 0x80010001, 0x80E40000, 0xA0E4003D,
    0x02000006, 0x80010001, 0x80000001, 0x03000009, 0x80010002, 0x80E40000, 0xA0E4003A, 0x03000009, 0x80020002,
    0x80E40000, 0xA0E4003B, 0x04000004, 0x80030000, 0x80E40002, 0x81000001, 0x90E40000, 0x03000042, 0x800F0001,
    0x90E40000, 0xA0E40802, 0x03000002, 0x800C0000, 0x80440001, 0xA0FF0000, 0x04000004, 0x80030000, 0x80EE0000,
    0xA0AA0003, 0x80E40000, 0x03000005, 0x80030000, 0x80E40000, 0xA0000039, 0x04000004, 0x800F0002, 0x80440000,
    0xA0500001, 0x90440000, 0x03000042, 0x802F0003, 0x80E40002, 0xA0E40800, 0x03000042, 0x802F0002, 0x80EE0002,
    0xA0E40800, 0x03000002, 0x80040000, 0x81AA0001, 0x80FF0003, 0x02000001, 0x80020001, 0xA0550003, 0x04000058,
    0x80280004, 0x80AA0000, 0xA0550026, 0x80550001, 0x03000005, 0x80270004, 0x80E40003, 0x80FF0004, 0x03000002,
    0x80040000, 0x81AA0001, 0x80FF0002, 0x04000058, 0x80280003, 0x80AA0000, 0xA0AA0026, 0x80550001, 0x03000005,
    0x80270003, 0x80E40002, 0x80FF0003, 0x03000002, 0x802F0002, 0x80E40003, 0x80E40004, 0x04000004, 0x800F0003,
    0x80440000, 0xA0FA0001, 0x90440000, 0x03000042, 0x802F0004, 0x80E40003, 0xA0E40800, 0x03000042, 0x802F0003,
    0x80EE0003, 0xA0E40800, 0x03000002, 0x80040000, 0x81AA0001, 0x80FF0004, 0x04000058, 0x80280005, 0x80AA0000,
    0xA0FF0026, 0x80550001, 0x03000005, 0x80270005, 0x80E40004, 0x80FF0005, 0x03000002, 0x802F0002, 0x80E40002,
    0x80E40005, 0x03000002, 0x80040000, 0x81AA0001, 0x80FF0003, 0x04000058, 0x80280004, 0x80AA0000, 0xA0000027,
    0x80550001, 0x03000005, 0x80270004, 0x80E40003, 0x80FF0004, 0x03000002, 0x802F0002, 0x80E40002, 0x80E40004,
    0x04000004, 0x800F0003, 0x80440000, 0xA0500002, 0x90440000, 0x04000004, 0x80030000, 0x80E40000, 0xA0FF0003,
    0x90E40000, 0x03000042, 0x802F0000, 0x80E40000, 0xA0E40800, 0x03000042, 0x802F0004, 0x80E40003, 0xA0E40800,
    0x03000042, 0x802F0003, 0x80EE0003, 0xA0E40800, 0x03000002, 0x80010001, 0x81AA0001, 0x80FF0004, 0x04000058,
    0x80280005, 0x80000001, 0xA0550027, 0x80550001, 0x03000005, 0x80270005, 0x80E40004, 0x80FF0005, 0x03000002,
    0x802F0002, 0x80E40002, 0x80E40005, 0x03000002, 0x80010001, 0x81AA0001, 0x80FF0003, 0x03000002, 0x80080000,
    0x81AA0001, 0x80FF0000, 0x04000058, 0x80280004, 0x80FF0000, 0xA0FF0027, 0x80550001, 0x04000058, 0x80280001,
    0x80000001, 0xA0AA0027, 0x80550001, 0x03000005, 0x80270001, 0x80FF0001, 0x80E40003, 0x03000002, 0x802F0001,
    0x80E40001, 0x80E40002, 0x03000005, 0x80270004, 0x80E40000, 0x80FF0004, 0x03000002, 0x802F0000, 0x80E40004,
    0x80E40001, 0x03000002, 0x80080000, 0x81FF0000, 0xA0000003, 0x03000042, 0x802F0001, 0x90E40000, 0xA0E40800,
    0x04000004, 0x80270800, 0x80E40001, 0x80FF0000, 0x80E40000, 0x02000001, 0x80280800, 0xA0000003, 0x0000FFFF,
};

bool is_copy_shader(const DWORD* code) {
    return same_instructions(code, kCopyShader, sizeof(kCopyShader) / sizeof(kCopyShader[0]));
}

// The final composite (FRPG_Fil_HDR_ColAdj.fx, ps_fe20dbc9): the scene (s0) with the 128x90 bloom (s1) and the
// 256x180 light shafts (s3) added, the colour matrix and the film grain (the 256x256 noise tile, s2). Its instructions,
// comments left out.
constexpr DWORD kHdrColAdj[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F800000, 0x3F000000, 0x00000000, 0x00000000, 0x0200001F, 0x80010005,
    0x900F0000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000, 0xA00F0801, 0x0200001F, 0x90000000,
    0xA00F0802, 0x0200001F, 0x90000000, 0xA00F0803, 0x03000042, 0x800F0000, 0x90EE0000, 0xA0E40802, 0x03000002,
    0x800F0001, 0x81E40000, 0xA0000000, 0x03000002, 0x800F0001, 0x80E40001, 0x80E40001, 0x03000042, 0x800F0002,
    0x90E40000, 0xA0E40800, 0x03000005, 0x80170002, 0x80E40002, 0xA0AA0038, 0x02000001, 0x80010003, 0xA0000038,
    0x03000002, 0x80080002, 0x81000003, 0xA0550047, 0x03000042, 0x800F0003, 0x90E40000, 0xA0E40801, 0x04000004,
    0x80080002, 0x80FF0003, 0x80FF0002, 0xA0000038, 0x04000004, 0x80070002, 0x80FF0002, 0x80E40003, 0x80E40002,
    0x03000042, 0x800F0003, 0x90E40000, 0xA0E40803, 0x04000004, 0x80070002, 0xA0550038, 0x80E40003, 0x80E40002,
    0x02000001, 0x80080002, 0xA0000000, 0x03000009, 0x80010003, 0x80E40002, 0xA0E4003E, 0x03000009, 0x80020003,
    0x80E40002, 0xA0E4003F, 0x03000009, 0x80040003, 0x80E40002, 0xA0E40040, 0x03000009, 0x80080003, 0x80E40002,
    0xA0E40041, 0x03000002, 0x800F0002, 0x81E40003, 0xA0000000, 0x04000004, 0x800F0001, 0x80E40001, 0x81E40002,
    0xA0000000, 0x03000002, 0x800F0002, 0x81E40000, 0xA0550000, 0x03000005, 0x800F0000, 0x80E40000, 0x80E40003,
    0x03000002, 0x800F0000, 0x80E40000, 0x80E40000, 0x04000058, 0x800F0000, 0x80E40002, 0xA0AA0000, 0x80E40000,
    0x04000058, 0x800F0001, 0x80E40002, 0x80E40001, 0xA0AA0000, 0x03000002, 0x800F0000, 0x80E40000, 0x80E40001,
    0x03000002, 0x800F0000, 0x81E40003, 0x80E40000, 0x04000004, 0x802F0800, 0xA0000044, 0x80E40000, 0x80E40003,
    0x0000FFFF};

// ---------------------------------------------------------------------------------------------------------------
// The low-resolution post-processing at the render resolution. The depth of field's blur levels (512x360, 256x180),
// the bloom (128x90) and the light shafts (256x180) keep their original sizes, so their amount is the game's at any
// resolution; two shaders stretch them over the scene: the depth of field's composite 2x at the original 1024x720 but
// 7.5x at 4K, and the final composite 10x and 5x at the original 1280x720 (then once more to the screen) but 30x and
// 15x at 4K. A single bilinear read that far shows the texture's grid: blocks and diamonds in the blurred distance,
// around the near blur and in every glow. Those two shaders are swapped for ours (shaders/*.hlsl, compiled by
// tools/build_shaders.bat): the same math, the low-resolution textures read with a cubic B-spline (four bilinear
// reads). Their sizes reach ours as c200/c201 (no game pixel shader uses a register above c183); those stages are set
// to bilinear and clamped for the draw. (Measured for the depth of field against the original at Firelink: detail and
// kinks of a half-blurred area 0.28/0.43 with ours, 0.29/0.42 in the original, 0.38/0.54 with one bilinear read.)
//
// The depth of field's near blur mask is swapped too (shaders/dof_near_rate.hlsl): the game's one depth read per
// 256x180 mask pixel became the average of the near rate over every depth pixel the mask pixel covers, so the near
// blur no longer flickers in blocks along near edges.
constexpr DWORD kTarget = 0xFF;  // size_stage: the render target's viewport instead of a stage
// The last copy of the frame buffer onto the back buffer in windowed and borderless mode (ps_067116db): one read of
// the frame buffer (s0), then the in-game Brightness through the 256x1 g_GammaTexture (s1). Its instructions.
constexpr DWORD kGammaCopy[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B000000, 0x3F800000, 0x00000000, 0x0200001F, 0x80000005,
    0x900F0000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000, 0xA00F0801, 0x0300005F, 0x800F0000,
    0x90E40000, 0xA0E40800, 0x04000004, 0x80070000, 0x80E40000, 0xA0000000, 0xA0550000, 0x0300005F, 0x800F0001,
    0x80000000, 0xA0E40801, 0x04000004, 0x80090800, 0x80000001, 0xA0E60000, 0xA0A70000, 0x0300005F, 0x800F0001,
    0x80550000, 0xA0E40801, 0x0300005F, 0x800F0000, 0x80AA0000, 0xA0E40801, 0x02000001, 0x80040800, 0x80AA0000,
    0x02000001, 0x80020800, 0x80550001, 0x0000FFFF};

struct SwapDef {
    const char* what;
    const DWORD* game;
    size_t tokens;
    const BYTE* ours;
    DWORD size_stage[2];  // their sizes go to c200 and c201
    float sizes[8];       // their original sizes, until the draw reads them from the textures
    DWORD smooth_mask;    // the stages read with the B-spline: bilinear, clamped for the draw
    DWORD point_mask;     // the stages read pixel by pixel: point sampled, clamped for the draw
};
constexpr SwapDef kSwaps[] = {
    {"the depth of field: its blur", kDofComposite, sizeof(kDofComposite) / sizeof(kDofComposite[0]), kDofCompositePs,
     {1, 4}, {512.0f, 360.0f, 1.0f / 512, 1.0f / 360, 256.0f, 180.0f, 1.0f / 256, 1.0f / 180}, 0x1E, 0},
    {"the final composite: the bloom and the light shafts", kHdrColAdj, sizeof(kHdrColAdj) / sizeof(kHdrColAdj[0]), kHdrColAdjPs, {1, 3},
     {128.0f, 90.0f, 1.0f / 128, 1.0f / 90, 256.0f, 180.0f, 1.0f / 256, 1.0f / 180}, 0x0A, 0},
    {"the depth of field: its near blur mask", kDofNearRate, sizeof(kDofNearRate) / sizeof(kDofNearRate[0]),
     kDofNearRatePs, {1, kTarget}, {1024.0f, 720.0f, 1.0f / 1024, 1.0f / 720, 256.0f, 180.0f, 1.0f / 256, 1.0f / 180},
     0, 0x02},
    {"the frame's scale-down to the window (windowed and borderless)", kGammaCopy,
     sizeof(kGammaCopy) / sizeof(kGammaCopy[0]), kPresentLutPs, {0, kTarget},
     {1280.0f, 720.0f, 1.0f / 1280, 1.0f / 720, 1280.0f, 720.0f, 1.0f / 1280, 1.0f / 720}, 0, 0x01},
};
constexpr int kSwapCount = sizeof(kSwaps) / sizeof(kSwaps[0]);
std::unordered_set<void*> g_swap_game[kSwapCount];       // the game's shaders, as it made them
IDirect3DPixelShader9* g_swap_ours[kSwapCount] = {};     // ours, once per device (a pixel shader outlives a reset)
IDirect3DPixelShader9* g_dof_side_ps = nullptr;          // the depth of field's, the scene's alpha from ours (10bit)
IDirect3DDevice9* g_swap_device[kSwapCount] = {};
volatile LONG g_swap_bound = -1;     // the swap whose shader (ours) is bound
volatile LONG g_game_bound = -1;     // the swap whose game shader the game bound (ours in its place or not)
volatile bool g_swap_enabled = true;  // RemoteControl `dof 0/1` (all our post-processing shaders)
volatile LONG g_dof_force = 0;        // diagnostics: 1-3 shows only that blur level
float g_dof_strength[4] = {1.0f, 0, 0, 0};  // DepthOfFieldStrength, to our composite's c202
constexpr int kDofSwap = 0;
constexpr int kNearSwap = 2;                  // the depth of field's near blur mask (kDofNearRate)
constexpr int kPresentSwap = 3;               // the windowed scale-down (kGammaCopy)
constexpr int kHdrSwap = 1;                   // the final composite (kHdrColAdj)
bool g_float_scene = false;                   // HighPrecisionColor: the scene's colour targets are above 8 bits
bool g_scene_10bit = false;                   // HighPrecisionColor = 10bit: they are 10-bit (their alpha 2 bits)
const float kDither[4] = {1.0f / 255.0f, 0, 0, 0};
const float kDither10[4] = {1.0f / 1023.0f, 0, 0, 0};  // HighPrecisionOutput: the screen's step is a 10-bit one
const float kNoDither[4] = {0, 0, 0, 0};
// HighPrecisionOutput (resolution_set_high_precision_output): the frame buffer is A2R10G10B10 and the device was asked
// for a 10-bit back buffer; g_out_back8: the back buffer stayed 8-bit after all.
bool g_out10 = false;
bool g_out_back8 = false;
const float* dither_step() { return g_out10 && !g_out_back8 ? kDither10 : kDither; }
// The composite's dither (hdr_coladj.hlsl): 2 a new noise pattern every frame, per channel (the default), 1 the same
// noise every frame, 0 the 2.9.0 ordered dither (RemoteControl `dither N`, for comparisons).
volatile LONG g_dither_mode = 2;
volatile bool g_present_swap_enabled = true;  // RemoteControl `reduce 0/1`
volatile LONG g_swap_off_mask = 0;            // RemoteControl `swapoff MASK` (diagnostics): bit i = swap i, bit 7 = copies,
                                              // bit 6 = the 10-bit scene's alpha kept in the scene (none of ours),
                                              // bit 4 = its draw not into ours, bit 5 = ours not read,
                                              // bit 8 = the averaging copies in one pass,
                                              // bit 9 = the camera blur drawn as the game does when it is off,
                                              // bit 10 = every resolve made (none left out as made already)
                                              // bit 17 = the effects' soft edges read with the game's offset
                                              // bit 18 = the half-size depth copy drawn with the game's quad
                                              // bit 19 = full-size effects against the scene's depth (T52)

int swap_of(const DWORD* code) {
    for (int i = 0; i < kSwapCount; ++i) {
        if (same_instructions(code, kSwaps[i].game, kSwaps[i].tokens)) return i;
    }
    return -1;
}

// ---------------------------------------------------------------------------------------------------------------
// The game's low-resolution effects at the render resolution (FullResolutionEffects; shaders/effects_composite.hlsl
// says why). The game's sequence each frame (Firelink at 4K, the targets as RemoteControl's frame log names them):
//  1. the scene's packed depth (T51, the render size) copied point by point into a 512x360 colour target (T63) and a
//     512x360 depth texture (T64) (FRPG_Fil_DepthCopy, a DrawUP);
//  2. the scene's colour target (T50) bound with the scene's depth (T52), for its occlusion queries;
//  3. the 512x360 effects target (T60) bound with T64 and cleared to black with alpha 1, then the effects drawn into
//     it (blended SRCALPHA / INVSRCALPHA; their soft edges read T63);
//  4. FRPG_Fil_Bilateral (a DrawUP) lays T60 over the scene: four reads weighted by T64 against T51, blend ONE +
//     SRCALPHA (the scene times what shows through, plus the effects).
// With this on, at 3 the effects go into our target of the scene's size over the scene's own depth (T52), with T51
// read in place of T63 and the viewport and clipping rectangle the whole target; at 4 our shader lays it over the
// scene pixel for pixel. The same in the game's multisampled mode (T50, T51 and T52 are then the resolved copies).
// RemoteControl `effects 0/1/2/3`: the game's, ours with an 8-bit target, ours with a float target and dither, ours
// at half the scene's size (EffectsResolution = half, the default: a quarter of the fill of 2 in heavy smoke and
// fog). Half: right after the game's depth copy (1) the same draw is made again into a half-size depth texture of
// ours; at 3 the effects go into our half-size float target over that depth; at 4 the game's own FRPG_Fil_Bilateral
// lays it over the scene, reading our target and our depth with its size (c12) set to theirs: its upsample at the 2x
// it was made for (the game's own ratio at 1024x720), not 7.5x6.

// FRPG_Fil_Bilateral (ps_5bedc424). Its instructions, comments left out.
constexpr DWORD kBilateral[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B7F0000, 0x377F0000, 0x3F000000, 0x05000051, 0xA00F0001,
    0x3F100000, 0x3E400000, 0x3D800000, 0x00000000, 0x05000051, 0xA00F0002, 0xBF800000, 0x3F800000, 0x00000000,
    0x38D1B717, 0x0200001F, 0x80010005, 0x90030000, 0x0200001F, 0x90000000, 0xA00F0800, 0x0200001F, 0x90000000,
    0xA00F0801, 0x0200001F, 0x90000000, 0xA00F0802, 0x03000005, 0x80030000, 0xA0E4000C, 0x90E40000, 0x02000013,
    0x80030000, 0x80E40000, 0x03000002, 0x80030000, 0x81E40000, 0xA0FF0000, 0x04000058, 0x80030000, 0x80E40000,
    0xA0000002, 0xA0550002, 0x04000004, 0x800C0000, 0x80440000, 0xA0E4000C, 0x90440000, 0x03000005, 0x80030001,
    0x80E40000, 0xA0EE000C, 0x03000042, 0x800F0002, 0x80EE0000, 0xA0E40801, 0x03000042, 0x800F0000, 0x80EE0000,
    0xA0E40800, 0x03000008, 0x80080001, 0x80E40002, 0xA0E40000, 0x03000042, 0x800F0002, 0x90E40000, 0xA0E40802,
    0x03000008, 0x80010002, 0x80E40002, 0xA0E40000, 0x03000002, 0x80080001, 0x81FF0001, 0x80000002, 0x03000002,
    0x80080001, 0x8BFF0001, 0xA0FF0002, 0x02000006, 0x80080001, 0x80FF0001, 0x03000005, 0x80080003, 0x80FF0001,
    0xA0AA0001, 0x03000042, 0x800F0004, 0x90E40000, 0xA0E40801, 0x03000008, 0x80080001, 0x80E40004, 0xA0E40000,
    0x03000002, 0x80080001, 0x81FF0001, 0x80000002, 0x03000002, 0x80080001, 0x8BFF0001, 0xA0FF0002, 0x02000006,
    0x80080001, 0x80FF0001, 0x03000005, 0x80010003, 0x80FF0001, 0xA0000001, 0x02000001, 0x80040001, 0xA0AA0002,
    0x03000002, 0x800F0001, 0x80680001, 0x90440000, 0x03000042, 0x800F0004, 0x80E40001, 0xA0E40801, 0x03000008,
    0x80020002, 0x80E40004, 0xA0E40000, 0x03000002, 0x80020002, 0x81550002, 0x80000002, 0x03000002, 0x80020002,
    0x8B550002, 0xA0FF0002, 0x02000006, 0x80020002, 0x80550002, 0x03000005, 0x80020003, 0x80550002, 0xA0550001,
    0x03000042, 0x800F0004, 0x80EE0001, 0xA0E40801, 0x03000008, 0x80020002, 0x80E40004, 0xA0E40000, 0x03000002,
    0x80010002, 0x81550002, 0x80000002, 0x03000002, 0x80010002, 0x8B000002, 0xA0FF0002, 0x02000006, 0x80010002,
    0x80000002, 0x03000005, 0x80040003, 0x80000002, 0xA0550001, 0x03000009, 0x80010002, 0x80E40003, 0xA0550002,
    0x02000006, 0x80010002, 0x80000002, 0x03000005, 0x800F0002, 0x80000002, 0x80E40003, 0x03000042, 0x800F0003,
    0x80E40001, 0xA0E40800, 0x03000042, 0x800F0001, 0x80EE0001, 0xA0E40800, 0x03000005, 0x800F0003, 0x80550002,
    0x80E40003, 0x03000042, 0x800F0004, 0x90E40000, 0xA0E40800, 0x04000004, 0x802F0003, 0x80E40004, 0x80000002,
    0x80E40003, 0x04000004, 0x802F0001, 0x80E40001, 0x80AA0002, 0x80E40003, 0x04000004, 0x802F0800, 0x80E40000,
    0x80FF0002, 0x80E40001, 0x0000FFFF};

constexpr UINT kSmallW = 512, kSmallH = 360;  // the game's effects target and depth copy (kept at their size)
volatile LONG g_fx_mode = 0;  // 0 the game's, 1 ours (8-bit), 2 ours (float, dither), 3 ours at half size (float)
std::unordered_set<void*> g_bilateral_shaders;
volatile bool g_bilateral_bound = false;

// FRPG_Fil_DepthCopy_MSAA (ps_89c708d8): the resolved depth (s0, two reads, the nearer kept) written back into the
// scene's depth texture (T52) through oDepth, and 1.0 into every pixel of its colour target. That colour target is a
// render-target surface of the scene's size the game makes for this one draw (a new one each frame: no texture, so
// nothing can sample it, and no StretchRect reads it): only there because a draw needs one. Its colour write is left
// out (COLORWRITEENABLE 0 for the draw; RemoteControl `swapoff 0x8000` writes it): 4 bytes a pixel at the render size
// (Firelink 4K, 2026-11-20: the pass 0.225 ms). Were such a surface ever read by a StretchRect, the log says so and
// the colour is written from then on.
constexpr DWORD kDepthCopyMsaa[] = {
    0xFFFF0300, 0x05000051, 0xA00F0000, 0x3F7F0000, 0x3B7F0000, 0x377F0000, 0x3F800000, 0x0200001F, 0x80000005,
    0x900F0000, 0x0200001F, 0x90000000, 0xA00F0800, 0x03000042, 0x800F0000, 0x90E40000, 0xA0E40800, 0x03000008,
    0x80010000, 0x80E40000, 0xA0E40000, 0x03000042, 0x800F0001, 0x90EE0000, 0xA0E40800, 0x03000008, 0x80020000,
    0x80E40001, 0xA0E40000, 0x0300000A, 0x900F0800, 0x80550000, 0x80000000, 0x02000001, 0x800F0800, 0xA0FF0000,
    0x0000FFFF};
std::unordered_set<void*> g_depth_copy_shaders;
volatile bool g_depth_copy_bound = false;
IDirect3DSurface9* g_dc_surf = nullptr;  // the last colour target its colour was left out of
bool g_dc_off = false;
bool g_dc_logged = false;
int g_render_w = 0, g_render_h = 0;  // the scene's size

// FRPG_Fil_Bilateral with an early exit where there are no effects (RemoteControl `swapoff 0x800` draws the game's).
// The effects target starts each frame cleared to (0, 0, 0, 1) and the shader's result is a weighted sum of four of
// its texels, blended ONE + SRCALPHA into the scene's colour (RGB only): where all four still hold (0, 0, 0, 1) that
// is the scene times the weights' sum (1 within a few float steps, which rounds back to the scene's own 10-bit, 8-bit
// or 16-bit float value). Those pixels are discarded before the five depth reads (one of them the scene's depth at
// full size) and the blend into the scene; at 4K that is most of the screen in most views. Every other pixel runs the
// game's own instructions, unchanged, in the else branch: the code is the game's with a test put in front of it.
// Firelink at 4K, 2026-11-20: 0.140 ms for the game's pass.
IDirect3DPixelShader9* g_bskip_ps = nullptr;
IDirect3DDevice9* g_bskip_dev = nullptr;
bool g_bskip_logged = false;

// kBilateral with the test in front of its seventh instruction (the first read). Instructions are a token with the
// count of their own tokens in bits 24-27, then those. The test (r5-r9 and c3 are free in the game's shader):
//   mov r1.z, c2.z; add r5, r1.xzzy, v0.xyxy          the two neighbours' coordinates, as the game makes them later
//   texld r6, r0.zwzw, s0; texld r7, r5, s0; texld r8, r5.zwzw, s0; texld r9, v0, s0   the four effects texels
//   add rN, rN, c3 (N = 6..9; c3 = 0, 0, 0, -1); add r6, r6_abs, r7_abs; add r6, r6, r8_abs; add r6, r6, r9_abs
//   dp4 r6.x, r6, c2.y                                 how far the four are from (0, 0, 0, 1) together
//   if_ge -r6.x, c2.z: mov oC0, c2.z; mov r6, c2.x; texkill r6   all four (0, 0, 0, 1): discarded
//   else: <the game's instructions> endif
// Microsoft's own Direct3D 9 (DXVK = false) refuses reads at computed coordinates inside a branch; without BRANCH the
// game's instructions stand behind the discard as they are:
//   cmp r6, -r6.x, c3.w, c3.x; texkill r6             all four (0, 0, 0, 1): discarded
bool bilateral_skip_code(std::vector<DWORD>& out, bool branch) {
    constexpr size_t n = sizeof(kBilateral) / sizeof(kBilateral[0]);
    static const DWORD kTest[] = {
        0x02000001, 0x80040001, 0xA0AA0002, 0x03000002, 0x800F0005, 0x80680001, 0x90440000, 0x03000042, 0x800F0006,
        0x80EE0000, 0xA0E40800, 0x03000042, 0x800F0007, 0x80E40005, 0xA0E40800, 0x03000042, 0x800F0008, 0x80EE0005,
        0xA0E40800, 0x03000042, 0x800F0009, 0x90E40000, 0xA0E40800, 0x03000002, 0x800F0006, 0x80E40006, 0xA0E40003,
        0x03000002, 0x800F0007, 0x80E40007, 0xA0E40003, 0x03000002, 0x800F0008, 0x80E40008, 0xA0E40003, 0x03000002,
        0x800F0009, 0x80E40009, 0xA0E40003, 0x03000002, 0x800F0006, 0x8BE40006, 0x8BE40007, 0x03000002, 0x800F0006,
        0x80E40006, 0x8BE40008, 0x03000002, 0x800F0006, 0x80E40006, 0x8BE40009, 0x03000009, 0x80010006, 0x80E40006,
        0xA0550002};
    static const DWORD kBranch[] = {0x02030029, 0x81000006, 0xA0AA0002, 0x02000001, 0x800F0800, 0xA0AA0002, 0x02000001,
                                    0x800F0006, 0xA0000002, 0x01000041, 0x800F0006, 0x0000002A};
    static const DWORD kDiscard[] = {0x04000058, 0x800F0006, 0x81000006, 0xA0FF0003, 0xA0000003, 0x01000041, 0x800F0006};
    static const DWORD kDefC3[] = {0x05000051, 0xA00F0003, 0x00000000, 0x00000000, 0x00000000, 0xBF800000};
    out.assign(kBilateral, kBilateral + 1);  // the version
    size_t i = 1;
    int arith = 0;  // instructions after the definitions and declarations
    bool defs_done = false;
    while (i < n && kBilateral[i] != 0x0000FFFF) {
        const DWORD op = kBilateral[i] & 0xFFFF;
        const size_t len = 1 + ((kBilateral[i] >> 24) & 0xF);
        if (i + len > n) return false;
        if (op != 0x51 && !defs_done) {
            out.insert(out.end(), kDefC3, kDefC3 + 6);  // after the game's definitions
            defs_done = true;
        }
        if (op != 0x51 && op != 0x1F && arith++ == 6) {
            // The seventh instruction must be the first read (texld r2, r0.zwzw, s1).
            if (kBilateral[i] != 0x03000042 || kBilateral[i + 2] != 0x80EE0000) return false;
            out.insert(out.end(), std::begin(kTest), std::end(kTest));
            if (branch) {
                out.insert(out.end(), std::begin(kBranch), std::end(kBranch));
            } else {
                out.insert(out.end(), std::begin(kDiscard), std::end(kDiscard));
            }
        }
        out.insert(out.end(), kBilateral + i, kBilateral + i + len);
        i += len;
    }
    if (i >= n || arith <= 6) return false;
    if (branch) out.push_back(0x0000002B);  // endif
    out.push_back(0x0000FFFF);
    return true;
}

// The bilateral upsample's draw with the early exit, when the draw is the one it was made for: blend ONE + SRCALPHA
// adding, no alpha written, no alpha test. Anything else draws the game's shader.
HRESULT bilateral_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    if (!g_bskip_ps || g_bskip_dev != dev || (g_swap_off_mask & 0x800)) return o_draw_up(dev, type, count, data, stride);
    DWORD blend = 0, src = 0, dst = 0, op = 0, mask = 0, test = 0;
    dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
    dev->GetRenderState(D3DRS_SRCBLEND, &src);
    dev->GetRenderState(D3DRS_DESTBLEND, &dst);
    dev->GetRenderState(D3DRS_BLENDOP, &op);
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
    dev->GetRenderState(D3DRS_ALPHATESTENABLE, &test);
    if (!blend || src != D3DBLEND_ONE || dst != D3DBLEND_SRCALPHA || op != D3DBLENDOP_ADD || (mask & 8) || test) {
        return o_draw_up(dev, type, count, data, stride);
    }
    IDirect3DPixelShader9* game = nullptr;
    dev->GetPixelShader(&game);
    o_set_ps(dev, g_bskip_ps);
    const HRESULT hr = o_draw_up(dev, type, count, data, stride);
    o_set_ps(dev, game);
    if (game) game->Release();
    if (!g_bskip_logged) {
        g_bskip_logged = true;
        LOG_INFO("Resolution: the effects' upsample skips the pixels without effects (first frame)");
    }
    return hr;
}

struct Fx {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DTexture9* tex = nullptr;  // ours, the scene's size (half of it in mode 3)
    IDirect3DSurface9* surf = nullptr;
    IDirect3DTexture9* hdepth = nullptr;  // mode 3: our half-size depth (D24S8 texture, as the game's 512x360 one)
    IDirect3DSurface9* hdepth_surf = nullptr;
    bool hdepth_filled = false;           // the depth copy was made into it (or into fdepth) this frame
    // Modes 1 and 2: our depth of the scene's size, the same copy (see fx_effects_depth).
    IDirect3DTexture9* fdepth = nullptr;
    IDirect3DSurface9* fdepth_surf = nullptr;
    bool fdepth_failed = false;
    bool hdepth_quad_logged = false;
    UINT w = 0, h = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
    int float_ok = -1;  // a 16-bit float target can be blended into (-1 not asked yet)
    IDirect3DPixelShader9* ps = nullptr;
    bool ps_failed = false;
    // The game's objects in this frame's sequence: compared, and bound only within the sequence that found them.
    IDirect3DSurface9* rt0 = nullptr;                // render target 0 as the game last set it
    IDirect3DSurface9* ds = nullptr;                 // the depth-stencil as the game last set it
    IDirect3DBaseTexture9* depth_full = nullptr;     // 1: the scene's packed depth (T51)
    IDirect3DBaseTexture9* depth_small = nullptr;    // 1: its 512x360 copy (T63)
    IDirect3DSurface9* depth_small_ds = nullptr;     // 1: the 512x360 depth (T64)
    IDirect3DSurface9* scene_ds = nullptr;           // 2: the scene's depth (T52)
    IDirect3DBaseTexture9* small_fx = nullptr;       // 3: the game's effects target (T60)
    bool phase = false;     // between 3 and the game's next render target
    bool pending = false;   // our target holds this frame's effects, for 4
    DWORD swapped = 0;      // stages where T51 stands in for T63
    bool logged = false;
    bool logged_missing = false;
};
Fx g_fx;

// The depth of field drawn straight into the scene while the camera blur is a copy (dof_direct says how): the scene's
// copy the game makes after its effects (T50 -> T53, for next frame's water), while it still equals the scene's colour,
// and what the camera blur read and drew into last.
struct SceneCopy {
    IDirect3DSurface9* scene = nullptr;  // the scene's surface (T50)
    IDirect3DBaseTexture9* scene_tex = nullptr;
    IDirect3DSurface9* copy = nullptr;  // its copy's surface (T53)
    IDirect3DBaseTexture9* copy_tex = nullptr;
    bool valid = false;  // nothing drawn into either's colour since the copy
};
SceneCopy g_scopy;
IDirect3DBaseTexture9* g_blur_src = nullptr;  // the texture the camera blur last read (the depth of field's output)
IDirect3DSurface9* g_blur_src_surf = nullptr;  // its surface
IDirect3DSurface9* g_blur_dst = nullptr;      // and the surface it drew into (the scene's)
bool g_dof_direct = false;                    // this frame's depth of field went into the scene: no camera blur draw
bool g_dof_copy_kept = false;                 // and the copy it read the scene from is unchanged since (dof_repair)
bool g_dof_direct_off = false;
bool g_dof_direct_logged = false;
LONG g_dof_repairs = 0;
volatile LONG g_dof_force_repair = 0;  // RemoteControl `dofrepair N`: the next N direct composites put right at once
IDirect3DBaseTexture9* g_alpha_alias = nullptr;  // read as the scene itself by alpha_of (the copy, while drawn from)
void dof_repair(IDirect3DDevice9* dev);

// A draw, clear or StretchRect into render target 0 (the game's): the copy no longer equals the scene when either is it.
// After a direct depth of field, a draw into the scene or the depth of field's output by anything but the camera blur
// first gets the targets as the game would have them (dof_repair).
inline void scopy_drawn(IDirect3DDevice9* dev) {
    if (g_scopy.valid && g_fx.rt0 && (g_fx.rt0 == g_scopy.scene || g_fx.rt0 == g_scopy.copy)) g_scopy.valid = false;
    if (g_dof_direct && g_cam_bound == 0 && g_fx.rt0 &&
        (g_fx.rt0 == g_scopy.scene || g_fx.rt0 == g_blur_src_surf || g_fx.rt0 == g_scopy.copy)) {
        dof_repair(dev);
    }
}

using SetRTFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDSFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using ClearFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using SetViewportFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
SetRTFn o_set_rt = nullptr;
SetDSFn o_set_ds = nullptr;
ClearFn o_clear = nullptr;
SetViewportFn o_set_viewport = nullptr;
using SetScissorFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*);
SetScissorFn o_set_scissor = nullptr;

bool surface_is(IDirect3DSurface9* s, UINT w, UINT h, D3DFORMAT f) {
    D3DSURFACE_DESC d{};
    return s && SUCCEEDED(s->GetDesc(&d)) && d.Width == w && d.Height == h && d.Format == f &&
           d.MultiSampleType == D3DMULTISAMPLE_NONE;
}

bool render_size(IDirect3DSurface9* s) {
    D3DSURFACE_DESC d{};
    return s && SUCCEEDED(s->GetDesc(&d)) && static_cast<int>(d.Width) == g_render_w &&
           static_cast<int>(d.Height) == g_render_h && d.MultiSampleType == D3DMULTISAMPLE_NONE;
}

bool texture_render_size(IDirect3DBaseTexture9* t) {
    D3DSURFACE_DESC d{};
    return t && t->GetType() == D3DRTYPE_TEXTURE &&
           SUCCEEDED(static_cast<IDirect3DTexture9*>(t)->GetLevelDesc(0, &d)) &&
           static_cast<int>(d.Width) == g_render_w && static_cast<int>(d.Height) == g_render_h;
}

IDirect3DBaseTexture9* container_of(IDirect3DSurface9* s) {
    IDirect3DTexture9* t = nullptr;
    if (!s || FAILED(s->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&t))) || !t) return nullptr;
    t->Release();  // identity only: the game holds it
    return t;
}

void fx_release_target() {
    if (g_fx.surf) g_fx.surf->Release();
    if (g_fx.tex) g_fx.tex->Release();
    if (g_fx.hdepth_surf) g_fx.hdepth_surf->Release();
    if (g_fx.hdepth) g_fx.hdepth->Release();
    g_fx.surf = nullptr;
    g_fx.tex = nullptr;
    g_fx.hdepth_surf = nullptr;
    g_fx.hdepth = nullptr;
    g_fx.hdepth_filled = false;
    if (g_fx.fdepth_surf) g_fx.fdepth_surf->Release();
    if (g_fx.fdepth) g_fx.fdepth->Release();
    g_fx.fdepth_surf = nullptr;
    g_fx.fdepth = nullptr;
    g_fx.fdepth_failed = false;
}

// The water's ripples at the render resolution (WaterResolution). The game draws the water's surface normals into a
// 512x360 colour target (T40 in RemoteControl's frame log, made the first time water is drawn) over the effects'
// 512x360 depth, cleared first to transparent black with its depth and stencil, then reads that target back in the
// water's own draws, stepping one texel at a time with c164 = (512, 360, 1/512, 1/360), which it sets once a frame
// with its other globals: at 4K each texel of the ripples covered 7.5x6 pixels, where the game drew them over 2x2 at
// its 1024x720. Here that pass goes into a target of ours (half the scene's size, the game's own ratio, or the
// scene's size) with a depth of ours and its viewport and clipping rectangle scaled; ours is read wherever the game
// reads its, and while it is bound c164 holds its size (the game's value is put back when it is unbound). The pass is
// recognized each frame by that clear, so a target the game makes again (after an area change) is followed.
struct Water {
    volatile LONG mode = 0;  // 0 the game's, 1 half the scene's size, 2 the scene's size
    IDirect3DTexture9* tex = nullptr;
    IDirect3DSurface9* surf = nullptr;
    IDirect3DSurface9* ds = nullptr;
    UINT w = 0, h = 0;
    IDirect3DBaseTexture9* game_tex = nullptr;  // the game's target as found at the last clear (identity only)
    IDirect3DSurface9* game_ds = nullptr;       // the depth the game had with it
    bool bound = false;        // our target is render target 0, from the clear to the game's next target
    DWORD stages = 0;          // texture stages where ours stands in for the game's
    bool c164_ours = false;    // c164 holds our size (while ours is bound to a stage)
    float game_c164[4] = {512.0f, 360.0f, 1.0f / 512, 1.0f / 360};
    bool failed = false;
    bool logged = false;
};
Water g_water;
using WaterPsConstFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
WaterPsConstFn o_set_ps_const_water = nullptr;
constexpr UINT kWaterReg = 164;

void water_release() {
    if (g_water.surf) g_water.surf->Release();
    if (g_water.tex) g_water.tex->Release();
    if (g_water.ds) g_water.ds->Release();
    g_water.surf = nullptr;
    g_water.tex = nullptr;
    g_water.ds = nullptr;
    g_water.w = g_water.h = 0;
}

bool water_ready(IDirect3DDevice9* dev) {
    const bool full = g_water.mode == 2;
    const UINT w = full ? g_render_w : (g_render_w + 1) / 2, h = full ? g_render_h : (g_render_h + 1) / 2;
    if (g_water.tex && g_water.w == w && g_water.h == h) return true;
    water_release();
    if (g_water.failed) return false;
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_water.tex,
                                  nullptr)) ||
        FAILED(g_water.tex->GetSurfaceLevel(0, &g_water.surf)) ||
        FAILED(dev->CreateDepthStencilSurface(w, h, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_water.ds,
                                              nullptr))) {
        LOG_ERROR("Resolution: could not make the water's %ux%u target; the game's 512x360 one is kept", w, h);
        water_release();
        g_water.failed = true;
        return false;
    }
    g_water.w = w;
    g_water.h = h;
    if (!g_water.logged) {
        g_water.logged = true;
        LOG_INFO("Resolution: the water's ripples are drawn at %ux%u (were 512x360; first water in view)", w, h);
    }
    return true;
}

// c164 to our target's size (ours = true) or back to the game's last value.
void water_c164(IDirect3DDevice9* dev, bool ours) {
    if (g_water.c164_ours == ours || !o_set_ps_const_water) return;
    g_water.c164_ours = ours;
    const float mine[4] = {static_cast<float>(g_water.w), static_cast<float>(g_water.h), 1.0f / g_water.w,
                           1.0f / g_water.h};
    o_set_ps_const_water(dev, kWaterReg, ours ? mine : g_water.game_c164, 1);
}

HRESULT WINAPI hk_set_ps_const_water(IDirect3DDevice9* dev, UINT start, const float* data, UINT count) {
    if (data && start <= kWaterReg && kWaterReg < start + count) {
        std::memcpy(g_water.game_c164, data + (kWaterReg - start) * 4, sizeof(g_water.game_c164));
        if (g_water.c164_ours && count <= 64) {
            float copy[64 * 4];
            std::memcpy(copy, data, count * 4 * sizeof(float));
            const float mine[4] = {static_cast<float>(g_water.w), static_cast<float>(g_water.h), 1.0f / g_water.w,
                                   1.0f / g_water.h};
            std::memcpy(copy + (kWaterReg - start) * 4, mine, sizeof(mine));
            return o_set_ps_const_water(dev, start, copy, count);
        }
    }
    return o_set_ps_const_water(dev, start, data, count);
}

// The water's pass: a clear of colour, depth and stencil to transparent black on a 512x360 colour target with a
// 512x360 depth (the effects' pass clears its target alone, to opaque black; the depth of field's, depth and stencil).
bool water_pass_clear(DWORD count, DWORD flags, D3DCOLOR color) {
    if (!g_water.mode || g_fx.phase || count != 0 || color != 0 ||
        flags != (D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
        return false;
    }
    return surface_is(g_fx.rt0, kSmallW, kSmallH, D3DFMT_A8R8G8B8) &&
           surface_is(g_fx.ds, kSmallW, kSmallH, D3DFMT_D24S8);
}

void water_forget() {
    g_water.game_tex = nullptr;
    g_water.game_ds = nullptr;
    g_water.bound = false;
    g_water.stages = 0;
    g_water.c164_ours = false;
}

// The water's reflection at the render resolution (with WaterResolution). The game draws the scene mirrored at the
// water's plane into a 256x180 colour target (T27 in the frame log, one of the two the post-processing later uses for
// its blurs) with a 256x180 depth, cleared to grey 0x404040 with depth and stencil, and the water reads it where its
// ripples bend the view. At 4K each of its pixels covered 15x12 of the screen (the game: 4x4 at 1024x720), so the
// mirrored scene crawled and danced as soon as the camera moved. Here that pass goes into a target of ours, a quarter of
// the scene's size per side (the game's ratio; half with full), with a depth of ours and its viewport and clipping
// rectangle scaled. Ours is read in the game's place from the end of the pass until the post-processing takes the
// game's target for its blurs (bindings put back then), and the game's copy of it (a StretchRect into another 256x180
// target) is made from ours. SkipUnusedReflection (passcull.cpp, in front of these hooks) still skips the pass where
// nothing reads it; its kept copy is made from ours (resolution_reflection_source).
struct Refl {
    IDirect3DTexture9* tex = nullptr;
    IDirect3DSurface9* surf = nullptr;
    IDirect3DSurface9* ds = nullptr;
    UINT w = 0, h = 0;
    IDirect3DBaseTexture9* game_tex = nullptr;  // the game's target (identity only)
    IDirect3DSurface9* game_surf = nullptr;
    IDirect3DSurface9* game_ds = nullptr;
    bool bound = false;   // ours is render target 0 (the pass)
    bool window = false;  // after the pass, until the game's target is drawn into again
    DWORD stages = 0;     // texture stages where ours stands in for the game's
    bool failed = false;
    bool logged = false;
};
Refl g_refl;
constexpr UINT kReflW = 256, kReflH = 180;
constexpr D3DCOLOR kReflClear = 0x00404040;

void refl_release() {
    if (g_refl.surf) g_refl.surf->Release();
    if (g_refl.tex) g_refl.tex->Release();
    if (g_refl.ds) g_refl.ds->Release();
    g_refl.surf = nullptr;
    g_refl.tex = nullptr;
    g_refl.ds = nullptr;
    g_refl.w = g_refl.h = 0;
}

bool refl_ready(IDirect3DDevice9* dev) {
    const bool full = g_water.mode == 2;
    const UINT w = full ? (g_render_w + 1) / 2 : (g_render_w + 3) / 4;
    const UINT h = full ? (g_render_h + 1) / 2 : (g_render_h + 3) / 4;
    if (g_refl.tex && g_refl.w == w && g_refl.h == h) return true;
    refl_release();
    if (g_refl.failed) return false;
    if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_refl.tex,
                                  nullptr)) ||
        FAILED(g_refl.tex->GetSurfaceLevel(0, &g_refl.surf)) ||
        FAILED(dev->CreateDepthStencilSurface(w, h, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &g_refl.ds,
                                              nullptr))) {
        LOG_ERROR("Resolution: could not make the water reflection's %ux%u target; the game's 256x180 one is kept", w,
                  h);
        refl_release();
        g_refl.failed = true;
        return false;
    }
    g_refl.w = w;
    g_refl.h = h;
    if (!g_refl.logged) {
        g_refl.logged = true;
        LOG_INFO("Resolution: the water's reflection is drawn at %ux%u (was 256x180; first reflection in view)", w, h);
    }
    return true;
}

bool refl_pass_clear(DWORD count, DWORD flags, D3DCOLOR color) {
    if (!g_water.mode || g_fx.phase || count != 0 || (color & 0x00FFFFFF) != kReflClear ||
        flags != (D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL)) {
        return false;
    }
    return surface_is(g_fx.rt0, kReflW, kReflH, D3DFMT_A8R8G8B8) && surface_is(g_fx.ds, kReflW, kReflH, D3DFMT_D24S8);
}

// The window ends: stages still holding ours get the game's target back (it is about to hold a blur).
void refl_close(IDirect3DDevice9* dev) {
    if (!g_refl.window) return;
    g_refl.window = false;
    for (DWORD s = 0; s < 16; ++s) {
        if (g_refl.stages & (1u << s)) o_set_texture(dev, s, g_refl.game_tex);
    }
    g_refl.stages = 0;
}

void refl_forget() {
    g_refl.game_tex = nullptr;
    g_refl.game_surf = nullptr;
    g_refl.game_ds = nullptr;
    g_refl.bound = g_refl.window = false;
    g_refl.stages = 0;
}

void fx_forget_sequence() {
    g_fx.rt0 = g_fx.ds = nullptr;
    g_fx.depth_full = g_fx.depth_small = nullptr;
    g_fx.depth_small_ds = g_fx.scene_ds = nullptr;
    g_fx.small_fx = nullptr;
    g_fx.phase = g_fx.pending = false;
    g_fx.swapped = 0;
    g_fx.hdepth_filled = false;
}

// Our shader and our target (the scene's size, half of it in mode 3; float in modes 2 and 3 when the card can blend
// into one), and in mode 3 our half-size depth.
bool fx_ready(IDirect3DDevice9* dev) {
    if (g_fx.dev != dev) {
        fx_release_target();
        if (g_fx.ps) g_fx.ps->Release();
        g_fx.ps = nullptr;
        g_fx.ps_failed = false;
        g_fx.float_ok = -1;
        g_fx.dev = dev;
    }
    if (!g_fx.ps && !g_fx.ps_failed &&
        FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kEffectsCompositePs), &g_fx.ps))) {
        g_fx.ps = nullptr;
        g_fx.ps_failed = true;
        LOG_ERROR("Resolution: the shader for the full-resolution effects could not be made; the game's are used");
    }
    if (!g_fx.ps) return false;
    if (g_fx.float_ok < 0) {
        IDirect3D9* d3d = nullptr;
        D3DDEVICE_CREATION_PARAMETERS cp{};
        D3DDISPLAYMODE mode{};
        g_fx.float_ok = 0;
        if (SUCCEEDED(dev->GetDirect3D(&d3d)) && d3d) {
            dev->GetCreationParameters(&cp);
            const D3DFORMAT adapter = SUCCEEDED(dev->GetDisplayMode(0, &mode)) && mode.Format != D3DFMT_UNKNOWN
                                          ? mode.Format
                                          : D3DFMT_X8R8G8B8;
            g_fx.float_ok = d3d->CheckDeviceFormat(cp.AdapterOrdinal, D3DDEVTYPE_HAL, adapter,
                                                   D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING,
                                                   D3DRTYPE_TEXTURE, D3DFMT_A16B16G16R16F) == D3D_OK;
            d3d->Release();
        }
    }
    const bool half = g_fx_mode == 3;
    const UINT w = half ? (g_render_w + 1) / 2 : g_render_w, h = half ? (g_render_h + 1) / 2 : g_render_h;
    const D3DFORMAT want = (g_fx_mode >= 2 && g_fx.float_ok == 1) ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
    if (g_fx.tex && (g_fx.w != w || g_fx.h != h || g_fx.format != want || half != (g_fx.hdepth != nullptr))) {
        fx_release_target();
    }
    if (!g_fx.tex) {
        if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, want, D3DPOOL_DEFAULT, &g_fx.tex, nullptr)) ||
            !g_fx.tex || FAILED(g_fx.tex->GetSurfaceLevel(0, &g_fx.surf)) || !g_fx.surf ||
            (half && (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8, D3DPOOL_DEFAULT,
                                                &g_fx.hdepth, nullptr)) ||
                      !g_fx.hdepth || FAILED(g_fx.hdepth->GetSurfaceLevel(0, &g_fx.hdepth_surf)) ||
                      !g_fx.hdepth_surf))) {
            fx_release_target();
            LOG_ERROR("Resolution: no %ux%u targets for the effects; the game's are used", w, h);
            g_fx_mode = 0;
            return false;
        }
        g_fx.w = w;
        g_fx.h = h;
        g_fx.format = want;
        LOG_INFO("Resolution: the game's low-resolution effects (glows, mist, fog, smoke; 512x360) are drawn at "
                 "%ux%u%s%s", w, h, half ? " over a half-size copy of the depth, laid over the scene by the game's "
                                           "own upsample at 2x" : " against the scene's own depth",
                 want == D3DFMT_A16B16G16R16F ? ", in 16-bit float" : " (8-bit)");
    }
    return true;
}

// Our target bound: the viewport (with the game's depth range) and the clipping rectangle the whole of it. Set
// explicitly rather than left to the render target change: with a device wrapper in between (DSfix's) a clipping
// rectangle that is not the last viewport set through it is dropped, so the viewport goes first.
void fx_whole_target(IDirect3DDevice9* dev, const D3DVIEWPORT9& game) {
    D3DVIEWPORT9 vp = game;
    vp.X = vp.Y = 0;
    vp.Width = g_fx.w;
    vp.Height = g_fx.h;
    o_set_viewport(dev, &vp);
    const RECT full{0, 0, static_cast<LONG>(g_fx.w), static_cast<LONG>(g_fx.h)};
    o_set_scissor(dev, &full);
}

// The effects' soft edges at the scene's depth. The effects that fade where they meet the scene (FRPG_Sfx_*'s
// VS_*_ZFeather: mist, fog, smoke) work out in their vertex shader where to read the depth, from the clip position
// with a half texel for a 1280x720 depth built in: def cN, 0.5, -0.5, 0.5 + 0.5/1280, 0.5 + 0.5/720, then
// mad oT.xy, r0, cN, cN.zwzw. On the game's 512x360 copy (T63) that lands inside the pixel's own texel (0.2 of one from
// its left edge). On the scene's depth read in its place (3 above) it is 1.5 texels: every effects pixel read the depth
// one pixel right of and one below its own, so beside anything nearer than the effect the edge fade took the effect out
// of the pixels just left of and above it (2026-11-29, grass in front of Firelink's mist: a dark line along the upper
// left side of each blade, about 4 pixels wide at 4K after the half-size effects' upsample). While the scene's depth
// stands in, those shaders draw with a copy whose offset is c244 (no shader of the game's uses c242-c245): at the
// scene's size each pixel reads its own; at half size, the right and lower pixel of its 2x2 block, the one the game's
// own copy reads at its 2x ratio (and our half-size depth copy too, see below), so the edge fade and the depth test
// agree. The game's 512x360 effects draw as before.
// RemoteControl `swapoff 0x20000` draws them with the game's offset (comparisons).
using CreateVSFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
using SetVSFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
CreateVSFn o_create_vs = nullptr;
SetVSFn o_set_vs = nullptr;
constexpr UINT kFeatherConst = 244;
constexpr DWORD kFeatherOff = 0x20000;  // g_swap_off_mask: the game's offset
// RemoteControl `fxalign QDX QDY FDX FDY` (diagnostics): extra shifts in the scene's pixels (+x right, +y down) of the
// half-size depth copy's quad (what lands in each of its pixels moves by that much) and of the soft-edge depth reads.
volatile float g_align[4] = {0.0f, 0.0f, 0.0f, 0.0f};
struct Feather {
    IDirect3DDevice9* dev = nullptr;
    std::unordered_map<IDirect3DVertexShader9*, IDirect3DVertexShader9*> copies;  // the game's -> ours (held)
    IDirect3DVertexShader9* game_vs = nullptr;  // the vertex shader the game bound last
    bool bound = false;                         // ours stands in for it
    bool logged = false;
};
Feather g_feather;

// The copy's code: the same with the mad's offset read from c244, or false when the shader is not one of these (or
// already reads c244).
bool feather_code(const DWORD* code, std::vector<DWORD>& out) {
    if (!code || (code[0] & 0xFFFF0000) != 0xFFFE0000) return false;  // a vertex shader
    constexpr DWORD kDef = 0x51, kMad = 0x04, kComment = 0xFFFE, kEnd = 0x0000FFFF;
    constexpr DWORD kHalf = 0x3F000000, kMinusHalf = 0xBF000000;
    constexpr DWORD kTexel1280 = 0x3F00199A, kTexel720 = 0x3F002D83;  // 0.5 + 0.5/1280, 0.5 + 0.5/720
    size_t n = 1;
    while (code[n] != kEnd && n < 65536) {
        const DWORD op = code[n] & 0xFFFF;
        n += op == kComment ? 1 + ((code[n] >> 16) & 0x7FFF) : 1 + ((code[n] >> 24) & 0xF);
    }
    if (code[n] != kEnd) return false;
    int reg = -1;
    size_t mad_src = 0;
    for (size_t i = 1; i < n;) {
        const DWORD op = code[i] & 0xFFFF;
        const size_t len = op == kComment ? 1 + ((code[i] >> 16) & 0x7FFF) : 1 + ((code[i] >> 24) & 0xF);
        if (op == kDef && len == 6 && (code[i + 1] & 0xFFFFF800) == 0xA00F0000 && code[i + 2] == kHalf &&
            code[i + 3] == kMinusHalf && code[i + 4] == kTexel1280 && code[i + 5] == kTexel720) {
            reg = static_cast<int>(code[i + 1] & 0x7FF);
        } else if (op != kComment) {
            for (size_t k = 1; k < len; ++k) {  // any register c244 (type 2: bits 28-30 = 2, bits 11-12 = 0)
                if ((code[i + k] & 0x70001800) == 0x20000000 && (code[i + k] & 0x7FF) == kFeatherConst) return false;
            }
            if (op == kMad && len == 5 && reg >= 0 && code[i + 4] == (0xA0EE0000u | static_cast<DWORD>(reg))) {
                if (mad_src) return false;  // more than one: not the shape these have
                mad_src = i + 4;
            }
        }
        i += len;
    }
    if (reg < 0 || !mad_src) return false;
    out.assign(code, code + n + 1);
    out[mad_src] = 0xA0EE0000u | kFeatherConst;
    return true;
}

void feather_clear() {
    for (auto& kv : g_feather.copies) kv.second->Release();
    g_feather.copies.clear();
}

HRESULT WINAPI hk_create_vs(IDirect3DDevice9* dev, const DWORD* code, IDirect3DVertexShader9** out) {
    const HRESULT hr = o_create_vs(dev, code, out);
    if (FAILED(hr) || !out || !*out) return hr;
    std::vector<DWORD> copy;
    IDirect3DVertexShader9* ours = nullptr;
    if (feather_code(code, copy) && FAILED(o_create_vs(dev, copy.data(), &ours))) ours = nullptr;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_feather.dev != dev) {
        feather_clear();
        g_feather.dev = dev;
    }
    auto it = g_feather.copies.find(*out);  // a released shader's address used again
    if (it != g_feather.copies.end()) {
        it->second->Release();
        g_feather.copies.erase(it);
    }
    if (ours) g_feather.copies[*out] = ours;
    return hr;
}

// Ours for the game's shader while the scene's depth stands in for the effects' copy, else nullptr.
IDirect3DVertexShader9* feather_of(IDirect3DVertexShader9* vs) {
    if (!vs || !g_fx.phase || (g_swap_off_mask & kFeatherOff)) return nullptr;
    std::lock_guard<std::mutex> lock(g_lock);
    const auto it = g_feather.copies.find(vs);
    return it == g_feather.copies.end() ? nullptr : it->second;
}

HRESULT WINAPI hk_set_vs(IDirect3DDevice9* dev, IDirect3DVertexShader9* vs) {
    g_feather.game_vs = vs;
    IDirect3DVertexShader9* ours = feather_of(vs);
    g_feather.bound = ours != nullptr;
    if (ours && !g_feather.logged) {
        g_feather.logged = true;
        LOG_INFO("Resolution: the effects' soft edges read the scene's %dx%d depth at their own pixel (%zu shaders so "
                 "far; the game's offset is for a 1280x720 depth)", g_render_w, g_render_h, g_feather.copies.size());
    }
    return o_set_vs(dev, ours ? ours : vs);
}

// 3 and the game's next target: the copies' offset set, and the bound shader swapped to match.
void feather_begin(IDirect3DDevice9* dev) {
    if (!o_set_vs || g_render_w <= 0 || g_render_h <= 0) return;
    // The last pixel of the block a pixel of ours covers: (scene / ours - 1) pixels on (0 at the scene's size).
    const float bx = g_fx.w ? static_cast<float>(g_render_w) / static_cast<float>(g_fx.w) - 1.0f : 0.0f;
    const float by = g_fx.h ? static_cast<float>(g_render_h) / static_cast<float>(g_fx.h) - 1.0f : 0.0f;
    const float c[4] = {0.0f, 0.0f, 0.5f + (0.5f + bx + g_align[2]) / static_cast<float>(g_render_w),
                        0.5f + (0.5f + by + g_align[3]) / static_cast<float>(g_render_h)};
    dev->SetVertexShaderConstantF(kFeatherConst, c, 1);
    IDirect3DVertexShader9* ours = feather_of(g_feather.game_vs);
    if (ours) {
        o_set_vs(dev, ours);
        g_feather.bound = true;
    }
}

void feather_end(IDirect3DDevice9* dev) {
    if (g_feather.bound && o_set_vs) o_set_vs(dev, g_feather.game_vs);
    g_feather.bound = false;
}

// The depth the effects are drawn against. The game draws them against its copy of the scene's depth (T64, made from
// T51 by FRPG_Fil_DepthCopy), and so do ours: half size, our half-size copy; full size, our copy of the scene's size
// (fx_full_depth). The scene's own depth-stencil (T52) is not that depth with the game's anti-aliasing on: its
// multisampled depth is resolved into T52 by FRPG_Fil_DepthCopy_MSAA, which keeps the nearer of each pixel and the one
// to its left, so everything in T52 is a pixel wider on its right. Against it the effects stopped a pixel short of
// the right side of anything in front of them (2026-11-29, a thin dark line on the right of the grass in front of
// Firelink's mist with EffectsResolution = full; none with the anti-aliasing off). T52 is used only when our copy
// could not be made this frame, or with RemoteControl `swapoff 0x80000` (comparisons).
constexpr DWORD kFullDepthOff = 0x80000;

IDirect3DSurface9* fx_effects_depth() {
    if (g_fx.hdepth) return g_fx.hdepth_surf;
    if (g_fx.fdepth_surf && g_fx.hdepth_filled && !(g_swap_off_mask & kFullDepthOff)) return g_fx.fdepth_surf;
    return g_fx.scene_ds;
}

// Modes 1 and 2: our depth of the scene's size (made on first use), or nullptr.
IDirect3DSurface9* fx_full_depth(IDirect3DDevice9* dev) {
    if ((g_swap_off_mask & kFullDepthOff) || g_fx.fdepth_failed) return nullptr;
    if (!g_fx.fdepth) {
        if (FAILED(dev->CreateTexture(g_fx.w, g_fx.h, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8, D3DPOOL_DEFAULT,
                                      &g_fx.fdepth, nullptr)) ||
            !g_fx.fdepth || FAILED(g_fx.fdepth->GetSurfaceLevel(0, &g_fx.fdepth_surf)) || !g_fx.fdepth_surf) {
            if (g_fx.fdepth_surf) g_fx.fdepth_surf->Release();
            if (g_fx.fdepth) g_fx.fdepth->Release();
            g_fx.fdepth_surf = nullptr;
            g_fx.fdepth = nullptr;
            g_fx.fdepth_failed = true;
            LOG_ERROR("Resolution: no %ux%u depth for the full-resolution effects; they are drawn against the scene's",
                      g_fx.w, g_fx.h);
            return nullptr;
        }
    }
    return g_fx.fdepth_surf;
}

// 3: the game cleared its 512x360 effects target; its effects go into ours from here.
void fx_begin(IDirect3DDevice9* dev) {
    IDirect3DBaseTexture9* low = container_of(g_fx.rt0);
    if (!low || !fx_ready(dev)) return;
    const bool half = g_fx_mode == 3;
    if (half && !g_fx.hdepth_filled) return;  // no half-size depth this frame: the game's effects
    g_fx.small_fx = low;
    D3DVIEWPORT9 vp{};
    dev->GetViewport(&vp);
    o_set_rt(dev, 0, g_fx.surf);
    o_set_ds(dev, fx_effects_depth());
    fx_whole_target(dev, vp);
    o_clear(dev, 0, nullptr, D3DCLEAR_TARGET, 0xFF000000, 1.0f, 0);
    g_fx.phase = true;
    g_fx.swapped = 0;
    for (DWORD s = 0; s < 16; ++s) {
        IDirect3DBaseTexture9* t = nullptr;
        if (SUCCEEDED(dev->GetTexture(s, &t)) && t) {
            if (t == g_fx.depth_small && o_set_texture && SUCCEEDED(o_set_texture(dev, s, g_fx.depth_full))) {
                g_fx.swapped |= 1u << s;
            }
            t->Release();
        }
    }
    feather_begin(dev);
}

// The pass ends with our target, a depth of its size and the whole-target viewport in place, unless some of the
// game's calls reached the device past these hooks (with a device wrapper such as DSfix's in between, a call made on
// the device under it): its own 512x360 depth or viewport used with our target draws the effects into a corner of it
// with their depth out of place (the mist cut off at the side, figures' outlines in it). Then the game's
// low-resolution effects from here on, and what was found in the log.
HRESULT WINAPI hk_set_rt(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* rt);
HRESULT WINAPI hk_set_ds(IDirect3DDevice9* dev, IDirect3DSurface9* ds);
HRESULT WINAPI hk_set_viewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp);

bool fx_pass_held(IDirect3DDevice9* dev) {
    IDirect3DSurface9* rt = nullptr;
    IDirect3DSurface9* ds = nullptr;
    D3DVIEWPORT9 vp{};
    D3DSURFACE_DESC rd{}, dd{};
    if (FAILED(dev->GetRenderTarget(0, &rt))) rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&ds))) ds = nullptr;
    dev->GetViewport(&vp);
    if (rt) rt->GetDesc(&rd);
    if (ds) ds->GetDesc(&dd);
    const bool depth_ok = !ds || (ds != g_fx.depth_small_ds && dd.Width >= g_fx.w && dd.Height >= g_fx.h);
    const bool ok = rt == g_fx.surf && depth_ok && vp.X == 0 && vp.Y == 0 && vp.Width == g_fx.w && vp.Height == g_fx.h;
    if (!ok) {
        LOG_ERROR("Resolution: the effects pass (%ux%u) ended with the device holding a %ux%u target%s, a %ux%u "
                  "depth%s and the viewport %lu,%lu %lux%lu: some of the game's calls reach the device past this mod's "
                  "hooks (the device's SetRenderTarget %p, SetDepthStencilSurface %p, SetViewport %p; ours %p, %p, %p). "
                  "EffectsResolution is off from here on (the game's low-resolution effects)",
                  g_fx.w, g_fx.h, rd.Width, rd.Height, rt == g_fx.surf ? " (ours)" : "", dd.Width, dd.Height,
                  !ds ? " (none)" : (ds == g_fx.depth_small_ds ? " (the game's own)" : ""), vp.X, vp.Y, vp.Width,
                  vp.Height, (*reinterpret_cast<void***>(dev))[37], (*reinterpret_cast<void***>(dev))[39],
                  (*reinterpret_cast<void***>(dev))[47], reinterpret_cast<void*>(&hk_set_rt),
                  reinterpret_cast<void*>(&hk_set_ds), reinterpret_cast<void*>(&hk_set_viewport));
    }
    if (rt) rt->Release();
    if (ds) ds->Release();
    return ok;
}

// The game moves on to another target: what it bound stays as it believes.
void fx_end(IDirect3DDevice9* dev) {
    const bool held = fx_pass_held(dev);
    for (DWORD s = 0; s < 16; ++s) {
        if (g_fx.swapped & (1u << s)) o_set_texture(dev, s, g_fx.depth_small);
    }
    g_fx.swapped = 0;
    g_fx.phase = false;
    feather_end(dev);
    g_fx.pending = held;
    if (!held) {
        g_fx.hdepth_filled = false;
        g_fx_mode = 0;
    }
}

// 4, half size: the game's own bilateral upsample with our target (s0), our depth (s1) and their size (c12).
HRESULT fx_composite_half(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    g_fx.pending = false;
    g_fx.hdepth_filled = false;
    IDirect3DBaseTexture9* game_depth = container_of(g_fx.depth_small_ds);
    float saved_c12[4] = {};
    dev->GetPixelShaderConstantF(12, saved_c12, 1);
    const float c12[4] = {static_cast<float>(g_fx.w), static_cast<float>(g_fx.h), 1.0f / g_fx.w, 1.0f / g_fx.h};
    dev->SetPixelShaderConstantF(12, c12, 1);
    o_set_texture(dev, 0, g_fx.tex);
    o_set_texture(dev, 1, g_fx.hdepth);
    const HRESULT hr = bilateral_draw(dev, type, count, data, stride);
    o_set_texture(dev, 0, g_fx.small_fx);
    o_set_texture(dev, 1, game_depth);
    dev->SetPixelShaderConstantF(12, saved_c12, 1);
    if (!g_fx.logged) {
        g_fx.logged = true;
        LOG_INFO("Resolution: the half-size effects are laid over the scene (first frame)");
    }
    return hr;
}

// 4: our target over the scene with the game's blend (ONE, SRCALPHA), pixel for pixel.
HRESULT fx_composite(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    if (g_fx.hdepth) return fx_composite_half(dev, type, count, data, stride);
    g_fx.pending = false;
    g_fx.hdepth_filled = false;
    IDirect3DPixelShader9* game = nullptr;
    dev->GetPixelShader(&game);
    o_set_ps(dev, g_fx.ps);
    o_set_texture(dev, 0, g_fx.tex);
    const float dither[4] = {g_fx.format == D3DFMT_A16B16G16R16F && !g_float_scene ? 1.0f / 255.0f : 0.0f, 0, 0, 0};
    dev->SetPixelShaderConstantF(200, dither, 1);
    static const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                  D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    static const DWORD kValues[] = {D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP,
                                    FALSE};
    DWORD saved[6] = {};
    for (int i = 0; i < 6; ++i) {
        dev->GetSamplerState(0, kStates[i], &saved[i]);
        if (saved[i] != kValues[i]) dev->SetSamplerState(0, kStates[i], kValues[i]);
    }
    const HRESULT hr = o_draw_up(dev, type, count, data, stride);
    for (int i = 0; i < 6; ++i) {
        if (saved[i] != kValues[i]) dev->SetSamplerState(0, kStates[i], saved[i]);
    }
    o_set_texture(dev, 0, g_fx.small_fx);
    o_set_ps(dev, game);
    if (game) game->Release();
    if (!g_fx.logged) {
        g_fx.logged = true;
        LOG_INFO("Resolution: the full-resolution effects are laid over the scene (first frame)");
    }
    return hr;
}

// ---------------------------------------------------------------------------------------------------------------
// HighPrecisionColor = 10bit. The scene's colour targets are A2R10G10B10 (index 8 of the game's own format table):
// the same 32 bits a pixel as the game's A8R8G8B8, so no more memory or bandwidth, with four times the steps per
// colour (the scene is kept in the screen's gamma, where 10 bits fade smoothly once dithered into the final 8). Their
// alpha has 2 bits, though, and the game keeps one value there: after the scene its depth of field's rate pass
// (FRPG_Fil_Dof_DofRate, from the depth) draws the far blur rate into the scene's alpha alone (colour writes = alpha),
// and the depth of field reads it back (its 512x360 copy of the scene, its composite). Nothing else reads the scene's
// alpha (Firelink's frame log, 2026-11-16): the scene's own draws write colour only (colour writes = RGB), the
// glare's bright pass makes its own alpha, the final composite reads colour. So that draw goes into an 8-bit texture
// of ours of the scene's size (the game's own precision for it), and our shaders that read the rate (the averaging
// copy into 512x360, the depth of field's levels and composite) take it from there. The depth of field's output stays
// 16-bit float: the camera blur keeps the view depth in its alpha (FRPG_Fil_CameraBlurPower) and reads it back in the
// game's own shader.
struct SceneAlpha {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DTexture9* tex = nullptr;
    IDirect3DSurface9* surf = nullptr;
    UINT w = 0, h = 0;
    IDirect3DBaseTexture9* owner = nullptr;  // the game's texture whose alpha ours holds (the scene)
    bool written = false;
    bool failed = false;
    bool logged = false;
};
SceneAlpha g_alpha;
volatile bool g_rt0_10bit = false;  // render target 0 is a 10-bit texture of the game's (a scene target)

void alpha_release() {
    if (g_alpha.surf) g_alpha.surf->Release();
    if (g_alpha.tex) g_alpha.tex->Release();
    g_alpha.surf = nullptr;
    g_alpha.tex = nullptr;
    g_alpha.owner = nullptr;
    g_alpha.written = false;
}

bool alpha_ready(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_alpha.dev != dev) {
        alpha_release();
        g_alpha.dev = dev;
        g_alpha.failed = false;
    }
    if (g_alpha.failed) return false;
    if (g_alpha.tex && (g_alpha.w != w || g_alpha.h != h)) alpha_release();
    if (!g_alpha.tex) {
        if (FAILED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_alpha.tex,
                                      nullptr)) ||
            !g_alpha.tex || FAILED(g_alpha.tex->GetSurfaceLevel(0, &g_alpha.surf))) {
            alpha_release();
            g_alpha.failed = true;
            LOG_ERROR("HighPrecisionColor: no %ux%u texture for the scene's depth of field rate; it stays in the 10-bit "
                      "scene's 2-bit alpha (the depth of field's distance blur in steps)", w, h);
            return false;
        }
        g_alpha.w = w;
        g_alpha.h = h;
    }
    return true;
}

// Ours, holding this texture's alpha; nullptr when it holds none.
IDirect3DBaseTexture9* alpha_of(IDirect3DBaseTexture9* t) {
    if (t && t == g_alpha_alias) t = g_scopy.scene_tex;
    return t && g_alpha.written && g_alpha.tex && t == g_alpha.owner && !(g_swap_off_mask & 0x60) ? g_alpha.tex : nullptr;
}

// A draw into the alpha alone of a 10-bit target of the game's goes into ours, with the game's viewport and clipping
// rectangle. False: not such a draw (or no target of ours), the caller draws as it is.
bool alpha_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride,
                HRESULT* result) {
    DWORD mask = 0;
    if (FAILED(dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask)) || mask != D3DCOLORWRITEENABLE_ALPHA) return false;
    IDirect3DSurface9* rt = g_fx.rt0;
    IDirect3DBaseTexture9* owner = container_of(rt);
    D3DSURFACE_DESC d{};
    if (!owner || FAILED(rt->GetDesc(&d)) || !alpha_ready(dev, d.Width, d.Height)) return false;
    D3DVIEWPORT9 vp{};
    RECT scissor{};
    dev->GetViewport(&vp);
    dev->GetScissorRect(&scissor);
    o_set_rt(dev, 0, g_alpha.surf);
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    *result = o_draw_up(dev, type, count, data, stride);
    o_set_rt(dev, 0, rt);
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    g_alpha.owner = owner;
    g_alpha.written = SUCCEEDED(*result);
    if (!g_alpha.logged && g_alpha.written) {
        g_alpha.logged = true;
        LOG_INFO("HighPrecisionColor: the depth of field's rate (the 10-bit scene's alpha) is kept in an 8-bit "
                 "%ux%u texture of its own, as precise as the game's", d.Width, d.Height);
    }
    return true;
}

// Stage `stage` set up to read ours (bilinear, clamped, no mips, no sRGB) for one draw: what it held is saved in
// `saved_tex` and `saved` for alpha_stage_restore.
constexpr D3DSAMPLERSTATETYPE kAlphaStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                D3DSAMP_ADDRESSU,  D3DSAMP_ADDRESSV,  D3DSAMP_SRGBTEXTURE};
constexpr DWORD kAlphaValues[] = {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP,
                                  FALSE};
void alpha_stage_set(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* side, IDirect3DBaseTexture9** saved_tex,
                     DWORD* saved) {
    dev->GetTexture(stage, saved_tex);
    o_set_texture(dev, stage, side);
    for (int i = 0; i < 6; ++i) {
        dev->GetSamplerState(stage, kAlphaStates[i], &saved[i]);
        if (saved[i] != kAlphaValues[i]) dev->SetSamplerState(stage, kAlphaStates[i], kAlphaValues[i]);
    }
}
void alpha_stage_restore(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* saved_tex, const DWORD* saved) {
    for (int i = 0; i < 6; ++i) {
        if (saved[i] != kAlphaValues[i]) dev->SetSamplerState(stage, kAlphaStates[i], saved[i]);
    }
    o_set_texture(dev, stage, saved_tex);
    if (saved_tex) saved_tex->Release();
}

void resolve_forget(IDirect3DSurface9* s);

// A resolve held back until it is used (lazy_copy, after hk_stretch's Resolve, says how).
struct Held {
    IDirect3DSurface9* src = nullptr;
    IDirect3DSurface9* dst = nullptr;
    IDirect3DBaseTexture9* tex = nullptr;  // dst's texture
    RECT s{}, d{};
    bool has_s = false, has_d = false;
    D3DTEXTUREFILTERTYPE filter = D3DTEXF_NONE;
    UINT w = 0, h = 0;
    D3DFORMAT format = D3DFMT_UNKNOWN;
};
Held g_held;                               // the resolve held back (src null: none)
Held g_owed;                               // the resolve made into a copy's target instead (src null: none)
IDirect3DBaseTexture9* g_stale = nullptr;  // a texture whose resolve was left out, not written since
IDirect3DSurface9* g_stale_surf = nullptr;  // its surface
bool g_lazy_off = false;
bool g_lazy_logged = false;
bool g_lazy_why_logged = false;
// Per texture surface resolved into: how often its held-back resolve went into the copy's target (hits) and how often
// something else needed it first (misses). A resolve whose texture is read elsewhere is made as asked once it has
// missed three times more than it hit: held back, it would be made in the middle of the reading pass instead, which
// splits the pass under DXVK (Demon Ruins, 2026-11-20: +0.013 ms on the render thread for the depth's resolve).
struct HoldScore {
    IDirect3DSurface9* dst = nullptr;
    unsigned hits = 0, misses = 0;
};
HoldScore g_hold_scores[8];
HoldScore& hold_score(IDirect3DSurface9* dst) {
    for (HoldScore& h : g_hold_scores) {
        if (h.dst == dst) return h;
    }
    HoldScore* best = &g_hold_scores[0];  // a free slot, else the one with the least use
    for (HoldScore& h : g_hold_scores) {
        if (!h.dst) {
            best = &h;
            break;
        }
        if (h.hits + h.misses < best->hits + best->misses) best = &h;
    }
    *best = HoldScore{};
    best->dst = dst;
    return *best;
}
void lazy_make(IDirect3DDevice9* dev);
void lazy_before_write(IDirect3DDevice9* dev, IDirect3DSurface9* s);
void lazy_before_read(IDirect3DDevice9* dev, int stage, IDirect3DBaseTexture9* tex);
bool lazy_copy(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride, HRESULT* hr);
inline bool lazy_watching() { return g_held.src || g_owed.src || g_stale; }

HRESULT WINAPI hk_set_rt(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* rt) {
    if (lazy_watching()) lazy_before_write(dev, rt);
    resolve_forget(rt);  // drawn into from here
    if (index != 0 && rt && g_scopy.valid && (rt == g_scopy.scene || rt == g_scopy.copy)) g_scopy.valid = false;
    if (g_dof_direct && rt && rt == g_scopy.copy) dof_repair(dev);  // drawn into: as the game has it first
    if (index == 0 && g_scene_10bit) {
        D3DSURFACE_DESC d{};
        g_rt0_10bit = rt && SUCCEEDED(rt->GetDesc(&d)) && d.Format == D3DFMT_A2R10G10B10 &&
                      d.MultiSampleType == D3DMULTISAMPLE_NONE;
    }
    if (index == 0) {
        g_water.bound = false;
        if (g_refl.bound) {
            g_refl.bound = false;  // the pass is over: ours is read from here
            g_refl.window = true;
        } else if (g_refl.window && rt && rt == g_refl.game_surf) {
            refl_close(dev);  // the post-processing takes the game's target
        }
        if (g_fx.phase) fx_end(dev);
        g_fx.rt0 = rt;
    }
    return o_set_rt(dev, index, rt);
}

HRESULT WINAPI hk_set_ds(IDirect3DDevice9* dev, IDirect3DSurface9* ds) {
    if (lazy_watching()) lazy_before_write(dev, ds);
    resolve_forget(ds);
    g_fx.ds = ds;
    if (g_water.bound && ds && ds == g_water.game_ds) return o_set_ds(dev, g_water.ds);
    if (g_refl.bound && ds && ds == g_refl.game_ds) return o_set_ds(dev, g_refl.ds);
    if (g_fx.phase && ds && ds == g_fx.depth_small_ds) return o_set_ds(dev, fx_effects_depth());
    // 2: the scene's colour and depth bound together, both the scene's size and not multisampled.
    if (!g_fx.phase && g_fx_mode && ds && render_size(ds) && render_size(g_fx.rt0)) g_fx.scene_ds = ds;
    return o_set_ds(dev, ds);
}

HRESULT WINAPI hk_clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z,
                        DWORD stencil) {
    if (flags & D3DCLEAR_TARGET) scopy_drawn(dev);
    if (refl_pass_clear(count, flags, color)) {
        refl_close(dev);  // a frame without the blurs
        IDirect3DBaseTexture9* t = container_of(g_fx.rt0);
        if (t && refl_ready(dev)) {
            g_refl.game_tex = t;
            g_refl.game_surf = g_fx.rt0;
            g_refl.game_ds = g_fx.ds;
            o_set_rt(dev, 0, g_refl.surf);
            o_set_ds(dev, g_refl.ds);
            g_refl.bound = true;
            return o_clear(dev, count, rects, flags, color, z, stencil);
        }
    }
    if (water_pass_clear(count, flags, color)) {
        IDirect3DBaseTexture9* t = container_of(g_fx.rt0);
        if (t && water_ready(dev)) {
            g_water.game_tex = t;
            g_water.game_ds = g_fx.ds;
            o_set_rt(dev, 0, g_water.surf);
            o_set_ds(dev, g_water.ds);
            g_water.bound = true;
            return o_clear(dev, count, rects, flags, color, z, stencil);
        }
    }
    const HRESULT hr = o_clear(dev, count, rects, flags, color, z, stencil);
    // 3: the effects target cleared to black with alpha 1, over the 512x360 depth from 1.
    if (g_fx_mode && !g_fx.phase && count == 0 && flags == D3DCLEAR_TARGET && color == 0xFF000000 && g_fx.ds &&
        g_fx.ds == g_fx.depth_small_ds && surface_is(g_fx.rt0, kSmallW, kSmallH, D3DFMT_A8R8G8B8)) {
        if (g_fx.scene_ds && g_fx.depth_full && g_fx.depth_small) {
            if (g_fx.pending && !g_fx.logged_missing) {
                g_fx.logged_missing = true;
                LOG_ERROR("Resolution: the full-resolution effects of the last frame were never laid over the scene");
            }
            fx_begin(dev);
        } else if (!g_fx.logged_missing) {
            g_fx.logged_missing = true;
            LOG_ERROR("Resolution: the game's effects pass came without the depth it is drawn against (scene depth %s, "
                      "depth copy %s); the game's low-resolution effects are kept", g_fx.scene_ds ? "found" : "missing",
                      g_fx.depth_full ? "found" : "missing");
        }
    }
    return hr;
}

HRESULT WINAPI hk_set_viewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp) {
    if ((g_water.bound || g_refl.bound) && vp) {
        const UINT w = g_water.bound ? g_water.w : g_refl.w, h = g_water.bound ? g_water.h : g_refl.h;
        const UINT gw = g_water.bound ? kSmallW : kReflW, gh = g_water.bound ? kSmallH : kReflH;
        D3DVIEWPORT9 v = *vp;
        v.X = vp->X * w / gw;
        v.Y = vp->Y * h / gh;
        v.Width = vp->Width * w / gw;
        v.Height = vp->Height * h / gh;
        return o_set_viewport(dev, &v);
    }
    if (g_fx.phase && vp) {
        D3DVIEWPORT9 full = *vp;
        full.X = full.Y = 0;
        full.Width = g_fx.w;
        full.Height = g_fx.h;
        return o_set_viewport(dev, &full);
    }
    return o_set_viewport(dev, vp);
}

HRESULT WINAPI hk_create_texture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f,
                                 D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared) {
    const bool post = (w == 512 && h == 360) || (w == 256 && h == 180);
    if (g_bypass_dsfix && post && (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && out && !shared) {
        // The device under the wrapper: any texture the wrapper hands out knows it.
        IDirect3DTexture9* probe = nullptr;
        if (SUCCEEDED(o_create_texture(dev, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &probe, nullptr)) && probe) {
            IDirect3DDevice9* real = nullptr;
            probe->GetDevice(&real);
            probe->Release();
            if (real && real != dev) {
                const HRESULT hr = real->CreateTexture(w, h, levels, usage, f, pool, out, nullptr);
                real->Release();
                if (SUCCEEDED(hr)) {
                    if (usage & D3DUSAGE_DEPTHSTENCIL) {
                        if (InterlockedIncrement(&g_bypassed_depth) == 1) {
                            LOG_INFO("Resolution: the %ux%u depth textures (effects, water reflection) are made beside "
                                     "DSfix, so its dofOverrideResolution leaves them at their original sizes", w, h);
                        }
                    } else if (InterlockedIncrement(&g_bypassed) == 1) {
                        LOG_INFO("Resolution: the %ux%u depth of field and glare targets are made beside DSfix, so its "
                                 "dofOverrideResolution leaves them at their original sizes", w, h);
                    }
                    return hr;
                }
            } else if (real) {
                real->Release();
            }
        }
    }
    return o_create_texture(dev, w, h, levels, usage, f, pool, out, shared);
}

HRESULT WINAPI hk_create_ps(IDirect3DDevice9* dev, const DWORD* code, IDirect3DPixelShader9** out) {
    const HRESULT hr = o_create_ps(dev, code, out);
    if (SUCCEEDED(hr) && out && *out && same_instructions(code, kBilateral, sizeof(kBilateral) / sizeof(kBilateral[0]))) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_bilateral_shaders.insert(*out);
        ps_sets_changed();
        if (g_bskip_dev != dev) {
            if (g_bskip_ps) g_bskip_ps->Release();
            g_bskip_ps = nullptr;
            g_bskip_dev = dev;
            for (const bool branch : {true, false}) {
                std::vector<DWORD> skip;
                if (bilateral_skip_code(skip, branch) && SUCCEEDED(o_create_ps(dev, skip.data(), &g_bskip_ps))) break;
                g_bskip_ps = nullptr;
            }
            if (!g_bskip_ps) {
                LOG_ERROR("Resolution: the effects' upsample with its early exit could not be made; the game's is used");
            }
        }
    }
    if (SUCCEEDED(hr) && out && *out &&
        same_instructions(code, kDepthCopyMsaa, sizeof(kDepthCopyMsaa) / sizeof(kDepthCopyMsaa[0]))) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_depth_copy_shaders.insert(*out);
        ps_sets_changed();
    }
    if (SUCCEEDED(hr) && out && *out &&
        same_instructions(code, kCameraBlurPower, sizeof(kCameraBlurPower) / sizeof(kCameraBlurPower[0]))) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_cam_power_shaders.insert(*out);
        ps_sets_changed();
    }
    if (SUCCEEDED(hr) && out && *out && same_instructions(code, kCameraBlur, sizeof(kCameraBlur) / sizeof(kCameraBlur[0]))) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_cam_blur_shaders.insert(*out);
        ps_sets_changed();
        if (g_cam_copy_dev != dev) {
            if (g_cam_copy_ps) g_cam_copy_ps->Release();
            g_cam_copy_ps = nullptr;
            g_cam_copy_dev = dev;
            if (FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kCopyRgbPs), &g_cam_copy_ps))) g_cam_copy_ps = nullptr;
        }
    }
    if (SUCCEEDED(hr) && out && *out && is_copy_shader(code)) {
        std::lock_guard<std::mutex> lock(g_lock);
        g_copy_shaders.insert(*out);
        ps_sets_changed();
        if (g_area_device != dev) {
            if (g_area_ps) g_area_ps->Release();
            if (g_area_side_ps) g_area_side_ps->Release();
            g_area_ps = nullptr;
            g_area_side_ps = nullptr;
            g_area_device = dev;
            if (FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kAreaReducePs), &g_area_ps))) {
                g_area_ps = nullptr;
                LOG_ERROR("Resolution: the averaging shader for the blur and glare copies could not be made; the "
                          "game's copy is used");
            }
            if (g_scene_10bit &&
                FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kAreaReduceSidePs), &g_area_side_ps))) {
                g_area_side_ps = nullptr;
            }
        }
    } else if (SUCCEEDED(hr) && out && *out && !g_scale_post) {
        const int i = swap_of(code);
        if (i >= 0) {
            std::lock_guard<std::mutex> lock(g_lock);
            g_swap_game[i].insert(*out);
            ps_sets_changed();
            if (g_swap_device[i] != dev) {
                if (g_swap_ours[i]) g_swap_ours[i]->Release();
                g_swap_ours[i] = nullptr;
                g_swap_device[i] = dev;
                if (i == kDofSwap) {
                    if (g_dof_side_ps) g_dof_side_ps->Release();
                    g_dof_side_ps = nullptr;
                    if (g_scene_10bit &&
                        FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofCompositeSidePs), &g_dof_side_ps))) {
                        g_dof_side_ps = nullptr;
                    }
                }
                if (FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kSwaps[i].ours), &g_swap_ours[i]))) {
                    g_swap_ours[i] = nullptr;
                    LOG_ERROR("Resolution: the smooth shader for %s could not be made; the game's is used",
                              kSwaps[i].what);
                } else {
                    if (kSwaps[i].point_mask) {
                        LOG_INFO("Resolution: %s averaged over every pixel it covers (steady at %dx%d)",
                                 kSwaps[i].what, g_frame_w, g_frame_h);
                    } else {
                        LOG_INFO("Resolution: %s read with a cubic filter (the game's own, smooth at %dx%d)",
                                 kSwaps[i].what, g_frame_w, g_frame_h);
                    }
                }
            }
        }
    }
    return hr;
}

HRESULT WINAPI hk_set_ps(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps) {
    bool copy = false;
    bool bilateral = false;
    uint32_t flags_seen = 0;
    int game = -1;
    int swap = -1;
    LONG cam = 0;
    if (ps) {
        const uint32_t key = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ps));
        uint64_t* slot = &g_ps_cache[shader_slot(key)];
        const uint16_t gen = static_cast<uint16_t>(g_ps_gen);
        uint64_t e;  // one 8-byte read of the slot (movq), whole even while another thread writes it
        _mm_storel_epi64(reinterpret_cast<__m128i*>(&e), _mm_loadl_epi64(reinterpret_cast<const __m128i*>(slot)));
        uint32_t flags;
        if (static_cast<uint32_t>(e) == key && static_cast<uint16_t>(e >> 32) == gen) {
            flags = static_cast<uint32_t>(e >> 48);
        } else {
            std::lock_guard<std::mutex> lock(g_lock);
            flags = g_copy_shaders.count(ps) ? 1u : 0u;
            flags |= (g_cam_power_shaders.count(ps) ? 1u : g_cam_blur_shaders.count(ps) ? 2u : 0u) << 1;
            flags |= g_bilateral_shaders.count(ps) ? 8u : 0u;
            flags |= g_depth_copy_shaders.count(ps) ? 0x80u : 0u;
            for (int i = 0; i < kSwapCount; ++i) {
                if (g_swap_game[i].count(ps)) {
                    flags |= static_cast<uint32_t>(i + 1) << 4;
                    break;
                }
            }
            const uint64_t n = key | (static_cast<uint64_t>(gen) << 32) | (static_cast<uint64_t>(flags) << 48);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(slot), _mm_loadl_epi64(reinterpret_cast<const __m128i*>(&n)));
        }
        flags_seen = flags;
        copy = (flags & 1u) != 0;
        cam = static_cast<LONG>((flags >> 1) & 3u);
        bilateral = (flags & 8u) != 0;
        game = static_cast<int>((flags >> 4) & 7u) - 1;
        if (game >= 0 && g_swap_enabled && g_swap_ours[game] && g_swap_device[game] == dev &&
            (game != kPresentSwap || g_present_swap_enabled) && !(g_swap_off_mask & (1 << game))) {
            swap = game;
        }
    }
    // The held-back resolve's texture on stage 0 and another shader than the copy: it is read.
    if (!copy && g_held.src && g_tex0 && g_tex0 == g_held.tex) lazy_make(dev);
    g_copy_bound = copy;
    g_cam_bound = cam;
    g_bilateral_bound = bilateral;
    g_depth_copy_bound = ps && (flags_seen & 0x80u) != 0;
    g_game_bound = game;
    g_swap_bound = swap;
    if (swap >= 0) {
        // The original sizes; the draw sets them again from the textures it binds.
        dev->SetPixelShaderConstantF(200, kSwaps[swap].sizes, 2);
        if (swap == kDofSwap) dev->SetPixelShaderConstantF(202, g_dof_strength, 1);
        if (swap == kHdrSwap) {
            float d[4] = {0, 0, 0, 0};
            if (g_float_scene) {
                static uint32_t frame = 0;  // the composite runs once a frame
                d[0] = dither_step()[0];
                d[1] = static_cast<float>(frame++ & 63);
                d[2] = g_dither_mode == 2 ? 1.0f : 0.0f;
                d[3] = g_dither_mode == 0 ? 1.0f : 0.0f;
            }
            dev->SetPixelShaderConstantF(203, d, 1);
        }
        return o_set_ps(dev, g_swap_ours[swap]);
    }
    return o_set_ps(dev, ps);
}

// The texture bound to a stage: its width and height into out[0..3] (w, h, 1/w, 1/h). False for none.
bool stage_size(IDirect3DDevice9* dev, DWORD stage, float* out) {
    IDirect3DBaseTexture9* t = nullptr;
    if (FAILED(dev->GetTexture(stage, &t)) || !t) return false;
    D3DSURFACE_DESC d{};
    const bool ok = t->GetType() == D3DRTYPE_TEXTURE && SUCCEEDED(static_cast<IDirect3DTexture9*>(t)->GetLevelDesc(0, &d)) &&
                    d.Width && d.Height;
    t->Release();
    if (!ok) return false;
    out[0] = static_cast<float>(d.Width);
    out[1] = static_cast<float>(d.Height);
    out[2] = 1.0f / d.Width;
    out[3] = 1.0f / d.Height;
    return true;
}

// The viewport's width and height into out[0..3] (w, h, 1/w, 1/h). False for none.
bool viewport_size(IDirect3DDevice9* dev, float* out) {
    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp)) || !vp.Width || !vp.Height) return false;
    out[0] = static_cast<float>(vp.Width);
    out[1] = static_cast<float>(vp.Height);
    out[2] = 1.0f / vp.Width;
    out[3] = 1.0f / vp.Height;
    return true;
}

bool near2_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride, HRESULT* hr);

// RemoteControl `neardump`: the near blur mask's alpha, right after it is drawn, into fpsu-near-N-{one,two}.raw next to
// the game (8-bit, width x height; for comparing the one- and two-pass masks).
volatile LONG g_near_dump = 0;
volatile LONG g_near_force = 0;  // RemoteControl `nearforce 1`: the mask drawn with near blur from 0 to 50 m (tests)
LONG g_near_dump_n = 0;
void near_dump(IDirect3DDevice9* dev, bool two) {
    IDirect3DSurface9* rt = nullptr;
    D3DSURFACE_DESC d{};
    if (FAILED(dev->GetRenderTarget(0, &rt)) || !rt) return;
    IDirect3DSurface9* sys = nullptr;
    if (SUCCEEDED(rt->GetDesc(&d)) && d.Format == D3DFMT_A8R8G8B8 &&
        SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) &&
        SUCCEEDED(dev->GetRenderTargetData(rt, sys))) {
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
            char name[64];
            std::snprintf(name, sizeof(name), "fpsu-near-%ld-%s.raw", ++g_near_dump_n, two ? "two" : "one");
            FILE* f = std::fopen(name, "wb");
            if (f) {
                for (UINT y = 0; y < d.Height; ++y) {
                    const auto* row = static_cast<const uint8_t*>(lr.pBits) + y * lr.Pitch;
                    for (UINT x = 0; x < d.Width; ++x) std::fputc(row[x * 4 + 3], f);
                }
                std::fclose(f);
            }
            sys->UnlockRect();
            LOG_INFO("neardump: %s (%ux%u)", name, d.Width, d.Height);
        }
    }
    if (sys) sys->Release();
    rt->Release();
}

// Our shader's draw: the sizes, bilinear (or point) and clamped reads on its stages, then the game's states back.
HRESULT swap_draw(IDirect3DDevice9* dev, int swap, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    const SwapDef& d = kSwaps[swap];
    float sizes[8];
    std::memcpy(sizes, d.sizes, sizeof(sizes));
    for (int k = 0; k < 2; ++k) {
        if (d.size_stage[k] == kTarget) {
            viewport_size(dev, sizes + 4 * k);
        } else {
            stage_size(dev, d.size_stage[k], sizes + 4 * k);
        }
    }
    dev->SetPixelShaderConstantF(200, sizes, 2);
    static const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                  D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV};
    static const DWORD kSmooth[] = {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP};
    static const DWORD kPoint[] = {D3DTEXF_POINT, D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP};
    const DWORD mask = d.smooth_mask | d.point_mask;
    DWORD saved[8][5] = {};
    for (DWORD s = 0; s < 8; ++s) {
        if (!(mask & (1u << s))) continue;
        const DWORD* want = (d.point_mask & (1u << s)) ? kPoint : kSmooth;
        for (int i = 0; i < 5; ++i) {
            dev->GetSamplerState(s, kStates[i], &saved[s][i]);
            if (saved[s][i] != want[i]) dev->SetSamplerState(s, kStates[i], want[i]);
        }
    }
    // HighPrecisionColor = 10bit: the depth of field's composite reads the scene's rate from ours (stage 5).
    IDirect3DBaseTexture9* side = swap == kDofSwap && g_dof_side_ps ? alpha_of(g_tex0) : nullptr;
    IDirect3DBaseTexture9* side_saved_tex = nullptr;
    DWORD side_saved[6] = {};
    if (side) {
        alpha_stage_set(dev, 5, side, &side_saved_tex, side_saved);
        o_set_ps(dev, g_dof_side_ps);
    }
    HRESULT hr = S_OK;
    bool two = false;
    float near_saved[4] = {};
    const bool forced = swap == kNearSwap && g_near_force;
    if (forced) {
        dev->GetPixelShaderConstantF(10, near_saved, 1);
        const float c10[4] = {0.0f, 50.0f, 1.0f, 0.0f};
        dev->SetPixelShaderConstantF(10, c10, 1);
    }
    if (swap != kNearSwap || !(two = near2_draw(dev, type, count, data, stride, &hr))) {
        hr = o_draw_up(dev, type, count, data, stride);
    }
    if (swap == kNearSwap && InterlockedExchange(&g_near_dump, 0)) near_dump(dev, two);
    if (forced) dev->SetPixelShaderConstantF(10, near_saved, 1);
    if (side) {
        o_set_ps(dev, g_swap_ours[swap]);
        alpha_stage_restore(dev, 5, side_saved_tex, side_saved);
    }
    for (DWORD s = 0; s < 8; ++s) {
        if (!(mask & (1u << s))) continue;
        const DWORD* want = (d.point_mask & (1u << s)) ? kPoint : kSmooth;
        for (int i = 0; i < 5; ++i) {
            if (saved[s][i] != want[i]) dev->SetSamplerState(s, kStates[i], saved[s][i]);
        }
    }
    return hr;
}

HRESULT WINAPI hk_set_texture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex) {
    if (tex && (tex == g_held.tex || tex == g_owed.tex || tex == g_stale)) {
        lazy_before_read(dev, static_cast<int>(stage), tex);
    }
    // After a direct depth of field, the scene, its copy or the depth of field's output read by anything but the camera
    // blur: the targets as the game would have them first.
    if (g_dof_direct && tex && g_cam_bound != 2 &&
        (tex == g_blur_src || tex == g_scopy.scene_tex || tex == g_scopy.copy_tex)) {
        dof_repair(dev);
    }
    if (stage == 0) g_tex0 = tex;
    if (stage < 16 && (g_refl.stages || (tex && tex == g_refl.game_tex))) {
        // The water's reflection read from ours while it holds this frame's.
        if (tex && tex == g_refl.game_tex && g_refl.window && g_refl.tex) {
            g_refl.stages |= 1u << stage;
            return o_set_texture(dev, stage, g_refl.tex);
        }
        g_refl.stages &= ~(1u << stage);
    }
    if (stage < 16 && (g_water.stages || (tex && tex == g_water.game_tex))) {
        // The water's ripples read from ours, with c164 holding its size while it is bound.
        if (tex && tex == g_water.game_tex && g_water.mode && g_water.tex) {
            g_water.stages |= 1u << stage;
            water_c164(dev, true);
            return o_set_texture(dev, stage, g_water.tex);
        }
        if (g_water.stages & (1u << stage)) {
            g_water.stages &= ~(1u << stage);
            if (!g_water.stages) water_c164(dev, false);
        }
    }
    if (g_fx.phase && stage < 16) {
        // The effects' soft edges read the scene's own depth in place of its 512x360 copy.
        if (tex && tex == g_fx.depth_small) {
            g_fx.swapped |= 1u << stage;
            return o_set_texture(dev, stage, g_fx.depth_full);
        }
        g_fx.swapped &= ~(1u << stage);
    }
    return o_set_texture(dev, stage, tex);
}

// The same average in two passes (shaders/area_reduce2.hlsl says why): along x into a float target of ours of the
// destination's width and the source's height (drawn with our quad), then along y into the game's target with the
// game's own draw. Measured 2026-11-17 (Firelink 5760x3240, 4x AA, DXVK): the two copies of the scene each frame
// (the depth of field's 512x360, the glare's 256x180) took about 0.9 ms in one pass (RemoteControl `swapoff 0x100`
// draws them so for comparison).
struct Area2 {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DPixelShader9* h = nullptr;
    IDirect3DPixelShader9* v = nullptr;
    struct Mid {
        IDirect3DTexture9* tex = nullptr;
        IDirect3DSurface9* surf = nullptr;
        UINT w = 0, h = 0;
    } mid[3];
    bool failed = false;
    bool logged = false;
};
Area2 g_area2;

void area2_release_targets() {
    for (Area2::Mid& m : g_area2.mid) {
        if (m.surf) m.surf->Release();
        if (m.tex) m.tex->Release();
        m = Area2::Mid{};
    }
}

// The pass-1 target for a w x h result (made on first use; float where the card can render into it), or nullptr.
Area2::Mid* area2_mid(IDirect3DDevice9* dev, UINT w, UINT h) {
    if (g_area2.dev != dev) {
        area2_release_targets();
        IUnknown* objs[] = {g_area2.vs, g_area2.decl, g_area2.h, g_area2.v};
        for (IUnknown* o : objs) {
            if (o) o->Release();
        }
        g_area2.vs = nullptr;
        g_area2.decl = nullptr;
        g_area2.h = g_area2.v = nullptr;
        g_area2.dev = dev;
        g_area2.failed = false;
        static const D3DVERTEXELEMENT9 kDecl[] = {
            {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, D3DDECL_END()};
        if (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(kDofHrVs), &g_area2.vs)) ||
            FAILED(dev->CreateVertexDeclaration(kDecl, &g_area2.decl)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kAreaReduce2HPs), &g_area2.h)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kAreaReduce2VPs), &g_area2.v))) {
            g_area2.failed = true;
            LOG_ERROR("Resolution: the two-pass averaging shaders could not be made; the one-pass copy is used");
        }
    }
    if (g_area2.failed) return nullptr;
    Area2::Mid* free_slot = nullptr;
    for (Area2::Mid& m : g_area2.mid) {
        if (m.tex && m.w == w && m.h == h) return &m;
        if (!m.tex && !free_slot) free_slot = &m;
    }
    if (!free_slot) {
        area2_release_targets();  // the sizes changed (a new resolution): made again
        free_slot = &g_area2.mid[0];
    }
    const D3DFORMAT formats[] = {D3DFMT_A16B16G16R16F, D3DFMT_A8R8G8B8};
    for (D3DFORMAT f : formats) {
        if (SUCCEEDED(dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, f, D3DPOOL_DEFAULT, &free_slot->tex,
                                         nullptr)) &&
            free_slot->tex && SUCCEEDED(free_slot->tex->GetSurfaceLevel(0, &free_slot->surf))) {
            free_slot->w = w;
            free_slot->h = h;
            return free_slot;
        }
        if (free_slot->tex) free_slot->tex->Release();
        free_slot->tex = nullptr;
    }
    return nullptr;
}

// Pass 1 into `mid` with our quad (the game's target, viewport, clipping, vertex shader and its c0 back after), then
// pass 2: the game's draw with our shader reading `mid`.
HRESULT area2_draw(IDirect3DDevice9* dev, const D3DSURFACE_DESC& src, const D3DVIEWPORT9& vp, Area2::Mid* mid,
                   D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    RECT scissor{};
    dev->GetScissorRect(&scissor);
    DWORD scissor_on = FALSE;
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor_on);
    IDirect3DVertexShader9* game_vs = nullptr;
    dev->GetVertexShader(&game_vs);
    IDirect3DVertexDeclaration9* game_decl = nullptr;
    dev->GetVertexDeclaration(&game_decl);
    float game_c0[4] = {};
    dev->GetVertexShaderConstantF(0, game_c0, 1);

    o_set_rt(dev, 0, mid->surf);
    const D3DVIEWPORT9 whole{0, 0, mid->w, mid->h, 0.0f, 1.0f};
    o_set_viewport(dev, &whole);
    if (scissor_on) dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    dev->SetVertexShader(g_area2.vs);
    dev->SetVertexDeclaration(g_area2.decl);
    const float half[4] = {-1.0f / mid->w, 1.0f / mid->h, 0, 0};
    dev->SetVertexShaderConstantF(0, half, 1);
    const float sizes1[8] = {static_cast<float>(src.Width), static_cast<float>(src.Height), 1.0f / src.Width,
                             1.0f / src.Height, static_cast<float>(mid->w), static_cast<float>(mid->h),
                             1.0f / mid->w, 1.0f / mid->h};
    dev->SetPixelShaderConstantF(200, sizes1, 2);
    o_set_ps(dev, g_area2.h);
    static const float kQuad[16] = {-1, 1, 0, 1, 1, 1, 0, 1, -1, -1, 0, 1, 1, -1, 0, 1};
    o_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, kQuad, 16);

    o_set_rt(dev, 0, rt);  // resets the viewport and clipping rectangle: the game's back
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    if (scissor_on) dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    dev->SetVertexShader(game_vs);
    dev->SetVertexDeclaration(game_decl);
    dev->SetVertexShaderConstantF(0, game_c0, 1);
    if (game_vs) game_vs->Release();
    if (game_decl) game_decl->Release();
    if (rt) rt->Release();

    IDirect3DBaseTexture9* source = nullptr;
    dev->GetTexture(0, &source);
    o_set_texture(dev, 0, mid->tex);
    const float sizes2[8] = {static_cast<float>(mid->w), static_cast<float>(mid->h), 1.0f / mid->w, 1.0f / mid->h,
                             static_cast<float>(vp.Width), static_cast<float>(vp.Height), 1.0f / vp.Width,
                             1.0f / vp.Height};
    dev->SetPixelShaderConstantF(200, sizes2, 2);
    o_set_ps(dev, g_area2.v);
    const HRESULT hr = o_draw_up(dev, type, count, data, stride);
    o_set_texture(dev, 0, source);
    if (source) source->Release();
    if (!g_area2.logged) {
        g_area2.logged = true;
        LOG_INFO("Resolution: the scene's averaging copies are made in two passes (along x into %ux%u, then along y)",
                 mid->w, mid->h);
    }
    return hr;
}

// The depth of field's near blur mask in two passes (shaders/dof_near_rate2.hlsl says why): along x into the same kind
// of float target of ours (the mask's width, the depth's height), then along y with the game's draw. Called from
// swap_draw with the stages and sizes set for dof_near_rate.hlsl (s1 the depth, point sampled). False: drawn in one
// pass (RemoteControl `swapoff 0x100` too, with the averaging copies). Measured 2026-11-17 (Firelink 4K, 4x AA,
// DXVK, RemoteControl gputime): the one-pass mask 0.22 ms a frame.
IDirect3DPixelShader9* g_near_h = nullptr;
IDirect3DPixelShader9* g_near_v = nullptr;
IDirect3DDevice9* g_near_dev = nullptr;
bool g_near_logged = false;

bool near2_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride, HRESULT* hr) {
    if (g_swap_off_mask & 0x100) return false;
    if (g_near_dev != dev) {
        if (g_near_h) g_near_h->Release();
        if (g_near_v) g_near_v->Release();
        g_near_h = g_near_v = nullptr;
        g_near_dev = dev;
        if (FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofNearRate2HPs), &g_near_h)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofNearRate2VPs), &g_near_v))) {
            if (g_near_h) g_near_h->Release();
            g_near_h = nullptr;
            g_near_v = nullptr;
        }
    }
    if (!g_near_h || !g_near_v) return false;
    IDirect3DBaseTexture9* depth = nullptr;
    D3DSURFACE_DESC dd{};
    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetTexture(1, &depth)) || !depth) return false;
    const bool ok = depth->GetType() == D3DRTYPE_TEXTURE &&
                    SUCCEEDED(static_cast<IDirect3DTexture9*>(depth)->GetLevelDesc(0, &dd)) &&
                    SUCCEEDED(dev->GetViewport(&vp)) && vp.Width && vp.Height && vp.Width < dd.Width;
    Area2::Mid* mid = ok ? area2_mid(dev, vp.Width, dd.Height) : nullptr;
    if (!mid) {
        depth->Release();
        return false;
    }
    IDirect3DSurface9* rt = nullptr;
    dev->GetRenderTarget(0, &rt);
    RECT scissor{};
    dev->GetScissorRect(&scissor);
    DWORD scissor_on = FALSE;
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor_on);
    IDirect3DVertexShader9* game_vs = nullptr;
    dev->GetVertexShader(&game_vs);
    IDirect3DVertexDeclaration9* game_decl = nullptr;
    dev->GetVertexDeclaration(&game_decl);
    float game_c0[4] = {};
    dev->GetVertexShaderConstantF(0, game_c0, 1);
    IDirect3DPixelShader9* game_ps = nullptr;
    dev->GetPixelShader(&game_ps);

    // Pass 1 into ours (its colour writes all on: the game's mask pass writes alpha alone).
    DWORD write_mask = 0xF;
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &write_mask);
    o_set_rt(dev, 0, mid->surf);
    const D3DVIEWPORT9 whole{0, 0, mid->w, mid->h, 0.0f, 1.0f};
    o_set_viewport(dev, &whole);
    if (scissor_on) dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    if (write_mask != 0xF) dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
    dev->SetVertexShader(g_area2.vs);
    dev->SetVertexDeclaration(g_area2.decl);
    const float half[4] = {-1.0f / mid->w, 1.0f / mid->h, 0, 0};
    dev->SetVertexShaderConstantF(0, half, 1);
    const float sizes1[8] = {static_cast<float>(dd.Width), static_cast<float>(dd.Height), 1.0f / dd.Width,
                             1.0f / dd.Height, static_cast<float>(mid->w), static_cast<float>(mid->h), 1.0f / mid->w,
                             1.0f / mid->h};
    dev->SetPixelShaderConstantF(200, sizes1, 2);
    o_set_ps(dev, g_near_h);
    static const float kQuad[16] = {-1, 1, 0, 1, 1, 1, 0, 1, -1, -1, 0, 1, 1, -1, 0, 1};
    o_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, kQuad, 16);

    // Pass 2: the game's draw into its mask, reading ours on stage 1.
    o_set_rt(dev, 0, rt);
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    if (scissor_on) dev->SetRenderState(D3DRS_SCISSORTESTENABLE, TRUE);
    if (write_mask != 0xF) dev->SetRenderState(D3DRS_COLORWRITEENABLE, write_mask);
    dev->SetVertexShader(game_vs);
    dev->SetVertexDeclaration(game_decl);
    dev->SetVertexShaderConstantF(0, game_c0, 1);
    o_set_texture(dev, 1, mid->tex);
    const float sizes2[8] = {static_cast<float>(mid->w), static_cast<float>(mid->h), 1.0f / mid->w, 1.0f / mid->h,
                             static_cast<float>(vp.Width), static_cast<float>(vp.Height), 1.0f / vp.Width,
                             1.0f / vp.Height};
    dev->SetPixelShaderConstantF(200, sizes2, 2);
    o_set_ps(dev, g_near_v);
    *hr = o_draw_up(dev, type, count, data, stride);
    o_set_texture(dev, 1, depth);
    o_set_ps(dev, game_ps);
    if (game_ps) game_ps->Release();
    if (game_vs) game_vs->Release();
    if (game_decl) game_decl->Release();
    if (rt) rt->Release();
    depth->Release();
    if (!g_near_logged) {
        g_near_logged = true;
        LOG_INFO("Resolution: the depth of field's near blur mask is made in two passes (along x into %ux%u, then "
                 "along y)", mid->w, mid->h);
    }
    return true;
}

// The game's copy of a large render target into a small one, drawn with our averaging shader: the sizes to c200/c201,
// bilinear filtering (the shader reads pairs of pixels per fetch) and clamping on stage 0, then the game's shader and
// states back.
HRESULT area_draw(IDirect3DDevice9* dev, const D3DSURFACE_DESC& src, const D3DVIEWPORT9& vp, D3DPRIMITIVETYPE type,
                  UINT count, const void* data, UINT stride, IDirect3DBaseTexture9* side) {
    const float sizes[8] = {static_cast<float>(src.Width), static_cast<float>(src.Height), 1.0f / src.Width,
                            1.0f / src.Height, static_cast<float>(vp.Width), static_cast<float>(vp.Height),
                            1.0f / vp.Width, 1.0f / vp.Height};
    dev->SetPixelShaderConstantF(200, sizes, 2);
    static const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                  D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV};
    static const DWORD kValues[] = {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP};
    DWORD saved[5] = {};
    for (int i = 0; i < 5; ++i) {
        dev->GetSamplerState(0, kStates[i], &saved[i]);
        if (saved[i] != kValues[i]) dev->SetSamplerState(0, kStates[i], kValues[i]);
    }
    IDirect3DPixelShader9* game = nullptr;
    dev->GetPixelShader(&game);
    // HighPrecisionColor = 10bit: the scene's alpha (the depth of field's rate) from ours, stage 1 (one pass).
    if (!g_area_side_ps) side = nullptr;
    Area2::Mid* mid = nullptr;
    if (!side && !(g_swap_off_mask & 0x100) && vp.Width < src.Width && vp.Height < src.Height) {
        mid = area2_mid(dev, vp.Width, src.Height);
    }
    IDirect3DBaseTexture9* side_saved_tex = nullptr;
    DWORD side_saved[6] = {};
    if (side) alpha_stage_set(dev, 1, side, &side_saved_tex, side_saved);
    HRESULT hr;
    if (mid) {
        hr = area2_draw(dev, src, vp, mid, type, count, data, stride);
    } else {
        o_set_ps(dev, side ? g_area_side_ps : g_area_ps);
        hr = o_draw_up(dev, type, count, data, stride);
    }
    o_set_ps(dev, game);
    if (game) game->Release();
    if (side) alpha_stage_restore(dev, 1, side_saved_tex, side_saved);
    for (int i = 0; i < 5; ++i) {
        if (saved[i] != kValues[i]) dev->SetSamplerState(0, kStates[i], saved[i]);
    }
    return hr;
}


// ---------------------------------------------------------------------------------------------------------------
// DepthOfFieldResolution = half (shaders/dof_hr.hlsl says why): at the depth of field's composite (kDofSwap's draw)
// its three blur levels are made again from the scene at half the render size (level 3 at a quarter) and the
// composite reads those in place of the game's 512x360 and 256x180 ones. full: levels 1 and 2 at the render size and
// level 3 at half; the same widths, so the same picture without the half-size levels' last softness (and about four
// times the blur work). The widths are the game's, in its original 1024x720 pixels (kDofSigma), times g_dofhr_pct
// (RemoteControl `dofhr PCT`, for comparisons; 0 = the game's levels).
// Measured 2026-11-12 (Firelink, 4K, RemoteControl dofforce 1-3 against the game's levels; detail of 4x4 blocks, which
// leaves out the pixel grain): the estimates from the game's kernels (1.0, 1.68, 3.7) times 1.30, 1.15 and 1.10.
constexpr float kDofSigma[3] = {1.3f, 1.93f, 4.07f};
volatile LONG g_dofhr_pct = 100;  // 0: the game's levels (smoothly read), else ours with the widths at this percent
volatile LONG g_dofhr_full = 0;   // 1: levels 1 and 2 at the render size, level 3 at half (else half and a quarter)

struct DofHr {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* down = nullptr;
    IDirect3DPixelShader9* blur = nullptr;
    IDirect3DPixelShader9* comp = nullptr;
    IDirect3DPixelShader9* down_side = nullptr;  // down and comp with the scene's rate from ours (10bit)
    IDirect3DPixelShader9* comp_side = nullptr;
    IDirect3DPixelShader9* comp_sharp = nullptr;  // comp_side for dof_direct: sharp pixels left as they are
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DStateBlock9* state = nullptr;
    // A, level 1, level 2 at half size (full: the render size); Q, Q2, level 3 at half of that.
    IDirect3DTexture9* tex[6] = {};
    IDirect3DSurface9* surf[6] = {};
    UINT hw = 0, hh = 0, qw = 0, qh = 0;
    bool failed = false;
    UINT logged_w = 0;  // the level size last logged
};
DofHr g_dofhr;
enum { kHrA, kHrL1, kHrL2, kHrQ, kHrQ2, kHrL3, kHrCount };

void dofhr_release_targets() {
    for (int i = 0; i < kHrCount; ++i) {
        if (g_dofhr.surf[i]) g_dofhr.surf[i]->Release();
        if (g_dofhr.tex[i]) g_dofhr.tex[i]->Release();
        g_dofhr.surf[i] = nullptr;
        g_dofhr.tex[i] = nullptr;
    }
    if (g_dofhr.state) g_dofhr.state->Release();
    g_dofhr.state = nullptr;
}

bool dofhr_ready(IDirect3DDevice9* dev, UINT scene_w, UINT scene_h) {
    if (g_dofhr.dev != dev) {
        dofhr_release_targets();
        IUnknown* objs[] = {g_dofhr.vs,   g_dofhr.down,      g_dofhr.blur,     g_dofhr.comp,
                            g_dofhr.decl, g_dofhr.down_side, g_dofhr.comp_side, g_dofhr.comp_sharp};
        for (IUnknown* o : objs) {
            if (o) o->Release();
        }
        g_dofhr.vs = nullptr;
        g_dofhr.down = g_dofhr.blur = g_dofhr.comp = nullptr;
        g_dofhr.down_side = g_dofhr.comp_side = g_dofhr.comp_sharp = nullptr;
        g_dofhr.decl = nullptr;
        g_dofhr.failed = false;
        g_dofhr.dev = dev;
        static const D3DVERTEXELEMENT9 kDecl[] = {
            {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, D3DDECL_END()};
        if (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(kDofHrVs), &g_dofhr.vs)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrDownPs), &g_dofhr.down)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrBlurPs), &g_dofhr.blur)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrCompositePs), &g_dofhr.comp)) ||
            FAILED(dev->CreateVertexDeclaration(kDecl, &g_dofhr.decl))) {
            g_dofhr.failed = true;
            LOG_ERROR("Resolution: the shaders for DepthOfFieldResolution could not be made; the game's levels are "
                      "used");
        }
        if (!g_dofhr.failed && g_scene_10bit &&
            (FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrDownSidePs), &g_dofhr.down_side)) ||
             FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrCompositeSidePs), &g_dofhr.comp_side)))) {
            if (g_dofhr.down_side) g_dofhr.down_side->Release();
            if (g_dofhr.comp_side) g_dofhr.comp_side->Release();
            g_dofhr.down_side = g_dofhr.comp_side = nullptr;
        }
        if (g_dofhr.comp_side &&
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kDofHrCompositeSharpPs), &g_dofhr.comp_sharp))) {
            g_dofhr.comp_sharp = nullptr;
        }
    }
    if (g_dofhr.failed) return false;
    const bool full = g_dofhr_full != 0;
    const UINT hw = full ? scene_w : (scene_w + 1) / 2, hh = full ? scene_h : (scene_h + 1) / 2;
    const UINT qw = (hw + 1) / 2, qh = (hh + 1) / 2;
    if (g_dofhr.tex[0] && (g_dofhr.hw != hw || g_dofhr.hh != hh)) dofhr_release_targets();
    if (!g_dofhr.tex[0]) {
        const D3DFORMAT f = g_fx.float_ok == 0 ? D3DFMT_A8R8G8B8 : D3DFMT_A16B16G16R16F;
        for (int i = 0; i < kHrCount; ++i) {
            const bool quarter = i >= kHrQ;
            if (FAILED(dev->CreateTexture(quarter ? qw : hw, quarter ? qh : hh, 1, D3DUSAGE_RENDERTARGET, f,
                                          D3DPOOL_DEFAULT, &g_dofhr.tex[i], nullptr)) ||
                !g_dofhr.tex[i] || FAILED(g_dofhr.tex[i]->GetSurfaceLevel(0, &g_dofhr.surf[i]))) {
                dofhr_release_targets();
                g_dofhr.failed = true;
                LOG_ERROR("Resolution: no %ux%u targets for DepthOfFieldResolution; the game's levels are used", hw,
                          hh);
                return false;
            }
        }
        g_dofhr.hw = hw;
        g_dofhr.hh = hh;
        g_dofhr.qw = qw;
        g_dofhr.qh = qh;
    }
    if (!g_dofhr.state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_dofhr.state))) return false;
    return true;
}

// One full-target pass of ours: dst from src with ps, c1-c3 as given.
void dofhr_pass(IDirect3DDevice9* dev, int dst, IDirect3DBaseTexture9* src, UINT src_w, UINT src_h,
                IDirect3DPixelShader9* ps, const float* step, const float* kernel) {
    const UINT w = dst >= kHrQ ? g_dofhr.qw : g_dofhr.hw, h = dst >= kHrQ ? g_dofhr.qh : g_dofhr.hh;
    dev->SetRenderTarget(0, g_dofhr.surf[dst]);
    const float c[16] = {-1.0f / w, 1.0f / h, 0, 0, 1.0f / src_w, 1.0f / src_h, 0, 0,
                         step ? step[0] : 0, step ? step[1] : 0, 0, 0,
                         kernel ? kernel[0] : 0, kernel ? kernel[1] : 0, kernel ? kernel[2] : 0,
                         kernel ? kernel[3] : 0};
    dev->SetVertexShaderConstantF(0, c, 1);
    dev->SetPixelShaderConstantF(1, c + 4, 3);
    o_set_texture(dev, 0, src);
    o_set_ps(dev, ps);
    static const float kQuad[16] = {-1, 1, 0, 1, 1, 1, 0, 1, -1, -1, 0, 1, 1, -1, 0, 1};
    o_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, kQuad, 16);
}

// A separable Gaussian of sigma (sx, sy) texels: src -> tmp along x, tmp -> dst along y. rate_rule: a tap counts
// only when its blur rate is at least the centre's (the game's levels 2 and 3); without it every tap counts (the
// game's plain average into level 1).
void dofhr_blur(IDirect3DDevice9* dev, int src, int tmp, int dst, float sx, float sy, bool rate_rule) {
    const bool quarter = src >= kHrQ;
    const UINT w = quarter ? g_dofhr.qw : g_dofhr.hw, h = quarter ? g_dofhr.qh : g_dofhr.hh;
    // 2.5 sigma (over 99% of the weight); the shader reads two texels a fetch.
    const float all = rate_rule ? 0.0f : 1.0f;
    const float kx[4] = {sx, static_cast<float>(static_cast<int>(sx * 2.5f + 0.999f)), 1.0f / (2.0f * sx * sx), all};
    const float ky[4] = {sy, static_cast<float>(static_cast<int>(sy * 2.5f + 0.999f)), 1.0f / (2.0f * sy * sy), all};
    const float stepx[2] = {1.0f / w, 0}, stepy[2] = {0, 1.0f / h};
    dofhr_pass(dev, tmp, g_dofhr.tex[src], w, h, g_dofhr.blur, stepx, kx);
    dofhr_pass(dev, dst, g_dofhr.tex[tmp], w, h, g_dofhr.blur, stepy, ky);
}

float inc_sigma(float total, float have_var) {
    const float v = total * total - have_var;
    return std::sqrt(v > 0.09f ? v : 0.09f);
}

HRESULT dofhr_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    IDirect3DBaseTexture9* scene = nullptr;
    D3DSURFACE_DESC sd{};
    if (FAILED(dev->GetTexture(0, &scene)) || !scene) return swap_draw(dev, kDofSwap, type, count, data, stride);
    const bool ok = scene->GetType() == D3DRTYPE_TEXTURE &&
                    SUCCEEDED(static_cast<IDirect3DTexture9*>(scene)->GetLevelDesc(0, &sd)) && sd.Width > 1024 &&
                    dofhr_ready(dev, sd.Width, sd.Height);
    if (!ok) {
        scene->Release();
        return swap_draw(dev, kDofSwap, type, count, data, stride);
    }
    // The game's state, targets and depth, back after our passes (Apply after the targets: they reset the viewport).
    g_dofhr.state->Capture();
    IDirect3DSurface9* rts[4] = {};
    for (DWORD i = 0; i < 4; ++i) dev->GetRenderTarget(i, &rts[i]);
    IDirect3DSurface9* depth = nullptr;
    dev->GetDepthStencilSurface(&depth);
    for (DWORD i = 1; i < 4; ++i) {
        if (rts[i]) dev->SetRenderTarget(i, nullptr);
    }
    dev->SetDepthStencilSurface(nullptr);
    static const D3DRENDERSTATETYPE kRs[] = {D3DRS_ZENABLE,          D3DRS_ZWRITEENABLE,     D3DRS_ALPHABLENDENABLE,
                                            D3DRS_ALPHATESTENABLE,  D3DRS_CULLMODE,         D3DRS_STENCILENABLE,
                                            D3DRS_COLORWRITEENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE,
                                            D3DRS_CLIPPLANEENABLE,  D3DRS_SRGBWRITEENABLE};
    const DWORD rs_values[] = {FALSE, FALSE, FALSE, FALSE, D3DCULL_NONE, FALSE, 0xF, FALSE, D3DFILL_SOLID, 0, FALSE};
    for (size_t i = 0; i < sizeof(kRs) / sizeof(kRs[0]); ++i) dev->SetRenderState(kRs[i], rs_values[i]);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    dev->SetVertexShader(g_dofhr.vs);
    dev->SetVertexDeclaration(g_dofhr.decl);

    // The widths in our texels: the original 1024x720 pixel is hw/1024 of our texels wide and hh/720 high.
    const float scale = static_cast<float>(g_dofhr_pct) / 100.0f;
    const float hx = g_dofhr.hw / 1024.0f, hy = g_dofhr.hh / 720.0f, qx = g_dofhr.qw / 1024.0f, qy = g_dofhr.qh / 720.0f;
    const float s1x = kDofSigma[0] * scale * hx, s1y = kDofSigma[0] * scale * hy;
    const float s2x = kDofSigma[1] * scale * hx, s2y = kDofSigma[1] * scale * hy;
    const float s3x = kDofSigma[2] * scale * qx, s3y = kDofSigma[2] * scale * qy;
    const float s2qx = kDofSigma[1] * scale * qx, s2qy = kDofSigma[1] * scale * qy;
    // A: the scene's 2x2 average (a half texel box, 1/12) and the composite's bilinear read (1/6) are part of level 1.
    // At full size A is the scene as it is (the same read, at the texel centres) and the composite reads level 1 at
    // its texel centres: nothing to take off. Level 2's target is level 1's scratch, and A level 2's.
    const bool full = g_dofhr.hw == sd.Width;
    const float have1 = full ? 0.0f : 0.25f;
    // HighPrecisionColor = 10bit: the scene's rate from ours (stage 1; the state block puts the game's back).
    IDirect3DBaseTexture9* side = g_dofhr.down_side && g_dofhr.comp_side ? alpha_of(scene) : nullptr;
    if (side) {
        o_set_texture(dev, 1, side);
        for (int i = 0; i < 6; ++i) dev->SetSamplerState(1, kAlphaStates[i], kAlphaValues[i]);
    }
    dofhr_pass(dev, kHrA, scene, sd.Width, sd.Height, side ? g_dofhr.down_side : g_dofhr.down, nullptr, nullptr);
    dofhr_blur(dev, kHrA, kHrL2, kHrL1, inc_sigma(s1x, have1), inc_sigma(s1y, have1), false);
    dofhr_blur(dev, kHrL1, kHrA, kHrL2, inc_sigma(s2x, s1x * s1x), inc_sigma(s2y, s1y * s1y), true);
    // Level 3 at a quarter: level 2 averaged down (1/12), then read with a B-spline (1/3 instead of 1/6).
    dofhr_pass(dev, kHrQ, g_dofhr.tex[kHrL2], g_dofhr.hw, g_dofhr.hh, g_dofhr.down, nullptr, nullptr);
    dofhr_blur(dev, kHrQ, kHrQ2, kHrL3, inc_sigma(s3x, s2qx * s2qx + 0.25f), inc_sigma(s3y, s2qy * s2qy + 0.25f),
               true);

    for (DWORD i = 0; i < 4; ++i) {
        if (i == 0 || rts[i]) dev->SetRenderTarget(i, rts[i]);
        if (rts[i]) rts[i]->Release();
    }
    dev->SetDepthStencilSurface(depth);
    if (depth) depth->Release();
    g_dofhr.state->Apply();

    // The composite with our levels (s1-s3); the game's textures, shader and states back after it.
    IDirect3DBaseTexture9* game_tex[4] = {};
    for (DWORD s = 1; s <= 3; ++s) dev->GetTexture(s, &game_tex[s]);
    IDirect3DPixelShader9* bound = nullptr;
    dev->GetPixelShader(&bound);
    o_set_texture(dev, 1, g_dofhr.tex[kHrL1]);
    o_set_texture(dev, 2, g_dofhr.tex[kHrL2]);
    o_set_texture(dev, 3, g_dofhr.tex[kHrL3]);
    IDirect3DBaseTexture9* side_saved_tex = nullptr;
    DWORD side_saved[6] = {};
    if (side) alpha_stage_set(dev, 5, side, &side_saved_tex, side_saved);
    // Drawn into the scene itself (dof_direct): its sharp pixels are left as they are.
    const bool sharp = side && g_alpha_alias && g_dofhr.comp_sharp && !(g_swap_off_mask & 0x10000);
    o_set_ps(dev, sharp ? g_dofhr.comp_sharp : side ? g_dofhr.comp_side : g_dofhr.comp);
    float sizes[8] = {static_cast<float>(g_dofhr.qw), static_cast<float>(g_dofhr.qh), 1.0f / g_dofhr.qw,
                      1.0f / g_dofhr.qh, 256.0f, 180.0f, 1.0f / 256, 1.0f / 180};
    stage_size(dev, 4, sizes + 4);
    dev->SetPixelShaderConstantF(200, sizes, 2);
    dev->SetPixelShaderConstantF(202, g_dof_strength, 1);
    static const D3DSAMPLERSTATETYPE kStates[] = {D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER,
                                                  D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE};
    static const DWORD kValues[] = {D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP,
                                    FALSE};
    DWORD saved[5][6] = {};
    for (DWORD s = 0; s < 5; ++s) {
        for (int i = 0; i < 6; ++i) {
            dev->GetSamplerState(s, kStates[i], &saved[s][i]);
            if (saved[s][i] != kValues[i]) dev->SetSamplerState(s, kStates[i], kValues[i]);
        }
    }
    const HRESULT hr = o_draw_up(dev, type, count, data, stride);
    for (DWORD s = 0; s < 5; ++s) {
        for (int i = 0; i < 6; ++i) {
            if (saved[s][i] != kValues[i]) dev->SetSamplerState(s, kStates[i], saved[s][i]);
        }
    }
    for (DWORD s = 1; s <= 3; ++s) {
        o_set_texture(dev, s, game_tex[s]);
        if (game_tex[s]) game_tex[s]->Release();
    }
    if (side) alpha_stage_restore(dev, 5, side_saved_tex, side_saved);
    o_set_ps(dev, bound);
    if (bound) bound->Release();
    scene->Release();
    if (g_dofhr.logged_w != g_dofhr.hw) {
        g_dofhr.logged_w = g_dofhr.hw;
        LOG_INFO("Resolution: the depth of field's blur levels are made at %ux%u and %ux%u from the %ux%u scene, with "
                 "the game's widths (in place of its 512x360 and 256x180)", g_dofhr.hw, g_dofhr.hh, g_dofhr.qw,
                 g_dofhr.qh, sd.Width, sd.Height);
    }
    return hr;
}

// The depth of field drawn straight into the scene (RemoteControl `swapoff 0x2000` draws it into its own target).
// The game draws the depth of field's composite into a target of its own (T54, 16-bit float with HighPrecisionColor)
// and the camera blur then draws that into the scene (T50). The camera blur is almost always off (its weights 0, even
// running and turning at full stick at Firelink, 2026-11-20) and then drawn as a copy (kCameraBlur): a full pass at
// the render size (0.115 ms at 4K on the RTX 3090), after the composite wrote 8 bytes a pixel. While the camera blur
// will be that copy this frame (its depth pass is skipped by the same test), the composite goes into the scene
// instead, reading the scene from the copy the game made of it after its effects (T50 -> T53, for the next frame's
// water: the same colour while nothing has drawn into the scene's colour since), RGB only as the camera blur's copy
// writes, and the camera blur's draw is left out. With HighPrecisionColor = 10bit only: the composite then reads the
// scene's rate from our texture, not from the scene's alpha (which the copy does not hold). The one difference is a
// rounding left out: the composite's colour goes into the 10-bit scene directly instead of through 16-bit float first.
bool dof_direct(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride, HRESULT* hr) {
    if (g_dof_direct_off || (g_swap_off_mask & 0x2000) || !g_scopy.valid || !g_scene_10bit) return false;
    // The camera blur's depth pass will be skipped and the blur drawn as a copy (the test in hk_draw_up).
    if (!g_cam_off || !g_cam_copy_ps || g_cam_copy_dev != dev || (g_swap_off_mask & 0x200)) return false;
    // The composite reads the scene and draws into what the camera blur read into the scene last time.
    IDirect3DSurface9* out = g_fx.rt0;
    if (!out || out != g_blur_src_surf || g_tex0 != g_scopy.scene_tex || g_blur_dst != g_scopy.scene ||
        !alpha_of(g_scopy.scene_tex)) {
        return false;
    }
    D3DSURFACE_DESC od{}, sd{};
    DWORD blend = 1;
    if (FAILED(out->GetDesc(&od)) || FAILED(g_scopy.scene->GetDesc(&sd)) || od.Width != sd.Width ||
        od.Height != sd.Height || FAILED(dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend)) || blend) {
        return false;
    }
    D3DVIEWPORT9 vp{};
    RECT scissor{};
    DWORD mask = 0xF;
    dev->GetViewport(&vp);
    dev->GetScissorRect(&scissor);
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
    dev->SetRenderTarget(0, g_scopy.scene);  // through the hooks, as dofhr_draw sets its targets
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    o_set_texture(dev, 0, g_scopy.copy_tex);
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, mask & 7);
    g_alpha_alias = g_scopy.copy_tex;
    *hr = g_dofhr_pct > 0 ? dofhr_draw(dev, type, count, data, stride)
                          : swap_draw(dev, kDofSwap, type, count, data, stride);
    g_alpha_alias = nullptr;
    dev->SetRenderState(D3DRS_COLORWRITEENABLE, mask);
    o_set_texture(dev, 0, g_scopy.scene_tex);
    dev->SetRenderTarget(0, out);
    o_set_viewport(dev, &vp);
    o_set_scissor(dev, &scissor);
    g_scopy.valid = false;  // the scene holds the depth of field now
    g_dof_direct = SUCCEEDED(*hr);
    g_dof_copy_kept = g_dof_direct;
    if (g_dof_direct && g_dof_force_repair > 0) {
        InterlockedDecrement(&g_dof_force_repair);
        dof_repair(dev);  // a test: the camera blur then draws its copy from the depth of field's own target
    }
    if (!g_dof_direct_logged && g_dof_direct) {
        g_dof_direct_logged = true;
        LOG_INFO("Resolution: the depth of field is drawn straight into the scene while the camera blur is off (its "
                 "copy left out)");
    }
    return true;
}

HRESULT WINAPI hk_draw_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride) {
    if (g_scopy.valid && g_fx.rt0 && (g_fx.rt0 == g_scopy.scene || g_fx.rt0 == g_scopy.copy)) {
        DWORD mask = 0xF;
        dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
        if (mask & 7) g_scopy.valid = false;  // an alpha-only draw leaves the colour as it is
    }
    if (g_dof_direct && g_cam_bound == 0 && g_fx.rt0 &&
        (g_fx.rt0 == g_scopy.scene || g_fx.rt0 == g_blur_src_surf || g_fx.rt0 == g_scopy.copy)) {
        dof_repair(dev);  // a draw into them by anything but the camera blur: as the game has them first
    }
    if (g_held.src && g_tex0 && g_tex0 == g_held.tex) {
        HRESULT hr = S_OK;
        if (lazy_copy(dev, type, count, data, stride, &hr)) return hr;
    }
    if (g_depth_copy_bound && !g_dc_off && !(g_swap_off_mask & 0x8000)) {
        IDirect3DSurface9* rt = g_fx.rt0;
        IDirect3DSwapChain9* chain = nullptr;
        IDirect3DSurface9* more = nullptr;
        bool dummy = rt && !container_of(rt);
        if (dummy && SUCCEEDED(rt->GetContainer(__uuidof(IDirect3DSwapChain9), reinterpret_cast<void**>(&chain))) &&
            chain) {
            chain->Release();
            dummy = false;  // a back buffer is presented
        }
        if (dummy && SUCCEEDED(dev->GetRenderTarget(1, &more)) && more) {
            more->Release();
            dummy = false;
        }
        if (dummy) {
            DWORD mask = 0xF;
            dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
            const HRESULT hr = o_draw_up(dev, type, count, data, stride);
            dev->SetRenderState(D3DRS_COLORWRITEENABLE, mask);
            g_dc_surf = rt;
            if (!g_dc_logged) {
                g_dc_logged = true;
                LOG_INFO("Resolution: the depth copy into the scene's depth leaves its throwaway colour target alone");
            }
            return hr;
        }
    }
    HRESULT alpha_hr = S_OK;
    if (g_rt0_10bit && !(g_swap_off_mask & 0x50) && alpha_draw(dev, type, count, data, stride, &alpha_hr)) {
        return alpha_hr;
    }
    // The camera blur while it is off (see kCameraBlur).
    if (g_cam_bound == 1) {
        g_cam_skipped = g_cam_off && g_cam_copy_ps && g_cam_copy_dev == dev && !(g_swap_off_mask & 0x200);
        if (g_cam_skipped) return S_OK;
    }
    if (g_cam_bound == 2) {
        float w[8] = {};
        dev->GetPixelShaderConstantF(38, w, 2);
        g_cam_off = w[1] == 0.0f && w[2] == 0.0f && w[3] == 0.0f && w[4] == 0.0f && w[5] == 0.0f && w[6] == 0.0f &&
                    w[7] == 0.0f;
        // A frame whose depth pass was skipped draws the copy even when the camera starts moving in it: the nine
        // reads would weigh a depth that was not written this frame.
        const bool skipped = g_cam_skipped;
        g_cam_skipped = false;
        if (g_blur_src != g_tex0) {
            g_blur_src = g_tex0;
            g_blur_src_surf = nullptr;
            IDirect3DSurface9* surf = nullptr;
            if (g_tex0 && g_tex0->GetType() == D3DRTYPE_TEXTURE &&
                SUCCEEDED(static_cast<IDirect3DTexture9*>(g_tex0)->GetSurfaceLevel(0, &surf)) && surf) {
                surf->Release();  // identity only: the game holds it
                g_blur_src_surf = surf;
            }
        }
        g_blur_dst = g_fx.rt0;
        if (g_dof_direct) {
            g_dof_direct = false;
            return S_OK;  // the scene holds the depth of field already: the copy would give the same
        }
        if ((skipped || (g_cam_off && !(g_swap_off_mask & 0x200))) && g_cam_copy_ps && g_cam_copy_dev == dev) {
            IDirect3DPixelShader9* game = nullptr;
            dev->GetPixelShader(&game);
            o_set_ps(dev, g_cam_copy_ps);
            const HRESULT hr = o_draw_up(dev, type, count, data, stride);
            o_set_ps(dev, game);
            if (game) game->Release();
            if (!g_cam_logged) {
                g_cam_logged = true;
                LOG_INFO("Resolution: the camera blur is off (its weights 0): its depth pass is skipped and the blur "
                         "drawn as a copy");
            }
            return hr;
        }
    }
    const LONG force = g_dof_force;
    const LONG swap = g_swap_bound;
    if (force >= 1 && force <= 3 && g_game_bound == kDofSwap) {
        // blend = (0, level 1, level 2, level 3) from saturate(blurW * c66 + c67): c66 = 0, c67 = the cumulative mask.
        float saved[8] = {};
        dev->GetPixelShaderConstantF(66, saved, 2);
        float forced[8] = {0, 0, 0, 0, 0, force <= 1 ? 1.0f : 0.0f, force <= 2 ? 1.0f : 0.0f, 1.0f};
        dev->SetPixelShaderConstantF(66, forced, 2);
        const HRESULT hr = swap == kDofSwap ? (g_dofhr_pct > 0 ? dofhr_draw(dev, type, count, data, stride)
                                                              : swap_draw(dev, swap, type, count, data, stride))
                                            : o_draw_up(dev, type, count, data, stride);
        dev->SetPixelShaderConstantF(66, saved, 2);
        return hr;
    }
    if (swap == kDofSwap) {
        g_dof_direct = false;
        HRESULT hr = S_OK;
        if (dof_direct(dev, type, count, data, stride, &hr)) return hr;
    }
    if (swap == kDofSwap && g_dofhr_pct > 0) return dofhr_draw(dev, type, count, data, stride);
    if (swap >= 0) return swap_draw(dev, swap, type, count, data, stride);
    IDirect3DBaseTexture9* tex = g_tex0;
    if (g_fx.pending && g_bilateral_bound && tex && tex == g_fx.small_fx) {
        return fx_composite(dev, type, count, data, stride);
    }
    if (g_bilateral_bound) return bilateral_draw(dev, type, count, data, stride);  // the game's own effects target
    // 1: the scene's packed depth copied into the 512x360 colour target and depth (FRPG_Fil_DepthCopy).
    if (g_fx_mode && !g_fx.phase && tex && g_fx.ds && surface_is(g_fx.rt0, kSmallW, kSmallH, D3DFMT_A8R8G8B8) &&
        surface_is(g_fx.ds, kSmallW, kSmallH, D3DFMT_D24S8) && texture_render_size(tex)) {
        IDirect3DBaseTexture9* low = container_of(g_fx.rt0);
        if (low) {
            g_fx.depth_full = tex;
            g_fx.depth_small = low;
            g_fx.depth_small_ds = g_fx.ds;
            IDirect3DSurface9* own = nullptr;
            if (g_fx_mode && fx_ready(dev)) own = g_fx_mode == 3 ? g_fx.hdepth_surf : fx_full_depth(dev);
            if (own) {
                // The same copy into our depth, half size or the scene's (our effects target as its colour target,
                // cleared at 3: only the depth is written, not 8 bytes of colour a pixel that the clear replaces).
                const HRESULT hr = o_draw_up(dev, type, count, data, stride);
                IDirect3DSurface9* rt = g_fx.rt0;
                IDirect3DSurface9* ds = g_fx.ds;
                D3DVIEWPORT9 vp{};
                dev->GetViewport(&vp);
                RECT scissor{};
                dev->GetScissorRect(&scissor);
                DWORD mask = 0xF;
                dev->GetRenderState(D3DRS_COLORWRITEENABLE, &mask);
                o_set_rt(dev, 0, g_fx.surf);
                o_set_ds(dev, own);
                fx_whole_target(dev, vp);
                if (!(g_swap_off_mask & 0x4000)) dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0);
                // The quad where our target's pixels read their own texels. The game's corners are in 512x360 pixels
                // with Direct3D 9's half-pixel shift (-0.5, so pixel i of its target reads texel i's centre; c0 =
                // 2/512 x - 1, c1 = 1 - 2/360 y). Drawn as they are into ours that shift grows with the size: -1.875
                // and -1.5 of our pixels, so the half-size depth held the scene's depth from about 2.75 pixels to the
                // right and 2 below (at 4K): the effects were hidden just left of and above anything nearer than them
                // and drawn over its right side (2026-11-29, a dark line along the upper left of the grass in front of
                // Firelink's mist). Here each of our pixels reads the centre of one texel of the scene's depth: its own at
                // the scene's size; at half size the right and lower pixel of its 2x2 block, as the game's own copy does at
                // its 2x ratio (its corners land on the border between the two, which rounds to the second). Tested at
                // Firelink (2026-11-29): the left pixel of the block left the mist a pixel or two short of the right side
                // of the grass, the right one is the closest to the full-size effects on both sides. RemoteControl
                // `swapoff 0x40000`: the game's quad.
                float quad[8] = {};
                const bool shift = !(g_swap_off_mask & 0x40000) && SUCCEEDED(dev->GetVertexShaderConstantF(0, quad, 2)) &&
                                   std::fabs(quad[0] - 2.0f / kSmallW) < 1e-7f &&
                                   std::fabs(quad[5] + 2.0f / kSmallH) < 1e-7f;
                if (shift) {
                    float ours[8];
                    std::memcpy(ours, quad, sizeof(ours));
                    ours[3] += quad[0] * 0.5f - 1.0f / static_cast<float>(g_fx.w);
                    ours[7] += quad[5] * 0.5f + 1.0f / static_cast<float>(g_fx.h);
                    // The block's last pixel: our pixels read (0.5 - 0.5 * ours / scene) of their own further on.
                    if (g_render_w > 0 && g_render_h > 0) {
                        const float sx = 0.5f - 0.5f * static_cast<float>(g_fx.w) / static_cast<float>(g_render_w);
                        const float sy = 0.5f - 0.5f * static_cast<float>(g_fx.h) / static_cast<float>(g_render_h);
                        ours[3] -= 2.0f * sx / static_cast<float>(g_fx.w);
                        ours[7] += 2.0f * sy / static_cast<float>(g_fx.h);
                    }
                    if (g_render_w > 0 && g_render_h > 0) {  // fxalign: the content moves right / down
                        ours[3] += 2.0f * g_align[0] / static_cast<float>(g_render_w);
                        ours[7] -= 2.0f * g_align[1] / static_cast<float>(g_render_h);
                    }
                    dev->SetVertexShaderConstantF(0, ours, 2);
                } else if (!g_fx.hdepth_quad_logged && !(g_swap_off_mask & 0x40000)) {
                    g_fx.hdepth_quad_logged = true;
                    LOG_INFO("Resolution: the depth copy's quad is not the game's 512x360 one (c0.x %g, c1.y %g); the "
                             "half-size copy is drawn with it as it is", quad[0], quad[5]);
                }
                g_fx.hdepth_filled = SUCCEEDED(o_draw_up(dev, type, count, data, stride));
                if (shift) dev->SetVertexShaderConstantF(0, quad, 2);
                dev->SetRenderState(D3DRS_COLORWRITEENABLE, mask);
                o_set_rt(dev, 0, rt);
                o_set_ds(dev, ds);
                o_set_viewport(dev, &vp);
                o_set_scissor(dev, &scissor);
                return hr;
            }
        }
    }
    if (g_copy_bound && tex && tex->GetType() == D3DRTYPE_TEXTURE) {
        auto* src = static_cast<IDirect3DTexture9*>(tex);
        D3DSURFACE_DESC sd{};
        if (SUCCEEDED(src->GetLevelDesc(0, &sd)) && (sd.Usage & D3DUSAGE_RENDERTARGET) && sd.Width > kOriginalWidth &&
            (sd.Format == D3DFMT_A8R8G8B8 || sd.Format == D3DFMT_A16B16G16R16F || sd.Format == D3DFMT_A2R10G10B10)) {
            IDirect3DSurface9* rt = nullptr;
            D3DSURFACE_DESC rd{};
            D3DVIEWPORT9 vp{};
            const bool into_small = SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt && SUCCEEDED(rt->GetDesc(&rd)) &&
                                    rd.Width * 2 <= kOriginalWidth && SUCCEEDED(dev->GetViewport(&vp)) && vp.Width &&
                                    vp.Height;
            if (rt) rt->Release();
            if (into_small && g_swap_enabled && !(g_swap_off_mask & 0x80) && g_area_ps && g_area_device == dev) {
                // The scene's rate (HighPrecisionColor = 10bit) only into the depth of field's 512x360 copy, and
                // only where the game's own blur levels are used (they are made from it); ours are made from the scene.
                const bool game_levels = g_dofhr_pct == 0 || g_dofhr.failed || !g_swap_enabled || (g_swap_off_mask & 1);
                IDirect3DBaseTexture9* side = game_levels && vp.Width == kSmallW && vp.Height == kSmallH ? alpha_of(tex)
                                                                                                         : nullptr;
                const HRESULT hr = area_draw(dev, sd, vp, type, count, data, stride, side);
                if (!g_logged) {
                    g_logged = true;
                    LOG_INFO("Resolution: the scene (%ux%u) is averaged into the game's %ux%u blur and glare targets "
                             "(each pixel from all the scene pixels it covers)", sd.Width, sd.Height, vp.Width,
                             vp.Height);
                }
                return hr;
            }
        }
    }
    return o_draw_up(dev, type, count, data, stride);
}

// The menus lay out in the frame buffer's original 1280x720: their vertices are in those units and the menu shader
// maps them onto the viewport, so they scale with the frame buffer. A clipping rectangle the menu sets (SetScissorRect)
// is in pixels of the target, though, and the game passes it in the same 1280x720 units: at 4K the pause menu's
// heading box (848,109-1144,134, the selected tab's name, and 848,137-1144,162) clipped a third of the screen away
// from its text, which was never drawn. A rectangle set while the frame buffer (the scaled 1280x720 target) is the
// render target and that lies within 1280x720 is mapped onto the viewport as the menu's vertices are. The game's own
// full-target rectangles (0,0 to the target size) are larger and stay as they are. With FixAspectUI the layout
// sits in the middle of a frame of another shape, and the rectangle goes with it.

HRESULT WINAPI hk_set_scissor(IDirect3DDevice9* dev, const RECT* r) {
    if ((g_water.bound || g_refl.bound) && r) {
        const LONG w = static_cast<LONG>(g_water.bound ? g_water.w : g_refl.w);
        const LONG h = static_cast<LONG>(g_water.bound ? g_water.h : g_refl.h);
        const LONG sw = static_cast<LONG>(g_water.bound ? kSmallW : kReflW);
        const LONG sh = static_cast<LONG>(g_water.bound ? kSmallH : kReflH);
        const RECT m{r->left * w / sw, r->top * h / sh, r->right * w / sw, r->bottom * h / sh};
        return o_set_scissor(dev, &m);
    }
    if (g_fx.phase && r) {
        const RECT full{0, 0, static_cast<LONG>(g_fx.w), static_cast<LONG>(g_fx.h)};
        return o_set_scissor(dev, &full);
    }
    // The menus' rectangles (1280x720 units) go onto the frame buffer as the layout is drawn (layout.cpp), unless
    // the game's call site mapped this one already (layout_patch_scissor_sites).
    RECT m;
    if (r && !layout_scissor_premapped() && layout_map_scissor(dev, r, g_frame_w, g_frame_h, &m)) {
        return o_set_scissor(dev, &m);
    }
    return o_set_scissor(dev, r);
}

// ---------------------------------------------------------------------------------------------------------------
// The frame's last scale-down (shaders/present_reduce.hlsl): when the frame buffer is larger than the screen
// (Supersampling, or RenderResolution above the display), the game's StretchRect of it onto the back buffer is drawn
// as an exact area average in linear light instead of the driver's bilinear filter. The shader converts to and from
// linear light itself; the device's sRGB reads and writes are kept off (see present_reduce.hlsl).
using StretchRectFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                       const RECT*, D3DTEXTUREFILTERTYPE);
StretchRectFn o_stretch = nullptr;
volatile bool g_reduce_enabled = true;

struct Reduce {
    IDirect3DDevice9* dev = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    IDirect3DStateBlock9* state = nullptr;
    bool failed = false;
    bool logged = false;
};
Reduce g_reduce;

template <typename T>
void release_ptr(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

bool reduce_ready(IDirect3DDevice9* dev) {
    if (g_reduce.dev != dev) {
        release_ptr(g_reduce.vs);
        release_ptr(g_reduce.ps);
        release_ptr(g_reduce.decl);
        release_ptr(g_reduce.state);
        g_reduce.dev = dev;
        g_reduce.failed = false;
        static const D3DVERTEXELEMENT9 kDecl[] = {
            {0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0}, D3DDECL_END()};
        if (FAILED(dev->CreateVertexShader(reinterpret_cast<const DWORD*>(kPresentReduceVs), &g_reduce.vs)) ||
            FAILED(o_create_ps(dev, reinterpret_cast<const DWORD*>(kPresentReducePs), &g_reduce.ps)) ||
            FAILED(dev->CreateVertexDeclaration(kDecl, &g_reduce.decl))) {
            g_reduce.failed = true;
            LOG_ERROR("Resolution: the shaders for the frame's scale-down could not be made; the driver's filter is "
                      "used");
            return false;
        }
    }
    if (g_reduce.failed) return false;
    if (!g_reduce.state && FAILED(dev->CreateStateBlock(D3DSBT_ALL, &g_reduce.state))) return false;
    return true;
}

HRESULT reduce_draw(IDirect3DDevice9* dev, IDirect3DTexture9* tex, const D3DSURFACE_DESC& sd, const RECT& s,
                    IDirect3DSurface9* dst, const RECT& d) {
    if (FAILED(g_reduce.state->Capture())) return E_FAIL;
    IDirect3DSurface9* rts[4] = {};
    for (DWORD i = 0; i < 4; ++i) dev->GetRenderTarget(i, &rts[i]);
    IDirect3DSurface9* depth = nullptr;
    dev->GetDepthStencilSurface(&depth);

    dev->SetRenderTarget(0, dst);
    for (DWORD i = 1; i < 4; ++i) {
        if (rts[i]) dev->SetRenderTarget(i, nullptr);
    }
    dev->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp{static_cast<DWORD>(d.left), static_cast<DWORD>(d.top), static_cast<DWORD>(d.right - d.left),
                    static_cast<DWORD>(d.bottom - d.top), 0.0f, 1.0f};
    dev->SetViewport(&vp);
    static const D3DRENDERSTATETYPE kRs[] = {D3DRS_ZENABLE,          D3DRS_ZWRITEENABLE,     D3DRS_ALPHABLENDENABLE,
                                            D3DRS_ALPHATESTENABLE,  D3DRS_CULLMODE,         D3DRS_STENCILENABLE,
                                            D3DRS_COLORWRITEENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE,
                                            D3DRS_CLIPPLANEENABLE,  D3DRS_SRGBWRITEENABLE};
    const DWORD rs_values[] = {FALSE, FALSE, FALSE, FALSE, D3DCULL_NONE, FALSE, 0xF, FALSE, D3DFILL_SOLID, 0, FALSE};
    for (size_t i = 0; i < sizeof(kRs) / sizeof(kRs[0]); ++i) dev->SetRenderState(kRs[i], rs_values[i]);
    dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    o_set_texture(dev, 0, tex);
    dev->SetVertexShader(g_reduce.vs);
    o_set_ps(dev, g_reduce.ps);
    dev->SetVertexDeclaration(g_reduce.decl);
    const float sx = static_cast<float>(s.right - s.left) / static_cast<float>(d.right - d.left);
    const float sy = static_cast<float>(s.bottom - s.top) / static_cast<float>(d.bottom - d.top);
    const float consts[8] = {sx, sy, s.left - d.left * sx, s.top - d.top * sy, 1.0f / sd.Width, 1.0f / sd.Height,
                             static_cast<float>(sd.Width), static_cast<float>(sd.Height)};
    dev->SetPixelShaderConstantF(200, consts, 2);
    static const float kQuad[16] = {-1, 1, 0, 1, 1, 1, 0, 1, -1, -1, 0, 1, 1, -1, 0, 1};
    const HRESULT hr = o_draw_up(dev, D3DPT_TRIANGLESTRIP, 2, kQuad, 16);

    for (DWORD i = 0; i < 4; ++i) {
        if (i == 0 || rts[i]) dev->SetRenderTarget(i, rts[i]);
        if (rts[i]) rts[i]->Release();
    }
    dev->SetDepthStencilSurface(depth);
    if (depth) depth->Release();
    g_reduce.state->Apply();  // after the targets: setting a target resets the viewport
    return hr;
}

// A resolve made again for nothing: with the game's anti-aliasing the multisampled depth (R32F with
// FixAntialiasingDepth) is resolved into its texture after the opaque scene and again after the effects, with nothing
// drawn into either in between (Firelink's frame log, 2026-11-17): the second gives the same texture. A resolve (a
// StretchRect from a multisampled surface) the same as one made before, from the same surface into the same one with the
// same rectangles and filter, is left out while neither has been a render target, the depth buffer or a copy's target
// since. RemoteControl `swapoff 0x400` makes them all.
struct Resolve {
    IDirect3DSurface9* src = nullptr;
    IDirect3DSurface9* dst = nullptr;
    RECT s{}, d{};
    bool has_s = false, has_d = false;
    D3DTEXTUREFILTERTYPE filter = D3DTEXF_NONE;
};
Resolve g_resolves[4];
int g_resolve_next = 0;
bool g_resolve_logged = false;

void resolve_forget(IDirect3DSurface9* s) {
    if (!s) return;
    for (Resolve& r : g_resolves) {
        if (r.src == s || r.dst == s) r = Resolve{};
    }
}

bool resolve_same(const Resolve& r, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr,
                  D3DTEXTUREFILTERTYPE filter) {
    return r.src == src && r.dst == dst && r.filter == filter && r.has_s == (sr != nullptr) &&
           r.has_d == (dr != nullptr) && (!sr || std::memcmp(&r.s, sr, sizeof(RECT)) == 0) &&
           (!dr || std::memcmp(&r.d, dr, sizeof(RECT)) == 0);
}

void resolve_record(IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst, const RECT* dr,
                    D3DTEXTUREFILTERTYPE filter) {
    Resolve& r = g_resolves[g_resolve_next];
    g_resolve_next = (g_resolve_next + 1) % 4;
    r.src = src;
    r.dst = dst;
    r.has_s = sr != nullptr;
    r.has_d = dr != nullptr;
    if (sr) r.s = *sr;
    if (dr) r.d = *dr;
    r.filter = filter;
}

// A resolve made where it is used (RemoteControl `swapoff 0x1000` makes every resolve when asked). With the game's
// anti-aliasing the scene (R41, multisampled) is resolved into a texture of its own (T48 in Firelink's frame log,
// 2026-11-20) that one draw reads: the game's copy shader, drawing it whole into the scene texture the effects and the
// post-processing work on (T50), a full pass over the scene (0.07 ms at 4K on the RTX 3090). A resolve from a
// multisampled surface into a texture of the same size and format is held back until something needs it:
//  - the copy shader drawing that texture whole into a surface of the same size and format, nothing blended or
//    tested: the resolve goes into that surface instead and the draw is left out (the same pixels: a resolve, then an
//    exact copy). The texture is then owed the resolve while the multisampled surface keeps what it holds;
//  - anything else (the texture bound for reading, either surface drawn into or used by a StretchRect, another resolve
//    held back): the resolve is made as the game asked, first.
// The texture still owed when the multisampled surface is about to be drawn into again keeps what it held (stale).
// Were a stale texture ever read, the log says so and resolves are made as asked from then on.

HRESULT held_make(IDirect3DDevice9* dev, const Held& h) {
    const HRESULT hr = o_stretch(dev, h.src, h.has_s ? &h.s : nullptr, h.dst, h.has_d ? &h.d : nullptr, h.filter);
    if (SUCCEEDED(hr)) resolve_record(h.src, h.has_s ? &h.s : nullptr, h.dst, h.has_d ? &h.d : nullptr, h.filter);
    return hr;
}

// The held-back resolve made as the game asked (something else than the copy needs it).
void lazy_make(IDirect3DDevice9* dev) {
    if (!g_held.src) return;
    const Held h = g_held;
    g_held = Held{};
    HoldScore& score = hold_score(h.dst);
    if (score.misses < 1000000) ++score.misses;
    held_make(dev, h);
}

// The texture owed its resolve gets it (the multisampled surface still holds it).
void lazy_pay(IDirect3DDevice9* dev) {
    if (!g_owed.src) return;
    const Held h = g_owed;
    g_owed = Held{};
    held_make(dev, h);
}

void lazy_stale_read() {
    LOG_ERROR("Resolution: a texture was read whose resolve had gone into the copy's target instead (one frame may "
              "show an old picture there); resolves are made as asked from now on");
    g_stale = nullptr;
    g_stale_surf = nullptr;
    g_lazy_off = true;
}

// A surface about to be drawn into or written by a StretchRect.
void lazy_before_write(IDirect3DDevice9* dev, IDirect3DSurface9* s) {
    if (!s) return;
    if (s == g_held.src || s == g_held.dst) lazy_make(dev);
    if (s == g_owed.dst) {
        lazy_pay(dev);  // drawn over: what it should hold first
    } else if (s == g_owed.src) {
        g_stale = g_owed.tex;  // the resolve can no longer be made
        g_stale_surf = g_owed.dst;
        g_owed = Held{};
    }
    if (s == g_stale_surf) {
        g_stale = nullptr;
        g_stale_surf = nullptr;
    }
}

// A texture about to be bound for reading on a stage, or read by a StretchRect (stage -1).
void lazy_before_read(IDirect3DDevice9* dev, int stage, IDirect3DBaseTexture9* tex) {
    if (!tex) return;
    if (tex == g_held.tex && !(stage == 0 && g_copy_bound)) lazy_make(dev);  // the copy may be the next draw
    if (tex == g_owed.tex) lazy_pay(dev);
    if (tex == g_stale) lazy_stale_read();
}

// The resolve can wait: a whole multisampled surface not bound for drawing, into the whole first level of a
// render-target texture of its size and format.
bool lazy_can_hold(IDirect3DDevice9* dev, IDirect3DSurface9* src, const D3DSURFACE_DESC& sd, const RECT* sr,
                   IDirect3DSurface9* dst, const RECT* dr, Held* out) {
    if (g_lazy_off || (g_swap_off_mask & 0x1000)) return false;
    const HoldScore& score = hold_score(dst);
    if (score.misses > score.hits + 3) return false;
    D3DSURFACE_DESC dd{};
    if (FAILED(dst->GetDesc(&dd)) || dd.Width != sd.Width || dd.Height != sd.Height || dd.Format != sd.Format ||
        dd.MultiSampleType != D3DMULTISAMPLE_NONE || !(dd.Usage & D3DUSAGE_RENDERTARGET)) {
        return false;
    }
    const RECT whole{0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height)};
    if ((sr && std::memcmp(sr, &whole, sizeof(RECT)) != 0) || (dr && std::memcmp(dr, &whole, sizeof(RECT)) != 0)) {
        return false;
    }
    IDirect3DBaseTexture9* tex = container_of(dst);
    if (!tex) return false;
    for (DWORD i = 0; i < 4; ++i) {
        IDirect3DSurface9* rt = nullptr;
        if (SUCCEEDED(dev->GetRenderTarget(i, &rt)) && rt) {
            rt->Release();
            if (rt == src || rt == dst) return false;
        }
    }
    out->src = src;
    out->dst = dst;
    out->tex = tex;
    out->has_s = sr != nullptr;
    out->has_d = dr != nullptr;
    if (sr) out->s = *sr;
    if (dr) out->d = *dr;
    out->w = sd.Width;
    out->h = sd.Height;
    out->format = sd.Format;
    return true;
}

// hk_draw_up with the held-back texture on stage 0: true when the draw was the copy and the resolve went into its
// target instead (*hr its result). Otherwise the resolve is made as asked and the draw is left to the caller.
// Why the draw is not a copy of the whole held-back texture into a surface like it (null: it is). rt: render target 0.
const char* lazy_not_copy(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride,
                          IDirect3DSurface9* rt) {
    if (!g_copy_bound) return "not the copy shader";
    if ((type != D3DPT_TRIANGLEFAN && type != D3DPT_TRIANGLESTRIP) || count != 2 || stride < 8 || !data) {
        return "not a quad";
    }
    D3DSURFACE_DESC d{};
    if (!rt || FAILED(rt->GetDesc(&d)) || d.Width != g_held.w || d.Height != g_held.h || d.Format != g_held.format ||
        d.MultiSampleType != D3DMULTISAMPLE_NONE || rt == g_held.src || rt == g_held.dst) {
        return "another size or format";
    }
    for (DWORD i = 1; i < 4; ++i) {
        IDirect3DSurface9* more = nullptr;
        if (SUCCEEDED(dev->GetRenderTarget(i, &more)) && more) {
            more->Release();
            return "more render targets";
        }
    }
    D3DVIEWPORT9 vp{};
    if (FAILED(dev->GetViewport(&vp)) || vp.X != 0 || vp.Y != 0 || vp.Width != g_held.w || vp.Height != g_held.h) {
        return "a smaller viewport";
    }
    // Nothing blended, tested or converted: every channel written as read.
    DWORD v = 1;
    if (FAILED(dev->GetRenderState(D3DRS_ALPHABLENDENABLE, &v)) || v) return "blended";
    if (FAILED(dev->GetRenderState(D3DRS_ALPHATESTENABLE, &v)) || v) return "alpha test";
    if (FAILED(dev->GetRenderState(D3DRS_SRGBWRITEENABLE, &v)) || v) return "sRGB write";
    if (FAILED(dev->GetSamplerState(0, D3DSAMP_SRGBTEXTURE, &v)) || v) return "sRGB read";
    if (FAILED(dev->GetRenderState(D3DRS_COLORWRITEENABLE, &v)) || (v & 0xF) != 0xF) return "channels masked";
    if (SUCCEEDED(dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &v)) && v) {
        RECT sc{};
        if (FAILED(dev->GetScissorRect(&sc)) || sc.left > 0 || sc.top > 0 || sc.right < static_cast<LONG>(g_held.w) ||
            sc.bottom < static_cast<LONG>(g_held.h)) {
            return "a smaller scissor rectangle";
        }
    }
    IDirect3DSurface9* ds = nullptr;
    if (SUCCEEDED(dev->GetDepthStencilSurface(&ds)) && ds) {
        ds->Release();
        DWORD z = 1, stencil = 1;
        if (FAILED(dev->GetRenderState(D3DRS_ZENABLE, &z)) || z ||
            FAILED(dev->GetRenderState(D3DRS_STENCILENABLE, &stencil)) || stencil) {
            return "depth or stencil test";
        }
    }
    // The quad covers the target from corner to corner (pixel coordinates with the half-pixel offset first).
    const auto* bytes = static_cast<const BYTE*>(data);
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (UINT k = 0; k < 4; ++k) {
        const float* p = reinterpret_cast<const float*>(bytes + k * stride);
        x0 = (std::min)(x0, p[0]);
        x1 = (std::max)(x1, p[0]);
        y0 = (std::min)(y0, p[1]);
        y1 = (std::max)(y1, p[1]);
    }
    if (x0 != -0.5f || y0 != -0.5f || x1 != static_cast<float>(g_held.w) - 0.5f ||
        y1 != static_cast<float>(g_held.h) - 0.5f) {
        return "not the whole target";
    }
    return nullptr;
}

// hk_draw_up with the held-back texture on stage 0: true when the draw was the copy and the resolve went into its
// target instead (*hr its result). Otherwise the resolve is made as asked and the draw is left to the caller.
bool lazy_copy(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT count, const void* data, UINT stride, HRESULT* hr) {
    IDirect3DSurface9* rt = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &rt))) rt = nullptr;
    const char* why = lazy_not_copy(dev, type, count, data, stride, rt);
    if (why) {
        if (rt) rt->Release();
        if (g_copy_bound && !g_lazy_why_logged) {
            g_lazy_why_logged = true;
            LOG_INFO("Resolution: a held-back resolve made as asked (the copy reading it: %s)", why);
        }
        lazy_make(dev);
        return false;
    }
    const Held h = g_held;
    g_held = Held{};
    *hr = o_stretch(dev, h.src, h.has_s ? &h.s : nullptr, rt, nullptr, h.filter);
    rt->Release();
    if (FAILED(*hr)) {
        held_make(dev, h);
        return false;
    }
    resolve_forget(rt);
    g_owed = h;
    HoldScore& score = hold_score(h.dst);
    if (score.hits < 1000000) ++score.hits;
    if (!g_lazy_logged) {
        g_lazy_logged = true;
        LOG_INFO("Resolution: the anti-aliased scene is resolved straight into the texture the game copied it into "
                 "(the copy left out)");
    }
    return true;
}

// A StretchRect: into the scene or its copy, the copy no longer equals it; the scene (the texture the camera blur draws
// into, the scene's size) copied whole into a texture of its size and format is recorded (10-bit scene only).
void scopy_note(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                const RECT* dr) {
    if (g_dof_direct && (src == g_scopy.scene || src == g_blur_src_surf || src == g_scopy.copy || dst == g_scopy.scene ||
                         dst == g_blur_src_surf || dst == g_scopy.copy)) {
        dof_repair(dev);  // as the game has them first
    }
    if (g_scopy.valid && (dst == g_scopy.scene || dst == g_scopy.copy)) g_scopy.valid = false;
    if (!g_scene_10bit || !g_blur_dst || src != g_blur_dst) return;
    D3DSURFACE_DESC sd{}, dd{};
    if (FAILED(src->GetDesc(&sd)) || FAILED(dst->GetDesc(&dd)) || sd.MultiSampleType != D3DMULTISAMPLE_NONE ||
        dd.Width != sd.Width || dd.Height != sd.Height || dd.Format != sd.Format) {
        return;
    }
    const RECT whole{0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height)};
    if ((sr && std::memcmp(sr, &whole, sizeof(RECT)) != 0) || (dr && std::memcmp(dr, &whole, sizeof(RECT)) != 0)) return;
    IDirect3DBaseTexture9* st = container_of(src);
    IDirect3DBaseTexture9* dt = container_of(dst);
    if (!st || !dt) return;
    g_scopy.scene = src;
    g_scopy.scene_tex = st;
    g_scopy.copy = dst;
    g_scopy.copy_tex = dt;
    g_scopy.valid = true;
}

// A frame whose depth of field went straight into the scene, where something other than the camera blur then reads
// or draws into the scene, its copy or the depth of field's output (the game skipped the camera blur that frame, or
// does something else between them; seen once, 2.7 s after a load, 2026-11-20): the targets are made what the game
// would have, first: the depth of field's result (now in the scene) into its own target, and the scene as it was
// before it back from the copy it was read from (when that copy is unchanged). The camera blur, if it still comes,
// then draws as the game's. More than 100 repairs in a session: the depth of field goes into its own target from then.
void dof_repair(IDirect3DDevice9* dev) {
    g_dof_direct = false;
    if (!g_blur_src_surf || !g_scopy.scene) return;
    const bool kept = g_dof_copy_kept && g_scopy.copy;
    g_dof_copy_kept = false;
    o_stretch(dev, g_scopy.scene, nullptr, g_blur_src_surf, nullptr, D3DTEXF_POINT);
    if (kept) o_stretch(dev, g_scopy.copy, nullptr, g_scopy.scene, nullptr, D3DTEXF_POINT);
    resolve_forget(g_scopy.scene);
    resolve_forget(g_blur_src_surf);
    const LONG n = ++g_dof_repairs;
    if (n == 1 || n == 100) {
        LOG_INFO("Resolution: a frame read the depth of field's targets after it went straight into the scene: both "
                 "made as the game has them (%ld so far%s)", n, kept ? "" : "; the scene's copy had changed");
    }
    if (n >= 100 && !g_dof_direct_off) {
        g_dof_direct_off = true;
        LOG_INFO("Resolution: the depth of field goes into its own target from now on (it needed putting right too often)");
    }
}

HRESULT WINAPI hk_stretch(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                          const RECT* dr, D3DTEXTUREFILTERTYPE filter) {
    if (src && dst && src != dst) scopy_note(dev, src, sr, dst, dr);
    if (src && src == g_dc_surf && !g_dc_off) {
        g_dc_off = true;
        LOG_ERROR("Resolution: the depth copy's colour target was read by a StretchRect (one frame may be wrong there); "
                  "its colour is written from now on");
    }
    if (g_held.src || g_owed.src || g_stale) {
        lazy_before_read(dev, -1, container_of(src));
        lazy_before_write(dev, dst);
    }
    if (src && dst && src != dst) {
        D3DSURFACE_DESC rd{};
        const bool resolve = SUCCEEDED(src->GetDesc(&rd)) && rd.MultiSampleType != D3DMULTISAMPLE_NONE;
        if (resolve && !(g_swap_off_mask & 0x400)) {
            for (const Resolve& r : g_resolves) {
                if (resolve_same(r, src, sr, dst, dr, filter)) {
                    if (!g_resolve_logged) {
                        g_resolve_logged = true;
                        LOG_INFO("Resolution: a resolve made again with nothing drawn into either surface since the "
                                 "last one is left out (the anti-aliased depth, after the effects)");
                    }
                    return D3D_OK;
                }
            }
        }
        resolve_forget(dst);  // its target holds something else from here
        if (resolve) {
            Held h;
            if (lazy_can_hold(dev, src, rd, sr, dst, dr, &h)) {
                h.filter = filter;
                lazy_make(dev);
                g_held = h;
                return D3D_OK;
            }
            const HRESULT hr = o_stretch(dev, src, sr, dst, dr, filter);
            if (SUCCEEDED(hr)) resolve_record(src, sr, dst, dr, filter);
            return hr;
        }
    }
    // The game's copy of its reflection target: made from ours (scaled down).
    if (src && g_refl.window && src == g_refl.game_surf && g_refl.surf && !sr) {
        return o_stretch(dev, g_refl.surf, nullptr, dst, dr, D3DTEXF_LINEAR);
    }
    D3DSURFACE_DESC sd{}, dd{};
    if (g_reduce_enabled && src && dst && g_frame_w > 0 && SUCCEEDED(src->GetDesc(&sd)) &&
        static_cast<int>(sd.Width) == g_frame_w && static_cast<int>(sd.Height) == g_frame_h &&
        SUCCEEDED(dst->GetDesc(&dd)) && (dd.Usage & D3DUSAGE_RENDERTARGET)) {
        const RECT s = sr ? *sr : RECT{0, 0, static_cast<LONG>(sd.Width), static_cast<LONG>(sd.Height)};
        RECT d = dr ? *dr : RECT{0, 0, static_cast<LONG>(dd.Width), static_cast<LONG>(dd.Height)};
        // FixAspect opens the game's 16:9 present blit to the whole target (aspect.cpp's stretch hook, which this one
        // is in front of): the same here first, so the average covers that rectangle (a taller screen than 16:9 at
        // RenderResolution = auto makes this blit a scale-down).
        if (dr) aspect_open_letterbox(dst, &d);
        const LONG sw = s.right - s.left, sh = s.bottom - s.top, dw = d.right - d.left, dh = d.bottom - d.top;
        // Only a scale-down (in one direction at least, in none up): a same-size copy stays the game's.
        if (dw > 0 && dh > 0 && sw >= dw && sh >= dh && (sw > dw || sh > dh)) {
            IDirect3DTexture9* tex = nullptr;
            if (SUCCEEDED(src->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void**>(&tex))) && tex &&
                reduce_ready(dev)) {
                const HRESULT hr = reduce_draw(dev, tex, sd, s, dst, d);
                tex->Release();
                if (SUCCEEDED(hr)) {
                    if (!g_reduce.logged) {
                        g_reduce.logged = true;
                        LOG_INFO("Resolution: the frame (%ldx%ld) is scaled down to the screen (%ldx%ld) as an exact "
                                 "average of the pixels each screen pixel covers, in linear light", sw, sh, dw, dh);
                    }
                    return hr;
                }
            } else if (tex) {
                tex->Release();
            }
        }
    }
    return o_stretch(dev, src, sr, dst, dr, filter);
}

using DrawPrimFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIdxFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawIdxUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT,
                                     const void*, UINT);
DrawPrimFn o_draw_prim = nullptr;
DrawIdxFn o_draw_idx = nullptr;
DrawIdxUPFn o_draw_idx_up = nullptr;

HRESULT WINAPI hk_draw_prim(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT start, UINT prims) {
    scopy_drawn(dev);
    return o_draw_prim(dev, type, start, prims);
}

HRESULT WINAPI hk_draw_idx(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, INT base, UINT min_index, UINT verts,
                           UINT start, UINT prims) {
    scopy_drawn(dev);
    return o_draw_idx(dev, type, base, min_index, verts, start, prims);
}

HRESULT WINAPI hk_draw_idx_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE type, UINT min_index, UINT verts, UINT prims,
                              const void* indices, D3DFORMAT index_format, const void* data, UINT stride) {
    scopy_drawn(dev);
    return o_draw_idx_up(dev, type, min_index, verts, prims, indices, index_format, data, stride);
}

void* patch_slot(void* object, int slot, void* replacement) {
    void** vtable = *reinterpret_cast<void***>(object);
    void* original = vtable[slot];
    if (original == replacement) return nullptr;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
    vtable[slot] = replacement;
    DWORD ignored = 0;
    VirtualProtect(&vtable[slot], sizeof(void*), old, &ignored);
    return original;
}

bool g_active = false;

}  // namespace

bool resolution_is_active() { return g_active; }

void resolution_frame_size(int* width, int* height) {
    *width = g_active ? g_frame_w : 0;
    *height = g_active ? g_frame_h : 0;
}

void resolution_hook_device(IDirect3DDevice9* dev) {
    if (!g_active || !dev) return;
    if (g_bypass_dsfix) {
        void* t = patch_slot(dev, 23, reinterpret_cast<void*>(&hk_create_texture));
        if (t && !o_create_texture) o_create_texture = reinterpret_cast<CreateTextureFn>(t);
    }
    void* p = patch_slot(dev, 106, reinterpret_cast<void*>(&hk_create_ps));
    if (p && !o_create_ps) o_create_ps = reinterpret_cast<CreatePSFn>(p);
    p = patch_slot(dev, 107, reinterpret_cast<void*>(&hk_set_ps));
    if (p && !o_set_ps) o_set_ps = reinterpret_cast<SetPSFn>(p);
    p = patch_slot(dev, 65, reinterpret_cast<void*>(&hk_set_texture));
    if (p && !o_set_texture) o_set_texture = reinterpret_cast<SetTextureFn>(p);
    p = patch_slot(dev, 83, reinterpret_cast<void*>(&hk_draw_up));
    if (p && !o_draw_up) o_draw_up = reinterpret_cast<DrawUPFn>(p);
    // The other draws only say whether they went into the scene (dof_direct's copy of it).
    p = patch_slot(dev, 81, reinterpret_cast<void*>(&hk_draw_prim));
    if (p && !o_draw_prim) o_draw_prim = reinterpret_cast<DrawPrimFn>(p);
    p = patch_slot(dev, 82, reinterpret_cast<void*>(&hk_draw_idx));
    if (p && !o_draw_idx) o_draw_idx = reinterpret_cast<DrawIdxFn>(p);
    p = patch_slot(dev, 84, reinterpret_cast<void*>(&hk_draw_idx_up));
    if (p && !o_draw_idx_up) o_draw_idx_up = reinterpret_cast<DrawIdxUPFn>(p);
    p = patch_slot(dev, 75, reinterpret_cast<void*>(&hk_set_scissor));
    if (p && !o_set_scissor) o_set_scissor = reinterpret_cast<SetScissorFn>(p);
    p = patch_slot(dev, 34, reinterpret_cast<void*>(&hk_stretch));
    if (p && !o_stretch) o_stretch = reinterpret_cast<StretchRectFn>(p);
    // The full-resolution effects (the hooks pass everything through while it is off).
    p = patch_slot(dev, 37, reinterpret_cast<void*>(&hk_set_rt));
    if (p && !o_set_rt) o_set_rt = reinterpret_cast<SetRTFn>(p);
    p = patch_slot(dev, 39, reinterpret_cast<void*>(&hk_set_ds));
    if (p && !o_set_ds) o_set_ds = reinterpret_cast<SetDSFn>(p);
    p = patch_slot(dev, 43, reinterpret_cast<void*>(&hk_clear));
    if (p && !o_clear) o_clear = reinterpret_cast<ClearFn>(p);
    p = patch_slot(dev, 47, reinterpret_cast<void*>(&hk_set_viewport));
    if (p && !o_set_viewport) o_set_viewport = reinterpret_cast<SetViewportFn>(p);
    // The effects' soft edges at the scene's depth (feather_code).
    p = patch_slot(dev, 91, reinterpret_cast<void*>(&hk_create_vs));
    if (p && !o_create_vs) o_create_vs = reinterpret_cast<CreateVSFn>(p);
    p = patch_slot(dev, 92, reinterpret_cast<void*>(&hk_set_vs));
    if (p && !o_set_vs) o_set_vs = reinterpret_cast<SetVSFn>(p);
    // The water's ripples: c164 follows our target while it is bound.
    if (g_water.mode) {
        p = patch_slot(dev, 109, reinterpret_cast<void*>(&hk_set_ps_const_water));
        if (p && !o_set_ps_const_water) o_set_ps_const_water = reinterpret_cast<WaterPsConstFn>(p);
    }
}

void resolution_set_fx_align(float qdx, float qdy, float fdx, float fdy) {
    g_align[0] = qdx;
    g_align[1] = qdy;
    g_align[2] = fdx;
    g_align[3] = fdy;
}

void resolution_set_effects(int mode) {
    g_fx_mode = mode < 0 ? 0 : (mode > 3 ? 3 : mode);
}

void resolution_set_swap_off_mask(int mask) { g_swap_off_mask = mask; }
void resolution_force_dof_repair(int frames) { InterlockedExchange(&g_dof_force_repair, frames); }

void resolution_set_present_reduce(bool on) {
    g_reduce_enabled = on;
    g_present_swap_enabled = on;
}

void resolution_set_smooth_dof(bool on) { g_swap_enabled = on; }
void resolution_force_dof_level(int level) { g_dof_force = level; }
void resolution_set_dof_strength(float strength) { g_dof_strength[0] = strength; }
void resolution_near_dump() { InterlockedExchange(&g_near_dump, 1); }
void resolution_near_force(bool on) { InterlockedExchange(&g_near_force, on ? 1 : 0); }
void resolution_set_dof_resolution(int percent, bool full) {
    g_dofhr_full = full ? 1 : 0;
    g_dofhr_pct = percent < 0 ? 0 : (percent > 400 ? 400 : percent);
}

void resolution_reset() {
    g_tex0 = nullptr;
    alpha_release();  // the default pool goes before a Reset; made again on the next use
    g_rt0_10bit = false;
    release_ptr(g_reduce.state);  // made again on the next use
    for (Resolve& r : g_resolves) r = Resolve{};
    g_held = Held{};
    g_owed = Held{};
    g_stale = nullptr;
    g_stale_surf = nullptr;
    for (HoldScore& h : g_hold_scores) h = HoldScore{};
    g_scopy = SceneCopy{};
    g_dc_surf = nullptr;
    g_blur_src = nullptr;
    g_blur_src_surf = nullptr;
    g_blur_dst = nullptr;
    g_dof_direct = false;
    g_dof_copy_kept = false;
    area2_release_targets();
    fx_release_target();          // the default pool goes before a Reset; made again on the next use
    dofhr_release_targets();
    fx_forget_sequence();
    water_release();
    water_forget();
    refl_release();
    refl_forget();
}

IDirect3DSurface9* resolution_reflection_source(IDirect3DSurface9* game_surface) {
    return (game_surface && game_surface == g_refl.game_surf && (g_refl.bound || g_refl.window) && g_refl.surf)
               ? g_refl.surf
               : game_surface;
}

void resolution_set_water(int mode) {
    g_water.mode = mode < 0 ? 0 : (mode > 2 ? 2 : mode);
}

namespace {
// fld qword ptr [0x011E7DE8] (0.8) in the lens flare's visibility function; the address operand is at +2.
constexpr uint32_t kSunScaleLoad = 0x00FD3A52;
constexpr uint8_t kSunScaleBytes[] = {0xDD, 0x05, 0xE8, 0x7D, 0x1E, 0x01};
constexpr double kSunScaleGame = 0.8;
constexpr int kQueryGetDataSlot = 7;  // IDirect3DQuery9::GetData (the game calls [vtable+0x1C])
double g_sun_scale = kSunScaleGame;   // read by the patched fld
double g_sun_probe = 1.0;             // how much larger the probe's count comes out than the game expects
double g_sun_dsfix = 1.0;             // DSfix's renderWidth x renderHeight / (1024 x 720)
bool g_sun_patched = false;
volatile LONG g_sun_checked = 0;
using QueryGetDataFn = HRESULT(WINAPI*)(IDirect3DQuery9*, void*, DWORD, DWORD);
QueryGetDataFn o_query_get_data = nullptr;

// The first occlusion count the game asks for: who asks the real query for it. DSfix 2.x passes the game's queries
// through, so the game itself asks; DSfix 3.0 (since 2026-10-09) wraps them and divides each count by its renderWidth x
// renderHeight / (1024 x 720), so the call comes from DSfix's module. With DSfix's division the probe's count already
// matches the game's expectation when DSfix makes the resolution, and comes out too small by that much when ours does.
void sun_check_caller(void* from) {
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(from), &caller);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&sun_check_caller), &self);
    if (caller && caller == self) {
        // Only in diagnostics builds: RemoteControl's or the profiler's query hook sits in front of this one.
        LOG_INFO("Sun and moon: another hook of this mod sits in front of the query; cannot tell whether DSfix corrects "
                 "the count itself (assuming it does not: the expected count is %.2f times the game's)", g_sun_probe);
        return;
    }
    // DSfix is DINPUT8.dll beside the game (the system's dinput8.dll, which DSfix loads too, never asks a query).
    wchar_t name[MAX_PATH] = L"?";
    if (caller) GetModuleFileNameW(caller, name, MAX_PATH);
    const wchar_t* slash = wcsrchr(name, L'\\');
    const wchar_t* base = slash ? slash + 1 : name;
    const bool divides = _wcsicmp(base, L"dinput8.dll") == 0;
    const double scale = kSunScaleGame * g_sun_probe / (divides ? g_sun_dsfix : 1.0);
    g_sun_scale = scale;
    if (divides) {
        LOG_INFO("Sun and moon: DSfix divides the lens flare's visibility count by %.2f itself (DSfix 3.0); the "
                 "expected count is now %.2f times the game's%s", g_sun_dsfix, scale / kSunScaleGame,
                 scale == kSunScaleGame ? " (unchanged: DSfix's correction is enough)" : "");
    } else {
        LOG_INFO("Sun and moon: the visibility count is read without DSfix's correction (by %ls); the expected count "
                 "is %.2f times the game's", base, scale / kSunScaleGame);
    }
}

HRESULT WINAPI hk_query_get_data(IDirect3DQuery9* q, void* data, DWORD size, DWORD flags) {
    void* from = _ReturnAddress();
    if (q->GetType() == D3DQUERYTYPE_OCCLUSION && InterlockedExchange(&g_sun_checked, 1) == 0) {
        sun_check_caller(from);
        // Decided: the original back, unless another hook has been put in front of this one since.
        if ((*reinterpret_cast<void***>(q))[kQueryGetDataSlot] == reinterpret_cast<void*>(&hk_query_get_data)) {
            patch_slot(q, kQueryGetDataSlot, reinterpret_cast<void*>(o_query_get_data));
        }
    }
    return o_query_get_data(q, data, size, flags);
}
}  // namespace

bool resolution_dsfix_sun(double probe_factor, double dsfix_factor) {
    if (probe_factor <= 0.0 || dsfix_factor <= 0.0) return false;
    auto* p = reinterpret_cast<uint8_t*>(kSunScaleLoad);
    if (std::memcmp(p, kSunScaleBytes, sizeof(kSunScaleBytes)) != 0) {
        LOG_ERROR("Sun and moon: the lens flare code at %08X does not match this build. Not patching.", kSunScaleLoad);
        return false;
    }
    g_sun_probe = probe_factor;
    g_sun_dsfix = dsfix_factor > 0.01 ? dsfix_factor : 1.0;  // DSfix 3.0's own floor
    g_sun_scale = kSunScaleGame * g_sun_probe;  // until the first count shows whether DSfix divides
    DWORD old = 0;
    if (!VirtualProtect(p + 2, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    const uint32_t addr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&g_sun_scale));
    std::memcpy(p + 2, &addr, 4);
    DWORD ignored = 0;
    VirtualProtect(p + 2, 4, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof(kSunScaleBytes));
    g_sun_patched = true;
    LOG_INFO("Sun and moon: the lens flare's visibility probe comes out %.2f times the game's size (DSfix's renderWidth "
             "x renderHeight is %.2f times 1024x720); checking whether DSfix corrects the count itself", g_sun_probe,
             g_sun_dsfix);
    return true;
}

void resolution_sun_hook_device(IDirect3DDevice9* dev) {
    if (!g_sun_patched || !dev || o_query_get_data) return;
    // A query of the real device shares its method table with the game's; DSfix's wrapper (if any) sits above.
    IDirect3DQuery9* q = nullptr;
    if (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q)) || !q) {
        LOG_INFO("Sun and moon: no occlusion query to look at; assuming DSfix leaves the counts alone");
        return;
    }
    void* original = patch_slot(q, kQueryGetDataSlot, reinterpret_cast<void*>(&hk_query_get_data));
    if (original) o_query_get_data = reinterpret_cast<QueryGetDataFn>(original);
    q->Release();
}

namespace {
// The water's ripples (ps_9c053ad3 and the other water shaders): a 512x360 screen-space buffer of the surface's
// normals (drawn first, T40 in RemoteControl's frame log) read back with taps one texel apart, the texel being
// DL_FREG_164 = c164 = (512, 360, 1/512, 1/360), set once a frame with the game's other globals (163..176).
constexpr int kSetPsConstSlot = 109;
WaterPsConstFn o_set_ps_const_dsfix_water = nullptr;
float g_water_size[4] = {};
volatile LONG g_water_logged = 0;

HRESULT WINAPI hk_set_ps_const_dsfix_water(IDirect3DDevice9* dev, UINT start, const float* data, UINT count) {
    if (data && start <= kWaterReg && kWaterReg < start + count && count <= 64) {
        const float* c = data + (kWaterReg - start) * 4;
        if (c[0] == 512.0f && c[1] == 360.0f && c[2] == 1.0f / 512 && c[3] == 1.0f / 360) {
            float copy[64 * 4];
            std::memcpy(copy, data, count * 4 * sizeof(float));
            std::memcpy(copy + (kWaterReg - start) * 4, g_water_size, sizeof(g_water_size));
            if (InterlockedExchange(&g_water_logged, 1) == 0) {
                LOG_INFO("Water: the ripples' texel (c164) set to DSfix's %gx%g in place of 512x360 (first frame)",
                         g_water_size[0], g_water_size[1]);
            }
            return o_set_ps_const_dsfix_water(dev, start, copy, count);
        }
    }
    return o_set_ps_const_dsfix_water(dev, start, data, count);
}
}  // namespace

void resolution_water_hook_device(IDirect3DDevice9* dev, int dof_override) {
    if (!dev || dof_override <= 0 || o_set_ps_const_dsfix_water) return;
    // DSfix's size for the game's 512x360 targets (getDofRes: the override's 16:9 width and its height).
    const UINT w = static_cast<UINT>(dof_override) * 16 / 9, h = static_cast<UINT>(dof_override);
    const float size[4] = {static_cast<float>(w), static_cast<float>(h), 1.0f / w, 1.0f / h};
    std::memcpy(g_water_size, size, sizeof(size));
    void* p = patch_slot(dev, kSetPsConstSlot, reinterpret_cast<void*>(&hk_set_ps_const_dsfix_water));
    if (p) {
        o_set_ps_const_dsfix_water = reinterpret_cast<WaterPsConstFn>(p);
        LOG_INFO("Water: DSfix's dofOverrideResolution %d makes the game's 512x360 targets %ux%u, the water's normals "
                 "among them; the ripples are read with that texel (DSfix 3.0 sets it itself: then nothing changes)",
                 dof_override, w, h);
    }
}

void resolution_bypass_dsfix(bool on) { g_bypass_dsfix = on; }

// HighPrecisionColor (the 10-bit mode, the default, is described at SceneAlpha above; this is the float mode, and the
// sites both use). The scene's colour targets are 8-bit (A8R8G8B8): every layer of fog, smoke or glow blended into
// them is rounded to 1/255, and the final composite then scales the scene (c56.z, 1.3 at Firelink) and grades it, so
// thin fog and dark gradients show bands, and a pulsing glow's halo shows rings that crawl as it pulses. These
// targets are made 16-bit float instead (A16B16G16R16F, by their format index in RenderTargetManImp's constructor:
// index 6 -> 15 of the game's format table at 0x10D3670), and the final composite dithers the result into the 8-bit
// frame. Found 2026-11-12 (texture creation follows the constructor's order; frame logs at Firelink, both with and
// without the game's multisampling): the scene's colour (descriptor at 0x100A999, the frame log's T11/T50), its copy
// for refraction (0x100AD38, T14/T53), the depth of field's output (0x100AE0A, T15/T54), the target the multisampled
// scene is resolved into (0x100A69D, T9/T48) and the multisampled scene itself (pushed at 0x100A5A7, R41). The packed
// depth (0x100AAF1, T12/T51, and its multisampled R42) stays 8-bit: its encoding relies on the 8-bit rounding.
// Our shaders that read the scene clamp it to 0..1 as the 8-bit targets did (area_reduce, dof_composite, hdr_coladj).
struct FormatSite {
    uint32_t at;     // the format index (imm32 of a mov, or imm8 of a push)
    uint32_t bytes;  // 4 or 1
};
constexpr FormatSite kSceneFormats[] = {
    {0x0100A9A7, 4}, {0x0100AD46, 4}, {0x0100AE18, 4}, {0x0100A6AB, 4}, {0x0100A5A8, 1},
};
constexpr uint32_t kFormatA8R8G8B8 = 6, kFormatA2R10G10B10 = 8, kFormatA16B16G16R16F = 15;
constexpr uint32_t kDofOutSite = 0x0100AE18;  // the depth of field's output: float in both modes (its alpha)
static int g_want_float_scene = 0;  // 1 float, 2 10-bit

// The format indexes into the sites: `scene` for the scene's own targets, `dof_out` for the depth of field's output.
static bool write_scene_formats(uint32_t scene, uint32_t dof_out) {
    for (const FormatSite& f : kSceneFormats) {
        auto* p = reinterpret_cast<uint8_t*>(f.at);
        DWORD old = 0;
        if (!VirtualProtect(p, f.bytes, PAGE_EXECUTE_READWRITE, &old)) return false;
        const uint32_t v = f.at == kDofOutSite ? dof_out : scene;
        std::memcpy(p, &v, f.bytes);
        DWORD ignored = 0;
        VirtualProtect(p, f.bytes, old, &ignored);
    }
    return true;
}

static bool patch_scene_formats() {
    for (const FormatSite& f : kSceneFormats) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(f.at), f.bytes);
        if (v != kFormatA8R8G8B8) {
            LOG_ERROR("HighPrecisionColor: the scene format at %08X is %u, not %u in this build. Not changing it.", f.at,
                      v, kFormatA8R8G8B8);
            return false;
        }
    }
    return write_scene_formats(g_want_float_scene == 2 ? kFormatA2R10G10B10 : kFormatA16B16G16R16F,
                               kFormatA16B16G16R16F);
}

void resolution_check_scene_format(IDirect3DDevice9* dev, int samples) {
    if (!g_scene_10bit || !dev) return;
    IDirect3D9* d3d = nullptr;
    D3DDEVICE_CREATION_PARAMETERS cp{};
    D3DDISPLAYMODE mode{};
    if (FAILED(dev->GetDirect3D(&d3d)) || !d3d) return;
    dev->GetCreationParameters(&cp);
    const D3DFORMAT adapter = SUCCEEDED(dev->GetDisplayMode(0, &mode)) && mode.Format != D3DFMT_UNKNOWN
                                  ? mode.Format
                                  : D3DFMT_X8R8G8B8;
    const auto msaa = static_cast<D3DMULTISAMPLE_TYPE>(samples >= 2 && samples <= 16 ? samples : 2);
    // A target the scene's draws can blend into, read back filtered, and multisample (the game's anti-aliasing).
    const auto can = [&](D3DFORMAT f) {
        return d3d->CheckDeviceFormat(cp.AdapterOrdinal, D3DDEVTYPE_HAL, adapter,
                                      D3DUSAGE_RENDERTARGET | D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING |
                                          D3DUSAGE_QUERY_FILTER,
                                      D3DRTYPE_TEXTURE, f) == D3D_OK &&
               d3d->CheckDeviceMultiSampleType(cp.AdapterOrdinal, D3DDEVTYPE_HAL, f, TRUE, msaa, nullptr) == D3D_OK &&
               d3d->CheckDeviceMultiSampleType(cp.AdapterOrdinal, D3DDEVTYPE_HAL, f, FALSE, msaa, nullptr) == D3D_OK;
    };
    const bool ten = can(D3DFMT_A2R10G10B10);
    const bool fl = !ten && can(D3DFMT_A16B16G16R16F);
    d3d->Release();
    if (ten) return;
    // Before the game makes its render targets (it does after the device exists).
    g_scene_10bit = false;
    if (fl) {
        write_scene_formats(kFormatA16B16G16R16F, kFormatA16B16G16R16F);
        LOG_ERROR("HighPrecisionColor: the graphics driver cannot blend into or multisample a 10-bit target here; the "
                  "scene's colour targets are 16-bit float instead (smooth too, about 10%% of the frame rate)");
        return;
    }
    write_scene_formats(kFormatA8R8G8B8, kFormatA8R8G8B8);
    g_float_scene = false;
    LOG_ERROR("HighPrecisionColor: the graphics driver can blend into neither a 10-bit nor a float target here; the "
              "scene stays 8-bit as in the game");
}

void resolution_set_high_precision_color(int mode) { g_want_float_scene = mode; }

// HighPrecisionOutput. The game's frame buffer, the target of the final composite (FRPG_Fil_HDR_ColAdj, ours with
// RenderResolution) and of the HUD, menus and subtitles drawn over it, is made in CoreGraphics' init (0xF90C30) from a
// descriptor whose format index comes from `mov ecx, 6` (A8R8G8B8 in the game's format table) at 0xF90D0C; ecx goes
// into the descriptor twice (+0x8C beside the frame's 1280x720, and +0xD4). The composite dithered the 10-bit scene
// into that 8-bit target (an ordered 4x4 dither of half an 8-bit step), and the 8-bit steps it leaves showed as a fine
// grid of lighter dots in dark places, more so on a display composed in HDR (user 2026-11-22: "little white dots",
// the Undead Asylum's opening; a pixel one step above its neighbours, every second pixel, where the dither's
// threshold falls). Index 8 makes it A2R10G10B10, the same 32 bits a pixel.
constexpr uint32_t kFrameFormatSite = 0x00F90D0C;  // B9 06 00 00 00: mov ecx, 6
static bool g_want_out10 = false;

void resolution_set_high_precision_output(bool want) { g_want_out10 = want; }
void resolution_set_dither_mode(int mode) { InterlockedExchange(&g_dither_mode, mode < 0 ? 0 : mode > 2 ? 2 : mode); }
bool resolution_output_10bit() { return g_out10; }
void resolution_output_8bit_back() {
    if (!g_out10 || g_out_back8) return;
    g_out_back8 = true;
    LOG_ERROR("HighPrecisionOutput: the screen could not get a 10-bit back buffer; the picture is dithered into 8 bits "
              "as before (the frame buffer stays 10-bit)");
}

static bool patch_frame_format() {
    auto* p = reinterpret_cast<uint8_t*>(kFrameFormatSite);
    uint32_t imm = 0;
    std::memcpy(&imm, p + 1, 4);
    if (p[0] != 0xB9 || imm != kFormatA8R8G8B8) {
        LOG_ERROR("HighPrecisionOutput: the frame buffer's format at %08X is %02X %u, not B9 %u in this build. Not "
                  "changing it.", kFrameFormatSite, p[0], imm, kFormatA8R8G8B8);
        return false;
    }
    DWORD old = 0;
    if (!VirtualProtect(p + 1, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    const uint32_t v = kFormatA2R10G10B10;
    std::memcpy(p + 1, &v, 4);
    DWORD ignored = 0;
    VirtualProtect(p + 1, 4, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), p, 5);
    return true;
}

bool resolution_install(int width, int height, bool scale_post) {
    g_scale_post = scale_post;
    if (width < 64 || height < 64 || width > 8192 || height > 8192) return false;
    for (const Imm& s : kSizes) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(s.at), 4);
        if (v != s.value) {
            LOG_ERROR("Resolution: the render target size at %08X is %u, not %u in this build. Not changing it.", s.at,
                      v, s.value);
            return false;
        }
    }
    for (const Imm& s : kSizes) {
        auto* p = reinterpret_cast<uint8_t*>(s.at);
        DWORD old = 0;
        if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
        const uint32_t v = scaled(s.value, width, height);
        std::memcpy(p, &v, 4);
        DWORD ignored = 0;
        VirtualProtect(p, 4, old, &ignored);
    }
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(0x0100A1E0), 0x19A1);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(0x00F90D60), 0x20);
    g_frame_w = static_cast<int>(scaled(1280, width, height));
    g_frame_h = static_cast<int>(scaled(720, width, height));
    g_render_w = static_cast<int>(scaled(1024, width, height));
    g_render_h = static_cast<int>(scaled(720, width, height));
    if (scale_post) g_fx_mode = 0;  // its effects target is already the scene's half size
    // Beside DSfix, frame.cpp has decided already (dsfix_smaa_on_scene: off only where DSfix's SMAA runs on this
    // scene). The post targets made beside DSfix's wrapper (g_bypass_dsfix, set after this) are no reason: this scene
    // with them gave the 8-bit scene's picture beside DSfix 3.0's FXAA and SSAO (2026-11-17).
    if (g_want_float_scene && !scale_post && patch_scene_formats()) {
        g_float_scene = true;
        g_scene_10bit = g_want_float_scene == 2;
        LOG_INFO("HighPrecisionColor: the scene's colour targets are %s (were 8-bit); the final picture is "
                 "dithered into the screen's 8 bits, so fog, smoke, glows and dark gradients fade without bands",
                 g_want_float_scene == 2 ? "10-bit" : "16-bit float");
        if (g_want_out10 && patch_frame_format()) {
            g_out10 = true;
            LOG_INFO("HighPrecisionOutput: the frame buffer is 10-bit and the screen gets 10 bits a channel; the "
                     "final picture's dither is a 10-bit step, too fine to see");
        }
    }
    g_active = true;
    if (scale_post) {
        LOG_INFO("Resolution: the 3D scene renders at %dx%d (was 1024x720); depth of field and glare at %dx%d and "
                 "%dx%d, bloom at %dx%d", width, height, width / 2, height / 2, width / 4, height / 4, width / 8,
                 height / 8);
    } else {
        LOG_INFO("Resolution: the 3D scene and the HUD render at %dx%d (were 1024x720 and 1280x720); depth of field, "
                 "glare and bloom keep their original sizes", width, height);
    }
    return true;
}
