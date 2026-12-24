#include "v100.h"
#include "remote.h"
#include "d3d.h"

#include "fpsu_buildcfg.h"

#if FPSU_DIAGNOSTICS

#include "camera.h"
#include "settingsmenu.h"
#include "stepup.h"
#include "snap.h"
#include "bullettrace.h"
#include "trace.h"
#include "frame.h"
#include "drawdist.h"
#include "foliage.h"
#include "footik.h"
#include "dxgipresent.h"
#include "limiter.h"
#include "profile.h"
#include "atoc.h"
#include "layout.h"
#include "menuscale.h"
#include "eventwaits.h"
#include "passcull.h"
#include "surfpool.h"
#include "d3dperf.h"
#include "phases.h"
#include "occl.h"
#include "inputcache.h"
#include "resolution.h"
#include "sfx.h"
#include "rendermath.h"
#include "watch.h"
#include "loadwatch.h"
#include "log.h"
#include "scanwatch.h"

#include <d3d9.h>

#include <intrin.h>

#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <algorithm>
#include <vector>

extern volatile int g_cmd_totals[6];

namespace {

// ---------------------------------------------------------------------------------------------------------------
// Device method slots (IDirect3DDevice9) and query slots (IDirect3DQuery9).
enum Slot {
    kPresent = 17, kCreateTexture = 23, kCreateRenderTarget = 28, kCreateDepth = 29, kGetRTData = 32,
    kStretchRect = 34, kColorFill = 35, kSetRenderTarget = 37, kSetDepth = 39, kClear = 43, kSetViewport = 47,
    kSetRenderState = 57, kSetTexture = 65, kSetScissor = 75, kDrawPrim = 81, kDrawIdxPrim = 82, kDrawPrimUP = 83,
    kDrawIdxPrimUP = 84, kCreateVS = 91, kSetVS = 92, kSetVSConstF = 94, kCreatePS = 106, kSetPS = 107, kSetPSConstF = 109,
    kCreateQuery = 118,
};
constexpr int kQueryIssue = 6, kQueryGetData = 7;

using PresentFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
using CreateTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
                                         IDirect3DTexture9**, HANDLE*);
using CreateSurfFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                      IDirect3DSurface9**, HANDLE*);
using GetRTDataFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, IDirect3DSurface9*);
using StretchRectFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                       const RECT*, D3DTEXTUREFILTERTYPE);
using ColorFillFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, D3DCOLOR);
using SetRenderTargetFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
using SetDepthFn = HRESULT(WINAPI*)(IDirect3DDevice9*, IDirect3DSurface9*);
using ClearFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
using SetViewportFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const D3DVIEWPORT9*);
using SetRenderStateFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD);
using SetTextureFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
using SetScissorFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*);
using DrawPrimFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
using DrawIdxPrimFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
using DrawPrimUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
using DrawIdxPrimUPFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*,
                                         D3DFORMAT, const void*, UINT);
using CreateShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const DWORD*, void**);
using SetShaderFn = HRESULT(WINAPI*)(IDirect3DDevice9*, void*);
using SetConstFFn = HRESULT(WINAPI*)(IDirect3DDevice9*, UINT, const float*, UINT);
using CreateQueryFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DQUERYTYPE, IDirect3DQuery9**);
using QueryIssueFn = HRESULT(WINAPI*)(IDirect3DQuery9*, DWORD);
using QueryGetDataFn = HRESULT(WINAPI*)(IDirect3DQuery9*, void*, DWORD, DWORD);

PresentFn o_present;
CreateTextureFn o_create_texture;
CreateSurfFn o_create_rt, o_create_depth;
GetRTDataFn o_get_rt_data;
StretchRectFn o_stretch;
ColorFillFn o_color_fill;
SetRenderTargetFn o_set_rt;
SetDepthFn o_set_depth;
ClearFn o_clear;
SetViewportFn o_set_viewport;
SetRenderStateFn o_set_rs;
SetTextureFn o_set_texture;
SetScissorFn o_set_scissor;
DrawPrimFn o_draw;
DrawIdxPrimFn o_draw_idx;
DrawPrimUPFn o_draw_up;
DrawIdxPrimUPFn o_draw_idx_up;
CreateShaderFn o_create_vs, o_create_ps;
SetShaderFn o_set_vs, o_set_ps;
SetConstFFn o_set_ps_const, o_set_vs_const;
CreateQueryFn o_create_query;
QueryIssueFn o_query_issue;
QueryGetDataFn o_query_get_data;

// D3DX from the game's own d3dx9_43.dll.
struct XBuffer {
    virtual HRESULT __stdcall QueryInterface(REFIID, void**) = 0;
    virtual ULONG __stdcall AddRef() = 0;
    virtual ULONG __stdcall Release() = 0;
    virtual void* __stdcall GetBufferPointer() = 0;
    virtual DWORD __stdcall GetBufferSize() = 0;
};
using SaveSurfaceFn = HRESULT(WINAPI*)(const wchar_t*, int, IDirect3DSurface9*, const PALETTEENTRY*, const RECT*);
using DisassembleFn = HRESULT(WINAPI*)(const DWORD*, BOOL, const char*, XBuffer**);
constexpr int kPng = 3;
SaveSurfaceFn x_save_surface;
DisassembleFn x_disassemble;

// ---------------------------------------------------------------------------------------------------------------
bool g_on = false;
wchar_t g_dir[MAX_PATH];
ULONGLONG g_t0 = 0;
std::mutex g_out_lock;

RemoteExtension g_extension = nullptr;  // remote_set_extension

void out(const char* fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(g_out_lock);
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\fpsu-remote.txt", g_dir);
    FILE* f = _wfopen(path, L"a");
    if (f) {
        std::fprintf(f, "%8.3f %s\n", (GetTickCount64() - g_t0) / 1000.0, line);
        std::fclose(f);
    }
}

std::wstring widen(const std::string& s) {
    std::wstring w;
    for (char c : s) w.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return w;
}

std::wstring shot_path(const std::string& name, const wchar_t* ext) {
    std::wstring dir = std::wstring(g_dir) + L"\\fpsu-shots";
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir + L"\\" + widen(name) + ext;
}

// ---------------------------------------------------------------------------------------------------------------
// Controller injection.
struct XState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
std::mutex g_pad_lock;
WORD g_pad_buttons = 0;
BYTE g_pad_lt = 0, g_pad_rt = 0;
ULONGLONG g_pad_until = 0;
SHORT g_stick[4] = {};
ULONGLONG g_stick_until = 0;
// `walkdir DX DZ MS [SIGN]`: the left stick held toward a world direction (x, z), turned into the follow camera's
// frame at every read (its right row at +0x10, its view row at +0x30), so the camera turning does not change it.
float g_walk[2] = {};
float g_walk_sign = 1.0f;
float g_walk_mag = 32000.0f;
// `walkto X Z MS`: walked toward the point (x, z) and let go within 0.12 m of it.
bool g_walk_to = false;
float g_walk_target[2] = {};
// `walkvia X1 Z1 X2 Z2 ... MS [MAG]`: walked through each point in turn without stopping (the next once within 0.6 m
// of it), let go within 0.12 m of the last. MAG: stick magnitude (32000 full, ~14000 walks).
float g_via[16][2] = {};
int g_via_count = 0, g_via_at = 0;
float g_via_mag = 32000.0f;
bool player_position(float* xyz);
DWORD g_packet = 0;

WORD parse_buttons(const std::string& s) {
    static const struct { const char* name; WORD bit; } names[] = {
        {"UP", 0x0001}, {"DOWN", 0x0002}, {"LEFT", 0x0004}, {"RIGHT", 0x0008}, {"START", 0x0010}, {"BACK", 0x0020},
        {"LS", 0x0040}, {"RS", 0x0080}, {"LB", 0x0100}, {"RB", 0x0200}, {"A", 0x1000}, {"B", 0x2000},
        {"X", 0x4000}, {"Y", 0x8000},
    };
    WORD bits = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find('+', i);
        if (j == std::string::npos) j = s.size();
        std::string part = s.substr(i, j - i);
        for (auto& c : part) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
        for (const auto& n : names) {
            if (part == n.name) bits |= n.bit;
        }
        i = j + 1;
    }
    return bits;
}

// ---------------------------------------------------------------------------------------------------------------
// Resource and shader names.
struct Res {
    int id;
    char kind;  // 'T' texture, 'R' render target surface, 'D' depth surface
    UINT w, h;
    D3DFORMAT fmt;
    DWORD usage;
};
std::mutex g_res_lock;
std::unordered_map<void*, Res> g_res;
std::unordered_map<void*, std::string> g_shaders;
std::unordered_map<void*, int> g_queries;
int g_next_res = 1, g_next_query = 1;

const char* fmt_name(D3DFORMAT f, char* buf) {
    switch (f) {
        case D3DFMT_A8R8G8B8: return "A8R8G8B8";
        case D3DFMT_X8R8G8B8: return "X8R8G8B8";
        case D3DFMT_R5G6B5: return "R5G6B5";
        case D3DFMT_A2R10G10B10: return "A2R10G10B10";
        case D3DFMT_A2B10G10R10: return "A2B10G10R10";
        case D3DFMT_A16B16G16R16F: return "RGBA16F";
        case D3DFMT_A32B32G32R32F: return "RGBA32F";
        case D3DFMT_R16F: return "R16F";
        case D3DFMT_G16R16F: return "RG16F";
        case D3DFMT_R32F: return "R32F";
        case D3DFMT_G32R32F: return "RG32F";
        case D3DFMT_A16B16G16R16: return "RGBA16";
        case D3DFMT_G16R16: return "RG16";
        case D3DFMT_D24S8: return "D24S8";
        case D3DFMT_D24X8: return "D24X8";
        case D3DFMT_D16: return "D16";
        case D3DFMT_D32: return "D32";
        case D3DFMT_A8: return "A8";
        case D3DFMT_L8: return "L8";
        default: break;
    }
    const DWORD v = static_cast<DWORD>(f);
    if (v > 0xFFFF) {
        std::snprintf(buf, 16, "'%c%c%c%c'", static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF),
                      static_cast<char>((v >> 16) & 0xFF), static_cast<char>((v >> 24) & 0xFF));
    } else {
        std::snprintf(buf, 16, "fmt%lu", v);
    }
    return buf;
}

std::string res_text(void* p) {
    if (!p) return "null";
    char buf[96], fb[16];
    {
        std::lock_guard<std::mutex> lock(g_res_lock);
        auto it = g_res.find(p);
        if (it != g_res.end()) {
            std::snprintf(buf, sizeof(buf), "%c%d(%ux%u %s)", it->second.kind, it->second.id, it->second.w,
                          it->second.h, fmt_name(it->second.fmt, fb));
            return buf;
        }
    }
    std::snprintf(buf, sizeof(buf), "%p", p);
    return buf;
}

// A surface: the render target texture it belongs to, else the surface itself, else its size and format.
const GUID kIidTexture = {0x85c31227, 0x3de5, 0x4f00, {0x9b, 0x3a, 0xf1, 0x1a, 0xc3, 0x8c, 0x18, 0xb5}};

std::string surface_text(IDirect3DSurface9* s) {
    if (!s) return "null";
    bool known;
    {
        std::lock_guard<std::mutex> lock(g_res_lock);
        known = g_res.count(s) != 0;
    }
    if (!known) {
        IDirect3DTexture9* tex = nullptr;
        if (SUCCEEDED(s->GetContainer(kIidTexture, reinterpret_cast<void**>(&tex))) && tex) {
            std::string t = res_text(tex);
            tex->Release();
            if (t.size() && t[0] == 'T') return t;
        }
        D3DSURFACE_DESC d{};
        char buf[96], fb[16];
        if (SUCCEEDED(s->GetDesc(&d))) {
            std::snprintf(buf, sizeof(buf), "surf(%ux%u %s)", d.Width, d.Height, fmt_name(d.Format, fb));
            return buf;
        }
    }
    return res_text(s);
}

std::string texture_text(IDirect3DBaseTexture9* t) {
    if (!t) return "null";
    std::string known = res_text(t);
    if (known.size() && known[0] == 'T') return known;
    if (t->GetType() == D3DRTYPE_TEXTURE) {
        D3DSURFACE_DESC d{};
        char buf[96], fb[16];
        if (SUCCEEDED(static_cast<IDirect3DTexture9*>(t)->GetLevelDesc(0, &d))) {
            std::snprintf(buf, sizeof(buf), "tex(%ux%u %s %lu mips)", d.Width, d.Height, fmt_name(d.Format, fb),
                          static_cast<unsigned long>(t->GetLevelCount()));
            return buf;
        }
    } else if (t->GetType() == D3DRTYPE_CUBETEXTURE) {
        return "cube";
    }
    return "tex?";
}

std::string shader_name(void* sh) {
    if (!sh) return "none";
    std::lock_guard<std::mutex> lock(g_res_lock);
    auto it = g_shaders.find(sh);
    return it != g_shaders.end() ? it->second : "unknown";
}

std::unordered_map<std::string, int> g_made;  // shader creations by name (name_shader)
bool g_shader_dumps = true;
int g_made_fresh = 0, g_made_again = 0;
ULONGLONG g_made_next = 0;

void name_shader(const DWORD* code, void* shader, const char* prefix) {
    if (!code || !shader) return;
    size_t n = 1;
    while (n < 65536 && code[n] != 0x0000FFFF) ++n;
    uint64_t h = 1469598103934665603ULL;
    const auto* b = reinterpret_cast<const uint8_t*>(code);
    for (size_t i = 0; i < (n + 1) * 4; ++i) h = (h ^ b[i]) * 1099511628211ULL;
    char name[40];
    std::snprintf(name, sizeof(name), "%s_%08x", prefix, static_cast<unsigned>(h ^ (h >> 32)));
    {
        // Shader creations, new and again (the same bytecode made before), summed every 10 s: whether the game makes
        // the same shaders again as map parts stream in (each one a driver compile).
        char line[160] = "";
        {
            std::lock_guard<std::mutex> lock(g_res_lock);
            g_shaders[shader] = name;
            int& n = g_made[name];
            if (n++) {
                ++g_made_again;
            } else {
                ++g_made_fresh;
            }
            const ULONGLONG now = GetTickCount64();
            if (!g_made_next) g_made_next = now + 10000;
            if (now >= g_made_next) {
                std::snprintf(line, sizeof(line), "[shaders] last 10 s: %d new, %d made again (same bytecode as one "
                              "made before); %u distinct so far", g_made_fresh, g_made_again,
                              static_cast<unsigned>(g_made.size()));
                g_made_fresh = g_made_again = 0;
                g_made_next = now + 10000;
            }
        }
        if (line[0]) LOG_INFO("%s", line);
    }
    if (!g_shader_dumps) return;
    std::wstring dir = std::wstring(g_dir) + L"\\fpsu-shaders";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\" + widen(name) + L".txt";
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    {
        // The bytecode too (fpsu-shaders\NAME.bin), for matching a shader in release code.
        // Its whole length: comment blocks skipped (a debug comment can hold the end token's value). The name keeps
        // the first count above, so names stay as they were.
        size_t full = 1;
        while (full < 65536 && code[full] != 0x0000FFFF) {
            full += (code[full] & 0xFFFF) == 0xFFFE ? 1 + ((code[full] >> 16) & 0x7FFF) : 1;
        }
        const std::wstring bin = dir + L"\\" + widen(name) + L".bin";
        FILE* fb = _wfopen(bin.c_str(), L"wb");
        if (fb) {
            std::fwrite(code, 4, full + 1, fb);
            std::fclose(fb);
        }
    }
    XBuffer* text = nullptr;
    if (x_disassemble && SUCCEEDED(x_disassemble(code, FALSE, nullptr, &text)) && text) {
        FILE* f = _wfopen(path.c_str(), L"wb");
        if (f) {
            std::fwrite(text->GetBufferPointer(), 1, std::strlen(static_cast<const char*>(text->GetBufferPointer())),
                        f);
            std::fclose(f);
        }
        text->Release();
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Frame capture.
volatile bool g_capturing = false;
volatile bool g_frame_requested = false;
std::string g_frame_name, g_shot_name, g_dump_name;
volatile bool g_shot_requested = false, g_dump_requested = false;
// shotfb NAME: the frame as the game hands it to the back buffer (the source of its last StretchRect), at the frame
// buffer's own size: the picture before the scale to the window.
volatile bool g_shotfb_requested = false;
volatile bool g_passdump_requested = false;
std::string g_passdump_name;
std::string g_shotfb_name;
// `lostquery SECS [device] [raw]`: what a lost display device does to the game's own visibility queries (queryguard.h).
// Alone: the render thread, after a frame, calls the "lost" callback of each and SECS later the "reset" one, with the device
// as it was. The list is the renderer's (+0xA48 to +0xA4C). `device`: for SECS the device says it needs a reset and every
// Reset fails, as when a display is lost; then one goes through (the game's own way, 0x584EC0 and 0x584F10). `raw`: the
// game's own callbacks are put back first, as without the guard.
uintptr_t g_query_renderer = 0;  // seen as the game makes its queries (0x590C7A returns there)
volatile LONG g_lost_req = 0;    // seconds
volatile LONG g_lost_device_req = 0;
ULONGLONG g_lost_until = 0;
ULONGLONG g_device_until = 0;    // the device plays lost until then
bool g_device_back = false;      // ... and has to be reset once after it
int g_device_failed = 0;
volatile LONG g_query_frames = 0;  // log occlusion query results for this many more frames
// frameocc NAME: a frame log whose indexed draws each count their visible samples (an occlusion query around each; the
// counts are read back at Present, waiting, and listed at the end of the log as "occ K samples N").
volatile bool g_occ_requested = false;
bool g_occ = false;
std::vector<IDirect3DQuery9*> g_occ_q;
std::mutex g_frame_lock;
std::string g_frame;
int g_frame_line = 0;

void cap(const char* fmt, ...) {
    if (!g_capturing) return;
    char line[1600];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lock(g_frame_lock);
    char head[32];
    std::snprintf(head, sizeof(head), "%5d %5lu ", ++g_frame_line, GetCurrentThreadId());
    g_frame += head;
    g_frame.append(line, n > 0 && n < static_cast<int>(sizeof(line)) ? n : std::strlen(line));
    g_frame += '\n';
}

void save_surface_png(IDirect3DDevice9* dev, IDirect3DSurface9* src, const std::wstring& path) {
    D3DSURFACE_DESC d{};
    if (FAILED(src->GetDesc(&d))) return;
    IDirect3DSurface9* sys = nullptr;
    if (FAILED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, nullptr)) ||
        !sys) {
        out("  could not make a %ux%u copy", d.Width, d.Height);
        return;
    }
    HRESULT hr = o_get_rt_data ? o_get_rt_data(dev, src, sys) : dev->GetRenderTargetData(src, sys);
    const bool bmp = path.size() > 4 && path.compare(path.size() - 4, 4, L".bmp") == 0;
    const bool dds = path.size() > 4 && path.compare(path.size() - 4, 4, L".dds") == 0;  // keeps the format's bits
    if (SUCCEEDED(hr) && x_save_surface) {
        hr = x_save_surface(path.c_str(), bmp ? 0 : (dds ? 4 : kPng), sys, nullptr, nullptr);
    }
    sys->Release();
    if (FAILED(hr)) out("  saving failed, hr 0x%08lX", static_cast<unsigned long>(hr));
}

void save_backbuffer(IDirect3DDevice9* dev, const std::string& name) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) {
        out("shot %s: no back buffer", name.c_str());
        return;
    }
    save_surface_png(dev, bb, shot_path(name, L".bmp"));
    // A back buffer above 8 bits (HighPrecisionOutput) also as DDS, all its bits.
    D3DSURFACE_DESC d{};
    if (SUCCEEDED(bb->GetDesc(&d)) && d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_X8R8G8B8) {
        save_surface_png(dev, bb, shot_path(name, L".dds"));
    }
    bb->Release();
    out("shot %s: saved", name.c_str());
}

// Small, quick pictures: the back buffer scaled down on the GPU first (bursts of these show motion).
std::string g_snap_name;
volatile LONG g_snap_left = 0;
volatile LONG g_snap_index = 0;
ULONGLONG g_snap_next = 0;
DWORD g_snap_interval = 100;
UINT g_snap_width = 640;
IDirect3DSurface9* g_snap_rt = nullptr;
UINT g_snap_w = 0, g_snap_h = 0;

void snap(IDirect3DDevice9* dev) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC d{};
    bb->GetDesc(&d);
    const UINT w = g_snap_width, h = d.Width ? d.Height * w / d.Width : 0;
    if (g_snap_rt && (g_snap_w != w || g_snap_h != h)) {
        g_snap_rt->Release();
        g_snap_rt = nullptr;
    }
    if (!g_snap_rt && o_create_rt) {
        o_create_rt(dev, w, h, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_snap_rt, nullptr);
        g_snap_w = w;
        g_snap_h = h;
    }
    if (g_snap_rt && o_stretch && SUCCEEDED(o_stretch(dev, bb, nullptr, g_snap_rt, nullptr, D3DTEXF_LINEAR))) {
        char tag[48];
        std::snprintf(tag, sizeof(tag), "-%03ld", static_cast<long>(g_snap_index));
        save_surface_png(dev, g_snap_rt, shot_path(g_snap_name + tag, L".bmp"));
    }
    bb->Release();
}

// snapring NAME N [W]: the next N frames copied (scaled to W wide) into a ring of render targets in video memory, a
// cheap copy per frame, so the frame rate stays what it is; saved as NAME-000.bmp.. once all are taken (the stall
// comes after), with NAME-times.txt (ms since the first). Frame-by-frame looks at motion at high frame rates (the
// Hellkite's landing, 2026-11-20).
std::string g_ring_name;
std::vector<IDirect3DSurface9*> g_ring;
std::vector<double> g_ring_ms;
volatile LONG g_ring_left = 0;
UINT g_ring_width = 640;
LONG g_ring_n = 0;

void ring_tick(IDirect3DDevice9* dev) {
    IDirect3DSurface9* bb = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) return;
    D3DSURFACE_DESC d{};
    bb->GetDesc(&d);
    const UINT w = g_ring_width, h = d.Width ? d.Height * w / d.Width : 0;
    const LONG i = g_ring_n - g_ring_left;
    if (static_cast<LONG>(g_ring.size()) <= i) g_ring.resize(i + 1, nullptr);
    if (!g_ring[i]) dev->CreateRenderTarget(w, h, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_ring[i], nullptr);
    if (g_ring[i]) dev->StretchRect(bb, nullptr, g_ring[i], nullptr, D3DTEXF_LINEAR);
    LARGE_INTEGER now{}, f{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&f);
    g_ring_ms.push_back(1000.0 * static_cast<double>(now.QuadPart) / static_cast<double>(f.QuadPart));
    bb->Release();
    if (InterlockedDecrement(&g_ring_left) > 0) return;
    std::string times;
    for (LONG k = 0; k < static_cast<LONG>(g_ring.size()); ++k) {
        if (!g_ring[k]) continue;
        char tag[48];
        std::snprintf(tag, sizeof(tag), "-%03ld", static_cast<long>(k));
        save_surface_png(dev, g_ring[k], shot_path(g_ring_name + tag, L".bmp"));
        g_ring[k]->Release();
        g_ring[k] = nullptr;
        char line[48];
        std::snprintf(line, sizeof(line), "%.3f\n",
                      k < static_cast<LONG>(g_ring_ms.size()) ? g_ring_ms[k] - g_ring_ms[0] : 0.0);
        times += line;
    }
    if (FILE* fp = _wfopen(shot_path(g_ring_name + "-times", L".txt").c_str(), L"wb")) {
        std::fwrite(times.data(), 1, times.size(), fp);
        std::fclose(fp);
    }
    g_ring.clear();
    g_ring_ms.clear();
    out("snapring %s: saved %ld frames", g_ring_name.c_str(), static_cast<long>(g_ring_n));
}

// One render target texture saved every so often (rtseq): its own picture, without lighting or the HUD.
std::string g_seq_name;
int g_seq_id = 0;
volatile LONG g_seq_left = 0;
LONG g_seq_index = 0;
ULONGLONG g_seq_next = 0;
DWORD g_seq_interval = 33;

void seq_tick(IDirect3DDevice9* dev) {
    IDirect3DTexture9* tex = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_res_lock);
        for (const auto& kv : g_res) {
            if (kv.second.kind == 'T' && kv.second.id == g_seq_id) {
                tex = static_cast<IDirect3DTexture9*>(kv.first);
                tex->AddRef();
                break;
            }
        }
    }
    if (!tex) {
        out("rtseq: no T%d", g_seq_id);
        g_seq_left = 0;
        return;
    }
    IDirect3DSurface9* s = nullptr;
    if (SUCCEEDED(tex->GetSurfaceLevel(0, &s)) && s) {
        char tag[48];
        std::snprintf(tag, sizeof(tag), "-%03ld", static_cast<long>(g_seq_index));
        save_surface_png(dev, s, shot_path(g_seq_name + tag, L".bmp"));
        s->Release();
    }
    tex->Release();
}

