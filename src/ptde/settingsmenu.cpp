#include "settingsmenu.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "atoc.h"
#include "cursor.h"
#include "drawdist.h"
#include "foliage.h"
#include "footik.h"
#include "inputcache.h"
#include "layout.h"
#include "limiter.h"
#include "loadwatch.h"
#include "log.h"
#include "menuscale.h"
#include "remote.h"
#include "resolution.h"
#include "xinput_proxy.h"
#include "dxgipresent.h"
#include "extension.h"
#include "v100.h"

#include <d3d9.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <string>

// FPS Unlock Settings in Prepare to Die Edition (the page itself, the INI and the controls: src/common/settingspage.cpp).
// Here: its rows, the Direct3D 9 drawing and the game's controls.
//
// The page's picture is uploaded to a texture when it changes and drawn over the finished frame in the device's
// Present (state saved and put back with a state block, the render target and depth buffer by hand). The PC settings
// screen and the rest of the System menu (kSystemDialogs) are noticed by their Draw (slot 0x48, thiscall(dlg, dc), on
// the game thread): while one draws, Y opens the page and a line at the bottom says so. The keys come from the
// game's DirectInput keyboard state (inputcache.cpp; no GetAsyncKeyState in the release DLL) and from the game
// window's key messages (cursor.cpp), the controller from every XInput read (xinput_proxy.cpp) or, when the game's
// read does not come through this DLL, from the game's pad poll itself (settingsmenu_watch_poll), and while the page
// is open (until every button is let go after closing) the game gets neither.
namespace {

// The System menu (2026-11-25, the user: the hint "whenever the player is in the system menu", for more visibility):
// the System tab's list and each of its screens. Every dialog class has its own method table; slot 0x48 is the base
// class's Draw (0x787E90) in all of them, so each class's entry is swapped for ours.
// 3.4.0: the title screen's menu too (the user, 2026-12-09: the hint there, "more visible and reachable"), but not
// while the list of saved characters is up over it (its own buttons). Same Draw in slot 0x48 (read from the
// executable's method tables by their RTTI names).
struct SystemDialog {
    uintptr_t vtable;
    const char* name;
    // 0 the System menu, 1 the title screen's menu, 2 the saved characters' list, 3 the start menu's tabs, 4 a screen
    // opened from the start menu
    int kind = 0;
};
// The start menu (the user, 2026-12-10: the hint there too, gone while Inventory, Equipment or Status is open and
// back with the start menu). Its row of tabs, FrpgMenuDlgStartTab, draws for as long as the start menu is up, under
// its screens too (seen with RemoteControl `dialogs`: alone on the start menu, with Inventory, with Equipment, with
// IngameStatus, and with the System tab and its screens, where the hint stays).
constexpr SystemDialog kSystemDialogs[] = {
    {0x011D0A1C, "the System tab"},        // FrpgMenuDlgSystem
    {0x011D251C, "Options"},               // FrpgMenuDlgEnvOption
    {0x011D1CFC, "Brightness"},            // FrpgMenuDlgDispOption
    {0x011D1EF4, "the sound options"},     // FrpgMenuDlgSoundOption
    {0x011D28E4, "PC settings"},           // FrpgMenuDlgPcOption
    {0x011D2C14, "Key settings"},          // FrpgMenuDlgKeyOption
    {0x011C28D4, "the title menu", 1},     // FrpgMenuDlgTitle
    {0x011C4094, "the saved characters", 2},  // FrpgMenuDlgProfileSelect
    {0x011BF104, "the start menu", 3},     // FrpgMenuDlgStartTab
    {0x011C4DEC, "Inventory", 4},          // FrpgMenuDlgInventory
    {0x011B92F4, "Equipment", 4},          // FrpgMenuDlgEquipment
    {0x011C4FA4, "Status", 4},             // FrpgMenuDlgIngameStatus
};
constexpr int kDialogCount = sizeof(kSystemDialogs) / sizeof(kSystemDialogs[0]);
constexpr int kDrawSlot = 0x48 / 4;

using DrawFn = void*(__fastcall*)(void* dlg, void* edx, void* dc);
DrawFn g_pcoption_draw = nullptr;  // the base class's Draw, the same for every one of them
volatile LONGLONG g_dialog_seen[kDialogCount] = {};  // the last time each one drew
volatile LONG g_told_title = 0, g_told_start = 0;
// The start menu's row of tabs says itself what it is doing (FrpgMenuDlgStartTab, read as it draws; 2026-12-10, the
// user: after the start menu was closed the hint stayed and Y still opened the page for about a second, "pressing Y
// when start is closed". The row goes on drawing for ~0.45 s while it fades out, and 0.3 s more passed here before a
// dialog counted as gone). Seen with a trace of the object against the buttons:
//   +0xF4   1 while the row itself has the controls: from 5 ms after its first draw, 0 from the press that opens
//           one of its screens or closes the menu, 1 again ~20 ms after a screen is left
//   +0x114  low word 0x101 on the start menu alone, 0x100 under one of its screens, 0 from the press that closes
//           the menu (and for ~5 ms on the way back from a screen)
constexpr uintptr_t kStartTabOwn = 0xF4, kStartTabState = 0x114;
volatile LONG g_start_own = 0;           // the row has the controls
volatile LONGLONG g_start_closing = 0;   // since when it has said "closing" without a break; 0: it does not

bool seen_kind(int kind, ULONGLONG now) {
    for (int i = 0; i < kDialogCount; ++i) {
        if (kSystemDialogs[i].kind == kind && now - static_cast<ULONGLONG>(g_dialog_seen[i]) < 300) return true;
    }
    return false;
}

// The hint shows and Y opens the page: in the System menu, on the title menu while the saved characters' list is
// not up over it, and on the start menu while none of its screens is open.
bool page_offered() {
    const ULONGLONG now = GetTickCount64();
    // The start menu by its own word, at once: there while its row of tabs has the controls, gone with the press
    // that closes it. The System menu's screens, opened from it, go with it too (60 ms of "closing": the row says
    // so for a few ms on the way back from a screen as well). On the title screen there is no start menu.
    const bool start = seen_kind(3, now);
    const LONGLONG closing = InterlockedCompareExchange64(&g_start_closing, 0, 0);  // a whole read (32-bit)
    if (start && closing && now - static_cast<ULONGLONG>(closing) >= 60) return false;
    if (seen_kind(0, now)) return true;
    if (seen_kind(1, now) && !seen_kind(2, now)) return true;
    // (Inventory, Equipment and Status take the controls from the row, and give them back ~20 ms after they are
    // left, while they still fade out: the row's word is enough, and brings the hint back at once.)
    return start && g_start_own;
}

// Diagnostics (a Steam Deck player saw neither the hint nor the page, 2026-11-25): the first time the PC settings
// screen draws, the first controller buttons the page reads, and each way its drawing can fail, once.
volatile LONG g_told_pcoption = 0, g_told_pad = 0;
// The game's controller read was seen not to come through this DLL (settingsmenu_watch_poll): another mod supplies
// it, and may put keyboard keys into it as buttons of its own choosing.
volatile LONG g_told_poll = 0;
volatile LONG g_told_fail[6] = {};

void tell_fail(int i, const char* what, HRESULT hr) {
    if (InterlockedExchange(&g_told_fail[i], 1) == 0) {
        LOG_ERROR("FPS Unlock Settings: the page cannot be drawn: %s (0x%08lX)", what, static_cast<unsigned long>(hr));
    }
}

void* __fastcall hk_pcoption_draw(void* dlg, void* edx, void* dc) {
    const uintptr_t table = *static_cast<uintptr_t*>(dlg);
    const LONGLONG now = static_cast<LONGLONG>(GetTickCount64());
    for (int i = 0; i < kDialogCount; ++i) {
        if (kSystemDialogs[i].vtable != table) continue;
        InterlockedExchange64(&g_dialog_seen[i], now);
        const int kind = kSystemDialogs[i].kind;
        if (kind == 1 && InterlockedExchange(&g_told_title, 1) == 0) {
            LOG_INFO("FPS Unlock Settings: the title menu is up: its hint is shown and Y opens the page");
        } else if (kind == 3 && InterlockedExchange(&g_told_start, 1) == 0) {
            LOG_INFO("FPS Unlock Settings: the start menu is up: its hint is shown and Y opens the page");
        } else if (kind == 0 && InterlockedExchange(&g_told_pcoption, 1) == 0) {
            LOG_INFO("FPS Unlock Settings: the System menu is up: its hint is shown and Y opens the page");
        }
        if (kind == 3) {
            const uint32_t* w = static_cast<const uint32_t*>(dlg);
            // One byte and two: the bytes above them are whatever the heap held (2026-12-10, the user: the start
            // menu's hint "disappeared mid-play", the System menu's did not. Read as 32 bits, the word was 1 in
            // a fresh game's memory and 0x10F0EB01 on a later opening of the menu).
            const uint32_t own = w[kStartTabOwn / 4] & 0xFF, state = w[kStartTabState / 4] & 0xFFFF;
            InterlockedExchange(&g_start_own, own == 1);
            if (own == 0 && state == 0) {
                InterlockedCompareExchange64(&g_start_closing, now, 0);
            } else {
                InterlockedExchange64(&g_start_closing, 0);
            }
        }
        break;
    }
    return g_pcoption_draw(dlg, edx, dc);
}

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The controller: each slot's latest reading (the game thread writes, the render thread reads).
volatile LONG g_pad_buttons[4] = {};
volatile LONG g_pad_stick[4] = {};  // lx in the low 16 bits, ly in the high 16
volatile LONG g_blank = 0;          // the page has the controls (settingspage's blank callback)

void blank(bool on) {
    InterlockedExchange(&g_blank, on ? 1 : 0);
    inputcache_set_blank(on);
}

// ---------------------------------------------------------------- the FPS Unlock's rows
int to_int(const char* v) { return std::atoi(v); }

void apply_max_fps(const char* v) { limiter_set_fps(to_int(v)); }
void apply_faster_loads(const char* v) { g_faster_loads = lower(v) != "false"; }
void apply_ui_scale(const char* v) {
    if (menuscale_installed()) {
        menuscale_set(to_int(v), -1);
    } else {
        layout_set_scale(to_int(v));
    }
}
void apply_ui_scale_world(const char* v) {
    if (menuscale_installed()) menuscale_set(-1, to_int(v));
}
void apply_dof(const char* v) { resolution_set_dof_strength(static_cast<float>(std::atof(v) / 100.0)); }
void apply_atoc(const char* v) { atoc_set_mode(lower(v) == "false" ? 0 : 2); }
// AntialiasingSamples: off and on at once (the switch in atoc.cpp); a new sample count needs the targets made again.
void apply_aa(const char* v) {
    const std::string s = lower(v);
    atoc_aa_switch(s == "game" ? 0 : (s == "off" || s == "false" || s == "0" || s == "1") ? 2 : 1);
}
void apply_paced(const char* v) {
    const std::string s = lower(v);
    dxgipresent_set_pacing(s == "auto" ? 3 : s == "false" ? 0 : 1, nullptr);
}
void apply_draw_pieces(const char* v) {
    const std::string s = lower(v);
    drawdist_set_mode(s == "all" ? 2 : s == "adjacent+" ? 3 : s == "adjacent" ? 1 : 0);
}
void apply_foot_ik_npcs(const char* v) { footik_set_npcs(lower(v) != "false"); }
void apply_sway_strength(const char* v) { foliage_set_strength(to_int(v)); }
void apply_tree_sway(const char* v) { foliage_set_trees(lower(v) == "true"); }
void apply_draw_objects(const char* v) { drawdist_set_widen(lower(v) == "false" ? 7 : 15); }
void apply_v100(const char* v) { v100::set_own(lower(v) == "true"); }
void apply_lod(const char* v) { drawdist_set_lod(to_int(v)); }
void apply_fx_lod(const char* v) { drawdist_set_effect_lod(to_int(v)); }

const SettingsMenuChoice kFps[] = {{"30", L"30"},   {"40", L"40"},   {"45", L"45"},   {"60", L"60"},   {"72", L"72"},
                                   {"90", L"90"},   {"100", L"100"}, {"120", L"120"}, {"144", L"144"}, {"165", L"165"},
                                   {"180", L"180"}, {"200", L"200"}, {"225", L"225"}, {"240", L"240"}, {"288", L"288"},
                                   {"300", L"300"}, {"360", L"360"}, {"480", L"480"}};
const SettingsMenuChoice kRefresh[] = {{"0", L"PC settings (else highest)"}, {"-1", L"The game's own"}, {"60", L"60 Hz"},
                                       {"75", L"75 Hz"},  {"100", L"100 Hz"}, {"120", L"120 Hz"}, {"144", L"144 Hz"},
                                       {"165", L"165 Hz"}, {"240", L"240 Hz"}, {"360", L"360 Hz"}};
const SettingsMenuChoice kAutoOnOff[] = {{"auto", L"Auto"}, {"true", L"On"}, {"false", L"Off"}};
const SettingsMenuChoice kOnOff[] = {{"true", L"On"}, {"false", L"Off"}};
const SettingsMenuChoice kPaced[] = {{"true", L"Timed"}, {"auto", L"Auto"}, {"false", L"When done"}};
const SettingsMenuChoice kPercentUi[] = {{"100", L"100%"}, {"95", L"95%"}, {"90", L"90%"}, {"85", L"85%"},
                                         {"80", L"80%"},   {"75", L"75%"}, {"70", L"70%"}, {"65", L"65%"},
                                         {"60", L"60%"},   {"55", L"55%"}, {"50", L"50%"}};
const SettingsMenuChoice kDof[] = {{"100", L"100% (the game's)"}, {"75", L"75%"}, {"50", L"50%"}, {"25", L"25%"},
                                   {"0", L"Off"}, {"125", L"125%"}, {"150", L"150%"}, {"200", L"200%"}};
const SettingsMenuChoice kSamples[] = {{"off", L"Off"}, {"2", L"2x"}, {"4", L"4x"}, {"8", L"8x"},
                                       {"game", L"The game's option"}};
const SettingsMenuChoice kAniso[] = {{"16", L"16x"}, {"8", L"8x"}, {"4", L"4x"}, {"2", L"2x"}, {"0", L"The game's"}};
const SettingsMenuChoice kShadow[] = {{"4096", L"4096"}, {"8192", L"8192"}, {"2048", L"2048 (the game's)"}};
const SettingsMenuChoice kSuper[] = {{"1", L"Off"}, {"1.25", L"1.25x"}, {"1.5", L"1.5x"}, {"1.75", L"1.75x"},
                                     {"2", L"2x"}};
const SettingsMenuChoice kColor[] = {{"true", L"10-bit"}, {"float", L"16-bit float"}, {"false", L"8-bit (the game's)"}};
const SettingsMenuChoice kPieces[] = {{"adjacent", L"Adjacent rooms"}, {"adjacent+", L"Adjacent+"}, {"all", L"All"},
                                      {"game", L"The game's"}};
const SettingsMenuChoice kSway[] = {{"25", L"25%"},   {"50", L"50%"},   {"75", L"75%"},
                                    {"100", L"100% (Remastered's)"}, {"125", L"125%"}, {"150", L"150%"},
                                    {"200", L"200%"}, {"300", L"300%"}};
const SettingsMenuChoice kLod[] = {{"100", L"100% (the game's)"}, {"125", L"125%"}, {"150", L"150%"}, {"200", L"200%"},
                                   {"300", L"300%"}, {"400", L"400%"}};

const SettingsMenuRow kDisplay[] = {
    {"MaxFPS", L"Frame rate cap", L"The highest frame rate the game runs at. Keep it a little below what your PC holds "
     L"in busy places, and below your display's refresh rate.", kFps, _countof(kFps), apply_max_fps, false},
    {"FasterLoads", L"Faster loading screens", L"The game loads one step a frame, so the frame rate cap holds a load back. On: "
     L"behind a loading screen it runs as fast as your PC can. The lower the cap, the more it saves.", kOnOff,
     _countof(kOnOff), apply_faster_loads, false},
    {"DxvkPacedPresent", L"DXVK frame timing", L"With DXVK and G-SYNC / FreeSync. Timed: each frame flips at the "
     L"game's own step, the smoothest at a cap your PC holds. When done: the graphics card flips each frame as it "
     L"finishes, less input lag below the cap. Auto: timed at the cap, when done below it.", kPaced, _countof(kPaced),
     apply_paced, false, nullptr, "auto"},
    {"FullscreenRefreshRate", L"Fullscreen refresh rate", L"In fullscreen: the Frequency chosen in the game's PC settings (which now lists every rate), or your "
     L"display's fastest rate while that is the game's own 60 Hz.", kRefresh, _countof(kRefresh), nullptr, false},
    {"BorderlessFullscreen", L"Borderless fullscreen", L"With the game set to windowed: the window without its frame, "
     L"over the whole screen. Auto: only with DXVK.", kAutoOnOff, _countof(kAutoOnOff), nullptr, false},
    {"UIScale", L"HUD size", L"The size of the HUD and the menus.", kPercentUi, _countof(kPercentUi), apply_ui_scale,
     false},
    {"UIScaleWorld", L"Marks over the world", L"The size of names, health bars and other marks over characters and "
     L"things in the world.", kPercentUi, _countof(kPercentUi), apply_ui_scale_world, false},
    {"HideMouseCursor", L"Hide the mouse pointer", L"Hides the mouse pointer over the game window.", kOnOff,
     _countof(kOnOff), nullptr, false},
};
const SettingsMenuRow kPicture[] = {
    {"DepthOfFieldStrength", L"Depth of field", L"How strongly distant things blur.", kDof, _countof(kDof), apply_dof,
     false},
    {"AntialiasingSamples", L"Anti-aliasing", L"Smooth edges (multisampling), whatever the game's own Antialiasing "
     L"option says. More samples: smoother, more GPU time. The game's option: that option decides, 2x.", kSamples,
     _countof(kSamples), apply_aa, false, L"Off and on at once; a new sample count after a restart"},
    {"AlphaToCoverage", L"Smooth foliage edges", L"Grass, leaves and hair get smooth edges with the "
     L"anti-aliasing on.", kOnOff, _countof(kOnOff), apply_atoc, false},
    {"AnisotropicFiltering", L"Texture filtering", L"Anisotropic filtering: sharper ground and walls at an angle.",
     kAniso, _countof(kAniso), nullptr, false},
    {"ShadowMapResolution", L"Shadow detail", L"The shadow map's size: finer shadow edges at more GPU time.", kShadow,
     _countof(kShadow), nullptr, false},
    {"Supersampling", L"Supersampling", L"The scene drawn larger than the screen and scaled down: smoother edges, much "
     L"more GPU time.", kSuper, _countof(kSuper), nullptr, false},
    {"HighPrecisionColor", L"Colour precision", L"10-bit colour removes banding in fog and dark skies.", kColor,
     _countof(kColor), nullptr, false},
    {"HighPrecisionOutput", L"10-bit output", L"With DXVK on an HDR display: the picture sent in 10 bits, with no "
     L"dither.", kAutoOnOff, _countof(kAutoOnOff), nullptr, false},
    {"FoliageSway", L"Swaying foliage", L"Grass, bushes and leaves move in the wind, as in Remastered.", kOnOff,
     _countof(kOnOff), nullptr, false},
    {"FoliageSwayStrength", L"Sway strength", L"With swaying foliage on: how far grass, bushes and leaves move, in "
     L"percent of Remastered's.", kSway, _countof(kSway), apply_sway_strength, false, nullptr, "100"},
    {"FoliageTreeSway", L"Swaying trees", L"With swaying foliage on: the leaves of the trees around Firelink Shrine, in "
     L"the Undead Burg and Parish, on the way to Sen's Fortress and in Anor Londo sway in the wind too.", kOnOff,
     _countof(kOnOff), apply_tree_sway, false},
    {"FootIkNpcs", L"NPCs' feet on the ground", L"Human NPCs and summoned phantoms place their feet on stairs and "
     L"slopes, as your character does.", kOnOff, _countof(kOnOff), apply_foot_ik_npcs, false},
};
const SettingsMenuRow kDistance[] = {
    {"DrawMapPieces", L"Draw distance", L"Adjacent rooms: the map pieces the rooms next to yours see. All: every "
     L"loaded piece (costly). The game's: only what your room sees.", kPieces, _countof(kPieces), apply_draw_pieces,
     false},
    {"DrawMapObjects", L"Objects of nearby rooms", L"With the draw distance above: the objects (torches, ladders, "
     L"crates) of those rooms too.", kOnOff, _countof(kOnOff), apply_draw_objects, false},
    {"LodDistance", L"Detail distance", L"How far models keep their detailed versions.", kLod, _countof(kLod),
     apply_lod, false},
    {"EffectLodDistance", L"Effect distance", L"How far effects (fires, smoke, magic) keep their detail.", kLod,
     _countof(kLod), apply_fx_lod, false},
};

// Dark Souls 1.0 (src/common/v100.h). Prepare to Co-op's build has the row on its Co-op page instead (the host decides).
const SettingsMenuChoice kRulesChoice[] = {{"false", L"Off (the final game)"}, {"true", L"On"}};
const SettingsMenuRow kRules[] = {
    {"DarkSouls10", L"Dark Souls 1.0", L"The true Dark Souls starts here. The game's rules as they were on its first release: enemy souls, "
     L"toughness and AI, weapon, armour and spell balance, drops and prices, equip load. Its bugs and data mistakes "
     L"stay fixed.", kRulesChoice,
     _countof(kRulesChoice), apply_v100, false,
     L"Applies at once; enemies already loaded keep theirs until the next load screen", "false"},
};

// ---------------------------------------------------------------- drawing
struct Tex {
    IDirect3DTexture9* tex = nullptr;
    unsigned version = 0;
    int w = 0, h = 0;
};
Tex g_panel_tex, g_hint_tex;
IDirect3DStateBlock9* g_sb = nullptr;
IDirect3DDevice9* g_sb_dev = nullptr;

void drop(Tex& t) {
    if (t.tex) t.tex->Release();
    t = Tex{};
}

// pageshot NAME (RemoteControl): the page's next picture to fpsu-shots\NAME-page.bmp, as drawn (development only).
char g_dump_name[64] = {};
volatile LONG g_dump = 0;

void dump_page(const SettingsPageImage* img) {
    wchar_t dir[MAX_PATH];
    GetModuleFileNameW(nullptr, dir, MAX_PATH);
    if (wchar_t* slash = wcsrchr(dir, L'\\')) slash[1] = 0;
    wchar_t path[MAX_PATH];
    _snwprintf_s(path, _TRUNCATE, L"%sfpsu-shots", dir);
    CreateDirectoryW(path, nullptr);
    _snwprintf_s(path, _TRUNCATE, L"%sfpsu-shots\\%hs-page.bmp", dir, g_dump_name);
    FILE* f = _wfopen(path, L"wb");
    if (!f) return;
    const uint32_t bytes = static_cast<uint32_t>(img->w) * img->h * 4;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + bytes;
    ih.biSize = sizeof(ih);
    ih.biWidth = img->w;
    ih.biHeight = -img->h;
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    ih.biCompression = BI_RGB;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(img->bits, 1, bytes, f);
    fclose(f);
    LOG_INFO("[cmd] pageshot %s: saved (%dx%d)", g_dump_name, img->w, img->h);
}

bool upload(IDirect3DDevice9* dev, Tex& t, const SettingsPageImage* img) {
    if (!img || !img->bits) return false;
    if (&t == &g_panel_tex && InterlockedExchange(&g_dump, 0) != 0) dump_page(img);
    if (t.tex && (t.w != img->w || t.h != img->h)) drop(t);
    if (!t.tex) {
        const HRESULT hr = dev->CreateTexture(img->w, img->h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t.tex, nullptr);
        if (FAILED(hr)) {
            tell_fail(0, "its texture was not made", hr);
            t.tex = nullptr;
            return false;
        }
        t.w = img->w;
        t.h = img->h;
        t.version = img->version - 1;
    }
    if (t.version != img->version) {
        D3DLOCKED_RECT lr{};
        const HRESULT hr = t.tex->LockRect(0, &lr, nullptr, 0);
        if (FAILED(hr)) {
            tell_fail(1, "its texture could not be written", hr);
            return false;
        }
        for (int y = 0; y < img->h; ++y) {
            std::memcpy(static_cast<uint8_t*>(lr.pBits) + static_cast<size_t>(y) * lr.Pitch,
                        img->bits + static_cast<size_t>(y) * img->w, static_cast<size_t>(img->w) * 4);
        }
        t.tex->UnlockRect(0);
        t.version = img->version;
    }
    return true;
}

void draw(IDirect3DDevice9* dev, const Tex& t, float x, float y) {
    struct V {
        float x, y, z, rhw, u, v;
    };
    const float x0 = x - 0.5f, y0 = y - 0.5f, x1 = x + t.w - 0.5f, y1 = y + t.h - 0.5f;
    const V v[4] = {{x0, y0, 0, 1, 0, 0}, {x1, y0, 0, 1, 1, 0}, {x0, y1, 0, 1, 0, 1}, {x1, y1, 0, 1, 1, 1}};
    dev->SetTexture(0, t.tex);
    dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, v, sizeof(V));
}

