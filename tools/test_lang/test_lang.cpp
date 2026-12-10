// Checks src/common/lang.cpp: a translation file's lines, tr, tr_line (a filled template back into its translation),
// the built-in set against a file in Translations\, and names of languages.
#include "../../src/common/lang.h"

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>

void log_write(const char*, const char*, ...) {}

extern const LangBlob kFpsUnlockLang[] = {{nullptr, nullptr, 0u}};

namespace {

int g_failed = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++g_failed;
        std::printf("FAILED: %s\n", what);
    }
}

const char kTest[] =
    "# a comment\n"
    "> Frame rate cap\n= Limite\n\n"
    "> {} has joined!\n= {} ist da!\n"
    "> {} gave {} souls to {}\n= {3} bekam {2} Seelen von {1}\n"
    "> Watching\\s\n= Beobachte\\s\n"
    "> \\sis in a boss fight\n= \\skaempft\n"
    "> Two\\nlines \\\\ here\n= Zwei\\nZeilen \\\\ hier\n"
    "> Joined another world!\n= Welt betreten!\n"
    "> {}: {}\n= never\n"
    "> No world can take your group right now: {}\n= Keine Welt: {}\n"
    "> Empty\n= \n"
    "> Kept by the file\n= built in\n";

const LangBlob kSet[] = {{"de", reinterpret_cast<const unsigned char*>(kTest), sizeof(kTest) - 1}, {nullptr, nullptr, 0u}};

}  // namespace

int main() {
    check(std::wcscmp(tr(L"Frame rate cap"), L"Frame rate cap") == 0, "English before a language is set");
    check(lang_from_name("auto") == nullptr && lang_from_name("") == nullptr, "auto");
    check(std::strcmp(lang_from_name(" FRENCH "), "fr") == 0, "FRENCH");
    check(std::strcmp(lang_from_name("pt_br"), "pt-BR") == 0, "pt_br");
    check(std::strcmp(lang_from_name("klingon"), "en") == 0, "unknown name");

    // A file in Translations\ wins over the built-in line and adds its own.
    wchar_t dir[MAX_PATH];
    GetTempPathW(MAX_PATH, dir);
    const std::wstring folder = std::wstring(dir) + L"Translations";
    CreateDirectoryW(folder.c_str(), nullptr);
    const std::wstring file = folder + L"\\de.txt";
    FILE* f = nullptr;
    _wfopen_s(&f, file.c_str(), L"wb");
    if (f) {
        std::fputs("\xEF\xBB\xBF> Kept by the file\r\n= from the file  \r\n> Only in the file\r\n= nur Datei\r\n", f);
        std::fclose(f);
    }
    lang_register(kSet);
    const unsigned before = lang_generation();
    lang_set("german", dir);
    DeleteFileW(file.c_str());
    check(lang_generation() != before, "generation");
    check(std::strcmp(lang_code(), "de") == 0, "code");
    check(std::wcscmp(tr(L"Frame rate cap"), L"Limite") == 0, "tr");
    check(std::wcscmp(tr(L"Not there"), L"Not there") == 0, "tr falls back");
    check(std::wcscmp(tr(L"Empty"), L"Empty") == 0, "an empty translation is no translation");
    check(std::wcscmp(tr(L"Kept by the file"), L"from the file") == 0, "the file wins, trailing blanks and CR dropped");
    check(std::wcscmp(tr(L"Only in the file"), L"nur Datei") == 0, "a line only the file has");
    check(std::wcscmp(tr(L"Watching "), L"Beobachte ") == 0, "edge space kept");
    check(std::wcscmp(tr(L" is in a boss fight"), L" kaempft") == 0, "leading space kept");
    check(std::wcscmp(tr(L"Two\nlines \\ here"), L"Zwei\nZeilen \\ hier") == 0, "escapes");
    const wchar_t* kept = tr(L"Frame rate cap");
    check(tr_line(L"Zofrea [Remastered] has joined!") == L"Zofrea [Remastered] ist da!", "one hole");
    check(tr_line(L"A gave 12 souls to B") == L"B bekam 12 Seelen von A", "numbered holes");
    check(tr_line(L"Joined another world!") == L"Welt betreten!", "a whole line");
    check(tr_line(L"Nothing like it") == L"Nothing like it", "no match");
    check(tr_line(L"Area: 5") == L"Area: 5", "a template with almost no fixed text is not used");
    check(tr_line(L"No world can take your group right now: full, in a boss fight") ==
              L"Keine Welt: full, in a boss fight",
          "the hole takes the rest");
    check(tr_line(L"") == L"", "empty");
    lang_set("en", dir);
    check(std::wcscmp(tr(L"Frame rate cap"), L"Frame rate cap") == 0, "back to English");
    check(std::wcscmp(kept, L"Limite") == 0, "an old pointer stays valid");
    check(tr_line(L"X has joined!") == L"X has joined!", "English lines pass");
    RemoveDirectoryW(folder.c_str());
    std::printf(g_failed ? "%d FAILED\n" : "all passed\n", g_failed);
    return g_failed ? 1 : 0;
}
