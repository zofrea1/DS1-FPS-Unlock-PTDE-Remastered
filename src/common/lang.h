#pragma once

#include <string>

// The mod's own text in the game's language.
//
// English stays in the source, and is the key: tr(L"Frame rate cap") gives the text in the current language, or the
// English itself when that language has no translation of it (so a new or changed line shows in English until it is
// translated, and never as nothing). The translations are built into the DLL (lang_data.cpp, made by
// tools/lang_build.py from lang/<code>.txt), and a file <game folder>\Translations\<code>.txt, when there is one,
// is read after them: its lines replace or add to the built-in ones, so a translation can be corrected or a language
// added without a new build.
//
// The language is the game's own (each game says which it runs in). The INI's Language key names another for the text
// the mod draws with a font of its own (the settings page, its hint line, the co-op's own boxes): a Windows font has
// every language's letters. Text the game draws (the message box, item texts, dialogs) is drawn with the font the
// game loaded for its own language, which lacks the letters of most others (Japanese on an English game: the kana
// without the kanji), so that text stays in the game's language unless the two share their letters (gamelang.cpp).
//
// A translation file (UTF-8), pairs of lines:
//     > English text, exactly as in the mod (\n for a line break, \\ for a backslash, \s for a space at the
//       start or end)
//     = The translation
// Lines starting with # and empty lines are skipped.

// The languages the two games ship. Codes as in the files' names.
//   en fr de it es es-419 pt-BR pl ru ja ko zh-TW zh-CN
struct LangBlob {
    const char* code;
    const unsigned char* text;  // a translation file's bytes
    unsigned size;
};

// A set of built-in translations (one LangBlob per language, the last with code nullptr). FPS Unlock's own set is
// always there; a mod built into the same DLL adds its own. May be called before or after lang_set.
void lang_register(const LangBlob* blobs);

// Chooses the language: CODE as above (anything else, or "en": English). game_dir (with the final backslash) is where
// Translations\<code>.txt is looked for. Called once the game's language is known; again only to change it.
void lang_set(const char* code, const wchar_t* game_dir);

// The language of the text the mod draws itself, when it is to differ from lang_set's: CODE as above, or nullptr for
// none (lang_set's language everywhere). It is used by tr, tr_line, lang_code and lang_font inside a LangPage scope.
void lang_set_page(const char* code, const wchar_t* game_dir);

// While one lives on a thread, that thread's text is the page's (lang_set_page): around the drawing of the mod's own
// text, and everything it calls for its words. Scopes nest.
struct LangPage {
    LangPage();
    ~LangPage();
    LangPage(const LangPage&) = delete;
    LangPage& operator=(const LangPage&) = delete;
};

// The current language's code ("en" until lang_set).
const char* lang_code();

// Goes up whenever the language or its translations change: text drawn and kept (a picture of a panel) is drawn
// again when this differs from the value it was drawn with.
unsigned lang_generation();

// The text in the current language; ENGLISH itself when there is none. The pointer stays valid for the life of the
// game (a translation, once loaded, is never changed or freed). Any thread.
const wchar_t* tr(const wchar_t* english);

// A finished English line into the current language: the line itself when it has a translation, else the template it
// fills. A template is a text with {} where a name or number goes ("{} has joined!"); the line is matched against the
// templates that have a translation, and what stood in each {} is put into the translation's {} in the same order
// (a translation that needs another order writes {1}, {2} ... for the first, second ... instead). The line as it is
// when nothing matches. This keeps the code, and the log, working in English: only what is shown is translated.
std::wstring tr_line(const std::wstring& english);

// Marks a text for translation where it is written (a table, a default), when tr() is applied later, where it is
// shown. tools/lang.py takes these into the list of texts.
#define TR(english) (english)

// The font face for text the mod draws itself in the current language (the page's own face for Latin, Cyrillic and
// Greek; a system face that has the glyphs for Japanese, Korean and Chinese).
const wchar_t* lang_font(const wchar_t* usual);

// "auto" or empty: nullptr (the game's language is used). Otherwise the code a Language value names ("fr", "french",
// "FRENCH", "pt-br", "brazilian" ...), or "en" for a name that is not known.
const char* lang_from_name(const char* name);