void render(IDirect3DDevice9* dev, bool panel, bool hint) {
    if (g_sb_dev != dev) {
        if (g_sb) g_sb->Release();
        g_sb = nullptr;
        g_sb_dev = dev;
    }
    if (!g_sb) {
        const HRESULT hr = dev->CreateStateBlock(D3DSBT_ALL, &g_sb);
        if (FAILED(hr)) {
            tell_fail(2, "the device's state could not be saved (CreateStateBlock)", hr);
            g_sb = nullptr;
            return;
        }
    }
    IDirect3DSurface9* bb = nullptr;
    const HRESULT hr_bb = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr_bb) || !bb) {
        tell_fail(3, "no back buffer", hr_bb);
        return;
    }
    D3DSURFACE_DESC bd{};
    bb->GetDesc(&bd);
    const int sh = static_cast<int>(bd.Height);
    if (panel && !upload(dev, g_panel_tex, settingspage_panel(static_cast<int>(bd.Width), sh))) panel = false;
    if (hint) {
        if (!upload(dev, g_hint_tex, settingspage_hint(static_cast<int>(bd.Width), sh, settingspage_hint_line()))) {
            hint = false;
        }
    }
    if (!panel && !hint) {
        bb->Release();
        return;
    }
    IDirect3DSurface9* old_rt = nullptr;
    IDirect3DSurface9* old_ds = nullptr;
    dev->GetRenderTarget(0, &old_rt);
    dev->GetDepthStencilSurface(&old_ds);
    g_sb->Capture();
    dev->SetRenderTarget(0, bb);
    dev->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp{0, 0, bd.Width, bd.Height, 0.0f, 1.0f};
    dev->SetViewport(&vp);
    const HRESULT hr_begin = dev->BeginScene();
    if (FAILED(hr_begin)) tell_fail(4, "BeginScene failed", hr_begin);
    if (SUCCEEDED(hr_begin)) {
        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(nullptr);
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
        if (panel) {
            draw(dev, g_panel_tex, static_cast<float>((static_cast<int>(bd.Width) - g_panel_tex.w) / 2),
                 static_cast<float>((sh - g_panel_tex.h) / 2));
        }
        if (hint) {
            draw(dev, g_hint_tex, static_cast<float>((static_cast<int>(bd.Width) - g_hint_tex.w) / 2),
                 static_cast<float>(sh - g_hint_tex.h - sh / 54));
        }
        dev->SetTexture(0, nullptr);
        dev->EndScene();
    }
    dev->SetRenderTarget(0, old_rt);
    dev->SetDepthStencilSurface(old_ds);
    g_sb->Apply();
    if (old_rt) old_rt->Release();
    if (old_ds) old_ds->Release();
    bb->Release();
}

