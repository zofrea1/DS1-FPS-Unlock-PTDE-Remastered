#include "gamelang.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "lang.h"
#include "log.h"
#include "settingspage.h"

#include <cstdint>
#include <cstring>
#include <string>

// Prepare to Die Edition's language. The game picks it once (0xF93A70: Steam's language for the game, mapped to its
// own numbers) and keeps the number at 0x12E3CB0, -1 until then; its boot line prints the name from the same number
// ("BOOT:REGION_%s LANG_%s", 0xF94120). The number is read, never asked for: the game asks Steam itself at start.
//   0 Japanese, 1/4/11/12 English (by region), 2/5 French, 3/6 Spanish, 7 German, 8 Italian, 9 Polish, 10 Russian,
//   13 Korean, 14 Traditional Chinese.
namespace {

constexpr uintptr_t kLanguageFn = 0x00F93A70;
constexpr uintptr_t kLanguage = 0x012E3CB0;
constexpr uint8_t kLanguageFnExpect[5] = {0xA1, 0xB0, 0x3C, 0x2E, 0x01};  // mov eax, [0x12E3CB0]

std::wstring g_dir;
bool g_known_build = false;

const char* code_of(int id) {
    switch (id) {
        case 0: return "ja";
        case 2: case 5: return "fr";
        case 3: case 6: return "es";
        case 7: return "de";
        case 8: return "it";
        case 9: return "pl";
        case 10: return "ru";
        case 13: return "ko";
        case 14: return "zh-TW";
        default: return "en";
    }
}

// Waits for the game's choice (two minutes at most: a game that has not chosen by then keeps English).
DWORD WINAPI watch(void*) {
    for (int i = 0; i < 2400; ++i) {
        const int id = *reinterpret_cast<const volatile int*>(kLanguage);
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
    __try {
        g_known_build = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)) == 0x400000 &&
                        std::memcmp(reinterpret_cast<const void*>(kLanguageFn), kLanguageFnExpect, 5) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_known_build = false;
    }
    if (!g_known_build) {
        LOG_INFO("Language: this build's language number is not where expected; the mod's text stays English "
                 "(the INI's Language key can name one)");
        lang_set("en", g_dir.c_str());
        return;
    }
    if (HANDLE t = CreateThread(nullptr, 0, watch, nullptr, 0, nullptr)) CloseHandle(t);
}
