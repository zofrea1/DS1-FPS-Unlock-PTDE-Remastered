#include "gamelang.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "lang.h"
#include "log.h"
#include "settingspage.h"

#include <cstdint>
#include <cstring>
#include <string>

// Prepare to Die Edition's language. The game picks it once (0xF93A70) and keeps the number at 0x12E3CB0, -1 until
// then; its boot line prints the name from the same number ("BOOT:REGION_%s LANG_%s", 0xF94120). The number is read,
// never asked for.
//   0 Japanese, 1/4/11/12 English (by region), 2/5 French, 3/6 Spanish, 7 German, 8 Italian, 9 Polish, 10 Russian,
//   13 Korean, 14 Traditional Chinese.
// This build stores only 4 to 10, 13 and 14 (review of 2026-12-10, read in the exe): 0xF93A70 folds the number of
// 0xF93860 (kept at 0x12E3CAC, read by nothing else), and what it does not know becomes 4, Japanese (1 there) too.
// So this exe runs in English where Windows is Japanese, with its English font, and English is right for the text it
// draws; code_of's 0 is for a build that stores it.
namespace {

constexpr uintptr_t kLanguageFn = 0x00F93A70;
constexpr uintptr_t kLanguage = 0x012E3CB0;
constexpr uint8_t kLanguageFnExpect[5] = {0xA1, 0xB0, 0x3C, 0x2E, 0x01};  // mov eax, [0x12E3CB0]

std::wstring g_dir;
const char* g_asked = nullptr;  // the INI's Language, when it names one

// Whether text in language `asked` can be drawn by the game running in language `game`: the same one, or the two
// Spanish ones (the same letters). Any other pair loses letters in the game's font (lang.h).
bool game_draws(const char* asked, const char* game) {
    if (std::strcmp(asked, game) == 0) return true;
    const auto spanish = [](const char* c) { return std::strcmp(c, "es") == 0 || std::strcmp(c, "es-419") == 0; };
    if (spanish(asked) && spanish(game)) return true;
    // Brazilian Portuguese, which this game does not ship, on the English game: its font drew every letter of it in
    // the message box (2026-12-10: a-tilde, o-tilde, c-cedilla and the accented vowels).
    return std::strcmp(asked, "pt-BR") == 0 && std::strcmp(game, "en") == 0;
}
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
            const char* game = code_of(id);
            if (g_asked && !game_draws(g_asked, game)) {
                LOG_INFO("Language: the INI's Language (%s) is used for the mod's own page; the text the game draws "
                         "stays in the game's language (%s), as its font lacks the other's letters",
                         g_asked, game);
            }
            lang_set(g_asked && game_draws(g_asked, game) ? g_asked : game, g_dir.c_str());
            settingspage_refresh();
            return 0;
        }
        Sleep(50);
    }
    LOG_INFO("Language: the game has not chosen a language; the mod's text stays English");
    return 0;
}

}  // namespace

void gamelang_init_no_game(const char* override_name, const wchar_t* game_dir) {
    if (const char* code = lang_from_name(override_name)) {
        LOG_INFO("Language: the INI's Language key names %s (%s)", code, override_name);
        lang_set(code, game_dir);
        return;
    }
    const LANGID id = GetUserDefaultUILanguage();
    const int sub = SUBLANGID(id);
    const char* code = "en";
    switch (PRIMARYLANGID(id)) {
        case LANG_JAPANESE: code = "ja"; break;
        case LANG_FRENCH: code = "fr"; break;
        case LANG_GERMAN: code = "de"; break;
        case LANG_ITALIAN: code = "it"; break;
        case LANG_SPANISH: code = sub == SUBLANG_SPANISH || sub == SUBLANG_SPANISH_MODERN ? "es" : "es-419"; break;
        case LANG_PORTUGUESE: code = "pt-BR"; break;
        case LANG_POLISH: code = "pl"; break;
        case LANG_RUSSIAN: code = "ru"; break;
        case LANG_KOREAN: code = "ko"; break;
        case LANG_CHINESE:
            code = sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE ? "zh-CN" : "zh-TW";
            break;
        default: break;
    }
    LOG_INFO("Language: Windows' own (0x%04X), for the notice", static_cast<unsigned>(id));
    lang_set(code, game_dir);
}

void gamelang_init(const char* override_name, const wchar_t* game_dir) {
    g_dir = game_dir ? game_dir : L"";
    if (const char* code = lang_from_name(override_name)) {
        LOG_INFO("Language: the INI's Language key names %s (%s)", code, override_name);
        g_asked = code;
        lang_set_page(code, g_dir.c_str());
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
