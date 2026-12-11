#include "lang.h"
#include "buildnotice.h"

#include "log.h"

#include <d3d9.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using CreateFn = IDirect3D9*(WINAPI*)(UINT);
using CreateDeviceFn = HRESULT(WINAPI*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*,
                                        IDirect3DDevice9**);
using PresentFn = HRESULT(WINAPI*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
constexpr int kCreateDeviceSlot = 16;  // IDirect3D9
constexpr int kPresentSlot = 17;       // IDirect3DDevice9
constexpr ULONGLONG kShownMs = 60000;

CreateFn g_create = nullptr;
CreateDeviceFn g_create_device = nullptr;
PresentFn g_present = nullptr;
std::vector<std::wstring> g_lines;
std::wstring g_name;       // the mod's name in the first line
unsigned g_for_lang = 0;   // lang_generation() the picture was made with

// The four lines in the language known by now (gamelang_init_no_game, from the worker thread: the INI's Language, else
// Windows' own; English until then, and the picture is made again when it changes).
void make_lines() {
    wchar_t first[192] = L"";
    _snwprintf_s(first, _TRUNCATE, tr(L"%s is not running"), g_name.c_str());
    g_lines = {first,
               tr(L"This DARKSOULS.exe is not the build the mod supports: the final version of Dark Souls:"),
               tr(L"Prepare to Die Edition that was released on Steam June 15 2015."),
               tr(L"The game runs as it does without the mod.")};
}
ULONGLONG g_first = 0;
bool g_over = false;
IDirect3DTexture9* g_tex = nullptr;
int g_text_w = 0, g_text_h = 0, g_for_w = 0, g_for_h = 0;

void** import_slot() {
    auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386) return nullptr;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    for (; desc->Name; ++desc) {
        if (_stricmp(reinterpret_cast<const char*>(base + desc->Name), "d3d9.dll") != 0) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA32*>(
            base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
        auto* slots = reinterpret_cast<void**>(base + desc->FirstThunk);
        for (int i = 0; names[i].u1.AddressOfData; ++i) {
            if (names[i].u1.Ordinal & IMAGE_ORDINAL_FLAG32) continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), "Direct3DCreate9") == 0) return &slots[i];
        }
    }
    return nullptr;
}

// Replaces one slot of the object's vtable; returns what was there (nullptr if it is ours already or cannot be set).
void* patch_slot(void* object, int slot, void* hook) {
    void** vtable = *reinterpret_cast<void***>(object);
    if (vtable[slot] == hook) return nullptr;
    DWORD old = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old)) return nullptr;
    void* original = vtable[slot];
    vtable[slot] = hook;
    DWORD ignored = 0;
    VirtualProtect(&vtable[slot], sizeof(void*), old, &ignored);
    return original;
}

// The lines as white text (the first gold) on a translucent dark box, rendered with GDI into a managed texture (it
// lives through the game's Reset, which is not hooked).
bool build(IDirect3DDevice9* dev, int screen_w, int screen_h) {
    const int ref = (std::min)(screen_h, screen_w * 9 / 16);
    int px = (std::max)(16, ref / 38);
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return false;
    HFONT font = nullptr;
    HGDIOBJ old_font = nullptr;
    int w = 0;
    for (int pass = 0; pass < 4; ++pass) {
        HFONT f = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                              CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, lang_font(L"Segoe UI"));
        HGDIOBJ was = SelectObject(dc, f);
        if (!old_font) old_font = was;
        if (font) DeleteObject(font);
        font = f;
        w = 0;
        for (const auto& l : g_lines) {
            SIZE sz{};
            GetTextExtentPoint32W(dc, l.c_str(), static_cast<int>(l.size()), &sz);
            w = (std::max)(w, static_cast<int>(sz.cx));
        }
        const int room = screen_w * 94 / 100 - 2 * px;
        if (w <= room || px <= 12 || w <= 0) break;
        px = (std::max)(12, px * room / w);
    }
    const int line_h = px + px / 4, pad = px;
    g_text_w = w + 2 * pad;
    g_text_h = static_cast<int>(g_lines.size()) * line_h + 2 * pad;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = g_text_w;
    bi.bmiHeader.biHeight = -g_text_h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        std::memset(bits, 0, static_cast<size_t>(g_text_w) * g_text_h * 4);
        SetBkMode(dc, TRANSPARENT);
        for (size_t i = 0; i < g_lines.size(); ++i) {
            SetTextColor(dc, i == 0 ? RGB(232, 196, 104) : RGB(255, 255, 255));
            TextOutW(dc, pad, pad + static_cast<int>(i) * line_h, g_lines[i].c_str(),
                     static_cast<int>(g_lines[i].size()));
        }
        GdiFlush();
        if (g_tex) g_tex->Release();
        g_tex = nullptr;
        D3DLOCKED_RECT lr{};
        if (SUCCEEDED(dev->CreateTexture(g_text_w, g_text_h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_tex, nullptr)) &&
            g_tex && SUCCEEDED(g_tex->LockRect(0, &lr, nullptr, 0))) {
            // GDI leaves alpha at 0: the text's coverage (its brightest channel) over a box of 70% black.
            for (int y = 0; y < g_text_h; ++y) {
                const auto* src = static_cast<const uint32_t*>(bits) + static_cast<size_t>(y) * g_text_w;
                auto* dst = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch);
                for (int x = 0; x < g_text_w; ++x) {
                    const uint32_t c = src[x] & 0x00FFFFFF;
                    const uint32_t cover = (std::max)((std::max)((c >> 16) & 0xFF, (c >> 8) & 0xFF), c & 0xFF);
                    const uint32_t alpha = 179 + cover * (255 - 179) / 255;
                    dst[x] = (alpha << 24) | c;
                }
            }
            g_tex->UnlockRect(0);
            ok = true;
        } else if (g_tex) {
            g_tex->Release();
            g_tex = nullptr;
        }
        SelectObject(dc, old_bmp);
    }
    if (bmp) DeleteObject(bmp);
    SelectObject(dc, old_font);
    DeleteObject(font);
    DeleteDC(dc);
    return ok;
}