// ---------------------------------------------------------------- input
bool game_window_focused() {
    DWORD pid = 0;
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}

// The keys, as the game's keyboard reads them (DirectInput key codes; no GetAsyncKeyState in the release DLL). Only
// while the game window has the focus does the game read its keyboard.
int dik_of(int vk) {
    static const uint8_t kLetters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                         0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    if (vk >= 'A' && vk <= 'Z') return kLetters[vk - 'A'];
    if (vk >= '1' && vk <= '9') return 0x02 + (vk - '1');
    if (vk == '0') return 0x0B;
    if (vk >= VK_F1 && vk <= VK_F10) return 0x3B + (vk - VK_F1);
    switch (vk) {
        case VK_F11: return 0x57;
        case VK_F12: return 0x58;
        case VK_ESCAPE: return 0x01;
        case VK_BACK: return 0x0E;
        case VK_RETURN: return 0x1C;
        case VK_UP: return 0xC8;
        case VK_DOWN: return 0xD0;
        case VK_LEFT: return 0xCB;
        case VK_RIGHT: return 0xCD;
        case VK_PRIOR: return 0xC9;
        case VK_NEXT: return 0xD1;
        case VK_SPACE: return 0x39;
        case VK_OEM_MINUS: return 0x0C;
        default: return 0;
    }
}