// rtdump NAME [ID]: every render target texture (or only T<ID>), 8-bit ones as BMP, others as DDS (all their bits).
int g_dump_id = -1;

void dump_targets(IDirect3DDevice9* dev, const std::string& name) {
    // A reference each while the list is locked: a texture leaves the list only on its last Release.
    std::vector<std::pair<IDirect3DTexture9*, Res>> list;
    {
        std::lock_guard<std::mutex> lock(g_res_lock);
        for (const auto& kv : g_res) {
            if (kv.second.kind == 'T' && (kv.second.usage & D3DUSAGE_RENDERTARGET) &&
                (g_dump_id < 0 || kv.second.id == g_dump_id)) {
                auto* t = static_cast<IDirect3DTexture9*>(kv.first);
                t->AddRef();
                list.emplace_back(t, kv.second);
            }
        }
    }
    int saved = 0;
    for (const auto& kv : list) {
        IDirect3DSurface9* s = nullptr;
        if (SUCCEEDED(kv.first->GetSurfaceLevel(0, &s)) && s) {
            char tag[32];
            std::snprintf(tag, sizeof(tag), "-T%d", kv.second.id);
            D3DSURFACE_DESC sd{};
            const bool eight = SUCCEEDED(s->GetDesc(&sd)) &&
                               (sd.Format == D3DFMT_A8R8G8B8 || sd.Format == D3DFMT_X8R8G8B8);
            save_surface_png(dev, s, shot_path(name + tag, eight ? L".bmp" : L".dds"));
            s->Release();
            ++saved;
        }
        kv.first->Release();
    }
    out("rtdump %s: %d render target textures", name.c_str(), saved);
}

void write_frame() {
    std::string text;
    {
        std::lock_guard<std::mutex> lock(g_frame_lock);
        text.swap(g_frame);
        g_frame_line = 0;
    }
    FILE* f = _wfopen(shot_path(g_frame_name, L".txt").c_str(), L"wb");
    if (f) {
        std::fwrite(text.data(), 1, text.size(), f);
        std::fclose(f);
    }
    out("frame %s: %zu bytes", g_frame_name.c_str(), text.size());
}

// ---------------------------------------------------------------------------------------------------------------
// RemoteControl `gputime N`: the GPU's time for each pass of the next N frames (a pass = the draws between two changes
// of render target 0), from timestamp queries issued at each change and at Present, read back a few frames later
// without waiting; then the frame's passes in order with their average time, draws and target, in the log.
struct GtMark {
    IDirect3DQuery9* q;
    std::string label;  // the target the pass after this mark draws into
    int draws;          // draws in the pass before this mark
};
struct GtFrame {
    IDirect3DQuery9* disjoint = nullptr;
    IDirect3DQuery9* freq = nullptr;
    std::vector<GtMark> marks;
    int ab_window = -1;  // `ab`: the window this frame was drawn in (-1 none, or settling)
};
volatile LONG g_gt_request = 0;  // RemoteControl's ask (frames), taken at the next Present
volatile LONG g_gt_left = 0;   // frames still to record
bool g_gt_recording = false;   // this frame (render thread)
int g_gt_draws = 0;
GtFrame g_gt_cur;
std::vector<GtFrame> g_gt_pending;
struct GtSum {
    double ms = 0;
    long draws = 0;
    int frames = 0;
    std::string label;
};
std::vector<GtSum> g_gt_sum;   // by the pass's index in the frame
double g_gt_total_ms = 0;
int g_gt_done = 0, g_gt_frames = 0;
std::vector<IDirect3DQuery9*> g_gt_pool;

// RemoteControl `ab SECONDS ROUNDS A|B` (A/B measurements): command A, then command B, each for SECONDS, ROUNDS times
// (0: until `ab off`); the first second of each window is left out (shaders made, the picture settled). The GPU's time
// of every frame is recorded as gputime does (frames tagged with their window), and the log gets each window's GPU
// time per frame, frame rate and the player's position, then each side's averages and the passes that differ (every
// 10 rounds when ROUNDS is 0). Only windows the player spent in the world without moving (under 0.25 m) and without
// touching the controls (a turned camera changes the view too) count, so a test on the Steam Deck
// (RemoteControlStartup) needs nothing but putting the Deck down where the view should be measured.
// Render thread, except the request (poll thread, under g_ab_lock).
bool player_position(float* xyz);
volatile LONG g_input_tick = 0;  // GetTickCount() when a controller last read anything but rest (remote_pad)
struct AbSide {
    double gpu_ms = 0;
    long gpu_frames = 0;
    double fps_sum = 0;
    int windows = 0;
    std::vector<GtSum> pass;
};
struct AbWin {
    double ms = 0;
    long frames = 0;
    std::vector<GtSum> pass;
    double fps = 0;
    bool ended = false, still = false, folded = false;
};
struct Ab {
    bool on = false;
    double secs = 10;
    int rounds = 0;
    std::string cmd[2];
    int window = -1;
    ULONGLONG start = 0, settle = 0;
    long presents = 0;
    bool player = false;     // the player was there at every frame of the window so far
    bool touched = false;    // the controls were used in the window
    float at[3] = {};        // where the window started
    float moved = 0;         // the farthest from there so far (m)
    std::vector<AbWin> win;  // by window
    AbSide side[2];
    double pair_diff = 0, pair_a = 0;  // neighbouring counted windows (one view): sum of B - A, of A
    int pairs = 0;
};
Ab g_ab;
std::mutex g_ab_lock;
bool g_ab_requested = false;
Ab g_ab_request;  // `ab` / `ab off` (on = false), taken at the next Present
std::mutex g_queue_lock;
std::vector<std::string> g_queue;  // commands for the poll thread (remote_queue, `ab`)

void queue_command(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_queue_lock);
    g_queue.push_back(line);
}

// A window that has ended, into its side's sums when it counts (once; its pass sums freed).
void ab_fold(int w) {
    if (w < 0 || w >= static_cast<int>(g_ab.win.size())) return;
    AbWin& x = g_ab.win[w];
    if (!x.ended || x.folded) return;
    x.folded = true;
    if (x.still && x.frames && w > 0) {
        const AbWin& y = g_ab.win[w - 1];
        if (y.folded && y.still && y.frames) {
            const double here = x.ms / x.frames, before = y.ms / y.frames;
            g_ab.pair_diff += (w & 1) ? here - before : before - here;
            g_ab.pair_a += (w & 1) ? before : here;
            ++g_ab.pairs;
        }
    }
    if (x.still && x.frames) {
        AbSide& s = g_ab.side[w & 1];
        s.gpu_ms += x.ms;
        s.gpu_frames += x.frames;
        s.fps_sum += x.fps;
        ++s.windows;
        if (s.pass.size() < x.pass.size()) s.pass.resize(x.pass.size());
        for (size_t i = 0; i < x.pass.size(); ++i) {
            s.pass[i].ms += x.pass[i].ms;
            s.pass[i].draws += x.pass[i].draws;
            s.pass[i].frames += x.pass[i].frames;
            if (s.pass[i].label.empty()) s.pass[i].label = x.pass[i].label;
        }
    }
    std::vector<GtSum>().swap(x.pass);
}

void ab_summary(const char* when) {
    const AbSide* s = g_ab.side;
    double ms[2] = {}, fps[2] = {};
    for (int k = 0; k < 2; ++k) {
        ms[k] = s[k].gpu_frames ? s[k].gpu_ms / s[k].gpu_frames : 0.0;
        fps[k] = s[k].windows ? s[k].fps_sum / s[k].windows : 0.0;
        LOG_INFO("ab %s: %s \"%s\": GPU %.3f ms a frame (%ld frames), %.1f FPS (%d windows standing still)", when,
                 k ? "B" : "A", g_ab.cmd[k].c_str(), ms[k], s[k].gpu_frames, fps[k], s[k].windows);
    }
    if (g_ab.pairs) {
        const double d = g_ab.pair_diff / g_ab.pairs, a = g_ab.pair_a / g_ab.pairs;
        LOG_INFO("ab %s: B - A in neighbouring windows (the same view): GPU %+.3f ms a frame (%+.1f%%) over %d pairs",
                 when, d, a > 0 ? 100.0 * d / a : 0.0, g_ab.pairs);
    }
    if (ms[0] > 0 && ms[1] > 0) {
        LOG_INFO("ab %s: B - A: GPU %+.3f ms a frame (%+.1f%%), %+.1f FPS", when, ms[1] - ms[0],
                 100.0 * (ms[1] - ms[0]) / ms[0], fps[1] - fps[0]);
        out("ab %s: A %.3f ms %.1f FPS, B %.3f ms %.1f FPS (B - A %+.3f ms)", when, ms[0], fps[0], ms[1], fps[1],
            ms[1] - ms[0]);
    }
    const size_t n = s[0].pass.size() < s[1].pass.size() ? s[0].pass.size() : s[1].pass.size();
    for (size_t i = 0; i < n; ++i) {
        const GtSum& a = s[0].pass[i];
        const GtSum& b = s[1].pass[i];
        if (!a.frames || !b.frames) continue;
        const double ma = a.ms / a.frames, mb = b.ms / b.frames;
        if (std::fabs(mb - ma) < 0.02) continue;
        LOG_INFO("ab %s: pass #%zu %.3f -> %.3f ms (%ld / %ld draws) %s", when, i, ma, mb, a.draws / a.frames,
                 b.draws / b.frames, a.label.c_str());
    }
}

void ab_end_window(ULONGLONG now) {
    const int w = g_ab.window;
    if (w < 0) return;
    const int k = w & 1;
    if (g_ab.win.size() <= static_cast<size_t>(w)) g_ab.win.resize(w + 1);
    AbWin& x = g_ab.win[w];
    const double secs = now > g_ab.settle ? static_cast<double>(now - g_ab.settle) / 1000.0 : 0.0;
    x.fps = secs > 0.1 ? static_cast<double>(g_ab.presents) / secs : 0.0;
    const LONG input = g_input_tick;
    g_ab.touched = g_ab.touched || (input != 0 && static_cast<LONG>(input - static_cast<LONG>(g_ab.start)) >= 0);
    x.still = g_ab.player && g_ab.moved < 0.25f && !g_ab.touched;
    x.ended = true;
    LOG_INFO("ab window %d %s \"%s\": GPU %.3f ms a frame (%ld frames), %.1f FPS%s at %.1f %.1f %.1f", w, k ? "B" : "A",
             g_ab.cmd[k].c_str(), x.frames ? x.ms / x.frames : 0.0, x.frames, x.fps,
             !g_ab.player       ? " (not in the world, not counted)"
             : g_ab.moved >= 0.25f ? " (moved, not counted)"
             : g_ab.touched        ? " (controls used, not counted)"
                                   : "",
             g_ab.at[0], g_ab.at[1], g_ab.at[2]);
    ab_fold(w - 1);  // its last frames are read back by now
}

// At Present (render thread): the request taken, windows switched, the player's stillness followed, the GPU's
// recording kept going.
void ab_present() {
    {
        std::lock_guard<std::mutex> lock(g_ab_lock);
        if (g_ab_requested) {
            g_ab_requested = false;
            if (g_ab.on) {
                ab_end_window(GetTickCount64());
                ab_fold(g_ab.window);
                ab_summary("stopped");
            }
            g_ab = g_ab_request;
            if (!g_ab.on) {
                g_gt_left = 0;
                g_gt_frames = 0;
            }
        }
    }
    if (!g_ab.on) return;
    const ULONGLONG now = GetTickCount64();
    float p[3];
    const bool here = player_position(p);
    if (g_ab.window < 0 || static_cast<double>(now - g_ab.start) >= g_ab.secs * 1000.0) {
        if (g_ab.window >= 0) ab_end_window(now);
        ++g_ab.window;
        if (g_ab.rounds > 0 && g_ab.window >= 2 * g_ab.rounds) {
            ab_fold(g_ab.window - 1);
            ab_summary("done");
            g_ab.on = false;
            g_gt_left = 0;
            g_gt_frames = 0;
            return;
        }
        if (g_ab.rounds == 0 && g_ab.window > 0 && g_ab.window % 20 == 0) ab_summary("so far");
        queue_command(g_ab.cmd[g_ab.window & 1]);
        g_ab.start = now;
        const double settle = g_ab.secs * 1000.0 / 4.0 < 1000.0 ? g_ab.secs * 1000.0 / 4.0 : 1000.0;
        g_ab.settle = now + static_cast<ULONGLONG>(settle);
        g_ab.presents = 0;
        g_ab.player = here;
        g_ab.touched = false;  // GetTickCount() is GetTickCount64()'s low half: input - (LONG)start compares them
        g_ab.moved = 0;
        if (here) std::memcpy(g_ab.at, p, sizeof(p));
        if (g_ab.win.size() <= static_cast<size_t>(g_ab.window)) g_ab.win.resize(g_ab.window + 1);
    } else if (!here) {
        g_ab.player = false;
    } else if (g_ab.player) {
        const float dx = p[0] - g_ab.at[0], dy = p[1] - g_ab.at[1], dz = p[2] - g_ab.at[2];
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (d > g_ab.moved) g_ab.moved = d;
    }
    if (now >= g_ab.settle) ++g_ab.presents;
    if (g_gt_left <= 0) g_gt_left = 1;
}

// A frame read back: its GPU time to its window.
void ab_frame(const GtFrame& f, const std::vector<UINT64>& t, UINT64 freq) {
    if (f.ab_window < 0 || t.size() < 2) return;
    if (g_ab.win.size() <= static_cast<size_t>(f.ab_window)) g_ab.win.resize(f.ab_window + 1);
    AbWin& x = g_ab.win[f.ab_window];
    if (x.folded) return;
    x.ms += static_cast<double>(t.back() - t.front()) * 1000.0 / static_cast<double>(freq);
    ++x.frames;
    for (size_t i = 0; i + 1 < f.marks.size(); ++i) {
        if (x.pass.size() <= i) x.pass.resize(i + 1);
        GtSum& q = x.pass[i];
        q.ms += static_cast<double>(t[i + 1] - t[i]) * 1000.0 / static_cast<double>(freq);
        q.draws += f.marks[i + 1].draws;
        ++q.frames;
        if (q.label.empty()) q.label = f.marks[i].label;
    }
}

IDirect3DQuery9* gt_query(IDirect3DDevice9* dev, D3DQUERYTYPE type) {
    IDirect3DQuery9* q = nullptr;
    if (type == D3DQUERYTYPE_TIMESTAMP && !g_gt_pool.empty()) {
        q = g_gt_pool.back();
        g_gt_pool.pop_back();
        return q;
    }
    if (FAILED(dev->CreateQuery(type, &q))) return nullptr;
    return q;
}

void gt_mark(IDirect3DDevice9* dev, const std::string& label) {
    IDirect3DQuery9* q = gt_query(dev, D3DQUERYTYPE_TIMESTAMP);
    if (!q) return;
    q->Issue(D3DISSUE_END);
    g_gt_cur.marks.push_back(GtMark{q, label, g_gt_draws});
    g_gt_draws = 0;
}

void gt_release(GtFrame& f) {
    for (GtMark& m : f.marks) g_gt_pool.push_back(m.q);
    if (f.disjoint) f.disjoint->Release();
    if (f.freq) f.freq->Release();
    f = GtFrame{};
}

void gt_report() {
    std::string out_text;
    char line[256];
    std::snprintf(line, sizeof(line), "gputime: %d frames, GPU %.3f ms a frame on average (passes of 0.02 ms or more):",
                  g_gt_done, g_gt_done ? g_gt_total_ms / g_gt_done : 0.0);
    LOG_INFO("%s", line);
    for (size_t i = 0; i < g_gt_sum.size(); ++i) {
        const GtSum& p = g_gt_sum[i];
        if (!p.frames) continue;
        const double ms = p.ms / p.frames;
        if (ms < 0.02) continue;
        LOG_INFO("gputime #%zu %.3f ms (%ld draws) %s", i, ms, p.draws / p.frames, p.label.c_str());
    }
    out("gputime: %d frames, %.3f ms a frame (passes in the log)", g_gt_done,
        g_gt_done ? g_gt_total_ms / g_gt_done : 0.0);
}

