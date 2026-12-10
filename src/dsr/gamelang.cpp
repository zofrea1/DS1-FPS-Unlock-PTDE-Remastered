#include "gamelang.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "lang.h"
#include "log.h"
#include "settingspage.h"

#include <cstdint>
#include <cstring>
#include <string>

// Remastered's language. The game picks it once at start (+0xC99F0: Steam's language for the game matched against
// its names, else Windows' language) and keeps its number at +0x1A25118, -1 until then. The number is read, never
// asked for.
//   0 English (and any name it does not know), 1 Japanese, 2 German, 3 French, 4 Spanish, 5 Italian, 6 Korean,
//   7 Traditional Chinese, 8 Simplified Chinese, 0xA Polish, 0xB Russian, 0x11 Brazilian Portuguese, 0x14 Latin
//   American Spanish. English and Japanese were the other way round here until the first run in the game
//   (2026-12-10, GameLanguage = japanese: the game in Japanese said 1): "english" stores the zeroed register
//   (+0xC9A73), and "japanese", the last name tried, stores its match as 1 or 0 (+0xC9CFC: sete bl).
namespace {

constexpr uintptr_t kLanguageRead = 0xC99FA;  // mov ebx, [rip+0x195B718]
constexpr uintptr_t kLanguage = 0x1A25118;
constexpr uint8_t kLanguageReadExpect[6] = {0x8B, 0x1D, 0x18, 0xB7, 0x95, 0x01};

std::wstring g_dir;
const uint8_t* g_base = nullptr;

const char* code_of(int id) {
    switch (id) {
        case 1: return "ja";
        case 2: return "de";
        case 3: return "fr";
        case 4: return "es";
        case 5: return "it";
        case 6: return "ko";
        case 7: return "zh-TW";
        case 8: return "zh-CN";
        case 0xA: return "pl";
        case 0xB: return "ru";
        case 0x11: return "pt-BR";
        case 0x14: return "es-419";
        default: return "en";
    }
}

// Waits for the game's choice (two minutes at most: a game that has not chosen by then keeps English).
DWORD WINAPI watch(void*) {
    for (int i = 0; i < 2400; ++i) {
        const int id = *reinterpret_cast<const volatile int*>(g_base + kLanguage);
        if (id != -1) {
            LOG_INFO("Language: the game runs in its language %d", id);
            lang_set(code_of(id), g_dir.c_str());
            settingspage_refresh();
            return 0;
        }
        Sleep(50);
    }
    LOG_INFO("Language: the game has not chosen a language; the mod's text stays English");
    return 0;
}

}  // namespace

void gamelang_init(const char* override_name, const wchar_t* game_dir) {
    g_dir = game_dir ? game_dir : L"";
    if (const char* code = lang_from_name(override_name)) {
        LOG_INFO("Language: the INI's Language key decides (%s)", override_name);
        lang_set(code, g_dir.c_str());
        return;
    }
    g_base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    bool known = false;
    __try {
        known = std::memcmp(g_base + kLanguageRead, kLanguageReadExpect, sizeof(kLanguageReadExpect)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        known = false;
    }
    if (!known) {
        LOG_INFO("Language: this build's language number is not where expected; the mod's text stays English "
                 "(the INI's Language key can name one)");
        lang_set("en", g_dir.c_str());
        return;
    }
    if (HANDLE t = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr)) CloseHandle(t);
}