// Either source: the game's own keyboard read, or what its window was told (another mod may give the game's read no
// keys at all: DSfix 3.0's DDTM Controller Fix reads the keyboard itself).
bool key(int vk) {
    if (window_key(vk)) return true;
    if (vk == VK_SHIFT) return inputcache_key(0x2A) || inputcache_key(0x36);
    if (vk == VK_CONTROL) return inputcache_key(0x1D) || inputcache_key(0x9D);
    if (vk == VK_RETURN && inputcache_key(0x9C)) return true;  // the keypad's Enter
    return inputcache_key(dik_of(vk));
}

SettingsPageInput read_input() {
    SettingsPageInput in;
    for (int i = 0; i < 4; ++i) {
        in.pad = static_cast<uint16_t>(in.pad | static_cast<uint16_t>(g_pad_buttons[i]));
        const LONG st = g_pad_stick[i];
        const int x = static_cast<int16_t>(st & 0xFFFF), y = static_cast<int16_t>((st >> 16) & 0xFFFF);
        if (std::abs(x) > std::abs(in.lx)) in.lx = x;
        if (std::abs(y) > std::abs(in.ly)) in.ly = y;
    }
    in.keyboard = game_window_focused();
    in.key = key;
    in.pad_opens = page_offered();
    in.pad_has_keys = g_told_poll != 0;
    if (in.pad && InterlockedExchange(&g_told_pad, 1) == 0) {
        LOG_INFO("FPS Unlock Settings: the controller's buttons reach the page (first seen: 0x%04X)", in.pad);
    }
    return in;
}

}  // namespace

