#pragma once

// The game's language for the mod's own text (lang.h). Each game has its own gamelang.cpp.
//
// override_name: the INI's Language value ("auto" or empty: the game's language; else a code or a name, lang.h).
// game_dir: the game folder, with the final backslash (Translations\<code>.txt is looked for there).
//
// The game chooses its language a moment after start; until then the mod's text is English. A short-lived thread
// waits for the game's choice (it only reads the number the game keeps) and sets the mod's language from it.
void gamelang_init(const char* override_name, const wchar_t* game_dir);

// Prepare to Die Edition on a DARKSOULS.exe the mod does not support: no address of the game is used, so the language
// is the INI's Language, else Windows' own (which this game follows too). Only the notice of that case is shown.
void gamelang_init_no_game(const char* override_name, const wchar_t* game_dir);