// At Present: close this frame's record, and read back the frames recorded before whose queries are done.
void gt_present(IDirect3DDevice9* dev) {
    if (g_gt_recording) {
        gt_mark(dev, "Present");
        if (g_gt_cur.disjoint) g_gt_cur.disjoint->Issue(D3DISSUE_END);
        if (g_gt_cur.freq) g_gt_cur.freq->Issue(D3DISSUE_END);
        g_gt_pending.push_back(std::move(g_gt_cur));
        g_gt_cur = GtFrame{};
        g_gt_recording = false;
    }
    for (size_t k = 0; k < g_gt_pending.size();) {
        GtFrame& f = g_gt_pending[k];
        BOOL disjoint = TRUE;
        UINT64 freq = 0;
        bool ready = f.disjoint && f.freq && f.disjoint->GetData(&disjoint, sizeof(disjoint), 0) == S_OK &&
                     f.freq->GetData(&freq, sizeof(freq), 0) == S_OK;
        std::vector<UINT64> t(f.marks.size(), 0);
        for (size_t i = 0; ready && i < f.marks.size(); ++i) {
            if (f.marks[i].q->GetData(&t[i], sizeof(UINT64), 0) != S_OK) ready = false;
        }
        if (!ready) {
            ++k;
            continue;
        }
        if (!disjoint && freq) {
            // Mark 0 starts the frame's first pass (at the frame's first target change).
            for (size_t i = 0; i + 1 < f.marks.size(); ++i) {
                if (g_gt_sum.size() <= i) g_gt_sum.resize(i + 1);
                GtSum& p = g_gt_sum[i];
                const double ms = static_cast<double>(t[i + 1] - t[i]) * 1000.0 / static_cast<double>(freq);
                p.ms += ms;
                p.draws += f.marks[i + 1].draws;
                ++p.frames;
                if (p.label.empty()) p.label = f.marks[i].label;
            }
            g_gt_total_ms += static_cast<double>(t.back() - t.front()) * 1000.0 / static_cast<double>(freq);
            ++g_gt_done;
            if (g_ab.on) ab_frame(f, t, freq);
        }
        gt_release(f);
        g_gt_pending.erase(g_gt_pending.begin() + static_cast<long>(k));
        if (g_gt_left <= 0 && g_gt_pending.empty() && !g_gt_recording && g_gt_frames > 0) {
            gt_report();
            g_gt_frames = 0;
        }
    }
    ab_present();
    const LONG asked = InterlockedExchange(&g_gt_request, 0);
    if (asked > 0) {
        g_gt_sum.clear();
        g_gt_total_ms = 0;
        g_gt_done = 0;
        g_gt_left = asked;
    }
    if (g_gt_left > 0) {
        InterlockedDecrement(&g_gt_left);
        g_gt_recording = true;
        g_gt_draws = 0;
        ++g_gt_frames;
        g_gt_cur.disjoint = gt_query(dev, D3DQUERYTYPE_TIMESTAMPDISJOINT);
        g_gt_cur.freq = gt_query(dev, D3DQUERYTYPE_TIMESTAMPFREQ);
        g_gt_cur.ab_window = g_ab.on && GetTickCount64() >= g_ab.settle ? g_ab.window : -1;
        if (g_gt_cur.disjoint) g_gt_cur.disjoint->Issue(D3DISSUE_BEGIN);
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Hooks.
bool safe_read(uintptr_t a, void* outp, size_t n);

void lost_query_each(int slot, bool call) {
    uint32_t from = 0, to = 0;
    if (!g_query_renderer || !safe_read(g_query_renderer + 0xA48, &from, 4) ||
        !safe_read(g_query_renderer + 0xA4C, &to, 4) || to < from || to - from > 65536) {
        out("lostquery: the list of the queries was not found (renderer %08X)", static_cast<unsigned>(g_query_renderer));
        return;
    }
    int all = 0, queries = 0, none = 0;
    for (uint32_t p = from; p + 4 <= to; p += 4) {
        uint32_t self = 0, vt = 0, fn = 0, object = 0, before = 0, after = 0;
        if (!safe_read(p, &self, 4) || !self || !safe_read(self, &vt, 4)) continue;
        ++all;
        if (vt != 0x010DA974 || !safe_read(self + 4, &object, 4) || !safe_read(object + 0x10, &before, 4)) continue;
        ++queries;
        after = before;
        if (call && safe_read(vt + slot * 4, &fn, 4) && fn) {
            reinterpret_cast<HRESULT(__thiscall*)(uint32_t)>(fn)(self);
            safe_read(object + 0x10, &after, 4);
        }
        if (!after) ++none;
        if (queries <= 12) {
            out("lostquery: query object %08X: its query %08X -> %08X", object, before, after);
        }
    }
    out("lostquery: %s: %d of the renderer's %d callbacks are queries, %d without one now",
        !call ? "as they are" : slot == 0 ? "lost" : "reset", queries, all, none);
}

void lost_query_frame() {
    if (const LONG secs = InterlockedExchange(&g_lost_req, 0)) {
        const ULONGLONG until = GetTickCount64() + static_cast<ULONGLONG>(secs) * 1000;
        if (InterlockedExchange(&g_lost_device_req, 0)) {
            lost_query_each(0, false);
            g_device_failed = 0;
            g_device_back = true;
            g_device_until = until;
        } else {
            g_lost_until = until;
            lost_query_each(0, true);
        }
    } else if (g_lost_until && GetTickCount64() >= g_lost_until) {
        g_lost_until = 0;
        lost_query_each(1, true);
    }
}

using TestLevelFn = HRESULT(WINAPI*)(IDirect3DDevice9*);
using ResetDeviceFn = HRESULT(WINAPI*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
TestLevelFn o_test_level;
ResetDeviceFn o_reset_device;

HRESULT WINAPI hk_test_level(IDirect3DDevice9* dev) {
    return g_device_back ? D3DERR_DEVICENOTRESET : o_test_level(dev);
}

HRESULT WINAPI hk_reset_device(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp) {
    if (g_device_back && GetTickCount64() < g_device_until) {
        if (g_device_failed++ == 0) {
            out("lostquery: the first Reset fails");
            lost_query_each(0, false);
        }
        return D3DERR_DEVICELOST;
    }
    if (g_snap_rt) {  // a surface of ours in the default pool would make every Reset fail
        g_snap_rt->Release();
        g_snap_rt = nullptr;
    }
    const HRESULT hr = o_reset_device(dev, pp);
    if (g_device_back) {
        g_device_back = false;
        out("lostquery: %d Reset(s) failed, the next one: %08X", g_device_failed, static_cast<unsigned>(hr));
    }
    return hr;
}

// The game's own callbacks back in their place (the guard's own are in there otherwise).
bool lost_query_raw() {
    const uint32_t own[2] = {0x00590CA0, 0x00590CC0};
    DWORD old = 0;
    void* slots = reinterpret_cast<void*>(0x010DA974);
    if (!VirtualProtect(slots, sizeof(own), PAGE_READWRITE, &old)) return false;
    std::memcpy(slots, own, sizeof(own));
    VirtualProtect(slots, sizeof(own), old, &old);
    return true;
}

HRESULT WINAPI hk_present(IDirect3DDevice9* dev, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
    if (g_capturing) {
        cap("Present");
        g_capturing = false;
        if (!g_occ_q.empty()) {
            const ULONGLONG until = GetTickCount64() + 3000;
            std::string list;
            for (size_t k = 0; k < g_occ_q.size(); ++k) {
                DWORD n = 0;
                HRESULT r = S_FALSE;
                while ((r = g_occ_q[k]->GetData(&n, sizeof(n), D3DGETDATA_FLUSH)) == S_FALSE && GetTickCount64() < until) {
                }
                char line[64];
                std::snprintf(line, sizeof(line), "occ %u samples %ld\n", static_cast<unsigned>(k),
                              r == S_OK ? static_cast<long>(n) : -1L);
                list += line;
                g_occ_q[k]->Release();
            }
            g_occ_q.clear();
            std::lock_guard<std::mutex> lock(g_frame_lock);
            g_frame += list;
        }
        g_occ = false;
        write_frame();
        save_backbuffer(dev, g_frame_name);
    }
    if (g_shot_requested) {
        g_shot_requested = false;
        save_backbuffer(dev, g_shot_name);
    }
    if (g_dump_requested) {
        g_dump_requested = false;
        dump_targets(dev, g_dump_name);
    }
    if (g_passdump_requested) {
        g_passdump_requested = false;
        IDirect3DSurface9* level = nullptr;
        IDirect3DTexture9* copy = passcull_copy();
        if (copy && SUCCEEDED(copy->GetSurfaceLevel(0, &level)) && level) {
            save_surface_png(dev, level, shot_path(g_passdump_name, L".bmp"));
            level->Release();
            out("passdump %s: saved (unused for %d frames)", g_passdump_name.c_str(), passcull_unused_frames());
        } else {
            out("passdump %s: no copy (unused for %d frames)", g_passdump_name.c_str(), passcull_unused_frames());
        }
    }
    if (g_query_frames > 0) InterlockedDecrement(&g_query_frames);
    lost_query_frame();
    if (g_seq_left > 0 && GetTickCount64() >= g_seq_next) {
        g_seq_next = GetTickCount64() + g_seq_interval;
        seq_tick(dev);
        ++g_seq_index;
        if (InterlockedDecrement(&g_seq_left) == 0) out("rtseq %s: done (%ld)", g_seq_name.c_str(), g_seq_index);
    }
    if (g_ring_left > 0) ring_tick(dev);
    if (g_snap_left > 0 && GetTickCount64() >= g_snap_next) {
        g_snap_next = GetTickCount64() + g_snap_interval;
        snap(dev);
        InterlockedIncrement(&g_snap_index);
        if (InterlockedDecrement(&g_snap_left) == 0) {
            out("snaps %s: done (%ld)", g_snap_name.c_str(), static_cast<long>(g_snap_index));
        }
    }
    gt_present(dev);
    const HRESULT hr = o_present(dev, a, b, w, r);
    if (g_frame_requested) {
        g_frame_requested = false;
        g_occ = g_occ_requested;
        g_occ_requested = false;
        g_capturing = true;
    }
    return hr;
}

// Game code return addresses on the current stack (the game's .text), for logging who made a call.
bool read_word(const uintptr_t* p, uintptr_t* v) {
    __try {
        *v = *p;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::string game_stack(const void* from, int want) {
    const uintptr_t* sp = static_cast<const uintptr_t*>(from);
    std::string st;
    char b[16];
    int found = 0;
    for (int i = 0; i < 400 && found < want; ++i) {
        uintptr_t a = 0;
        if (!read_word(sp + i, &a)) break;
        if (a >= 0x00401000 && a < 0x010CC000) {
            std::snprintf(b, sizeof(b), " %X", static_cast<unsigned>(a));
            st += b;
            ++found;
        }
    }
    return st;
}

// Tracked objects leave the list on their last Release (per class: a class's method table is shared).
using ReleaseFn = ULONG(WINAPI*)(IUnknown*);
struct ReleaseHook {
    void** vtable;
    ReleaseFn original;
};
ReleaseHook g_release[8];
volatile LONG g_release_count = 0;

ULONG WINAPI hk_release(IUnknown* o) {
    void** vt = *reinterpret_cast<void***>(o);
    ReleaseFn original = nullptr;
    for (LONG i = 0; i < g_release_count; ++i) {
        if (g_release[i].vtable == vt) {
            original = g_release[i].original;
            break;
        }
    }
    if (!original) return 1;
    const ULONG n = original(o);
    if (n == 0) {
        std::lock_guard<std::mutex> lock(g_res_lock);
        g_res.erase(o);
    }
    return n;
}

void hook_release(void* object) {
    void** vt = *reinterpret_cast<void***>(object);
    for (LONG i = 0; i < g_release_count; ++i) {
        if (g_release[i].vtable == vt) return;
    }
    if (g_release_count >= 8) return;
    // Publish the entry before the slot changes: other threads release objects of this class meanwhile.
    g_release[g_release_count].vtable = vt;
    g_release[g_release_count].original = reinterpret_cast<ReleaseFn>(vt[2]);
    InterlockedIncrement(&g_release_count);
    DWORD old = 0;
    if (VirtualProtect(&vt[2], sizeof(void*), PAGE_READWRITE, &old)) {
        vt[2] = reinterpret_cast<void*>(&hk_release);
        DWORD ignored = 0;
        VirtualProtect(&vt[2], sizeof(void*), old, &ignored);
    }
}

void track(void* p, char kind, UINT w, UINT h, D3DFORMAT f, DWORD usage, const char* what, void* caller) {
    int id;
    {
        std::lock_guard<std::mutex> lock(g_res_lock);
        id = g_next_res++;
        g_res[p] = Res{id, kind, w, h, f, usage};
        hook_release(p);
    }
    // Only the first creations are written out: a file write per frame (the game makes some surfaces every frame)
    // would slow the render thread being measured.
    if (id >= 400) {
        if (id == 400) out("create: later creations are not written out (counted in `surfpool`)");
        return;
    }
    char fb[16];
    const std::string st = game_stack(_AddressOfReturnAddress(), (w >= 2048 && w == h) || (w == 512 && h == 360) ? 28 : 6);
    out("create %c%d %s %ux%u %s usage 0x%lX caller %p game%s", kind, id, what, w, h, fmt_name(f, fb),
        static_cast<unsigned long>(usage), caller, st.c_str());
}

HRESULT WINAPI hk_create_texture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT f,
                                 D3DPOOL pool, IDirect3DTexture9** out_tex, HANDLE* shared) {
    const HRESULT hr = o_create_texture(dev, w, h, levels, usage, f, pool, out_tex, shared);
    if (SUCCEEDED(hr) && out_tex && *out_tex && (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) {
        track(*out_tex, 'T', w, h, f, usage, "texture", _ReturnAddress());
    }
    return hr;
}
HRESULT WINAPI hk_create_rt(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q,
                            BOOL lockable, IDirect3DSurface9** s, HANDLE* shared) {
    const HRESULT hr = o_create_rt(dev, w, h, f, ms, q, lockable, s, shared);
    if (SUCCEEDED(hr) && s && *s) track(*s, 'R', w, h, f, D3DUSAGE_RENDERTARGET, "surface", _ReturnAddress());
    return hr;
}
HRESULT WINAPI hk_create_depth(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT f, D3DMULTISAMPLE_TYPE ms, DWORD q,
                               BOOL discard, IDirect3DSurface9** s, HANDLE* shared) {
    const HRESULT hr = o_create_depth(dev, w, h, f, ms, q, discard, s, shared);
    if (SUCCEEDED(hr) && s && *s) {
        bool known;
        {
            std::lock_guard<std::mutex> lock(g_res_lock);
            known = g_res.count(*s) != 0;
        }
        if (!known) track(*s, 'D', w, h, f, D3DUSAGE_DEPTHSTENCIL, "depth", _ReturnAddress());
    }
    return hr;
}
HRESULT WINAPI hk_get_rt_data(IDirect3DDevice9* dev, IDirect3DSurface9* a, IDirect3DSurface9* b) {
    if (g_capturing) cap("GetRenderTargetData %s -> %s", surface_text(a).c_str(), surface_text(b).c_str());
    return o_get_rt_data(dev, a, b);
}
HRESULT WINAPI hk_stretch(IDirect3DDevice9* dev, IDirect3DSurface9* s, const RECT* sr, IDirect3DSurface9* d,
                          const RECT* dr, D3DTEXTUREFILTERTYPE f) {
    if (g_capturing) {
        char a[64] = "all", b[64] = "all";
        if (sr) std::snprintf(a, sizeof(a), "%ld,%ld-%ld,%ld", sr->left, sr->top, sr->right, sr->bottom);
        if (dr) std::snprintf(b, sizeof(b), "%ld,%ld-%ld,%ld", dr->left, dr->top, dr->right, dr->bottom);
        cap("StretchRect %s [%s] -> %s [%s] filter %d", surface_text(s).c_str(), a, surface_text(d).c_str(), b,
            static_cast<int>(f));
    }
    if (g_shotfb_requested && s && d) {
        IDirect3DSurface9* bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            if (bb == d) {
                g_shotfb_requested = false;
                D3DSURFACE_DESC sd{};
                s->GetDesc(&sd);
                save_surface_png(dev, s, shot_path(g_shotfb_name, L".bmp"));
                out("shotfb %s: saved %ux%u format %d", g_shotfb_name.c_str(), sd.Width, sd.Height,
                    static_cast<int>(sd.Format));
            }
            bb->Release();
        }
    }
    return o_stretch(dev, s, sr, d, dr, f);
}
HRESULT WINAPI hk_color_fill(IDirect3DDevice9* dev, IDirect3DSurface9* s, const RECT* r, D3DCOLOR c) {
    if (g_capturing) cap("ColorFill %s 0x%08lX", surface_text(s).c_str(), static_cast<unsigned long>(c));
    return o_color_fill(dev, s, r, c);
}
HRESULT WINAPI hk_set_rt(IDirect3DDevice9* dev, DWORD i, IDirect3DSurface9* s) {
    if (g_capturing) cap("SetRenderTarget %lu %s", static_cast<unsigned long>(i), surface_text(s).c_str());
    if (g_gt_recording && i == 0) gt_mark(dev, surface_text(s));
    return o_set_rt(dev, i, s);
}
HRESULT WINAPI hk_set_depth(IDirect3DDevice9* dev, IDirect3DSurface9* s) {
    if (g_capturing) cap("SetDepthStencil %s", surface_text(s).c_str());
    return o_set_depth(dev, s);
}
HRESULT WINAPI hk_clear(IDirect3DDevice9* dev, DWORD n, const D3DRECT* r, DWORD flags, D3DCOLOR c, float z,
                        DWORD st) {
    cap("Clear flags %lu color 0x%08lX z %g rects %lu", static_cast<unsigned long>(flags),
        static_cast<unsigned long>(c), z, static_cast<unsigned long>(n));
    return o_clear(dev, n, r, flags, c, z, st);
}
// The device that does the work when another mod (DSfix) hands the game a device of its own: frame logs then also say
// when its viewport or scissor rectangle at a draw is not what the game asked for (the wrapper changed it on the way).
IDirect3DDevice9* g_real_dev = nullptr;
D3DVIEWPORT9 g_asked_vp{};
RECT g_asked_sc{};
bool g_vp_told = false, g_sc_told = false;

void check_real_state() {
    if (!g_capturing || !g_real_dev) return;
    D3DVIEWPORT9 vp{};
    if (SUCCEEDED(g_real_dev->GetViewport(&vp)) &&
        (vp.X != g_asked_vp.X || vp.Y != g_asked_vp.Y || vp.Width != g_asked_vp.Width ||
         vp.Height != g_asked_vp.Height)) {
        if (!g_vp_told) {
            cap("  the device's viewport is %lu,%lu %lux%lu (asked %lu,%lu %lux%lu)", vp.X, vp.Y, vp.Width, vp.Height,
                g_asked_vp.X, g_asked_vp.Y, g_asked_vp.Width, g_asked_vp.Height);
            g_vp_told = true;
        }
    }
    RECT sc{};
    if (SUCCEEDED(g_real_dev->GetScissorRect(&sc)) &&
        (sc.left != g_asked_sc.left || sc.top != g_asked_sc.top || sc.right != g_asked_sc.right ||
         sc.bottom != g_asked_sc.bottom)) {
        if (!g_sc_told) {
            cap("  the device's scissor is %ld,%ld-%ld,%ld (asked %ld,%ld-%ld,%ld)", sc.left, sc.top, sc.right,
                sc.bottom, g_asked_sc.left, g_asked_sc.top, g_asked_sc.right, g_asked_sc.bottom);
            g_sc_told = true;
        }
    }
}

HRESULT WINAPI hk_set_viewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* v) {
    if (g_capturing && v) {
        cap("SetViewport %lu,%lu %lux%lu z %g-%g", v->X, v->Y, v->Width, v->Height, v->MinZ, v->MaxZ);
    }
    const HRESULT hr = o_set_viewport(dev, v);
    if (v) {
        g_asked_vp = *v;
        g_vp_told = false;
    }
    if (g_capturing && FAILED(hr)) cap("  SetViewport failed: 0x%08lX", static_cast<unsigned long>(hr));
    return hr;
}
HRESULT WINAPI hk_set_rs(IDirect3DDevice9* dev, D3DRENDERSTATETYPE s, DWORD v) {
    if (g_capturing) {
        switch (s) {
            case D3DRS_ZENABLE: case D3DRS_ZWRITEENABLE: case D3DRS_ALPHABLENDENABLE: case D3DRS_SRCBLEND:
            case D3DRS_DESTBLEND: case D3DRS_BLENDOP: case D3DRS_ALPHATESTENABLE: case D3DRS_ZFUNC:
            case D3DRS_COLORWRITEENABLE: case D3DRS_SRGBWRITEENABLE: case D3DRS_STENCILENABLE: case D3DRS_CULLMODE:
            case D3DRS_SCISSORTESTENABLE:
                cap("rs %d = %lu", static_cast<int>(s), static_cast<unsigned long>(v));
                break;
            default:
                break;
        }
    }
    return o_set_rs(dev, s, v);
}
HRESULT WINAPI hk_set_texture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* t) {
    if (g_capturing) cap("SetTexture %lu %s", static_cast<unsigned long>(stage), texture_text(t).c_str());
    return o_set_texture(dev, stage, t);
}
// In a frame capture: every sampler state the game sets (stage, state, value), for working out which of them change
// anything by the next draw.
using SetSamplerFn = HRESULT(WINAPI*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
SetSamplerFn o_set_sampler = nullptr;
HRESULT WINAPI hk_set_sampler(IDirect3DDevice9* dev, DWORD stage, D3DSAMPLERSTATETYPE type, DWORD value) {
    if (g_capturing) cap("SS %lu %d %lu", static_cast<unsigned long>(stage), static_cast<int>(type), static_cast<unsigned long>(value));
    return o_set_sampler(dev, stage, type, value);
}
HRESULT WINAPI hk_set_scissor(IDirect3DDevice9* dev, const RECT* r) {
    if (g_capturing && r) cap("SetScissor %ld,%ld-%ld,%ld", r->left, r->top, r->right, r->bottom);
    const HRESULT hr = o_set_scissor(dev, r);
    if (r) {
        g_asked_sc = *r;
        g_sc_told = false;
        if (g_real_dev) {
            RECT now{};
            if (SUCCEEDED(g_real_dev->GetScissorRect(&now)) &&
                (now.left != r->left || now.top != r->top || now.right != r->right || now.bottom != r->bottom)) {
                if (g_capturing) {
                    cap("  right after SetScissor the device has %ld,%ld-%ld,%ld", now.left, now.top, now.right,
                        now.bottom);
                }
            }
        }
    }
    return hr;
}
bool safe_read_any(uintptr_t a, void* outp, size_t n) {
    __try {
        std::memcpy(outp, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// vbwatch PS: while capturing, draws made with that pixel shader also log their first vertices (stream 0).
std::string g_vb_ps, g_cur_ps;

void log_vertices(IDirect3DDevice9* dev, UINT start, UINT verts) {
    IDirect3DVertexBuffer9* vb = nullptr;
    UINT offset = 0, stride = 0;
    if (FAILED(dev->GetStreamSource(0, &vb, &offset, &stride)) || !vb || !stride) {
        cap("  vb: none");
        if (vb) vb->Release();
        return;
    }
    D3DVERTEXBUFFER_DESC d{};
    vb->GetDesc(&d);
    void* p = nullptr;
    const UINT n = verts < 8 ? verts : 8;
    if (SUCCEEDED(vb->Lock(offset + start * stride, n * stride, &p, D3DLOCK_READONLY)) && p) {
        const float* f = static_cast<const float*>(p);
        const UINT nf = stride / 4;
        for (UINT v = 0; v < n; ++v) {
            std::string line;
            char b[32];
            for (UINT k = 0; k < nf && k < 12; ++k) {
                std::snprintf(b, sizeof(b), " %g", f[v * nf + k]);
                line += b;
            }
            cap("  v%u:%s", v, line.c_str());
        }
        vb->Unlock();
    } else {
        cap("  vb: lock failed (usage 0x%lX pool %d)", static_cast<unsigned long>(d.Usage), static_cast<int>(d.Pool));
    }
    vb->Release();
}

HRESULT WINAPI hk_draw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT start, UINT count) {
    cap("Draw type %d start %u prims %u", static_cast<int>(t), start, count);
    ++g_gt_draws;
    if (g_capturing && !g_vb_ps.empty() && g_cur_ps == g_vb_ps) log_vertices(dev, start, count * 3);
    return o_draw(dev, t, start, count);
}
HRESULT WINAPI hk_draw_idx(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT mn, UINT nv, UINT si, UINT pc) {
    IDirect3DQuery9* q = nullptr;
    if (g_capturing && g_occ && g_occ_q.size() < 20000 &&
        (FAILED(dev->CreateQuery(D3DQUERYTYPE_OCCLUSION, &q)) || !q || FAILED(q->Issue(D3DISSUE_BEGIN)))) {
        if (q) q->Release();
        q = nullptr;
    }
    if (q) {
        cap("DrawIndexed type %d verts %u prims %u occ %u", static_cast<int>(t), nv, pc,
            static_cast<unsigned>(g_occ_q.size()));
    } else {
        cap("DrawIndexed type %d verts %u prims %u", static_cast<int>(t), nv, pc);
    }
    ++g_gt_draws;
    const HRESULT hr = o_draw_idx(dev, t, base, mn, nv, si, pc);
    if (q) {
        q->Issue(D3DISSUE_END);
        g_occ_q.push_back(q);
    }
    check_real_state();
    return hr;
}
HRESULT WINAPI hk_draw_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT pc, const void* v, UINT stride) {
    ++g_gt_draws;
    if (g_shotfb_requested) {
        // The game's own last step in a window: a quad of the frame buffer (texture 0) drawn into the back buffer.
        IDirect3DSurface9* bb = nullptr;
        IDirect3DSurface9* rt = nullptr;
        IDirect3DBaseTexture9* tex = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb &&
            SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt == bb && SUCCEEDED(dev->GetTexture(0, &tex)) && tex &&
            tex->GetType() == D3DRTYPE_TEXTURE) {
            IDirect3DSurface9* level = nullptr;
            if (SUCCEEDED(static_cast<IDirect3DTexture9*>(tex)->GetSurfaceLevel(0, &level)) && level) {
                g_shotfb_requested = false;
                D3DSURFACE_DESC sd{};
                level->GetDesc(&sd);
                save_surface_png(dev, level, shot_path(g_shotfb_name, L".bmp"));
                out("shotfb %s: saved %ux%u format %d", g_shotfb_name.c_str(), sd.Width, sd.Height,
                    static_cast<int>(sd.Format));
                level->Release();
            }
        }
        if (tex) tex->Release();
        if (rt) rt->Release();
        if (bb) bb->Release();
    }
    if (g_capturing) {
        // Full-screen passes are usually a quad or triangle drawn from memory: show its first vertex.
        const float* f = static_cast<const float*>(v);
        if (f && stride >= 16) {
            cap("DrawUP type %d prims %u stride %u v0 %g %g %g %g", static_cast<int>(t), pc, stride, f[0], f[1], f[2],
                f[3]);
        } else {
            cap("DrawUP type %d prims %u stride %u", static_cast<int>(t), pc, stride);
        }
    }
    return o_draw_up(dev, t, pc, v, stride);
}
HRESULT WINAPI hk_draw_idx_up(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT mn, UINT nv, UINT pc, const void* idx,
                              D3DFORMAT ifmt, const void* v, UINT stride) {
    cap("DrawIndexedUP type %d verts %u prims %u stride %u", static_cast<int>(t), nv, pc, stride);
    ++g_gt_draws;
    return o_draw_idx_up(dev, t, mn, nv, pc, idx, ifmt, v, stride);
}
HRESULT WINAPI hk_create_vs(IDirect3DDevice9* dev, const DWORD* code, void** sh) {
    const HRESULT hr = o_create_vs(dev, code, sh);
    if (SUCCEEDED(hr) && sh) name_shader(code, *sh, "vs");
    return hr;
}
HRESULT WINAPI hk_create_ps(IDirect3DDevice9* dev, const DWORD* code, void** sh) {
    const HRESULT hr = o_create_ps(dev, code, sh);
    if (SUCCEEDED(hr) && sh) name_shader(code, *sh, "ps");
    return hr;
}
HRESULT WINAPI hk_set_vs(IDirect3DDevice9* dev, void* sh) {
    if (g_capturing) cap("SetVS %s", shader_name(sh).c_str());
    return o_set_vs(dev, sh);
}
HRESULT WINAPI hk_set_ps(IDirect3DDevice9* dev, void* sh) {
    if (g_capturing) {
        g_cur_ps = shader_name(sh);
        cap("SetPS %s", g_cur_ps.c_str());
    }
    return o_set_ps(dev, sh);
}
// scanval REG: at the watched shader's next upload of REG, find that float's bits in the game's writable memory.
volatile LONG g_scan_reg = -1;

void scan_value(const float* src) {
    uint32_t bits = 0;
    std::memcpy(&bits, src, 4);
    out("scanval: looking for %g (0x%08X), constant data at %p", *src, bits, src);
    MEMORY_BASIC_INFORMATION mbi{};
    uintptr_t a = 0x10000;
    int hits = 0;
    while (a < 0x7FFF0000 && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress), hi = lo + mbi.RegionSize;
        const bool rw = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                        (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
        if (rw) {
            for (uintptr_t q = lo; q + 4 <= hi && hits < 60; q += 4) {
                uint32_t w = 0;
                if (!safe_read_any(q, &w, 4)) break;
                if (w == bits && q != reinterpret_cast<uintptr_t>(src)) {
                    float n[8] = {};
                    safe_read_any(q - 16, n, 32);
                    out("  %08X: %g %g %g %g [%g] %g %g %g", static_cast<unsigned>(q), n[0], n[1], n[2], n[3], n[4],
                        n[5], n[6], n[7]);
                    ++hits;
                }
            }
        }
        a = hi;
    }
    out("scanval: %d places", hits);
}

// pscwatch NAME REG FRAMES [SPAN WMIN WMAX]: the first value the game gives pixel shader constant REG in each of FRAMES
// frames, with the time, written to NAME.psc ("ms frame x y z w") once done. For values computed on the CPU each frame
// (exposure). With SPAN WMIN WMAX: the first of REG..REG+SPAN-1 whose w is within WMIN..WMAX (one point light among
// several: c116-c118 hold each light's colour and radius).
struct PscRow {
    double ms;
    int frame;
    float v[4];
};
std::vector<PscRow> g_psc_rows;
std::string g_psc_name;
volatile LONG g_psc_reg = -1;
volatile LONG g_psc_left = 0;
LONG g_psc_span = 1;
float g_psc_wmin = -3.4e38f, g_psc_wmax = 3.4e38f;
int g_psc_last_frame = -1;

void psc_note(const float* v) {
    const int frame = g_cmd_totals[2];
    if (frame == g_psc_last_frame) return;
    g_psc_last_frame = frame;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    PscRow r{1000.0 * static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart), frame,
             {v[0], v[1], v[2], v[3]}};
    g_psc_rows.push_back(r);
    if (InterlockedDecrement(&g_psc_left) > 0) return;
    g_psc_reg = -1;
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\%hs.psc", g_dir, g_psc_name.c_str());
    FILE* f = _wfopen(path, L"wb");
    if (f) {
        for (const auto& row : g_psc_rows) {
            std::fprintf(f, "%.3f %d %.7g %.7g %.7g %.7g\n", row.ms, row.frame, row.v[0], row.v[1], row.v[2], row.v[3]);
        }
        std::fclose(f);
    }
    out("pscwatch %s done: %u frames", g_psc_name.c_str(), static_cast<unsigned>(g_psc_rows.size()));
    g_psc_rows.clear();
}

HRESULT WINAPI hk_set_ps_const(IDirect3DDevice9* dev, UINT start, const float* v, UINT count) {
    if (g_psc_left > 0 && v) {
        const LONG reg = g_psc_reg;
        for (LONG r = reg; reg >= 0 && r < reg + g_psc_span; ++r) {
            if (static_cast<UINT>(r) < start || static_cast<UINT>(r) >= start + count) continue;
            const float* p = v + (r - start) * 4;
            if (p[3] >= g_psc_wmin && p[3] <= g_psc_wmax) {
                psc_note(p);
                break;
            }
        }
    }
    if (g_scan_reg >= 0 && v && !g_vb_ps.empty() && g_cur_ps == g_vb_ps &&
        static_cast<UINT>(g_scan_reg) >= start && static_cast<UINT>(g_scan_reg) < start + count) {
        const LONG reg = g_scan_reg;
        g_scan_reg = -1;
        scan_value(v + (reg - start) * 4);
    }
    if (g_capturing && v) {
        std::string s;
        char b[96];
        for (UINT i = 0; i < count && i < 6; ++i) {
            std::snprintf(b, sizeof(b), " [%u] %g %g %g %g", start + i, v[i * 4], v[i * 4 + 1], v[i * 4 + 2],
                          v[i * 4 + 3]);
            s += b;
        }
        cap("PSConst %u+%u%s", start, count, s.c_str());
        if (!g_vb_ps.empty() && g_cur_ps == g_vb_ps) {
            // Who uploads the watched shader's constants: game code return addresses on the stack.
            const uintptr_t* sp = reinterpret_cast<const uintptr_t*>(_AddressOfReturnAddress());
            std::string st;
            char b[16];
            int found = 0;
            for (int i = 0; i < 160 && found < 12; ++i) {
                uintptr_t a = 0;
                if (!safe_read_any(reinterpret_cast<uintptr_t>(sp + i), &a, 4)) break;
                if (a >= 0x00401000 && a < 0x010CC000) {
                    std::snprintf(b, sizeof(b), " %X", static_cast<unsigned>(a));
                    st += b;
                    ++found;
                }
            }
            cap("  stack:%s", st.c_str());
        }
    }
    return o_set_ps_const(dev, start, v, count);
}
HRESULT WINAPI hk_set_vs_const(IDirect3DDevice9* dev, UINT start, const float* v, UINT count) {
    if (g_capturing && v) {
        std::string s;
        char b[96];
        for (UINT i = 0; i < count && i < 6; ++i) {
            std::snprintf(b, sizeof(b), " [%u] %g %g %g %g", start + i, v[i * 4], v[i * 4 + 1], v[i * 4 + 2],
                          v[i * 4 + 3]);
            s += b;
        }
        cap("VSConst %u+%u%s", start, count, s.c_str());
    }
    return o_set_vs_const(dev, start, v, count);
}
int query_id(IDirect3DQuery9* q) {
    std::lock_guard<std::mutex> lock(g_res_lock);
    auto it = g_queries.find(q);
    return it != g_queries.end() ? it->second : 0;
}
HRESULT WINAPI hk_query_issue(IDirect3DQuery9* q, DWORD flags) {
    if (g_capturing) cap("Query Q%d issue %s", query_id(q), (flags & D3DISSUE_BEGIN) ? "begin" : "end");
    return o_query_issue(q, flags);
}
// The caller's EDI at GetData (the lens flare code 0xFD3A20 keeps its LensFlareDrawEntity there).
volatile uint32_t g_query_edi = 0;

HRESULT WINAPI hk_query_get_data(IDirect3DQuery9* q, void* data, DWORD size, DWORD flags) {
    const uint32_t edi = g_query_edi;
    const HRESULT hr = o_query_get_data(q, data, size, flags);
    if (g_query_frames > 0 && reinterpret_cast<uintptr_t>(_ReturnAddress()) == 0x00FD3A52 && edi) {
        float wh[2] = {};
        uint32_t stored = 0;
        safe_read_any(edi + 0x40, &stored, 4);
        safe_read_any(edi + 0x60, wh, 8);
        out("lensflare %08X: result %ld hr 0x%08lX, stored %u, size %g x %g (expected %.0f px, kept below %.0f)",
            edi, hr == S_OK && data ? static_cast<long>(*static_cast<const DWORD*>(data)) : -1L,
            static_cast<unsigned long>(hr), stored, wh[1], wh[0], wh[0] * wh[1] * 0.8, wh[0] * wh[1] * 0.8 * 1.5);
    }
    if ((g_capturing || g_query_frames > 0) && hr == S_OK && data && size >= 4 && q->GetType() == D3DQUERYTYPE_OCCLUSION) {
        const unsigned long pixels = *static_cast<const DWORD*>(data);
        if (g_capturing) cap("Query Q%d result %lu pixels", query_id(q), pixels);
        if (g_query_frames > 0) out("query Q%d %lu pixels (caller %p)", query_id(q), pixels, _ReturnAddress());
    }
    return hr;
}
__declspec(naked) void hk_query_get_data_stub() {
    __asm {
        mov g_query_edi, edi
        jmp hk_query_get_data
    }
}

void* patch(void* object, int slot, void* replacement);
HRESULT WINAPI hk_create_query(IDirect3DDevice9* dev, D3DQUERYTYPE t, IDirect3DQuery9** q) {
    const HRESULT hr = o_create_query(dev, t, q);
    if (SUCCEEDED(hr) && q && *q) {
        int id;
        {
            std::lock_guard<std::mutex> lock(g_res_lock);
            id = g_next_query++;
            g_queries[*q] = id;
        }
        out("create Q%d query type %d caller %p", id, static_cast<int>(t), _ReturnAddress());
        if (reinterpret_cast<uintptr_t>(_ReturnAddress()) == 0x00590C7A) {  // [the query object + 0xC] is the renderer
            uint32_t renderer = 0;
            if (safe_read(reinterpret_cast<uintptr_t>(q) - 0x10 + 0xC, &renderer, 4)) g_query_renderer = renderer;
        }
        if (!o_query_issue) {
            o_query_issue = reinterpret_cast<QueryIssueFn>(patch(*q, kQueryIssue, reinterpret_cast<void*>(&hk_query_issue)));
            o_query_get_data =
                reinterpret_cast<QueryGetDataFn>(patch(*q, kQueryGetData, reinterpret_cast<void*>(&hk_query_get_data_stub)));
        }
    }
    return hr;
}

void* patch(void* object, int slot, void* replacement) {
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

template <typename T>
void hook(IDirect3DDevice9* dev, int slot, T& original, void* replacement) {
    void* o = patch(dev, slot, replacement);
    if (o && !original) original = reinterpret_cast<T>(o);
}

// ---------------------------------------------------------------------------------------------------------------
// Commands.
bool safe_read(uintptr_t a, void* outp, size_t n) {
    __try {
        std::memcpy(outp, reinterpret_cast<const void*>(a), n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The player's physics position block: [[[[WorldChrMan] + 4]] + 0x28] + 0x1C, xyz at +0x10.
uintptr_t player_physics() {
    uintptr_t wcm = 0, first = 0, chr = 0, ctrl = 0, phys = 0;
    if (!safe_read(0x0137DC70, &wcm, 4) || !wcm) return 0;
    if (!safe_read(wcm + 4, &first, 4) || !first) return 0;
    if (!safe_read(first, &chr, 4) || !chr) return 0;
    if (!safe_read(chr + 0x28, &ctrl, 4) || !ctrl) return 0;
    if (!safe_read(ctrl + 0x1C, &phys, 4) || !phys) return 0;
    return phys;
}

bool player_position(float* xyz) {
    const uintptr_t phys = player_physics();
    return phys && safe_read(phys + 0x10, xyz, 12);
}

// Event flags and warps, as the game's own event code does them (game thread only).
constexpr uint32_t kEventFlagMan = 0x0137D7D4;
constexpr uint32_t kGetFlag = 0x00D38C40;  // eax = EventFlagMan, cl = 0, push id -> al; ret 4
constexpr uint32_t kSetFlag = 0x00D38CB0;  // eax = EventFlagMan, cl = 0, push value, push id; ret 8
constexpr uint32_t kGameMan = 0x013784A0;
constexpr uint32_t kWarpKick = 0x00D62930;  // WarpNextStageKick: takes GameMan +0x14 map, +0x18 point

int read_flag(int id) {
    uint32_t efm = 0;
    if (!safe_read(kEventFlagMan, &efm, 4) || !efm) return -1;
    uint8_t on = 0;
    __asm {
        push id
        xor ecx, ecx
        mov eax, efm
        mov edx, kGetFlag
        call edx
        mov on, al
    }
    return on;
}

void write_flag(int id, int value) {
    uint32_t efm = 0;
    if (!safe_read(kEventFlagMan, &efm, 4) || !efm) return;
    uint32_t v = value ? 1 : 0;
    __asm {
        push v
        push id
        xor ecx, ecx
        mov eax, efm
        mov edx, kSetFlag
        call edx
    }
}

std::mutex g_game_lock;
std::vector<std::vector<std::string>> g_game_cmds;
volatile bool g_god = false;
float g_hold_pos[3] = {};
ULONGLONG g_hold_until = 0;
int g_tp_prompt_frames = 0;

// After `tp`: the action prompt ("Rest at bonfire"). A talk object cancels its prompt itself (0x456C40, from 0xD4E04B)
// on the frame the player leaves its range, and a teleport out of range in one frame skips that (Remastered the same;
// a player cannot do it), so the prompt stayed. Cancelled as Prepare to Co-op does after the Death Knell's warp
// (knell.cpp): the action manager [0x137D7CC] through the game's cancel (eax = the manager), and MenuMan's prompt
// [0x13786D0] as 0xC2A010 does (+0x814 text, +0x820 state, -1). Anything in range registers again on the next frame.
static bool tp_clear_prompt() {
    __try {
        const uint32_t mgr = *reinterpret_cast<const uint32_t*>(0x0137D7CC);
        if (mgr) {
            const uint32_t fn = 0x00456C40;
            __asm {
                mov eax, mgr
                mov ecx, fn
                call ecx
            }
        }
        const uint32_t mm = *reinterpret_cast<const uint32_t*>(0x013786D0);
        if (mm) {
            *reinterpret_cast<int32_t*>(mm + 0x820) = -1;
            *reinterpret_cast<int32_t*>(mm + 0x814) = -1;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// The game's own lookups of a map entity (an MSB entity id): a character (0xD6C360) or a map object (0xD6B830), eax =
// the entity; 0 when it is not loaded.
uintptr_t entity_lookup(uint32_t fn, int entity) {
    uintptr_t r = 0;
    __try {
        __asm {
            mov eax, entity
            mov edx, fn
            call edx
            mov r, eax
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        r = 0;
    }
    return r;
}

// The event command Warp Character to a region (2004[41], target type 1): eax = the character's entity,
// stdcall(region, 1) at 0xD71A90. With `floor` (not 0) first the copy of that entity's floor (2004[42]: eax = the
// character's entity, stdcall(floor) at 0xD61950), so the ground there is loaded.
bool warp_chr(int who, int region, int floor = 0) {
    __try {
        if (floor) {
            __asm {
                push floor
                mov eax, who
                mov edx, 0x00D61950
                call edx
            }
        }
        __asm {
            push 1
            push region
            mov eax, who
            mov edx, 0x00D71A90
            call edx
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

float g_atk_ref[3] = {};
bool g_atk_ref_set = false;
int g_warp_who = 0, g_warp_region = 0;
ULONGLONG g_warp_until = 0;

// A loaded region's MSB record by entity id (WorldPointManImp [0x137D6E8]: +0x24 id tables of 0x14 bytes from
// +0x28 {first, last, ?, count, (id, handle) pairs}; a handle is block << 20 | index into the blocks at +0x20, 0x1C
// bytes each, whose map data (+4) leads through +0x18 to the regions (+0x24: +8 count + 1, +0xC records); a record
// has its position at +0x10), as Prepare to Co-op's game.cpp reads it. 0 when not found.
uintptr_t region_record(int entity) {
    uint32_t wpm = 0;
    int tables = 0;
    if (!safe_read(0x0137D6E8, &wpm, 4) || !wpm || !safe_read(wpm + 0x24, &tables, 4) || tables <= 0 || tables > 64) {
        return 0;
    }
    for (int t = 0; t < tables; ++t) {
        const uintptr_t table = wpm + 0x28 + t * 0x14;
        int count = 0;
        uint32_t pairs = 0;
        if (!safe_read(table + 0xC, &count, 4) || !safe_read(table + 0x10, &pairs, 4) || !pairs) continue;
        for (int i = 0; i < count && i < 8192; ++i) {
            int id = -1;
            uint32_t handle = 0;
            if (!safe_read(pairs + i * 8, &id, 4) || id != entity || !safe_read(pairs + i * 8 + 4, &handle, 4)) continue;
            const uint32_t block = handle >> 20 & 0xFF, index = handle & 0xFFFFF;
            uint32_t nblocks = 0, blocks = 0, mapdata = 0, data = 0, list = 0;
            int n = 0;
            uint32_t rec = 0;
            if (!safe_read(wpm + 0x1C, &nblocks, 4) || block >= nblocks || !safe_read(wpm + 0x20, &blocks, 4) ||
                !safe_read(blocks + 4 + block * 0x1C, &mapdata, 4) || !safe_read(mapdata + 0x18, &data, 4) ||
                !safe_read(data + 0x24, &list, 4) || !safe_read(list + 8, &n, 4) || static_cast<int>(index) >= n - 1 ||
                !safe_read(list + 0xC + index * 4, &rec, 4)) {
                return 0;
            }
            return rec;
        }
    }
    return 0;
}

// track: entities followed every game frame (track MS ENTITY..), and where a map object keeps its position
// (objpath OFF [OFF2]: the float triple at obj+OFF, or at [obj+OFF]+OFF2).
struct Tracked {
    int entity;
    uintptr_t chr, obj;
};
std::vector<Tracked> g_tracked;
ULONGLONG g_track_until = 0;
LARGE_INTEGER g_track_t0{};
long g_obj_off = -1, g_obj_off2 = -1;

void track_frame() {
    if (g_tracked.empty()) return;
    if (GetTickCount64() >= g_track_until) {
        out("track: done");
        g_tracked.clear();
        return;
    }
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    char line[600];
    int n = std::snprintf(line, sizeof(line), "trk %8.4f", static_cast<double>(t.QuadPart - g_track_t0.QuadPart) /
                                                           static_cast<double>(f.QuadPart));
    for (const Tracked& e : g_tracked) {
        float p[3] = {0, 0, 0};
        if (e.chr) {
            uint32_t ctrl = 0, phys = 0, anim = 0, played = 0;
            uint8_t air = 0, ground = 0;
            int hp = -1;
            safe_read(e.chr + 0x28, &ctrl, 4);
            if (ctrl) safe_read(ctrl + 0x1C, &phys, 4);
            if (phys) safe_read(phys + 0x10, p, 12);
            if (phys) safe_read(phys + 0x1CC, &air, 1);
            if (phys) safe_read(phys + 0x32, &ground, 1);
            if (ctrl) safe_read(ctrl + 0x350, &anim, 4);
            if (ctrl) safe_read(ctrl + 0x370, &played, 4);
            safe_read(e.chr + 0x2D4, &hp, 4);
            // anim: ChrCtrl+0x350; played: +0x370, the animation id the player plays (7030 on a ladder, the fall's
            // own ids in the air); air: body+0x1CC (1 airborne); gnd: body+0x32 (the frame's ground test found ground).
            n += std::snprintf(line + n, sizeof(line) - n, " | %d %.3f %.3f %.3f hp %d anim %d played %d air %u gnd %u",
                               e.entity, p[0], p[1], p[2], hp, static_cast<int>(anim), static_cast<int>(played), air,
                               ground);
        } else if (e.obj && g_obj_off < 0) {
            // A map object: its model (ObjIns+0x90, made when the player comes near) keeps its placement as a 3x4
            // matrix at +0x20 and its bones' world matrices from +0xB0 (0x30 each); bone 0's place, and three floats
            // of its animation events (ObjIns+0xA4: +0x30, +0x12C, +0x14C, for its clock).
            uint32_t model = 0, tae = 0;
            safe_read(e.obj + 0x90, &model, 4);
            safe_read(e.obj + 0xA4, &tae, 4);
            float m[12] = {}, b[12] = {}, a[3] = {};
            if (model) {
                safe_read(model + 0x20, m, sizeof(m));
                safe_read(model + 0xB0, b, sizeof(b));
            }
            if (tae) {
                safe_read(tae + 0x30, &a[0], 4);
                safe_read(tae + 0x12C, &a[1], 4);
                safe_read(tae + 0x14C, &a[2], 4);
            }
            n += std::snprintf(line + n, sizeof(line) - n, " | %d model %d bone0 %.3f %.3f %.3f place %.3f %.3f %.3f tae %.4f %.4f %.4f",
                               e.entity, model ? 1 : 0, b[3], b[7], b[11], m[3], m[7], m[11], a[0], a[1], a[2]);
        } else if (e.obj && g_obj_off >= 0) {
            uintptr_t at = e.obj + g_obj_off;
            if (g_obj_off2 >= 0) {
                uint32_t q = 0;
                safe_read(at, &q, 4);
                at = q ? q + g_obj_off2 : 0;
            }
            if (at) safe_read(at, p, 12);
            n += std::snprintf(line + n, sizeof(line) - n, " | %d %.3f %.3f %.3f", e.entity, p[0], p[1], p[2]);
        }
        if (n >= static_cast<int>(sizeof(line)) - 80) break;
    }
    out("%s", line);
    // The attacks alive now (the list of 0x137D6AC's manager, linked at +0x1D0): every float triple in their first
    // 0x1D0 bytes within 3 m of the tracked map object's bone 0 (what the hit test of an event's damaging object uses).
    float near_to[3] = {g_atk_ref[0], g_atk_ref[1], g_atk_ref[2]};
    bool have = g_atk_ref_set;
    for (const Tracked& e : g_tracked) {
        if (have) break;
        uint32_t model = 0;
        if (e.obj && safe_read(e.obj + 0x90, &model, 4) && model) {
            float b[12] = {};
            safe_read(model + 0xB0, b, sizeof(b));
            near_to[0] = b[3];
            near_to[1] = b[7];
            near_to[2] = b[11];
            have = b[3] != 0.0f || b[11] != 0.0f;
        }
    }
    uint32_t mgr = 0, atk = 0;
    if (!have || !safe_read(0x0137D6AC, &mgr, 4) || !mgr || !safe_read(mgr, &atk, 4)) return;
    for (int k = 0; atk && k < 16; ++k) {
        float f[0x1D0 / 4];
        if (!safe_read(atk, f, sizeof(f))) break;
        char al[600];
        int an = std::snprintf(al, sizeof(al), "atk %08X", static_cast<unsigned>(atk));
        int hits = 0;
        for (int i = 0; i + 2 < static_cast<int>(sizeof(f) / 4) && hits < 10; ++i) {
            const float dx = f[i] - near_to[0], dy = f[i + 1] - near_to[1], dz = f[i + 2] - near_to[2];
            if (f[i] == f[i] && dx * dx + dy * dy + dz * dz < 9.0f) {
                an += std::snprintf(al + an, sizeof(al) - an, " +%X %.3f %.3f %.3f", i * 4, f[i], f[i + 1], f[i + 2]);
                ++hits;
                i += 2;
            }
        }
        // +0x70: radius, ?, knockback distance (an event's damaging object: its radius and AtkParam knockbackDist)
        if (hits) {
            an += std::snprintf(al + an, sizeof(al) - an, " | r %.3f %.3f %.3f", f[0x70 / 4], f[0x74 / 4], f[0x78 / 4]);
            out("%s", al);
        }
        uint32_t next = 0;
        if (!safe_read(atk + 0x1D0, &next, 4)) break;
        atk = next;
    }
}

// memsnap NAME N: the game's writable memory (private regions and the exe's data sections) written to
// NAME_f0.bin .. NAME_f<N-1>.bin at the start of N consecutive game frames, with the region list in NAME.regions
// ("base size offset", hex). With "forcedt" the world steps by a fixed time per frame, so two runs that differ only in
// that step show which values move by a fixed amount per frame (frame-counted code) and which by time.
struct SnapRegion {
    uintptr_t base;
    size_t size;
};
std::vector<SnapRegion> g_snap_regions;
std::string g_memsnap_name;
volatile LONG g_game_frames = 0;  // calls of the game's frame function (remote_game_frame)
LONG g_watch_frames0 = 0;
volatile LONG g_memsnap_left = 0;
int g_memsnap_index = 0;
constexpr uintptr_t kExeBase = 0x00400000, kExeEnd = 0x015C2000;

bool snap_readable(const MEMORY_BASIC_INFORMATION& m) {
    if (m.State != MEM_COMMIT || (m.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
    return (m.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)) != 0;
}

void snap_collect_regions() {
    g_snap_regions.clear();
    MEMORY_BASIC_INFORMATION m{};
    uintptr_t a = 0x10000;
    while (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) == sizeof(m)) {
        const uintptr_t base = reinterpret_cast<uintptr_t>(m.BaseAddress);
        const bool exe = m.Type == MEM_IMAGE && base >= kExeBase && base < kExeEnd;
        if (snap_readable(m) && (m.Type == MEM_PRIVATE || exe)) g_snap_regions.push_back({base, m.RegionSize});
        const uintptr_t next = base + m.RegionSize;
        if (next <= a) break;
        a = next;
    }
}

// The whole region if it is still committed and readable, else zeros of its size (the file stays aligned).
bool snap_write_region(HANDLE f, const SnapRegion& r, LONGLONG offset) {
    bool ok = true;
    for (uintptr_t a = r.base; a < r.base + r.size && ok;) {
        MEMORY_BASIC_INFORMATION m{};
        if (VirtualQuery(reinterpret_cast<void*>(a), &m, sizeof(m)) != sizeof(m) || !snap_readable(m)) ok = false;
        else a = reinterpret_cast<uintptr_t>(m.BaseAddress) + m.RegionSize;
    }
    LARGE_INTEGER at;
    at.QuadPart = offset;
    SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
    DWORD wrote = 0;
    if (ok && WriteFile(f, reinterpret_cast<const void*>(r.base), static_cast<DWORD>(r.size), &wrote, nullptr) &&
        wrote == r.size) {
        return true;
    }
    static char zeros[1 << 16];
    SetFilePointerEx(f, at, nullptr, FILE_BEGIN);
    for (size_t left = r.size; left;) {
        const DWORD n = static_cast<DWORD>(left < sizeof(zeros) ? left : sizeof(zeros));
        WriteFile(f, zeros, n, &wrote, nullptr);
        left -= n;
    }
    return false;
}

void memsnap_frame() {
    if (g_memsnap_left <= 0) return;
    const ULONGLONG t0 = GetTickCount64();
    if (g_memsnap_index == 0) {
        snap_collect_regions();
        wchar_t path[MAX_PATH];
        std::swprintf(path, MAX_PATH, L"%s\\%hs.regions", g_dir, g_memsnap_name.c_str());
        FILE* f = _wfopen(path, L"wb");
        if (f) {
            LONGLONG off = 0;
            for (const auto& r : g_snap_regions) {
                std::fprintf(f, "%08X %08X %llX\n", static_cast<unsigned>(r.base), static_cast<unsigned>(r.size), off);
                off += r.size;
            }
            std::fclose(f);
        }
    }
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\%hs_f%d.bin", g_dir, g_memsnap_name.c_str(), g_memsnap_index);
    HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LONGLONG off = 0;
    int lost = 0;
    if (f != INVALID_HANDLE_VALUE) {
        for (const auto& r : g_snap_regions) {
            if (!snap_write_region(f, r, off)) ++lost;
            off += r.size;
        }
        CloseHandle(f);
    }
    out("memsnap %s frame %d: %d regions, %.1f MB, %d gone, %llu ms (step %.6f)", g_memsnap_name.c_str(),
        g_memsnap_index, static_cast<int>(g_snap_regions.size()), off / 1048576.0, lost, GetTickCount64() - t0,
        *reinterpret_cast<const float*>(0x011E7E90));
    ++g_memsnap_index;
    InterlockedDecrement(&g_memsnap_left);
}

// probe NAME FRAMES: the dwords listed in NAME.addrs (hex, one a line) read at the start of each of FRAMES game frames,
// without stopping the game; written to NAME.probe: uint32 count, uint32 frames, then per frame double QPC ms,
// float world step, uint32 values[count] (0xDEADBEEF where unreadable).
std::vector<uint32_t> g_probe_addrs;
std::vector<uint32_t> g_probe_buf;
std::string g_probe_name;
volatile LONG g_probe_left = 0;
LONG g_probe_frames = 0;

uint32_t probe_read(uint32_t a) {
    __try {
        return *reinterpret_cast<volatile const uint32_t*>(a);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0xDEADBEEF;
    }
}

void probe_frame() {
    if (g_probe_left <= 0) return;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    const double ms = 1000.0 * static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
    const float step = *reinterpret_cast<const float*>(0x011E7E90);
    uint32_t head[3];
    std::memcpy(head, &ms, 8);
    std::memcpy(head + 2, &step, 4);
    g_probe_buf.insert(g_probe_buf.end(), head, head + 3);
    for (uint32_t a : g_probe_addrs) g_probe_buf.push_back(probe_read(a));
    if (InterlockedDecrement(&g_probe_left) > 0) return;
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\%hs.probe", g_dir, g_probe_name.c_str());
    FILE* f = _wfopen(path, L"wb");
    if (f) {
        const uint32_t hdr[2] = {static_cast<uint32_t>(g_probe_addrs.size()), static_cast<uint32_t>(g_probe_frames)};
        std::fwrite(hdr, 4, 2, f);
        std::fwrite(g_probe_buf.data(), 4, g_probe_buf.size(), f);
        std::fclose(f);
    }
    out("probe %s done: %u addresses, %ld frames", g_probe_name.c_str(), static_cast<unsigned>(g_probe_addrs.size()),
        g_probe_frames);
    g_probe_buf.clear();
    g_probe_buf.shrink_to_fit();
}

void probe_start(const std::string& name, long frames) {
    if (g_probe_left > 0) {
        out("probe: %s still running", g_probe_name.c_str());
        return;
    }
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\%hs.addrs", g_dir, name.c_str());
    FILE* f = _wfopen(path, L"rb");
    if (!f) {
        out("probe: no %s.addrs", name.c_str());
        return;
    }
    g_probe_addrs.clear();
    char line[64];
    while (std::fgets(line, sizeof(line), f)) {
        const unsigned long a = std::strtoul(line, nullptr, 16);
        if (a) g_probe_addrs.push_back(static_cast<uint32_t>(a));
    }
    std::fclose(f);
    g_probe_name = name;
    g_probe_frames = frames > 0 ? frames : 20;
    g_probe_buf.clear();
    g_probe_buf.reserve(static_cast<size_t>(g_probe_frames) * (g_probe_addrs.size() + 3));
    InterlockedExchange(&g_probe_left, g_probe_frames);
    out("probe %s: %u addresses, %ld frames", name.c_str(), static_cast<unsigned>(g_probe_addrs.size()), g_probe_frames);
}

// Keeps the player's HP at its maximum (chr +0x2D4 HP, +0x2D8 max HP) while `god` is on.
void god_tick() {
    uintptr_t wcm = 0, first = 0, chr = 0;
    if (!safe_read(0x0137DC70, &wcm, 4) || !wcm) return;
    if (!safe_read(wcm + 4, &first, 4) || !first) return;
    if (!safe_read(first, &chr, 4) || !chr) return;
    int hp[2] = {};
    if (!safe_read(chr + 0x2D4, hp, 8) || hp[1] <= 0 || hp[1] > 10000) return;
    if (hp[0] > 0 && hp[0] < hp[1]) *reinterpret_cast<int*>(chr + 0x2D4) = hp[1];
}

// fakefocus 1: the game reads input only while GetForegroundWindow() is its window (0xF6FB54, 0xF72500 store the
// answer at +0x4C); for runs where nothing can take the foreground (display asleep, input desktop unavailable), its
// import answers with the game's own window. fakefocus 0 gives back the real answer.
constexpr uint32_t kForegroundImport = 0x010CC2BC;
volatile bool g_fake_focus = false;
using GetForegroundFn = HWND(WINAPI*)();
GetForegroundFn g_get_foreground = nullptr;
HWND WINAPI fake_foreground() {
    if (g_fake_focus) {
        static HWND game = nullptr;
        if (!game || !IsWindow(game)) game = FindWindowW(L"DARK SOULS", nullptr);
        if (game) return game;
    }
    return g_get_foreground();
}

void set_fake_focus(bool on) {
    auto* slot = reinterpret_cast<void**>(kForegroundImport);
    if (!g_get_foreground) {
        DWORD old = 0;
        if (!VirtualProtect(slot, 4, PAGE_READWRITE, &old)) return;
        g_get_foreground = reinterpret_cast<GetForegroundFn>(*slot);
        *slot = reinterpret_cast<void*>(&fake_foreground);
        VirtualProtect(slot, 4, old, &old);
    }
    g_fake_focus = on;
}

// The player's character (WorldChrMan +4 -> first entry), or 0.
uintptr_t player_chr() {
    uintptr_t wcm = 0, first = 0, chr = 0;
    if (!safe_read(0x0137DC70, &wcm, 4) || !wcm) return 0;
    if (!safe_read(wcm + 4, &first, 4) || !first) return 0;
    if (!safe_read(first, &chr, 4)) return 0;
    return chr;
}

// One effect (an .ffx id) at a world position, once. The game's own one-shot spawn (0xD34860, used by the bonfire's
// kindling burst at 0xD58BE8) takes a map object as owner, for the map whose effect resources hold the effect and its
// map coordinates; a character is not one. Here its inner call is made instead: 0xD34590 (ecx = id, eax = matrix;
// cdecl out handle, resource group), the group the loaded map's (FrpgSfxMan [0x1378520] +8 -> +0x10: 0x3C-byte entries,
// vtable 0x01191554, map id at +4, group at +0x30) whose id is the player's map (chr +0x444), then the handle released
// (0x547570, thiscall). The matrix turns the effect by yaw (radians; forward is (sin, 0, cos)). Remastered's harness
// has the same command.
uint32_t g_sfx_fault[3];
uint32_t g_sfx_handle[6];
int g_sfx_mode = 0;
int sfx_filter(EXCEPTION_POINTERS* e) {
    g_sfx_fault[0] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(e->ExceptionRecord->ExceptionAddress));
    g_sfx_fault[1] = e->ExceptionRecord->NumberParameters > 1
                         ? static_cast<uint32_t>(e->ExceptionRecord->ExceptionInformation[1])
                         : 0;
    g_sfx_fault[2] = e->ExceptionRecord->ExceptionCode;
    return EXCEPTION_EXECUTE_HANDLER;
}

// Prepare to Co-op's items::give: 0xC0B700 stdcall(PlayerGameData +0x1B8, category, id, n, 1, 0) -> slot (-1: full).
int item_add(uint32_t category, int32_t id, int32_t n) {
    uint32_t gdm = 0, pgd = 0;
    if (!safe_read(0x01378700, &gdm, 4) || !gdm || !safe_read(gdm + 8, &pgd, 4) || !pgd) return -2;
    using Fn = int(__stdcall*)(uint32_t, uint32_t, int32_t, int32_t, int32_t, int32_t);
    __try {
        return reinterpret_cast<Fn>(0x00C0B700)(pgd + 0x1B8, category, id, n, 1, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -3;
    }
}

uint32_t sfx_group(uint32_t map) {
    uint32_t man = 0, holder = 0, table = 0;
    if (!safe_read(0x01378520, &man, 4) || !man || !safe_read(man + 8, &holder, 4) || !holder ||
        !safe_read(holder + 0x10, &table, 4) || !table) {
        return 0;
    }
    for (int k = 0; k < 24; ++k) {
        uint32_t e[13] = {};
        if (!safe_read(table + k * 0x3C, e, sizeof(e)) || e[0] != 0x01191554) break;
        if (e[1] == map) return e[12];
    }
    return 0;
}

// A character the map placed (an NPC or enemy: its +8 map reference set, +0xF its map's slot in the table above),
// for the one-shot spawn's owner. WorldChrMan [0x137D644] +0x240 + block * 4 -> {count, 0x20-byte entries, chr first}.
uint32_t sfx_owner(int slot) {
    uint32_t wcm = 0;
    if (!safe_read(0x0137D644, &wcm, 4) || !wcm) return 0;
    for (int block = 0; block <= 0x1C; ++block) {
        uint32_t set = 0, n = 0, entries = 0;
        if (!safe_read(wcm + 0x240 + block * 4, &set, 4) || !set || !safe_read(set, &n, 4) ||
            !safe_read(set + 4, &entries, 4) || !entries) {
            continue;
        }
        for (uint32_t i = 0; i < n && i < 512; ++i) {
            uint32_t chr = 0, ref = 0;
            uint8_t at = 0;
            if (!safe_read(entries + i * 0x20, &chr, 4) || !chr || !safe_read(chr + 8, &ref, 4) || !ref ||
                !safe_read(chr + 0xF, &at, 1)) {
                continue;
            }
            if (slot < 0 || at == slot) return chr;
        }
    }
    return 0;
}

int sfx_slot(uint32_t map) {
    uint32_t man = 0, holder = 0, table = 0;
    if (!safe_read(0x01378520, &man, 4) || !man || !safe_read(man + 8, &holder, 4) || !holder ||
        !safe_read(holder + 0x10, &table, 4) || !table) {
        return -1;
    }
    for (int k = 0; k < 24; ++k) {
        uint32_t e[2] = {};
        if (!safe_read(table + k * 0x3C, e, sizeof(e)) || e[0] != 0x01191554) break;
        if (e[1] == map) return k;
    }
    return -1;
}

// The game's own one-shot spawn with that owner: 0xD34860 (ecx = id; cdecl out handle, owner, matrix).
bool spawn_sfx_owned(int id, const float* pos, float yaw, uint32_t owner) {
    alignas(16) float m[16] = {std::cos(yaw), 0.0f, -std::sin(yaw), 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                               std::sin(yaw), 0.0f, std::cos(yaw),  0.0f, pos[0], pos[1], pos[2], 1.0f};
    if (g_sfx_mode == 1) {  // translation in the last column instead
        m[3] = pos[0];
        m[7] = pos[1];
        m[11] = pos[2];
        m[12] = m[13] = m[14] = 0.0f;
    }
    alignas(16) uint32_t handle[16] = {};
    void* h = handle;
    void* mp = m;
    const uint32_t fn = 0x00D34860, release = 0x00547570;
    __try {
        __asm {
            push mp
            push owner
            push h
            mov ecx, id
            call fn
            add esp, 0xC
        }
        std::memcpy(g_sfx_handle, handle, sizeof(g_sfx_handle));
        __asm {
            mov ecx, h
            call release
        }
    } __except (sfx_filter(GetExceptionInformation())) {
        return false;
    }
    return true;
}

bool spawn_sfx(int id, const float* pos, float yaw, uint32_t group) {
    alignas(16) float m[16] = {std::cos(yaw), 0.0f, -std::sin(yaw), 0.0f, 0.0f, 1.0f, 0.0f, 0.0f,
                               std::sin(yaw), 0.0f, std::cos(yaw),  0.0f, pos[0], pos[1], pos[2], 1.0f};
    alignas(16) uint32_t handle[16] = {0x011E69E0};
    void* h = handle;
    void* mp = m;
    const uint32_t fn = 0x00D34590, release = 0x00547570;
    __try {
        __asm {
            push group
            push h
            mov eax, mp
            mov ecx, id
            call fn
            add esp, 8
            mov ecx, h
            call release
        }
    } __except (sfx_filter(GetExceptionInformation())) {
        return false;
    }
    return true;
}

// ChrIns::ApplySpEffect (0xE7E950, vtable slot 125; thiscall id, source, 0, 1.0, 1.0, 1.0, own), as Prepare to
// Co-op's world.cpp calls it: the player as the source, the effect this game's own.
using ApplySpEffectFn = char(__fastcall*)(uintptr_t chr, void*, int id, uintptr_t src, int a, float f1, float f2,
                                          float f3, int own);
// The game's item-get window (its pickups' and awards'): 0xC22830, eax = the queue [0x137E174], stdcall(category, id,
// count) (as Prepare to Co-op's items::show_obtained). Shows the item only; nothing is given.
bool show_item_get(uint32_t category, int32_t id, int32_t n) {
    uint32_t queue = 0, shown = 0, spare = 0;
    if (!safe_read_any(0x0137E174, &queue, 4) || queue < 0x10000 || !safe_read_any(queue + 4, &shown, 4) ||
        !safe_read_any(queue + 8, &spare, 4) || (!shown && !spare) || n <= 0) {
        return false;
    }
    __try {
        __asm {
            push n
            push id
            push category
            mov eax, queue
            mov edx, 0x00C22830
            call edx
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// The game's message box with an OK button (the action box, MenuMan+0xEC0, drawn by the recall dialog 'F22'): a line
// queued into a free channel by 0x515B80 (ecx = box, eax = channel, push text; ret 4), MenuMan+0xF4 = 1 shows it, as
// RecallMenuEvent (0xD74950) and Prepare to Co-op's notices ("X has died") do.
bool show_action_box(const std::wstring& line, int want = -1) {
    uint32_t mm = 0;
    if (!safe_read_any(0x013786D0, &mm, 4) || mm < 0x10000) return false;
    static wchar_t bufs[2][256];
    const uint32_t box = mm + 0xEC0;
    int channel = want == 0 || want == 1 ? want : 0;
    for (int ch = 0, found = want == 0 || want == 1; ch < 2 && !found; ++ch) {
        for (int k = 0; k < 3; ++k) {
            uint8_t used = 1;
            if (safe_read_any(box + 4 + ch * 12 + 8 + k, &used, 1) && !used) {
                channel = ch;
                found = 1;
                break;
            }
        }
    }
    wchar_t* buf = bufs[channel];
    wcsncpy_s(buf, 256, line.c_str(), _TRUNCATE);
    const wchar_t* text = buf;
    __try {
        __asm {
            push text
            mov ecx, box
            mov eax, channel
            mov edx, 0x00515B80
            call edx
        }
        *reinterpret_cast<volatile uint32_t*>(mm + 0xF4) = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

bool apply_speffect(uintptr_t chr, int id) {
    uintptr_t vt = 0, fn = 0;
    if (!chr || !safe_read(chr, &vt, 4) || !safe_read(vt + 125 * 4, &fn, 4) || fn != 0x00E7E950) return false;
    __try {
        return reinterpret_cast<ApplySpEffectFn>(fn)(chr, nullptr, id, chr, 0, 1.0f, 1.0f, 1.0f, 1) != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The animation a character plays on layer 0 or 1 (0xE2C030: edi = layer, push the controller's animation
// object [chr+0x28]+0x2C; packed as the network samples carry it), -1 none.
int anim_on(uintptr_t chr, int layer) {
    uintptr_t ctrl = 0, ac = 0;
    if (!chr || !safe_read(chr + 0x28, &ctrl, 4) || !ctrl || !safe_read(ctrl + 0x2C, &ac, 4) || !ac) return -1;
    uint32_t r = 0xFFFFFFFF;
    __try {
        __asm {
            push edi
            mov edi, layer
            push ac
            mov eax, 0x00E2C030
            call eax
            pop edi
            mov r, eax
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
    return static_cast<int>(r);
}

// ChrIns event animation: 0xE69590 starts one (esi = character, edi = animation, stdcall(loop)), 0xE69470 stops it
// (edi = character).
bool play_event_anim(uintptr_t chr, int anim, int loop) {
    if (!chr) return false;
    __try {
        __asm {
            push esi
            push edi
            mov esi, chr
            mov edi, anim
            push loop
            mov eax, 0x00E69590
            call eax
            pop edi
            pop esi
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

bool stop_event_anim(uintptr_t chr) {
    if (!chr) return false;
    __try {
        __asm {
            push edi
            mov edi, chr
            mov eax, 0x00E69470
            call eax
            pop edi
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

void run_game(const std::vector<std::string>& t) {
    auto num = [&](size_t k, long dflt) { return k < t.size() ? std::strtol(t[k].c_str(), nullptr, 0) : dflt; };
    auto fnum = [&](size_t k) { return k < t.size() ? static_cast<float>(std::atof(t[k].c_str())) : 0.0f; };
    const std::string& c = t[0];
    if (c == "phases" && t.size() > 1) {
        uint32_t at = t.size() > 2 ? static_cast<uint32_t>(std::strtoul(t[2].c_str(), nullptr, 16)) : 0;
        if (t[1] == "d3d" && !at) at = d3dperf_device_table();
        out("phases %s: %s", t[1].c_str(), phases_command(t[1].c_str(), at));
    } else if (c == "itemget") {
        // itemget [CATEGORY ID COUNT]: the game's item-get window for that item (default: goods 0x40000000, 330 the
        // Homeward Bone, 1); shown only, nothing given (UI tests).
        const bool ok = show_item_get(static_cast<uint32_t>(num(1, 0x40000000)), static_cast<int32_t>(num(2, 330)),
                                      static_cast<int32_t>(num(3, 1)));
        out("itemget: %s", ok ? "shown" : "refused");
    } else if (c == "actionbox") {
        // actionbox [0|1] TEXT...: the game's message box with an OK button showing TEXT, in that channel (each of the
        // two channels is a box of its own: both can be up at once) or the first with a free line (UI tests).
        size_t first = 1;
        int want = -1;
        if (t.size() > 2 && (t[1] == "0" || t[1] == "1")) {
            want = t[1][0] - '0';
            first = 2;
        }
        std::wstring w;
        for (size_t k = first; k < t.size(); ++k) {
            if (k > first) w += L' ';
            for (char ch : t[k]) w += static_cast<wchar_t>(static_cast<unsigned char>(ch));
        }
        if (w.empty()) w = L"Someone has died";
        out("actionbox: %s", show_action_box(w, want) ? "shown" : "refused");
    } else if (c == "speffect") {
        // speffect ID: apply SpEffectParam row ID to the player (diagnostics: ticking effects, SpEffect timing).
        out("speffect %ld: %s", num(1, 0), apply_speffect(player_chr(), static_cast<int>(num(1, 0))) ? "applied" :
            "refused");
    } else if (c == "anim") {
        // anim: the player's animations on layers 0/1 (packed) and the animation id it plays (ChrCtrl+0x350);
        // anim ID [LOOP]: play event animation ID; anim stop.
        const uintptr_t me = player_chr();
        if (t.size() > 1 && t[1] == "stop") {
            out("anim stop: %s", stop_event_anim(me) ? "done" : "failed");
        } else if (t.size() > 1 && t[1] == "scan") {
            // anim scan LO HI: dwords in [LO, HI] in the player's character and controller, and one pointer deep.
            const long lo = num(2, 9000), hi = num(3, 9300);
            uintptr_t ctrl = 0;
            safe_read(me + 0x28, &ctrl, 4);
            const uintptr_t roots[2] = {me, ctrl};
            const char* names[2] = {"chr", "ctrl"};
            int hits = 0;
            for (int r = 0; r < 2 && hits < 60; ++r) {
                if (!roots[r]) continue;
                for (uint32_t o = 0; o < 0x800 && hits < 60; o += 4) {
                    uint32_t v = 0;
                    if (!safe_read_any(roots[r] + o, &v, 4)) break;
                    if (static_cast<long>(v) >= lo && static_cast<long>(v) <= hi) {
                        out("  %s+%X = %u", names[r], o, v);
                        ++hits;
                    }
                    if (v >= 0x01000000 && v < 0x7FFF0000 && (v & 3) == 0) {
                        for (uint32_t o2 = 0; o2 < 0x400 && hits < 60; o2 += 4) {
                            uint32_t w = 0;
                            if (!safe_read_any(v + o2, &w, 4)) break;
                            if (static_cast<long>(w) >= lo && static_cast<long>(w) <= hi) {
                                out("  [%s+%X]+%X = %u", names[r], o, o2, w);
                                ++hits;
                            }
                        }
                    }
                }
            }
            out("anim scan %ld..%ld: %d hits", lo, hi, hits);
        } else if (t.size() > 1) {
            out("anim %ld: %s", num(1, 0), play_event_anim(me, static_cast<int>(num(1, 0)),
                                                       static_cast<int>(num(2, 0))) ? "started" : "failed");
        } else {
            uintptr_t ctrl = 0;
            int playing = -1;
            int gesture = -1;
            if (me && safe_read(me + 0x28, &ctrl, 4) && ctrl) {
                safe_read(ctrl + 0x350, &playing, 4);
                safe_read(ctrl + 0x370, &gesture, 4);
            }
            out("anim %08X/%08X playing %d ctrl+370 %d", anim_on(me, 0), anim_on(me, 1), playing, gesture);
        }
    } else if (c == "flag") {
        out("flag %ld = %d", num(1, 0), read_flag(static_cast<int>(num(1, 0))));
    } else if (c == "setflag") {
        write_flag(static_cast<int>(num(1, 0)), static_cast<int>(num(2, 1)));
        out("setflag %ld -> %d", num(1, 0), read_flag(static_cast<int>(num(1, 0))));
    } else if (c == "tp") {
        const uintptr_t phys = player_physics();
        if (!phys) {
            out("tp: no player");
            return;
        }
        float p[3] = {fnum(1), fnum(2), fnum(3)};
        std::memcpy(reinterpret_cast<void*>(phys + 0x10), p, sizeof(p));
        // The character proxy keeps its own position and writes it back every frame: set it the way the movement
        // controller's step lift does (0xEC09BA: ecx = [body+0x38], thiscall setPosition(&vec4), 0x8F2380).
        uintptr_t proxy = 0;
        if (safe_read(phys + 0x38, &proxy, 4) && proxy) {
            alignas(16) float p4[4] = {p[0], p[1], p[2], 1.0f};
            float* arg = p4;
            const uint32_t fn = 0x008F2380;
            const uint32_t self = static_cast<uint32_t>(proxy);
            __asm {
                push arg
                mov ecx, self
                call fn
            }
        }
        // tp X Y Z MS: keep the player there for MS ms (the ground there may still be loading).
        std::memcpy(g_hold_pos, p, sizeof(p));
        g_hold_until = GetTickCount64() + static_cast<ULONGLONG>(num(4, 0));
        g_tp_prompt_frames = 2;  // the prompt of the place left: cleared two game frames on (remote_game_frame)
        out("tp %.2f %.2f %.2f (held %ld ms)", p[0], p[1], p[2], num(4, 0));
    } else if (c == "warpchr") {
        // warpchr ENTITY REGION: the event command Warp Character to a region (2004[41], target type 1: eax = the
        // character's entity, stdcall(region, 1) at 0xD71A90), within the loaded map. 10000 = the player.
        // warpchr ENTITY REGION [MS [FLOOR]]: again every game frame for MS ms, while the ground there loads; FLOOR:
        // first take that entity's floor (a character standing near the region).
        const int who = static_cast<int>(num(1, 10000)), region = static_cast<int>(num(2, 0));
        const int floor = static_cast<int>(num(4, 0));
        out("warpchr %d -> region %d (floor of %d): %s", who, region, floor,
            warp_chr(who, region, floor) ? "done" : "exception");
        g_warp_who = who;
        g_warp_region = region;
        g_warp_until = GetTickCount64() + static_cast<ULONGLONG>(num(3, 0));
    } else if (c == "tpr") {
        // tpr X Y Z [MS]: the player to X Y Z through a region of the Undead Burg nobody uses offline (black invasion
        // point 1014011, moved there), held there by the same warp every game frame for MS ms.
        const uintptr_t rec = region_record(1014011);
        if (!rec) {
            out("tpr: region 1014011 not loaded");
            return;
        }
        float p[3] = {fnum(1), fnum(2), fnum(3)};
        DWORD old = 0;
        if (VirtualProtect(reinterpret_cast<void*>(rec + 0x10), 12, PAGE_READWRITE, &old)) {
            std::memcpy(reinterpret_cast<void*>(rec + 0x10), p, 12);
            VirtualProtect(reinterpret_cast<void*>(rec + 0x10), 12, old, &old);
        }
        const bool ok = warp_chr(10000, 1014011);
        g_warp_who = 10000;
        g_warp_region = 1014011;
        g_warp_until = GetTickCount64() + static_cast<ULONGLONG>(num(4, 0));
        out("tpr %.2f %.2f %.2f (region record %08X): %s", p[0], p[1], p[2], static_cast<unsigned>(rec),
            ok ? "done" : "exception");
    } else if (c == "atkref") {
        // atkref X Y Z: track's attack log takes attacks near this point (atkref off: near the object's bone 0).
        g_atk_ref_set = t.size() > 3;
        if (g_atk_ref_set) {
            g_atk_ref[0] = fnum(1);
            g_atk_ref[1] = fnum(2);
            g_atk_ref[2] = fnum(3);
        }
        out("atkref %s", g_atk_ref_set ? "set" : "off");
    } else if (c == "ent") {
        // ent ENTITY: the character or map object with that MSB entity id.
        const int id = static_cast<int>(num(1, 0));
        const uintptr_t chr = entity_lookup(0x00D6C360, id), obj = chr ? 0 : entity_lookup(0x00D6B830, id);
        out("ent %d: character %08X object %08X", id, static_cast<unsigned>(chr), static_cast<unsigned>(obj));
    } else if (c == "objscan") {
        // objscan ENTITY X Y Z: where the map object keeps a float triple within 1 of X Y Z (its own 0x400 bytes and
        // one pointer deep, 0x200 bytes each), for objpath.
        const uintptr_t obj = entity_lookup(0x00D6B830, static_cast<int>(num(1, 0)));
        const float want[3] = {fnum(2), fnum(3), fnum(4)};
        int found = 0;
        auto near3 = [&](uintptr_t a) {
            float v[3];
            if (!safe_read(a, v, 12)) return false;
            for (int k = 0; k < 3; ++k) {
                if (!(v[k] == v[k]) || std::fabs(v[k] - want[k]) > 1.0f) return false;
            }
            return true;
        };
        for (uint32_t off = 0; obj && off < 0x400 && found < 16; off += 4) {
            if (near3(obj + off)) {
                out("  objscan: obj+0x%X", off);
                ++found;
            }
            uint32_t q = 0;
            if (!safe_read(obj + off, &q, 4) || q < 0x10000) continue;
            for (uint32_t o2 = 0; o2 < 0x200 && found < 16; o2 += 4) {
                if (near3(q + o2)) {
                    out("  objscan: [obj+0x%X]+0x%X", off, o2);
                    ++found;
                }
            }
        }
        out("objscan: object %08X, %d places", static_cast<unsigned>(obj), found);
    } else if (c == "objpath") {
        g_obj_off = num(1, -1);
        g_obj_off2 = num(2, -1);
        out("objpath %ld %ld", g_obj_off, g_obj_off2);
    } else if (c == "track") {
        // track MS ENTITY..: every game frame for MS ms, each entity's place (a character's physics position, HP and
        // animation; a map object's position at objpath), as "trk" lines.
        g_tracked.clear();
        for (size_t k = 2; k < t.size(); ++k) {
            const int id = static_cast<int>(std::strtol(t[k].c_str(), nullptr, 0));
            const uintptr_t chr = entity_lookup(0x00D6C360, id), obj = chr ? 0 : entity_lookup(0x00D6B830, id);
            g_tracked.push_back(Tracked{id, chr, obj});
        }
        QueryPerformanceCounter(&g_track_t0);
        g_track_until = GetTickCount64() + static_cast<ULONGLONG>(num(1, 5000));
        out("track %ld ms, %u entities", num(1, 5000), static_cast<unsigned>(g_tracked.size()));
    } else if (c == "warp") {
        uint32_t gm = 0;
        if (!safe_read(kGameMan, &gm, 4) || !gm) {
            out("warp: no GameMan");
            return;
        }
        const int map = static_cast<int>((num(1, 0) << 24) | (num(2, 0) << 16));
        *reinterpret_cast<int*>(gm + 0x14) = map;
        *reinterpret_cast<int*>(gm + 0x18) = static_cast<int>(num(3, -1));
        if (num(3, -1) < 0) *reinterpret_cast<uint8_t*>(gm + 0xB02) = 1;
        __asm {
            mov eax, kWarpKick
            call eax
        }
        out("warp m%02ld_%02ld point %ld", num(1, 0), num(2, 0), num(3, -1));
    }
}

std::vector<uintptr_t> g_chrs_found;  // the "chrs" command's characters

// The commands added on 2026-11-28 (presents, snapcap, walkvia), out of run(): its if-else chain is at the compiler's
// nesting limit. True when the command was one of them.
bool run_more(const std::vector<std::string>& t) {
    const std::string& c = t[0];
    auto num = [&](size_t k, long dflt) { return k < t.size() ? std::strtol(t[k].c_str(), nullptr, 0) : dflt; };
    if (c == "lostquery") {  // here and not in the chain below, which is as long as the compiler takes
        const LONG secs = static_cast<LONG>(num(1, 5));
        bool raw = false, device = false;
        for (size_t k = 2; k < t.size(); ++k) {
            raw = raw || t[k] == "raw";
            device = device || t[k] == "device";
        }
        if (raw) raw = lost_query_raw();
        InterlockedExchange(&g_lost_device_req, device ? 1 : 0);
        InterlockedExchange(&g_lost_req, secs > 0 ? secs : 1);
        out("lostquery: %ld s, %s%s", secs, device ? "the device plays lost" : "the callbacks alone",
            raw ? ", without the guard" : "");
        return true;
    }
    if (c == "fasterloads") {  // fasterloads 0|1 (outside the chain below: its nesting is at the compiler's limit)
        g_faster_loads = num(1, 1) != 0;
        out("fasterloads %d", g_faster_loads ? 1 : 0);
        return true;
    }
    if (c == "dialogs") {
        // dialogs: the watched menu dialogs drawing now, and whether FPS Unlock Settings is offered there.
        char line[512];
        settingsmenu_dialogs(line, sizeof(line));
        out("%s", line);
        return true;
    }
    if (c == "presents") {
        // presents MS: record when each Present returns for MS ms; presents (alone): the gaps between them (median,
        // 99th, max) and every gap over 2.5x the median and 12 ms, timed from the last `track` start (trk lines).
        if (t.size() > 1) {
            d3d_present_log_start(static_cast<double>(num(1, 5000)));
            out("presents: recording %ld ms", num(1, 5000));
        } else {
            const long long* times = nullptr;
            const long n = d3d_present_log(&times);
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            const double k = 1000.0 / static_cast<double>(f.QuadPart);
            std::vector<double> gaps;
            for (long i = 1; i < n; ++i) gaps.push_back((times[i] - times[i - 1]) * k);
            if (gaps.empty()) {
                out("presents: none recorded");
            } else {
                std::vector<double> sorted = gaps;
                std::sort(sorted.begin(), sorted.end());
                const double med = sorted[sorted.size() / 2];
                out("presents: %ld, gap median %.2f ms, 99th %.2f, max %.2f", n, med,
                    sorted[(std::min)(sorted.size() - 1, static_cast<size_t>(sorted.size() * 0.99))], sorted.back());
                int listed = 0;
                for (size_t i = 0; i < gaps.size() && listed < 40; ++i) {
                    if (gaps[i] > 2.5 * med && gaps[i] > 12.0) {
                        out("  gap %.1f ms ending at t %.3f s", gaps[i], (times[i + 1] - g_track_t0.QuadPart) * k / 1000.0);
                        ++listed;
                    }
                }
            }
        }
        return true;
    }
    if (c == "snapcap") {
        // snapcap 0|1: FixStepDown's ladder-exit cap on unlifted frames that found ground: 0 leaves their snap to the
        // game (the default since the Ash Lake report), 1 caps them as up to 3.2.0 (comparisons).
        if (t.size() > 1) snap_set_cap_found(num(1, 0) != 0);
        out("snapcap %d (%s)", snap_cap_found() ? 1 : 0,
            snap_cap_found() ? "unlifted frames on the ground capped too, as up to 3.2.0" : "only put-backs capped");
        return true;
    }
    if (c == "bulletwatch") {
        // bulletwatch ID ..: BulletTrace (INI) logs these bullet ids too, each one's birth with a dump of it.
        int32_t ids[16] = {};
        int n = 0;
        for (size_t k = 1; k < t.size() && n < 16; ++k) ids[n++] = static_cast<int32_t>(num(k, 0));
        bullettrace_watch(ids, n);
        out("bulletwatch: %d id(s)", n);
        return true;
    }
    if (c == "npcvel") {
        // npcvel 0|2: FixStepDown's velocity rules for bodies other than the local player's (0 none, 2 all as in the
        // 3.2.0 test builds).
        if (t.size() > 1) snap_set_other_bodies(static_cast<int>(num(1, 0)));
        out("npcvel %d (velocity rules for other bodies: %s)", snap_other_bodies(),
            snap_other_bodies() == 2 ? "all" : "none, the game's own");
        return true;
    }
    if (c == "gstate" && t.size() > 1) {
        // gstate ENTITY: a character's physics body flags, velocities and FixStepDown's retail clock record.
        const int id = static_cast<int>(num(1, 0));
        const uintptr_t chr = entity_lookup(0x00D6C360, id);
        uint32_t ctrl = 0, body = 0, proxy = 0;
        if (chr) safe_read(chr + 0x28, &ctrl, 4);
        if (ctrl) safe_read(ctrl + 0x1C, &body, 4);
        if (body) safe_read(body + 0x38, &proxy, 4);
        uint8_t b[0x260] = {};
        float pv[4] = {}, pp[4] = {};
        if (!body || !safe_read(body, b, sizeof(b))) {
            out("gstate %d: character %08X, no body", id, static_cast<unsigned>(chr));
            return true;
        }
        if (proxy) {
            safe_read(proxy + 0x40, pv, sizeof(pv));
            safe_read(proxy + 0x20, pp, sizeof(pp));
        }
        auto f = [&](unsigned off) {
            float v = 0.0f;
            std::memcpy(&v, b + off, 4);
            return static_cast<double>(v);
        };
        out("gstate %d: chr %08X body %08X proxy %08X pos %.3f %.3f %.3f | 32 %u 33 %u 54 %u 55 %u 1CC %u 1CD %u 1CE %u "
            "1CF %u 1D0 %u 1D4 %u | C0 %.3f %.3f %.3f | proxy v %.3f %.3f %.3f | B4 %.3f D4 %.3f 208 %.3f | 1C4 %.3f",
            id, static_cast<unsigned>(chr), body, proxy, f(0x10), f(0x14), f(0x18), b[0x32], b[0x33], b[0x54], b[0x55],
            b[0x1CC], b[0x1CD], b[0x1CE], b[0x1CF], b[0x1D0], b[0x1D4], f(0xC0), f(0xC4), f(0xC8), pv[0], pv[1], pv[2],
            f(0xB4), f(0xD4), f(0x208), f(0x1C4));
        char st[700];
        snap_debug_state(reinterpret_cast<const void*>(body), st, sizeof(st));
        out("gstate %d: %s", id, st);
        return true;
    }
    if (c == "walkvia" && t.size() > 3) {
        std::lock_guard<std::mutex> lock(g_pad_lock);
        const size_t pts = (t.size() - 2) / 2;  // pairs before MS (and MAG when the count is even)
        const bool has_mag = (t.size() - 1) % 2 == 0;
        const size_t ms_at = has_mag ? t.size() - 2 : t.size() - 1;
        g_via_count = 0;
        for (size_t k = 1; k + 1 < ms_at && g_via_count < 16; k += 2) {
            g_via[g_via_count][0] = static_cast<float>(std::atof(t[k].c_str()));
            g_via[g_via_count][1] = static_cast<float>(std::atof(t[k + 1].c_str()));
            ++g_via_count;
        }
        (void)pts;
        g_via_at = 0;
        g_via_mag = has_mag ? static_cast<float>(std::atof(t.back().c_str())) : 32000.0f;
        g_walk_target[0] = g_via[0][0];
        g_walk_target[1] = g_via[0][1];
        g_walk_to = g_via_count > 0;
        g_walk_sign = 1.0f;
        g_walk[0] = 0.0f;
        g_walk[1] = 1.0f;
        for (int k = 0; k < 4; ++k) g_stick[k] = 0;
        const long ms = std::strtol(t[ms_at].c_str(), nullptr, 10);
        g_stick_until = GetTickCount64() + static_cast<ULONGLONG>(ms);
        out("walkvia %d points for up to %ld ms (stick %.0f)", g_via_count, ms, g_via_mag);
        return true;
    }
    return false;
}

void run(const std::string& line) {
    std::vector<std::string> t;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace(static_cast<unsigned char>(line[i]))) ++i;
        size_t j = i;
        while (j < line.size() && !isspace(static_cast<unsigned char>(line[j]))) ++j;
        if (j > i) t.push_back(line.substr(i, j - i));
        i = j;
    }
    if (t.empty()) return;
    if (run_more(t)) return;
    const std::string& c = t[0];
    auto num = [&](size_t k, long dflt) { return k < t.size() ? std::strtol(t[k].c_str(), nullptr, 0) : dflt; };
    if (c == "pageshot" && t.size() > 1) {  // pageshot NAME: the settings page's picture (it is drawn after `shot`)
        settingsmenu_dump_page(t[1].c_str());
        out("pageshot %s", t[1].c_str());
        return;
    }
    if (c == "v100") {  // v100 [on|off|own]: Dark Souls 1.0's state (v100.h), the answer in the log
        v100::command(line.c_str());
        out("v100 %s", t.size() > 1 ? t[1].c_str() : "status");
        return;
    }
    if (c == "sfxlive" && t.size() > 2) {  // outside the chain below (its nesting is at the compiler's limit)
        sfx_set_live(num(1, 1) != 0, num(2, 1) != 0);
        out("sfxlive sway %ld actions %ld", num(1, 1), num(2, 1));
        return;
    }
    if (c == "camrec" && t.size() > 2) {  // outside the chain below (its nesting is at the compiler's limit)
        // camrec SECONDS NAME: the follow camera after each update to fpsu-camrec-NAME.csv (yaw, recentre, boost ...).
        camera_record(std::atof(t[1].c_str()), t[2].c_str());
        out("camrec %s %s", t[1].c_str(), t[2].c_str());
        return;
    }
    if (c == "camfix" || c == "camsettle") {  // outside the chain below
        // camfix 0|1: the follow camera's frame-time fix off (the game's per-frame weights) or on.
        // camsettle 0|1: the yaw settle scaled as a blend weight (up to 3.2.0) or as the kept share it is.
        if (c == "camfix") camera_set_enabled(num(1, 1) != 0);
        if (c == "camsettle") camera_set_settle_kept(num(1, 1) != 0);
        out("%s %ld", c.c_str(), num(1, 1));
        return;
    }
    if (c == "fxalign" && t.size() > 4) {  // outside the chain below (its nesting is at the compiler's limit)
        resolution_set_fx_align(static_cast<float>(std::atof(t[1].c_str())), static_cast<float>(std::atof(t[2].c_str())),
                                static_cast<float>(std::atof(t[3].c_str())), static_cast<float>(std::atof(t[4].c_str())));
        out("fxalign %s %s %s %s", t[1].c_str(), t[2].c_str(), t[3].c_str(), t[4].c_str());
        return;
    }
    if (c == "ab" && t.size() > 1) {
        // ab SECONDS ROUNDS A|B, or ab off (see struct Ab).
        Ab r;
        if (t[1] != "off") {
            // The text after the third word: "commandA|commandB".
            size_t p = 0;
            for (int word = 0; word < 3; ++word) {
                while (p < line.size() && isspace(static_cast<unsigned char>(line[p]))) ++p;
                while (p < line.size() && !isspace(static_cast<unsigned char>(line[p]))) ++p;
            }
            const std::string rest = line.substr(p);
            const size_t bar = rest.find('|');
            if (t.size() < 4 || bar == std::string::npos) {
                out("ab: usage ab SECONDS ROUNDS commandA|commandB");
                return;
            }
            r.on = true;
            r.secs = std::atof(t[1].c_str());
            if (r.secs < 2) r.secs = 2;
            r.rounds = static_cast<int>(num(2, 0));
            r.cmd[0] = rest.substr(0, bar);
            r.cmd[1] = rest.substr(bar + 1);
            for (std::string* s : {&r.cmd[0], &r.cmd[1]}) {
                while (!s->empty() && s->back() == ' ') s->pop_back();
                while (!s->empty() && s->front() == ' ') s->erase(s->begin());
            }
            LOG_INFO("ab: A \"%s\" and B \"%s\" by turns, %.0f s each, %d rounds%s", r.cmd[0].c_str(),
                     r.cmd[1].c_str(), r.secs, r.rounds, r.rounds ? "" : " (until ab off)");
        }
        {
            std::lock_guard<std::mutex> lock(g_ab_lock);
            g_ab_request = r;
            g_ab_requested = true;
        }
        out("ab %s", r.on ? "started" : "stopping");
    } else if (c == "say") {
        out("say %s", line.size() > 4 ? line.c_str() + 4 : "");
    } else if (c == "fps") {
        limiter_set_fps(static_cast<int>(num(1, 0)));
        out("fps %ld", num(1, 0));
    } else if (c == "fastmath" && t.size() > 1 && t[1] == "stats") {
        long calls = 0, particles = 0, ucalls = 0, groups = 0, eased = 0;
        rendermath_stats(&calls, &particles, &ucalls, &groups, &eased);
        out("fastmath stats: particle quad loop %ld calls, %ld particles; update loop %ld calls, %ld groups of four; "
            "eased curve %ld calls",
            calls, particles, ucalls, groups, eased);
    } else if (c == "fastmath" && t.size() > 3 && t[1] == "at") {
        const auto at = static_cast<uintptr_t>(std::strtoul(t[2].c_str(), nullptr, 16));
        out("fastmath at %X %ld: %d sites", static_cast<unsigned>(at), num(3, 1), rendermath_set_site(at, num(3, 1) != 0));
    } else if (c == "fastmath" && t.size() > 2 && t[1] == "relaxed") {
        out("fastmath relaxed %d", rendermath_set_relaxed(num(2, 1) != 0) ? 1 : 0);
    } else if (c == "fastmath" && t.size() > 2 && t[1] == "rxloops") {
        out("fastmath rxloops %d", rendermath_set_rx_loops(num(2, 1) != 0) ? 1 : 0);
    } else if (c == "fastmath" && t.size() > 2 && t[1] == "fused") {
        out("fastmath fused %d", rendermath_set_fused(num(2, 1) != 0) ? 1 : 0);
    } else if (c == "fastmath" && t.size() > 2) {
        const int table = t[1] == "effects" ? 1 : t[1] == "new" ? 2 : t[1] == "bone" ? 3 : 0;
        out("fastmath %s %ld: %d sites", t[1].c_str(), num(2, 1), rendermath_set_table(table, num(2, 1) != 0));
    } else if (c == "cull") {
        out("cull %ld: %s", num(1, 1), rendermath_set_cull(num(1, 1) != 0) ? "done" : "not installed");
    } else if (c == "passdump" && t.size() > 1) {
        // passdump NAME: the kept copy of the water's mirror scene (passcull 1, after a frame that drew it).
        g_passdump_name = t[1];
        g_passdump_requested = true;
    } else if (c == "phases" && t.size() > 1) {
        // phases on | add ADDR | groups | tasks | vt:SLOT TABLE: subsystem times of the frame function ([phases] lines
        // every 5 s). Patched on the game thread at a frame start.
        std::lock_guard<std::mutex> lock(g_game_lock);
        g_game_cmds.push_back(t);
    } else if (c == "inputcache") {
        unsigned long cached = 0, passed = 0;
        inputcache_stats(&cached, &passed);
        out("inputcache %d (cached %lu, passed %lu)", inputcache_set(t.size() > 1 ? static_cast<int>(num(1, 1)) : -1),
            cached, passed);
    } else if (c == "ssfilter") {
        out("ssfilter %d", d3dperf_set_filter(t.size() > 1 ? static_cast<int>(num(1, 1)) : -1));
    } else if (c == "d3dfast") {
        out("d3dfast %d", d3dperf_set_quick(t.size() > 1 ? static_cast<int>(num(1, 1)) : -1));
    } else if (c == "surfpool") {
        // surfpool [MASK]: pooled kinds (bit 0 depth-stencil, 1 offscreen, 2 render target), with the counts so far.
        unsigned long reused = 0, created = 0;
        surfpool_stats(&reused, &created);
        out("surfpool %d (reused %lu, created %lu)", surfpool_set_kinds(t.size() > 1 ? static_cast<int>(num(1, 7)) : -1),
            reused, created);
    } else if (c == "passcull") {
        // passcull [0|1|2]: the water's mirror scene drawn always, skipped while unused, or always skipped.
        if (t.size() > 1) passcull_set_mode(static_cast<int>(num(1, 1)));
        if (t.size() > 2) passcull_debug_color(static_cast<unsigned long>(std::strtoul(t[2].c_str(), nullptr, 16)));
        if (t.size() > 3) passcull_set_queries(static_cast<int>(num(3, 1)));
        if (t.size() > 4) passcull_debug_copy(static_cast<unsigned long>(std::strtoul(t[4].c_str(), nullptr, 16)));
        if (t.size() > 5) passcull_set_nomask(static_cast<int>(num(5, 0)));
        long c[7] = {};
        passcull_counters(c);
        out("passcull %d (unused for %d frames; read at once: first %ld, in a query %ld, no query %ld; queried reads %ld; "
            "frames visible %ld hidden %ld late %ld)", passcull_mode(), passcull_unused_frames(), c[0], c[1], c[2], c[3],
            c[4], c[5], c[6]);
    } else if (c == "pacetrace") {
        // pacetrace S: presents (with their frame boundaries), flips and the display's vertical blanks for S seconds
        // into pacetrace.csv (ScanWatch must be on for the blanks).
        scanwatch_trace(static_cast<int>(t.size() > 1 ? num(1, 10) : 10));
        out("pacetrace: in pacetrace.csv when done");
    } else if (c == "dxgipace") {
        // dxgipace [0|1|2] [HZ]: presenting through DXGI with the GPU flipping each frame when done (0), timed to the
        // game's steps by our presenting thread (1), or that thread flipping each frame as soon as it is ready (2);
        // HZ: as if the display refreshed at that rate.
        if (t.size() > 1) dxgipresent_set_pacing(static_cast<int>(num(1, 1)), nullptr);
        if (t.size() > 2) dxgipresent_test_refresh(static_cast<int>(num(2, 0)));
        out("dxgipace %d%s", dxgipresent_pacing(), dxgipresent_pacing_auto() ? " (auto)" : "");
    } else if (c == "evensteps" && t.size() > 1) {
        // evensteps 0|1: EvenFrameSteps for this session (the cap's schedule as the frames' clock).
        frame_set_even_steps(num(1, 1) != 0);
        out("evensteps %ld", num(1, 1));
    } else if (c == "dxgiprecopy" && t.size() > 1) {
        // dxgiprecopy 0|1: timed presenting copies each frame into the back buffer ahead and flips once the copy is
        // done (1), or copies it just before its flip (0).
        dxgipresent_set_precopy(static_cast<int>(num(1, 1)));
        out("dxgiprecopy %ld", num(1, 1));
    } else if (c == "dxgihdr") {
        // dxgihdr [0|1|2]: DxvkHdrSwapChain for this session (1 an FP16 scRGB, 2 an HDR10 swap chain on a display in
        // HDR).
        if (t.size() > 1) dxgipresent_set_hdr_chain(static_cast<int>(num(1, 0)));
        out("dxgihdr %d", dxgipresent_hdr_chain());
    } else if (c == "limitpoint" && t.size() > 1) {
        limiter_set_point(t[1] == "present" ? kLimitPresent : kLimitEarly);
        out("limitpoint %s", limiter_point() == kLimitPresent ? "present" : "early");
    } else if (c == "pad") {
        std::lock_guard<std::mutex> lock(g_pad_lock);
        g_pad_buttons = t.size() > 1 && t[1] != "none" ? parse_buttons(t[1]) : 0;
        g_pad_until = GetTickCount64() + static_cast<ULONGLONG>(num(2, 150));
        g_pad_lt = static_cast<BYTE>(num(3, 0));
        g_pad_rt = static_cast<BYTE>(num(4, 0));
        out("pad 0x%04X for %ld ms", g_pad_buttons, num(2, 150));
    } else if (c == "settings") {
        // settings 0|1: FPS Unlock Settings closed / open.
        if (t.size() > 1) settingsmenu_set_open(num(1, 1) != 0);
        out("settings %s", settingsmenu_is_open() ? "open" : "closed");
    } else if (c == "trace") {
        // trace 1|0: start / stop a movement trace capture (the F9 key).
        trace_request(num(1, 1) != 0);
        out("trace %s", num(1, 1) != 0 ? "start" : "stop");
    } else if (c == "stepdown") {
        // stepdown 0|1|2|3: FixStepDown (the snap reach and the wall rise) off / on (the retail clock) / on with
        // the reach rule of 2.0.0 to 3.1.0 (whole frames, tolerance 1.2) / on with the exact sliding window alone.
        if (t.size() > 1) snap_set_mode(static_cast<int>(num(1, 1)));
        long ahead = 0, dooms = 0, held = 0;
        snap_clock_counts(&ahead, &dooms, &held);
        out("stepdown %s (mode %d); wall rise cut in %ld frames; retail clock: %ld ground tests ahead, %ld without "
            "ground, %ld frames held level",
            snap_enabled() ? "on" : "off", snap_mode(), snap_wall_rise_count(), ahead, dooms, held);
    } else if (c == "landcarry") {
        // landcarry 0|1: the landing carry and the jump's own retail frame (part of FixStepDown's retail clock)
        // off / on (comparisons); alone it reports.
        if (t.size() > 1) snap_set_carry(num(1, 1) != 0);
        long landings = 0, frames = 0, jumps = 0, ended = 0, deferred = 0;
        snap_carry_counts(&landings, &frames, &jumps, &ended, &deferred);
        out("landcarry: %ld landings carried to their boundary over %ld frames (ended early: %ld in the air again, "
            "%ld on a ladder, %ld other); %ld jumps started a retail frame; %ld frames kept out of the air until "
            "their retail frame's end",
            landings, frames, ended / 10000, ended / 100 % 100, ended % 100, jumps, deferred);


    } else if (c == "wallrise") {
        // wallrise [N]: the last N (default 12) wall rises put back, newest first.
        SnapWallRise ev[64];
        const unsigned n = snap_wall_rise_events(ev, static_cast<unsigned>(num(1, 12)));
        const ULONGLONG now = GetTickCount64();
        out("wallrise: %ld in all, last %u:", snap_wall_rise_count(), n);
        for (unsigned i = 0; i < n; ++i) {
            out("  %.1f s ago body %08X at %.2f %.2f %.2f snap %+.3f lift %.3f dt %.4f", (now - ev[i].ms) / 1000.0,
                static_cast<unsigned>(reinterpret_cast<uintptr_t>(ev[i].body)), ev[i].pos[0], ev[i].pos[1], ev[i].pos[2],
                ev[i].snap, ev[i].lift, ev[i].dt);
        }
    } else if (c == "stepup") {
        // stepup 0|1|2: FixStepUp off / boost / window (comparisons); stepup alone reports.
        if (t.size() > 1) stepup_set_mode(static_cast<int>(num(1, 2)));
        out("stepup mode %d, %ld frames boosted (last %.3f), %ld windows redone, %ld blocked entries; wall rise cut in "
            "%ld frames", stepup_mode(), stepup_boosted_frames(), stepup_last_boost(), stepup_redone_windows(),
            stepup_blocked_entries(), snap_wall_rise_count());

    } else if (c == "walkto" && t.size() > 3) {
        std::lock_guard<std::mutex> lock(g_pad_lock);
        g_via_count = 0;
        g_walk_target[0] = static_cast<float>(std::atof(t[1].c_str()));
        g_walk_target[1] = static_cast<float>(std::atof(t[2].c_str()));
        g_walk_to = true;
        g_walk_sign = 1.0f;
        g_walk[0] = 0.0f;
        g_walk[1] = 1.0f;
        for (int k = 0; k < 4; ++k) g_stick[k] = 0;
        g_stick_until = GetTickCount64() + static_cast<ULONGLONG>(num(3, 5000));
        out("walkto %.2f %.2f for up to %ld ms", g_walk_target[0], g_walk_target[1], num(3, 5000));
    } else if (c == "walkdir" && t.size() > 3) {
        g_walk_to = false;
        // walkdir DX DZ MS [SIGN] [MAG]: see g_walk.
        std::lock_guard<std::mutex> lock(g_pad_lock);
        float dx = static_cast<float>(std::atof(t[1].c_str())), dz = static_cast<float>(std::atof(t[2].c_str()));
        const float l = std::sqrt(dx * dx + dz * dz);
        g_walk[0] = l > 0 ? dx / l : 0.0f;
        g_walk[1] = l > 0 ? dz / l : 0.0f;
        g_walk_sign = t.size() > 4 ? static_cast<float>(std::atof(t[4].c_str())) : 1.0f;
        g_walk_mag = t.size() > 5 ? static_cast<float>(std::atof(t[5].c_str())) : 32000.0f;
        for (int k = 0; k < 4; ++k) g_stick[k] = 0;
        g_stick_until = GetTickCount64() + static_cast<ULONGLONG>(num(3, 500));
        out("walkdir %.3f %.3f for %ld ms", g_walk[0], g_walk[1], num(3, 500));
    } else if (c == "stick") {
        std::lock_guard<std::mutex> lock(g_pad_lock);
        g_walk[0] = g_walk[1] = 0.0f;
        for (int k = 0; k < 4; ++k) g_stick[k] = static_cast<SHORT>(num(1 + k, 0));
        g_stick_until = GetTickCount64() + static_cast<ULONGLONG>(num(5, 500));
        out("stick %d %d %d %d for %ld ms", g_stick[0], g_stick[1], g_stick[2], g_stick[3], num(5, 500));
    } else if (c == "face" && t.size() > 1) {
        // face YAW: the player's facing (radians; forward is (sin, 0, cos)), physics +4 as Remastered's harness.
        const uintptr_t phys = player_physics();
        float f = static_cast<float>(std::atof(t[1].c_str()));
        DWORD old = 0;
        const bool ok = phys && VirtualProtect(reinterpret_cast<void*>(phys + 4), 4, PAGE_READWRITE, &old);
        if (ok) std::memcpy(reinterpret_cast<void*>(phys + 4), &f, 4);
        out("face %.4f: %s", f, ok ? "done" : "no player");
    } else if (c == "itemadd" && t.size() > 1) {
        // itemadd ID [COUNT] [CATEGORY]: put COUNT (1) of an item into the player's inventory (goods 0x40000000 by
        // default), as Prepare to Co-op's items::give: 0xC0B700 stdcall(PlayerGameData +0x1B8, category, id, n, 1, 0).
        const int slot = item_add(static_cast<uint32_t>(num(3, 0x40000000)), static_cast<int32_t>(num(1, 0)),
                                  static_cast<int32_t>(num(2, 1)));
        out("itemadd %ld x%ld: slot %d", num(1, 0), num(2, 1), slot);
    } else if (c == "sfxmode" && t.size() > 1) {
        g_sfx_mode = static_cast<int>(num(1, 0));
        out("sfxmode %d", g_sfx_mode);
    } else if ((c == "sfx" || c == "sfxat") && t.size() > 1) {
        // sfx ID [AHEAD] [UP] [SIDE]: effect ID once, AHEAD m in front of the player (4), UP m above its feet (1.5),
        // SIDE m to its right (0), turned as the player faces. sfxat ID X Y Z [YAW]: at a world position.
        auto fv = [&](size_t k) { return k < t.size() ? static_cast<float>(std::atof(t[k].c_str())) : 0.0f; };
        const uintptr_t phys = player_physics();
        float p[3] = {}, yaw = 0.0f;
        if (!phys || !safe_read(phys + 0x10, p, 12) || !safe_read(phys + 4, &yaw, 4)) {
            out("sfx: no player");
            return;
        }
        if (c == "sfxat") {
            p[0] = fv(2);
            p[1] = fv(3);
            p[2] = fv(4);
            if (t.size() > 5) yaw = fv(5);
        } else {
            const float ahead = t.size() > 2 ? fv(2) : 4.0f, up = t.size() > 3 ? fv(3) : 1.5f,
                        side = t.size() > 4 ? fv(4) : 0.0f;
            p[0] += std::sin(yaw) * ahead + std::cos(yaw) * side;
            p[1] += up;
            p[2] += std::cos(yaw) * ahead - std::sin(yaw) * side;
        }
        const int id = static_cast<int>(num(1, 0));
        int map = -1;
        safe_read(player_chr() + 0x444, &map, 4);
        const uint32_t group = sfx_group(static_cast<uint32_t>(map));
        const int slot = sfx_slot(static_cast<uint32_t>(map));
        // Owner: the collision part the player last stood on (physics +0x1C8, a map part like an object; its +8 map
        // reference and +0xF slot), else a placed character.
        uint32_t owner = 0, ref = 0;
        if (!safe_read(phys + 0x1C8, &owner, 4) || !owner || !safe_read(owner + 8, &ref, 4) || !ref) owner = sfx_owner(slot);
        const bool ok = owner ? spawn_sfx_owned(id, p, yaw, owner) : group && spawn_sfx(id, p, yaw, group);
        out("sfx handle %08X %08X %08X %08X %08X %08X", g_sfx_handle[0], g_sfx_handle[1], g_sfx_handle[2], g_sfx_handle[3],
            g_sfx_handle[4], g_sfx_handle[5]);
        out("sfx %d at %.3f %.3f %.3f yaw %.4f (map %08X slot %d owner %08X group %08X): %s", id, p[0], p[1], p[2], yaw,
            static_cast<unsigned>(map), slot, owner, group, ok ? "spawned" : "failed");
        {
            uint32_t w[6] = {};
            safe_read(player_chr(), w, sizeof(w));
            out("sfx fault at %08X address %08X code %08X; chr %08X: %08X %08X %08X %08X %08X %08X", g_sfx_fault[0],
                g_sfx_fault[1], g_sfx_fault[2], static_cast<unsigned>(player_chr()), w[0], w[1], w[2], w[3], w[4], w[5]);
        }
    } else if (c == "pos") {
        float p[3];
        if (player_position(p)) {
            uintptr_t wcm = 0, first = 0, chr = 0;
            int map = -1;
            if (safe_read(0x0137DC70, &wcm, 4) && wcm && safe_read(wcm + 4, &first, 4) && first &&
                safe_read(first, &chr, 4) && chr) {
                safe_read(chr + 0x444, &map, 4);
            }
            out("pos %.3f %.3f %.3f map 0x%08X", p[0], p[1], p[2], static_cast<unsigned>(map));
        } else {
            out("pos: no player");
        }
    } else if (c == "snaps" && t.size() > 1) {
        g_snap_name = t[1];
        g_snap_index = 0;
        g_snap_interval = static_cast<DWORD>(num(3, 100));
        g_snap_width = static_cast<UINT>(num(4, 640));
        g_snap_next = 0;
        g_snap_left = static_cast<LONG>(num(2, 10));
        out("snaps %s: %ld every %ld ms", t[1].c_str(), num(2, 10), num(3, 100));
    } else if (c == "snapring" && t.size() > 1) {
        if (g_ring_left > 0) {
            out("snapring: %s still running", g_ring_name.c_str());
        } else {
            g_ring_name = t[1];
            g_ring_width = static_cast<UINT>(num(3, 640));
            g_ring_n = static_cast<LONG>(num(2, 120));
            if (g_ring_n > 2000) g_ring_n = 2000;
            g_ring_ms.clear();
            InterlockedExchange(&g_ring_left, g_ring_n);
            out("snapring %s: %ld frames", t[1].c_str(), static_cast<long>(g_ring_n));
        }
    } else if (c == "rtseq" && t.size() > 2) {
        g_seq_name = t[1];
        g_seq_id = static_cast<int>(num(2, 0));
        g_seq_index = 0;
        g_seq_interval = static_cast<DWORD>(num(4, 33));
        g_seq_next = 0;
        g_seq_left = static_cast<LONG>(num(3, 10));
        out("rtseq %s: T%ld, %ld every %ld ms", t[1].c_str(), num(2, 0), num(3, 10), num(4, 33));
    } else if (c == "qptr" && t.size() > 1) {
        // The IDirect3DQuery9 pointer of query Qn.
        const int want = static_cast<int>(num(1, 0));
        std::lock_guard<std::mutex> lock(g_res_lock);
        for (const auto& kv : g_queries) {
            if (kv.second == want) out("qptr Q%d = %08X", want, static_cast<unsigned>(reinterpret_cast<uintptr_t>(kv.first)));
        }
    } else if (c == "findptr" && t.size() > 1) {
        const uint32_t v = static_cast<uint32_t>(std::strtoul(t[1].c_str(), nullptr, 16));
        MEMORY_BASIC_INFORMATION mbi{};
        uintptr_t a = 0x10000;
        int hits = 0;
        while (a < 0x7FFF0000 && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) && hits < 40) {
            const uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress), hi = lo + mbi.RegionSize;
            const bool rw = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                            (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
            if (rw) {
                for (uintptr_t q = lo; q + 4 <= hi && hits < 40; q += 4) {
                    uint32_t w = 0;
                    if (!safe_read_any(q, &w, 4)) break;
                    if (w == v) {
                        out("  findptr %08X at %08X", v, static_cast<unsigned>(q));
                        ++hits;
                    }
                }
            }
            a = hi;
        }
        out("findptr %08X: %d places", v, hits);
    } else if (c == "chrs") {
        // Characters by class (PlayerIns, ReplayGhostIns), found once by their vtable and kept: position, the class
        // of the manipulator the character holds (the first pointer in its first 0x200 bytes to an object with a
        // manipulator vtable) and its chr type word at +0x70. "chrs scan" searches again.
        std::vector<uintptr_t>& found = g_chrs_found;
        struct Known {
            uint32_t vt;
            const char* name;
        };
        static const Known kChr[] = {{0x0118A5D4, "PlayerIns"}, {0x0118A974, "ReplayGhostIns"}};
        static const Known kMan[] = {{0x0118DDEC, "NetworkManipulator"}, {0x0118E324, "ReplayManipulator"},
                                     {0x0118E23C, "PadManipulator"},     {0x0118DCCC, "NetAIManipulator"},
                                     {0x0118DB64, "ComManipulator"},     {0x0118D9EC, "ChrManipulator"}};
        if (found.empty() || (t.size() > 1 && t[1] == "scan")) {
            found.clear();
            MEMORY_BASIC_INFORMATION mbi{};
            uintptr_t a = 0x10000;
            while (a < 0x7FFF0000 && VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) && found.size() < 64) {
                const uintptr_t lo = reinterpret_cast<uintptr_t>(mbi.BaseAddress), hi = lo + mbi.RegionSize;
                const bool rw = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) &&
                                (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY));
                if (rw && lo >= 0x01400000) {
                    for (uintptr_t q = lo; q + 4 <= hi && found.size() < 64; q += 16) {
                        uint32_t w = 0;
                        if (!safe_read_any(q, &w, 4)) break;
                        for (const Known& k : kChr) {
                            if (w == k.vt) found.push_back(q);
                        }
                    }
                }
                a = hi;
            }
        }
        for (uintptr_t chr : found) {
            uint32_t vt = 0, ctrl = 0, phys = 0;
            float p[3] = {};
            if (!safe_read_any(chr, &vt, 4)) continue;
            const char* cls = "?";
            for (const Known& k : kChr) {
                if (vt == k.vt) cls = k.name;
            }
            if (*cls == '?') continue;  // freed or reused
            safe_read_any(chr + 0x28, &ctrl, 4);
            if (ctrl) safe_read_any(ctrl + 0x1C, &phys, 4);
            if (phys) safe_read_any(phys + 0x10, p, 12);
            const char* man = "-";
            uint32_t man_at = 0;
            for (uint32_t off = 4; off < 0x200 && *man == '-'; off += 4) {
                uint32_t ptr = 0, pvt = 0;
                if (!safe_read_any(chr + off, &ptr, 4) || ptr < 0x10000 || !safe_read_any(ptr, &pvt, 4)) continue;
                for (const Known& k : kMan) {
                    if (pvt == k.vt) {
                        man = k.name;
                        man_at = off;
                    }
                }
            }
            int type = 0;
            safe_read_any(chr + 0x70, &type, 4);
            out("  chr %08X %s pos %.2f %.2f %.2f type %d man %s (+0x%X)", static_cast<unsigned>(chr), cls, p[0], p[1],
                p[2], type, man, man_at);
        }
        out("chrs: %u", static_cast<unsigned>(found.size()));
    } else if (c == "peek" && t.size() > 1) {
        const uintptr_t a = std::strtoul(t[1].c_str(), nullptr, 16);
        const int n = static_cast<int>(num(2, 16));
        for (int i = 0; i < n && i < 256; i += 4) {
            uint32_t w[4] = {};
            if (!safe_read_any(a + i * 4, w, 16)) break;
            float f[4];
            std::memcpy(f, w, 16);
            out("  %08X: %08X %08X %08X %08X | %g %g %g %g", static_cast<unsigned>(a + i * 4), w[0], w[1], w[2], w[3],
                f[0], f[1], f[2], f[3]);
        }
    } else if (c == "poke" && t.size() > 2) {
        // poke ADDR VALUE [BYTES]: write 1 (default), 2 or 4 bytes (hex address, value as written: 0x.. or decimal).
        // E.g. the game's debug switches: 13784D2 PlayerNoDead, 13784EA AllNoDamage, 13784E9 AllNoDead.
        const uintptr_t a = std::strtoul(t[1].c_str(), nullptr, 16);
        const uint32_t v = static_cast<uint32_t>(std::strtoul(t[2].c_str(), nullptr, 0));
        const int n = static_cast<int>(num(3, 1));
        uint32_t before = 0;
        DWORD old = 0;
        if ((n == 1 || n == 2 || n == 4) && safe_read_any(a, &before, n) &&
            VirtualProtect(reinterpret_cast<void*>(a), n, PAGE_EXECUTE_READWRITE, &old)) {
            std::memcpy(reinterpret_cast<void*>(a), &v, n);
            VirtualProtect(reinterpret_cast<void*>(a), n, old, &old);
            out("poke %08X: %X -> %X (%d bytes)", static_cast<unsigned>(a), before, v, n);
        } else {
            out("poke %08X: not writable", static_cast<unsigned>(a));
        }
    } else if (c == "watch" && t.size() > 1) {
        // watch ADDR [ADDR ..] (hex, up to 4; xADDR = execute breakpoint, rADDR = read/write with the access order):
        // hardware watchpoints; the writers (callers, accesses) go to the main log on watchreport.
        uint32_t addr[4] = {};
        char modes[4] = {};
        int n = 0;
        for (size_t k = 1; k < t.size() && n < 4; ++k) {
            const char* p = t[k].c_str();
            const char m = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
            modes[n] = m == 'x' || m == 'r' ? m : 'a';
            if (modes[n] != 'a') ++p;
            addr[n++] = static_cast<uint32_t>(std::strtoul(p, nullptr, 16));
        }
        watch_arm_modes(addr, modes, n);
        g_watch_frames0 = g_game_frames;
        out("watch %08X (+%d more) armed (writers go to the main log on watchreport)", addr[0], n - 1);
    } else if (c == "watchreport") {
        watch_report_now();
        out("watchreport: see PTDE-FPS-Unlock.log (%ld game frames since armed)", g_game_frames - g_watch_frames0);
    } else if (c == "scanval") {
        g_scan_reg = static_cast<LONG>(num(1, 8));
        out("scanval: c%ld at the next %s upload (while a frame capture runs)", num(1, 8), g_vb_ps.c_str());
    } else if (c == "vbwatch") {
        g_vb_ps = t.size() > 1 ? t[1] : "";
        out("vbwatch %s", g_vb_ps.c_str());
    } else if (c == "dof") {
        resolution_set_smooth_dof(num(1, 1) != 0);
        out("dof %s", num(1, 1) != 0 ? "smooth (ours)" : "the game's");
    } else if (c == "dofstrength") {
        // dofstrength PCT: DepthOfFieldStrength for this session (100 = the game's).
        resolution_set_dof_strength(static_cast<float>(num(1, 100)) / 100.0f);
        out("dofstrength %ld%%", num(1, 100));
    } else if (c == "dofhr") {
        // dofhr PCT [FULL]: DepthOfFieldResolution with its widths at PCT percent of the game's (0: the game's levels),
        // FULL 1: levels 1 and 2 at the render size (full), else half.
        resolution_set_dof_resolution(static_cast<int>(num(1, 100)), num(2, 0) != 0);
        out("dofhr %ld %s", num(1, 100), num(2, 0) != 0 ? "full" : "half");
    } else if (c == "water" && t.size() > 1) {
        // water 0/1/2: the water's ripples at the game's 512x360, half the scene's size, the scene's size (needs
        // WaterResolution on at start for the hooks).
        resolution_set_water(static_cast<int>(num(1, 1)));
        out("water %ld", num(1, 1));
    } else if (c == "effects") {
        // effects 0/1/2/3: the game's low-resolution effects, ours at full resolution (8-bit), ours in float + dither,
        // ours at half resolution.
        resolution_set_effects(static_cast<int>(num(1, 3)));
        out("effects %ld", num(1, 3));
    } else if (c == "trails" && t.size() > 1) {
        // trails 0/1: FixSfxTrails off or on for this session (needs it on in the INI for the hook).
        sfx_trails_set(num(1, 1) != 0);
        out("trails %s", num(1, 1) != 0 ? "fixed" : "the game's own");
    } else if (c == "eventwaits" && t.size() > 1) {
        eventwaits_set(num(1, 1) != 0);
        out("eventwaits %s", num(1, 1) != 0 ? "fixed" : "the game's own");
    } else if (c == "footikprof") {
        // footikprof: start (again) timing the foot placement of every human character; footikprof report: its time
        // per call and per frame, for our character, the others placed (FootIkNpcs / FootIkPlayers) and the others left.
        if (t.size() > 1 && t[1] == "report") {
            char buf[480] = {};
            footik_profile_report(buf, sizeof(buf));
            out("%s", buf);
        } else {
            footik_profile_start();
            out("footikprof: started");
        }
    } else if (c == "footik") {
        // footik npcs|players 0|1: foot placement for the human NPCs / the other players while the game runs.
        if (t.size() > 2 && t[1] == "npcs") footik_set_npcs(num(2, 1) != 0);
        if (t.size() > 2 && t[1] == "players") footik_set_players(num(2, 1) != 0);
        out("footik npcs %d players %d", footik_npcs() ? 1 : 0, footik_players() ? 1 : 0);
    } else if (c == "uiscale" && t.size() > 1) {
        // uiscale N: the HUD at N percent for this session (at the menus' source, menuscale.cpp; else the layout's
        // corner groups, which need UIScale below 100 or FixAspectUI active at start for their hooks).
        if (menuscale_installed()) {
            menuscale_set(static_cast<int>(num(1, 100)), -1);
        } else {
            layout_set_scale(static_cast<int>(num(1, 100)));
        }
        out("uiscale %ld", num(1, 100));
    } else if (c == "uiscaleworld" && t.size() > 1) {
        // uiscaleworld N: the marks over things in the world at N percent for this session (at the menus' source; else
        // the layout's, which needs its hooks: UIScale or UIScaleWorld below 100, or FixAspectUI active, at start).
        if (menuscale_installed()) {
            menuscale_set(-1, static_cast<int>(num(1, 100)));
        } else {
            layout_set_world_scale(static_cast<int>(num(1, 100)));
        }
        out("uiscaleworld %ld", num(1, 100));
    } else if (c == "nearforce") {
        resolution_near_force(num(1, 1) != 0);
        out("nearforce %ld", num(1, 1));
    } else if (c == "neardump") {
        resolution_near_dump();
        out("neardump: requested");
    } else if (c == "gputime") {
        // gputime [N]: the GPU's time for each pass of the next N (default 120) frames, in the log when read back.
        InterlockedExchange(&g_gt_request, static_cast<LONG>(num(1, 120)));
        out("gputime: recording %ld frames", num(1, 120));
    } else if (c == "menuprobe") {
        // menuprobe [N]: the next N (default 400) calls of the menu context's transform and clipping methods in the
        // log, with the classes of the objects on the stack (menuscale.cpp).
        menuscale_probe(t.size() > 1 ? static_cast<int>(num(1, 400)) : 400);
        out("menuprobe");
    } else if (c == "menudlg") {
        // menudlg [N]: the next N (default 200) dialog draws in the log: class, current and file rectangles.
        menuscale_probe_dialogs(t.size() > 1 ? static_cast<int>(num(1, 200)) : 200);
        out("menudlg");
    } else if (c == "menuscale" && t.size() > 1) {
        // menuscale PCT [WORLD [TEXT [MENUS]]]: UIScale (and UIScaleWorld, UIScaleText: 0 = with each part,
        // UIScaleMenus: 0 = as UIScale) at the menus' source for this session.
        menuscale_set(static_cast<int>(num(1, 100)), static_cast<int>(num(2, num(1, 100))),
                      t.size() > 3 ? static_cast<int>(num(3, 0)) : -1, t.size() > 4 ? static_cast<int>(num(4, 0)) : -1);
        out("menuscale %ld %ld %ld %ld", num(1, 100), num(2, num(1, 100)), t.size() > 3 ? num(3, 0) : -1L,
            t.size() > 4 ? num(4, 0) : -1L);
    } else if (c == "uiscalemenus" && t.size() > 1) {
        // uiscalemenus N: the in-game menus at N percent about the middle of the screen (0 = as UIScale).
        menuscale_set(-1, -1, -1, static_cast<int>(num(1, 0)));
        out("uiscalemenus %ld", num(1, 0));
    } else if (c == "fixbossbar" && t.size() > 1) {
        // fixbossbar 0|1: FixBossBarOverlap for this session.
        menuscale_fix_boss_bar(num(1, 1) != 0);
        out("fixbossbar %ld", num(1, 1));
    } else if (c == "uiscaletext" && t.size() > 1) {
        // uiscaletext N: the HUD's letters at N percent of the game's size (0 = with each part) for this session.
        menuscale_set(-1, -1, static_cast<int>(num(1, 0)));
        out("uiscaletext %ld", num(1, 0));
    } else if (c == "uidump") {
        // uidump [N]: the next N (default 300) draws of the HUD and menu layout in the log, with the game code that
        // drew them (needs UIScale below 100 or FixAspectUI active).
        layout_dump(t.size() > 1 ? static_cast<int>(num(1, 300)) : 300);
        out("uidump");
    } else if (c == "drawmode") {
        drawdist_set_mode(static_cast<int>(num(1, 1)));
        out("drawmode %ld", num(1, 1));
    } else if (c == "occl") {
        // occl 0|1|2 (+4): OcclusionCulling off, the pieces DrawMapPieces adds, every map piece; +4 audit: what would
        // be skipped is drawn with its samples counted ([occl] audit lines, "wrong" for any seen).
        if (t.size() > 1) occl_set_mode(static_cast<int>(num(1, 1)));
        out("occl %d", occl_mode());
    } else if (c == "occlshow") {
        // occlshow 1: every OcclusionCulling candidate's box drawn as lines over the picture (no test).
        occl_set_show(static_cast<int>(num(1, 1)));
        out("occlshow %ld", num(1, 1));
    } else if (c == "occlvista") {
        // occlvista 1: OcclusionCulling leaves boxes over 150 m on a side alone (as before its own drawing decided).
        occl_set_vista_cap(static_cast<int>(num(1, 1)));
        out("occlvista %ld", num(1, 1));
    } else if (c == "occlinside") {
        // occlinside 0/1: DrawMapPieces' pieces of other rooms that hold the player left out (1) or drawn (0).
        occl_set_inside(num(1, 1) != 0);
        out("occlinside %ld", num(1, 1));
    } else if (c == "entwatch" && t.size() > 5) {
        // entwatch X Y Z R FRAMES: main-camera model draws whose box centre is within R of X Y Z, each frame.
        occl_watch(static_cast<float>(std::atof(t[1].c_str())), static_cast<float>(std::atof(t[2].c_str())),
                   static_cast<float>(std::atof(t[3].c_str())), static_cast<float>(std::atof(t[4].c_str())),
                   static_cast<int>(num(5, 100)));
        out("entwatch %s %s %s r %s: %ld frames", t[1].c_str(), t[2].c_str(), t[3].c_str(), t[4].c_str(), num(5, 100));
    } else if (c == "camspin") {
        const auto f = [&](size_t k) { return t.size() > k ? static_cast<float>(std::atof(t[k].c_str())) : 0.0f; };
        camera_set_spin(f(1), f(2), f(3), f(4));
        out("camspin %s", t.size() > 1 ? t[1].c_str() : "0");
    } else if (c == "camptr") {
        out("camptr %08X", static_cast<unsigned>(camera_follow_ptr()));
    } else if (c == "camhold") {
        camera_set_hold(num(1, 1) != 0);
        out("camhold %ld", num(1, 1));
    } else if (c == "occlrefl") {
        occl_set_refl(static_cast<int>(num(1, 1)));
        out("occlrefl %ld", num(1, 1));
    } else if (c == "occlobj") {
        occl_set_objshadow(static_cast<int>(num(1, 0)));
        out("occlobj %ld", num(1, 0));
    } else if (c == "occlfx") {
        occl_set_fx(static_cast<int>(num(1, 0)));
        out("occlfx %ld", num(1, 0));
    } else if (c == "zbias") {
        // zbias 0/1 [METRES MAX]: DrawMapPieces' added pieces drawn with a depth bias (1) or not (0): metres moved back
        // at the piece's nearest point, the most depth bias.
        const float k = t.size() > 2 ? static_cast<float>(std::atof(t[2].c_str())) : -1.0f,
                    s = t.size() > 3 ? static_cast<float>(std::atof(t[3].c_str())) : -1.0f;
        occl_set_zbias(num(1, 1) != 0, k, s);
        out("zbias %ld %g %g", num(1, 1), k, s);
    } else if (c == "floorlog") {
        // floorlog N: the player's floor changes (and its own groups) in the log for N s.
        drawdist_floorlog(static_cast<int>(num(1, 10)));
        out("floorlog %ld", num(1, 10));
    } else if (c == "shadowcull") {
        // shadowcull 0|1|2: shadow casters whose shadow cannot reach the view left out of the shadow maps (2: counted).
        occl_set_shadowcull(static_cast<int>(num(1, 1)));
        out("shadowcull %ld", num(1, 1));
    } else if (c == "zvp") {
        // zvp C: the depth levels through the viewport's depth range, C of the distance per level (0: DEPTHBIAS).
        if (t.size() > 1) {
            occl_set_zvp(static_cast<float>(std::atof(t[1].c_str())),
                         t.size() > 2 ? static_cast<float>(std::atof(t[2].c_str())) : -1.0f);
        }
        out("zvp %g", occl_zvp());
    } else if (c == "zprobe") {
        // zprobe SEED [EPS [WHICH]]: map pieces (WHICH 2: and objects) drawn +-EPS deeper by a hash of their model and
        // SEED (negative: the halves swapped), to find surfaces close enough in depth to fight; zprobe 0 = off.
        const float e = t.size() > 2 ? static_cast<float>(std::atof(t[2].c_str())) : -1.0f;
        occl_set_zprobe(static_cast<int>(num(1, 0)), e, t.size() > 3 ? static_cast<int>(num(3, 1)) : 0);
        out("zprobe %ld %g", num(1, 0), e);
    } else if (c == "entdump") {
        // entdump [N]: the next frame's model draws (up to N, default 2000) in the log, with their render target.
        occl_request_dump(t.size() > 1 ? static_cast<int>(num(1, 2000)) : 2000);  // -1: one line per pass
        out("entdump");
    } else if (c == "scenery") {
        // scenery 0/1: the scenery characters (Firelink's crow) kept active wherever their map is loaded.
        drawdist_set_scenery(static_cast<int>(num(1, 1)));
        out("scenery %ld", num(1, 1));
    } else if (c == "detailrules") {
        // detailrules 0|1: DrawMapPieces' detail rules off (every piece as the masks say, the generic depth bias) or on.
        drawdist_set_detail(static_cast<int>(num(1, 1)));
        out("detailrules %ld", num(1, 1));
    } else if (c == "drawwiden") {
        // drawwiden MASK: which managers adjacent/all widen (1 map pieces, 2 map effects, 4 point lights, 8 objects);
        // send drawmode again afterwards so the draw masks are rebuilt.
        drawdist_set_widen(static_cast<int>(num(1, 7)));
        out("drawwiden %ld", num(1, 7));
    } else if (c == "sway") {
        foliage_set_strength(static_cast<int>(num(1, 100)));
        out("sway %ld", num(1, 100));
    } else if (c == "swayspeed") {
        foliage_set_speed(static_cast<int>(num(1, 100)));
        out("swayspeed %ld", num(1, 100));
    } else if (c == "treesway") {
        // treesway 0|1: FoliageTreeSway off / on (at once); treesway alone reports.
        if (t.size() > 1) foliage_set_trees(num(1, 1) != 0);
        out("treesway %s", foliage_trees() ? "on" : "off");
    } else if (c == "swaystats") {
        foliage_log_stats();
        out("swaystats: see the log");
    } else if (c == "fxlodpct") {
        drawdist_set_effect_lod(static_cast<int>(num(1, 100)));
        out("fxlodpct %ld", num(1, 100));
    } else if (c == "lodpct") {
        drawdist_set_lod(static_cast<int>(num(1, 100)));
        out("lodpct %ld", num(1, 100));
    } else if (c == "aadepth") {
        atoc_set_depth_diag(static_cast<int>(num(1, 0)));
        out("aadepth %ld", num(1, 0));
    } else if (c == "dither") {
        // dither 0/1/2: the 2.9.0 ordered dither, the noise fixed, the noise new every frame (the default).
        resolution_set_dither_mode(static_cast<int>(num(1, 2)));
        out("dither %ld", num(1, 2));
    } else if (c == "atoc") {
        // atoc 0/1/2: AlphaToCoverage off, plain coverage, sharpened coverage (the default) for this session.
        atoc_set_mode(static_cast<int>(num(1, 2)));
        out("atoc %ld", num(1, 2));
    } else if (c == "aa") {
        // aa 0/1/2: the anti-aliasing switch (atoc.h): the game's option (followed every frame), on, off.
        const bool live = atoc_aa_switch(static_cast<int>(num(1, 1)));
        out("aa %ld: %s, scene multisampled now: %s", num(1, 1), live ? "switched" : "the game's tests are its own",
            atoc_aa_on() ? "yes" : "no");
    } else if (c == "dofforce") {
        resolution_force_dof_level(static_cast<int>(num(1, 0)));
        out("dofforce %ld", num(1, 0));
    } else if (c == "god") {
        g_god = num(1, 1) != 0;
        out("god %d", g_god ? 1 : 0);
    } else if (c == "pscwatch" && t.size() > 2) {
        if (g_psc_left > 0) {
            out("pscwatch: %s still running", g_psc_name.c_str());
        } else {
            g_psc_name = t[1];
            g_psc_rows.clear();
            g_psc_last_frame = -1;
            g_psc_span = t.size() > 6 && num(4, 1) > 1 ? num(4, 1) : 1;
            g_psc_wmin = t.size() > 6 ? static_cast<float>(std::atof(t[5].c_str())) : -3.4e38f;
            g_psc_wmax = t.size() > 6 ? static_cast<float>(std::atof(t[6].c_str())) : 3.4e38f;
            g_psc_reg = static_cast<LONG>(num(2, 0));
            InterlockedExchange(&g_psc_left, num(3, 300));
            out("pscwatch %s: c%ld for %ld frames", t[1].c_str(), num(2, 0), num(3, 300));
        }
    } else if (c == "probe" && t.size() > 1) {
        // probe NAME FRAMES: sample the addresses in NAME.addrs at the start of each frame (see probe_frame).
        probe_start(t[1], num(2, 20));
    } else if (c == "forcedt") {
        // forcedt RATE: the world steps 1/RATE s every frame whatever the frame time; forcedt 0 = measured again.
        const long rate = num(1, 0);
        frame_force_step(rate > 0 ? 1.0f / static_cast<float>(rate) : 0.0f);
        out("forcedt %ld", rate);
    } else if (c == "memsnap" && t.size() > 1) {
        if (g_memsnap_left > 0) {
            out("memsnap: %s still running", g_memsnap_name.c_str());
        } else {
            g_memsnap_name = t[1];
            g_memsnap_index = 0;
            InterlockedExchange(&g_memsnap_left, num(2, 4));
            out("memsnap %s: %ld frames", t[1].c_str(), num(2, 4));
        }
    } else if (c == "shot" && t.size() > 1) {
        g_shot_name = t[1];
        g_shot_requested = true;
    } else if (c == "rtdump" && t.size() > 1) {
        g_dump_name = t[1];
        g_dump_id = t.size() > 2 ? static_cast<int>(num(2, -1)) : -1;
        g_dump_requested = true;
    } else if (c == "frame" && t.size() > 1) {
        g_frame_name = t[1];
        g_frame_requested = true;
    } else if (c == "frameocc" && t.size() > 1) {
        g_frame_name = t[1];
        g_occ_requested = true;
        g_frame_requested = true;
    } else if (c == "shotfb" && t.size() > 1) {
        g_shotfb_name = t[1];
        g_shotfb_requested = true;
    } else if (c == "capture") {
        profile_request_capture();
        out("capture requested (the [prof] lines go to the main log in about 12 s)");
    } else if (c == "dofrepair") {
        // dofrepair N: the next N direct depth of field composites are put right at once (dof_repair), as in a frame
        // that reads its targets before the camera blur; the picture should stay the same.
        resolution_force_dof_repair(static_cast<int>(num(1, 1)));
        out("dofrepair %ld", num(1, 1));
    } else if (c == "swapoff") {
        resolution_set_swap_off_mask(static_cast<int>(num(1, 0)));
        out("swapoff 0x%lX", num(1, 0));
    } else if (c == "reduce") {
        resolution_set_present_reduce(num(1, 1) != 0);
        out("reduce %ld", num(1, 1));
    } else if (c == "fakefocus") {
        set_fake_focus(num(1, 1) != 0);
        out("fakefocus %d", g_fake_focus ? 1 : 0);
    } else if (c == "hp") {
        int hp[2] = {};
        const uintptr_t chr = player_chr();
        if (chr && safe_read(chr + 0x2D4, hp, 8)) {
            out("hp %d / %d", hp[0], hp[1]);
        } else {
            out("hp: no player");
        }
    } else if (c == "flag" || c == "setflag" || c == "tp" || c == "warp" || c == "speffect" || c == "itemget" ||
               c == "actionbox" ||
               c == "anim" || c == "ent" || c == "objscan" || c == "objpath" || c == "track" ||
               c == "warpchr" || c == "tpr" || c == "atkref") {
        std::lock_guard<std::mutex> lock(g_game_lock);
        g_game_cmds.push_back(t);
    } else if (c == "queries") {
        g_query_frames = static_cast<LONG>(num(1, 10));
        out("queries: logging occlusion results for %ld frames", num(1, 10));
    } else {
        char reply[512] = {};
        const RemoteExtension ext = g_extension;
        if (ext && ext(line.c_str(), reply, sizeof(reply))) {
            out("%s", reply);
        } else {
            out("unknown command: %s", line.c_str());
        }
    }
}

DWORD WINAPI poll_thread(void*) {
    wchar_t path[MAX_PATH];
    std::swprintf(path, MAX_PATH, L"%s\\fpsu-cmd.txt", g_dir);
    wchar_t taken[MAX_PATH];
    std::swprintf(taken, MAX_PATH, L"%s\\fpsu-cmd.taken", g_dir);
    for (;;) {
        Sleep(100);
        std::vector<std::string> queued;
        {
            std::lock_guard<std::mutex> lock(g_queue_lock);
            queued.swap(g_queue);
        }
        for (const std::string& line : queued) run(line);
        // Taken by renaming it first: a line appended between a read and a delete would be lost.
        if (!MoveFileExW(path, taken, MOVEFILE_REPLACE_EXISTING)) continue;
        FILE* f = _wfopen(taken, L"rb");
        if (!f) continue;
        std::string text;
        char buf[4096];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        std::fclose(f);
        DeleteFileW(taken);
        size_t i = 0;
        while (i < text.size()) {
            size_t j = text.find('\n', i);
            if (j == std::string::npos) j = text.size();
            std::string line = text.substr(i, j - i);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) run(line);
            i = j + 1;
        }
    }
}

}  // namespace

std::string remote_shader_name(void* shader) { return shader_name(shader); }

void remote_set_shader_dumps(bool on) { g_shader_dumps = on; }

// RemoteDeviceHooks = false: the device's methods are left alone (no frame logs, screenshots, resource or shader
// tracking), so speed measurements see the game's render thread without this layer. Under DXVK the hooks share the
// method table with FilterSamplerStates' and its per-frame check would also start its cache over every frame.
int g_device_hooks = 1;
void remote_set_device_hooks(int mode) { g_device_hooks = mode; }

bool remote_start() {
    GetModuleFileNameW(nullptr, g_dir, MAX_PATH);
    wchar_t* slash = wcsrchr(g_dir, L'\\');
    if (slash) *slash = 0;
    g_t0 = GetTickCount64();
    g_on = true;
    out("remote control on (build %s %s)", __DATE__, __TIME__);
    HANDLE h = CreateThread(nullptr, 0, &poll_thread, nullptr, 0, nullptr);
    if (h) CloseHandle(h);
    LOG_INFO("RemoteControl: commands from fpsu-cmd.txt, results in fpsu-remote.txt (development only)");
    return true;
}

bool remote_enabled() { return g_on; }
void remote_set_extension(RemoteExtension fn) { g_extension = fn; }

void remote_queue(const std::string& commands) {
    size_t i = 0;
    while (i <= commands.size()) {
        size_t j = commands.find(';', i);
        if (j == std::string::npos) j = commands.size();
        std::string line = commands.substr(i, j - i);
        while (!line.empty() && line.back() == ' ') line.pop_back();
        while (!line.empty() && line.front() == ' ') line.erase(line.begin());
        if (!line.empty()) {
            LOG_INFO("RemoteControlStartup: %s", line.c_str());
            queue_command(line);
        }
        i = j + 1;
    }
}

void remote_hook_device(IDirect3DDevice9* dev) {
    if (!g_on || !dev || !g_device_hooks) return;
    HMODULE x = GetModuleHandleW(L"d3dx9_43.dll");
    if (!x) x = LoadLibraryW(L"d3dx9_43.dll");
    if (x) {
        x_save_surface = reinterpret_cast<SaveSurfaceFn>(GetProcAddress(x, "D3DXSaveSurfaceToFileW"));
        x_disassemble = reinterpret_cast<DisassembleFn>(GetProcAddress(x, "D3DXDisassembleShader"));
    }
    hook(dev, kPresent, o_present, reinterpret_cast<void*>(&hk_present));
    if (g_device_hooks == 2) {  // Present only: screenshots, nothing on the per-draw path (speed measurements)
        out("device hooked: Present only (d3dx %s)", x_save_surface ? "found" : "MISSING");
        return;
    }
    hook(dev, kCreateTexture, o_create_texture, reinterpret_cast<void*>(&hk_create_texture));
    hook(dev, kCreateRenderTarget, o_create_rt, reinterpret_cast<void*>(&hk_create_rt));
    hook(dev, kCreateDepth, o_create_depth, reinterpret_cast<void*>(&hk_create_depth));
    hook(dev, kGetRTData, o_get_rt_data, reinterpret_cast<void*>(&hk_get_rt_data));
    hook(dev, kStretchRect, o_stretch, reinterpret_cast<void*>(&hk_stretch));
    hook(dev, kColorFill, o_color_fill, reinterpret_cast<void*>(&hk_color_fill));
    hook(dev, kSetRenderTarget, o_set_rt, reinterpret_cast<void*>(&hk_set_rt));
    hook(dev, kSetDepth, o_set_depth, reinterpret_cast<void*>(&hk_set_depth));
    hook(dev, kClear, o_clear, reinterpret_cast<void*>(&hk_clear));
    hook(dev, kSetViewport, o_set_viewport, reinterpret_cast<void*>(&hk_set_viewport));
    hook(dev, kSetRenderState, o_set_rs, reinterpret_cast<void*>(&hk_set_rs));
    hook(dev, kSetTexture, o_set_texture, reinterpret_cast<void*>(&hk_set_texture));
    hook(dev, kSetScissor, o_set_scissor, reinterpret_cast<void*>(&hk_set_scissor));
    hook(dev, 69, o_set_sampler, reinterpret_cast<void*>(&hk_set_sampler));
    hook(dev, kDrawPrim, o_draw, reinterpret_cast<void*>(&hk_draw));
    hook(dev, kDrawIdxPrim, o_draw_idx, reinterpret_cast<void*>(&hk_draw_idx));
    hook(dev, kDrawPrimUP, o_draw_up, reinterpret_cast<void*>(&hk_draw_up));
    hook(dev, kDrawIdxPrimUP, o_draw_idx_up, reinterpret_cast<void*>(&hk_draw_idx_up));
    hook(dev, kCreateVS, o_create_vs, reinterpret_cast<void*>(&hk_create_vs));
    hook(dev, kSetVS, o_set_vs, reinterpret_cast<void*>(&hk_set_vs));
    hook(dev, kCreatePS, o_create_ps, reinterpret_cast<void*>(&hk_create_ps));
    hook(dev, kSetPS, o_set_ps, reinterpret_cast<void*>(&hk_set_ps));
    hook(dev, kSetPSConstF, o_set_ps_const, reinterpret_cast<void*>(&hk_set_ps_const));
    hook(dev, kSetVSConstF, o_set_vs_const, reinterpret_cast<void*>(&hk_set_vs_const));
    hook(dev, kCreateQuery, o_create_query, reinterpret_cast<void*>(&hk_create_query));
    hook(dev, 3, o_test_level, reinterpret_cast<void*>(&hk_test_level));       // `lostquery`
    hook(dev, 16, o_reset_device, reinterpret_cast<void*>(&hk_reset_device));  // `lostquery`
    {
        IDirect3DVertexBuffer9* vb = nullptr;
        if (SUCCEEDED(dev->CreateVertexBuffer(16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_SYSTEMMEM, &vb, nullptr)) && vb) {
            IDirect3DDevice9* real = nullptr;
            if (SUCCEEDED(vb->GetDevice(&real)) && real) {
                if (real != dev) g_real_dev = real;  // kept for the device's life (one reference)
                else real->Release();
            }
            vb->Release();
        }
    }
    out("device hooked (d3dx %s)%s", x_save_surface ? "found" : "MISSING",
        g_real_dev ? "; another device object lies under it (frame logs check its viewport and scissor)" : "");
}

// `ab`: any button, trigger or stick off its dead zone (XInput's) marks the window as touched.
static void note_input(const XState* r) {
    const auto off = [](int v, int dead) { return v > dead || v < -dead; };
    if (r->buttons || r->lt > 30 || r->rt > 30 || off(r->lx, 7849) || off(r->ly, 7849) || off(r->rx, 8689) ||
        off(r->ry, 8689)) {
        InterlockedExchange(&g_input_tick, static_cast<LONG>(GetTickCount()));
    }
}

void remote_pad(DWORD index, void* state, DWORD* result) {
    if (g_on && state && result && *result == 0) note_input(static_cast<const XState*>(state));
    if (!g_on || index != 0 || !state || !result) return;
    std::lock_guard<std::mutex> lock(g_pad_lock);
    const ULONGLONG now = GetTickCount64();
    // Only while a command holds input: otherwise slot 0 reads exactly as the real one (a player's own pad on
    // another slot must not lose to an always-connected idle slot 0).
    // and for 30 s after it, so a sequence of presses does not reconnect the pad each time (the game ignores a
    // freshly connected pad briefly).
    if (now >= g_pad_until + 30000 && now >= g_stick_until + 30000) return;
    auto* s = static_cast<XState*>(state);
    if (*result != 0) {
        std::memset(s, 0, sizeof(*s));
        *result = 0;
    }
    if (now < g_pad_until) {
        s->buttons |= g_pad_buttons;
        if (g_pad_lt) s->lt = g_pad_lt;
        if (g_pad_rt) s->rt = g_pad_rt;
    }
    if (now < g_stick_until && g_walk_to) {
        float pp[3];
        if (player_position(pp)) {
            float dx = g_walk_target[0] - pp[0], dz = g_walk_target[1] - pp[2];
            float d = std::sqrt(dx * dx + dz * dz);
            if (g_via_count > 0 && g_via_at + 1 < g_via_count && d < 0.6f) {
                ++g_via_at;
                g_walk_target[0] = g_via[g_via_at][0];
                g_walk_target[1] = g_via[g_via_at][1];
                dx = g_walk_target[0] - pp[0];
                dz = g_walk_target[1] - pp[2];
                d = std::sqrt(dx * dx + dz * dz);
            }
            if (d < 0.12f) {
                g_walk_to = false;
                g_walk[0] = g_walk[1] = 0.0f;
                g_stick_until = now;
            } else {
                g_walk[0] = dx / d;
                g_walk[1] = dz / d;
                g_walk_mag = d > 0.6f ? 32000.0f : 12000.0f;  // slower near the point (above the dead zone)
                if (g_via_count > 0) g_walk_mag = g_via_at + 1 < g_via_count || d > 0.6f ? g_via_mag : 12000.0f;
            }
        }
    }
    if (now < g_stick_until) {
        if (g_walk[0] || g_walk[1]) {
            const uint32_t cam = camera_follow_ptr();
            float m[12];
            if (cam && safe_read_any(cam + 0x10, m, sizeof(m))) {
                float rx = m[0], rz = m[2], fx = m[8], fz = m[10];
                const float rl = std::sqrt(rx * rx + rz * rz), fl = std::sqrt(fx * fx + fz * fz);
                if (rl > 1e-3f && fl > 1e-3f) {
                    rx /= rl; rz /= rl; fx /= fl; fz /= fl;
                    const float a = (g_walk[0] * rx + g_walk[1] * rz) * g_walk_sign, b = g_walk[0] * fx + g_walk[1] * fz;
                    s->lx = static_cast<SHORT>(a * g_walk_mag);
                    s->ly = static_cast<SHORT>(b * g_walk_mag);
                }
            }
        } else if (g_stick[0] || g_stick[1]) {
            s->lx = g_stick[0];
            s->ly = g_stick[1];
        }
        if (g_stick[2] || g_stick[3]) { s->rx = g_stick[2]; s->ry = g_stick[3]; }
    }
    s->packet += ++g_packet;
    note_input(s);  // RemoteControl's own input too (tests)
}

void remote_game_frame() {
    if (!g_on) return;
    ++g_game_frames;
    memsnap_frame();
    probe_frame();
    if (g_god) god_tick();
    track_frame();
    if (g_warp_until && GetTickCount64() < g_warp_until) warp_chr(g_warp_who, g_warp_region);
    if (g_hold_until && GetTickCount64() < g_hold_until) {
        const uintptr_t phys = player_physics();
        if (phys) std::memcpy(reinterpret_cast<void*>(phys + 0x10), g_hold_pos, sizeof(g_hold_pos));
    }
    if (g_tp_prompt_frames > 0 && --g_tp_prompt_frames == 0) {
        LOG_INFO("[cmd] tp: action prompt %s", tp_clear_prompt() ? "cleared" : "not cleared (fault)");
    }
    std::vector<std::vector<std::string>> cmds;
    {
        std::lock_guard<std::mutex> lock(g_game_lock);
        if (g_game_cmds.empty()) return;
        cmds.swap(g_game_cmds);
    }
    for (const auto& t : cmds) run_game(t);
}

#else  // FPSU_DIAGNOSTICS
std::string remote_shader_name(void*) { return "none"; }
void remote_set_extension(RemoteExtension) {}

void remote_game_frame() {}
bool remote_start() { return false; }
void remote_set_shader_dumps(bool) {}
void remote_set_device_hooks(int) {}
bool remote_enabled() { return false; }
void remote_queue(const std::string&) {}
void remote_hook_device(IDirect3DDevice9*) {}
void remote_pad(DWORD, void*, DWORD*) {}

#endif  // FPSU_DIAGNOSTICS