void draw(IDirect3DDevice9* dev) {
    IDirect3DSurface9* back = nullptr;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) || !back) return;
    D3DSURFACE_DESC bd{};
    back->GetDesc(&bd);
    const int sw = static_cast<int>(bd.Width), sh = static_cast<int>(bd.Height);
    const unsigned lang = lang_generation();
    if (!g_tex || g_for_w != sw || g_for_h != sh || g_for_lang != lang) {
        make_lines();
        if (!build(dev, sw, sh)) {
            back->Release();
            return;
        }
    }
    g_for_w = sw;
    g_for_h = sh;
    g_for_lang = lang;
    // Made and released each frame: a state block left alive would fail the game's next Reset, which is not hooked.
    IDirect3DStateBlock9* state = nullptr;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &state)) || !state) {
        back->Release();
        return;
    }
    state->Capture();
    IDirect3DSurface9* old_rt = nullptr;
    IDirect3DSurface9* old_ds = nullptr;
    if (FAILED(dev->GetRenderTarget(0, &old_rt))) old_rt = nullptr;
    if (FAILED(dev->GetDepthStencilSurface(&old_ds))) old_ds = nullptr;
    const D3DVIEWPORT9 vp{0, 0, bd.Width, bd.Height, 0.0f, 1.0f};
    dev->SetRenderTarget(0, back);
    dev->SetDepthStencilSurface(nullptr);
    dev->SetViewport(&vp);
    if (SUCCEEDED(dev->BeginScene())) {
        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(nullptr);
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        dev->SetTexture(0, g_tex);
        struct Vertex {
            float x, y, z, rhw, u, v;
        };
        const float x0 = static_cast<float>((sw - g_text_w) / 2) - 0.5f, y0 = static_cast<float>(sh / 12) - 0.5f;
        const float x1 = x0 + static_cast<float>(g_text_w), y1 = y0 + static_cast<float>(g_text_h);
        const Vertex quad[4] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, quad, sizeof(Vertex));
        dev->EndScene();
    }
    dev->SetRenderTarget(0, old_rt ? old_rt : back);
    dev->SetDepthStencilSurface(old_ds);
    if (old_rt) old_rt->Release();
    if (old_ds) old_ds->Release();
    state->Apply();
    state->Release();
    back->Release();
}

bool draw_guarded(IDirect3DDevice9* dev) {
    __try {
        draw(dev);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

HRESULT WINAPI hk_present(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty) {
    if (!g_over) {
        const ULONGLONG now = GetTickCount64();
        if (!g_first) {
            g_first = now;
            LOG_INFO("Unsupported build: the notice is on screen for the first %d s", static_cast<int>(kShownMs / 1000));
        }
        if (now - g_first > kShownMs) {
            g_over = true;
            if (g_tex) g_tex->Release();
            g_tex = nullptr;
        } else if (!draw_guarded(dev)) {
            g_over = true;
        }
    }
    return g_present(dev, src, dst, wnd, dirty);
}

HRESULT WINAPI hk_create_device(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags,
                                D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out) {
    const HRESULT hr = g_create_device(d3d, adapter, type, wnd, flags, pp, out);
    if (SUCCEEDED(hr) && out && *out) {
        void* p = patch_slot(*out, kPresentSlot, reinterpret_cast<void*>(&hk_present));
        if (p && !g_present) g_present = reinterpret_cast<PresentFn>(p);
    }
    return hr;
}

IDirect3D9* WINAPI hk_create(UINT sdk) {
    IDirect3D9* d3d = g_create(sdk);
    if (d3d) {
        void* p = patch_slot(d3d, kCreateDeviceSlot, reinterpret_cast<void*>(&hk_create_device));
        if (p && !g_create_device) g_create_device = reinterpret_cast<CreateDeviceFn>(p);
    }
    return d3d;
}

}  // namespace

void buildnotice_install(const char* mod) {
    std::wstring name = L"DS1 FPS Unlock";
    if (mod && *mod) {
        wchar_t wide[128] = L"";
        if (MultiByteToWideChar(CP_UTF8, 0, mod, -1, wide, 128) > 0) name = wide;
    }
    g_name = name;  // the lines are made with the picture (make_lines): no language is known under the loader lock
    void** slot = import_slot();
    if (!slot) return;
    g_create = reinterpret_cast<CreateFn>(*slot);
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return;
    InterlockedExchangePointer(slot, reinterpret_cast<void*>(&hk_create));
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old, &ignored);
}