void settingsmenu_add_page(const wchar_t* title, const SettingsMenuRow* rows, int count) {
    settingspage_add_page(title, rows, count);
}

void settingsmenu_install(const wchar_t* ini_path, int key) {
    settingspage_init(ini_path, key, blank);
    settingspage_add_page(L"Display", kDisplay, _countof(kDisplay));
    settingspage_add_page(L"Picture", kPicture, _countof(kPicture));
    settingspage_add_page(L"Draw distance", kDistance, _countof(kDistance));
    if (!ptde_extension()) settingspage_add_page(L"Game rules", kRules, _countof(kRules));
    inputcache_require_hook();
    // Each System menu dialog's Draw: its own method table entry. All of them hold the base class's Draw; one that
    // holds anything else (another build, another mod) is left alone.
    int hooked = 0;
    for (const auto& d : kSystemDialogs) {
        auto** slot = reinterpret_cast<void**>(d.vtable) + kDrawSlot;
        DWORD old = 0;
        __try {
            if (*slot == reinterpret_cast<void*>(&hk_pcoption_draw)) {
                ++hooked;
                continue;
            }
            if (g_pcoption_draw && *slot != reinterpret_cast<void*>(g_pcoption_draw)) continue;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
                if (!g_pcoption_draw) g_pcoption_draw = reinterpret_cast<DrawFn>(*slot);
                *slot = reinterpret_cast<void*>(&hk_pcoption_draw);
                VirtualProtect(slot, sizeof(void*), old, &old);
                ++hooked;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    char k[16] = "none";
    if (key >= VK_F1 && key <= VK_F24) std::snprintf(k, sizeof(k), "F%d", key - VK_F1 + 1);
    LOG_INFO("FPS Unlock Settings: open with %s, or Y on a controller on the start menu, anywhere in the System menu "
             "and on the title menu (%d of %d of their screens)%s", k, hooked, static_cast<int>(sizeof(kSystemDialogs) / sizeof(kSystemDialogs[0])),
             hooked ? "" : " (not found: the key only)");
}

bool settingsmenu_enabled() { return settingspage_enabled(); }

// RemoteControl `dialogs`: the watched dialogs that drew in the last 300 ms.
void settingsmenu_dialogs(char* out, int size) {
    const ULONGLONG now = GetTickCount64();
    std::string line;
    for (int i = 0; i < kDialogCount; ++i) {
        if (now - static_cast<ULONGLONG>(g_dialog_seen[i]) < 300) line += std::string(" [") + kSystemDialogs[i].name + "]";
    }
    std::snprintf(out, size, "dialogs:%s; page %s", line.empty() ? " none" : line.c_str(),
                  page_offered() ? "offered" : "not offered");
}
void settingsmenu_set_open(bool open) { settingspage_set_open(open); }
void settingsmenu_dump_page(const char* name) {
    lstrcpynA(g_dump_name, name, sizeof(g_dump_name));
    InterlockedExchange(&g_dump, 1);
}
bool settingsmenu_is_open() { return settingspage_is_open(); }

void settingsmenu_present(IDirect3DDevice9* device) {
    if (!settingspage_enabled() || !device) return;
    settingspage_frame(read_input());
    const bool open = settingspage_is_open();
    const bool hint = !open && page_offered();
    if (open || hint) render(device, open, hint);
}

// The game's pad poll (PadDevice: the call at 0x643B5B, XInputGetState through the import's thunk). Another mod can
// take that read away from this DLL: DSfix 3.0 (2026-12, with DDTMControllerFix.dll) sends the import's thunk to its
// own code and puts a jump on this DLL's XInputGetState, so a controller read by SDL (a DualSense over Bluetooth) and
// the keyboard it turns into pad buttons never passed xinput_get_state: Y did not open the page, and the page could not
// keep the buttons from the game. The call itself is wrapped, whatever it calls: when the read did not pass
// xinput_get_state, what the game is about to get is taken here instead. Only with FixController false (with it on, the
// poll's call is controller.cpp's own, which reads through xinput_get_state).
namespace {
constexpr uint32_t kPadPollCall = 0x00643B5B;
using PollFn = DWORD(WINAPI*)(DWORD, void*);
PollFn g_poll_next = nullptr;

DWORD WINAPI poll_watch(DWORD index, void* state) {
    const LONG before = xinput_reads();
    DWORD result = g_poll_next(index, state);
    if (xinput_reads() == before) {
        if (InterlockedExchange(&g_told_poll, 1) == 0) {
            LOG_INFO("FPS Unlock Settings: the game's controller read does not come through this DLL's XInputGetState "
                     "(another mod supplies it); the page takes the controller from the game's own poll");
        }
        remote_pad(index, state, &result);
        settingsmenu_pad(index, state, result);
    }
    return result;
}
}  // namespace

void settingsmenu_watch_poll() {
    if (!settingspage_enabled()) return;
    if (reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) != 0x400000) return;
    uint8_t cur[5] = {};
    __try {
        std::memcpy(cur, reinterpret_cast<const void*>(kPadPollCall), sizeof(cur));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return;
    }
    if (cur[0] != 0xE8) {
        LOG_INFO("FPS Unlock Settings: the game's pad poll is not the call expected at 0x643B5B; the controller is "
                 "read through XInputGetState only");
        return;
    }
    int32_t rel = 0;
    std::memcpy(&rel, cur + 1, 4);
    const uint32_t target = kPadPollCall + 5 + static_cast<uint32_t>(rel);
    const uint32_t mine = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&poll_watch));
    if (target == mine) return;
    g_poll_next = reinterpret_cast<PollFn>(target);
    const int32_t to = static_cast<int32_t>(mine - (kPadPollCall + 5));
    DWORD old = 0;
    auto* site = reinterpret_cast<uint8_t*>(kPadPollCall);
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) return;
    std::memcpy(site + 1, &to, 4);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    VirtualProtect(site, 5, old, &old);
    LOG_INFO("FPS Unlock Settings: the game's pad poll is watched (0x643B5B, it called %08X)", target);
}

void settingsmenu_reset() {
    if (g_sb) {
        g_sb->Release();
        g_sb = nullptr;
    }
    g_sb_dev = nullptr;
}

void settingsmenu_pad(unsigned long index, void* state, unsigned long result) {
    if (!settingspage_enabled() || index > 3) return;
    if (result != 0 || !state) {
        InterlockedExchange(&g_pad_buttons[index], 0);
        InterlockedExchange(&g_pad_stick[index], 0);
        return;
    }
    // XINPUT_STATE: packet (4), buttons (2), triggers (2), lx, ly, rx, ry.
    auto* b = static_cast<uint8_t*>(state);
    WORD buttons = 0;
    int16_t lx = 0, ly = 0;
    std::memcpy(&buttons, b + 4, 2);
    std::memcpy(&lx, b + 8, 2);
    std::memcpy(&ly, b + 10, 2);
    InterlockedExchange(&g_pad_buttons[index], buttons);
    InterlockedExchange(&g_pad_stick[index], static_cast<LONG>((static_cast<uint32_t>(static_cast<uint16_t>(ly)) << 16) |
                                                               static_cast<uint16_t>(lx)));
    if (g_blank) std::memset(b + 4, 0, 12);
}
