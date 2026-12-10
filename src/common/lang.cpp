#include "lang.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "log.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// The mod's text in the game's language (lang.h).
extern const LangBlob kFpsUnlockLang[];  // lang_data.cpp

namespace {

std::mutex g_lock;
// English -> translation. An entry, once in, is never changed or removed (the file is read first and the built-in
// lines only fill what it left), and a change of language moves the old table to g_retired: a pointer tr() once gave
// stays valid.
std::unordered_map<std::wstring, std::wstring>* g_table = nullptr;
std::vector<std::unordered_map<std::wstring, std::wstring>*> g_retired;
std::vector<const LangBlob*> g_sets;
// The templates of the table (keys with {}), split at their holes: tr_line. Longest fixed text first.
struct Template {
    const std::wstring* key;
    const std::wstring* to;
    std::vector<std::wstring> parts;  // holes + 1
    size_t fixed = 0;                 // letters outside the holes
};
std::vector<Template> g_templates;
bool g_templates_made = false;
char g_code[12] = "en";
std::wstring g_dir;
bool g_set = false;
volatile LONG g_generation = 0;

std::wstring widen(const char* s, size_t n) {
    if (!n) return std::wstring();
    const int need = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
    std::wstring w(static_cast<size_t>(need > 0 ? need : 0), L'\0');
    if (need > 0) MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), &w[0], need);
    return w;
}

// \n, \\ and \s (a space at a text's start or end) in a file's line.
std::wstring unescape(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == L'\\' && i + 1 < s.size()) {
            const wchar_t c = s[++i];
            out.push_back(c == L'n' ? L'\n' : c == L's' ? L' ' : c);
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

// One file's pairs into the table. Returns how many.
int load_text(const char* text, size_t size) {
    if (size >= 3 && static_cast<unsigned char>(text[0]) == 0xEF && static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text += 3;
        size -= 3;
    }
    int count = 0;
    std::wstring english;
    bool have = false;
    size_t at = 0;
    while (at < size) {
        size_t end = at;
        while (end < size && text[end] != '\n') ++end;
        size_t e = end;
        while (e > at && (text[e - 1] == '\r' || text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
        if (e > at + 1 && text[at + 1] == ' ') {
            if (text[at] == '>') {
                english = unescape(widen(text + at + 2, e - at - 2));
                have = true;
            } else if (text[at] == '=' && have) {
                std::wstring to = unescape(widen(text + at + 2, e - at - 2));
                if (!to.empty() && !english.empty()) {
                    if (g_table->emplace(english, std::move(to)).second) {
                        ++count;
                        g_templates_made = false;
                    }
                }
                have = false;
            }
        }
        at = end + 1;
    }
    return count;
}

int load_blobs(const LangBlob* blobs) {
    int n = 0;
    for (const LangBlob* b = blobs; b && b->code; ++b) {
        if (std::strcmp(b->code, g_code) == 0) n += load_text(reinterpret_cast<const char*>(b->text), b->size);
    }
    return n;
}

int load_file() {
    if (g_dir.empty()) return -1;
    wchar_t name[16] = L"";
    for (size_t i = 0; g_code[i] && i < 11; ++i) name[i] = static_cast<wchar_t>(g_code[i]);
    const std::wstring path = g_dir + L"Translations\\" + name + L".txt";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return -1;
    const DWORD size = GetFileSize(f, nullptr);
    std::string text(size < (8u << 20) ? size : 0, '\0');
    DWORD got = 0;
    const BOOL ok = text.empty() || ReadFile(f, &text[0], static_cast<DWORD>(text.size()), &got, nullptr);
    CloseHandle(f);
    if (!ok) return -1;
    return load_text(text.data(), got);
}

void make_templates() {
    g_templates.clear();
    g_templates_made = true;
    if (!g_table) return;
    for (const auto& kv : *g_table) {
        if (kv.first.find(L"{}") == std::wstring::npos) continue;
        Template t;
        t.key = &kv.first;
        t.to = &kv.second;
        size_t pos = 0;
        for (;;) {
            const size_t hole = kv.first.find(L"{}", pos);
            t.parts.push_back(kv.first.substr(pos, hole == std::wstring::npos ? std::wstring::npos : hole - pos));
            t.fixed += t.parts.back().size();
            if (hole == std::wstring::npos) break;
            pos = hole + 2;
        }
        if (t.fixed >= 4) g_templates.push_back(std::move(t));  // "{}: {}" and the like would match anything
    }
    std::sort(g_templates.begin(), g_templates.end(),
              [](const Template& a, const Template& b) { return a.fixed != b.fixed ? a.fixed > b.fixed : *a.key < *b.key; });
}

// What stands in each hole of `t` if `line` fills it: the first part at the start, the last at the end, the others in
// order between (each hole takes as little as it can).
bool match(const Template& t, const std::wstring& line, std::vector<std::wstring>* args) {
    const std::wstring& first = t.parts.front();
    const std::wstring& last = t.parts.back();
    if (line.size() < t.fixed || line.compare(0, first.size(), first) != 0) return false;
    if (line.compare(line.size() - last.size(), last.size(), last) != 0) return false;
    const size_t end = line.size() - last.size();
    size_t at = first.size();
    args->clear();
    for (size_t i = 1; i + 1 < t.parts.size(); ++i) {
        const size_t found = line.find(t.parts[i], at);
        if (found == std::wstring::npos || found + t.parts[i].size() > end) return false;
        args->push_back(line.substr(at, found - at));
        at = found + t.parts[i].size();
    }
    if (at > end) return false;
    args->push_back(line.substr(at, end - at));
    return true;
}

// The translation with the holes filled: {} in order, {N} the Nth.
std::wstring fill(const std::wstring& to, const std::vector<std::wstring>& args) {
    std::wstring out;
    size_t next = 0;
    for (size_t i = 0; i < to.size(); ++i) {
        if (to[i] == L'{' && i + 1 < to.size() && to[i + 1] == L'}') {
            if (next < args.size()) out += args[next];
            ++next;
            ++i;
        } else if (to[i] == L'{' && i + 2 < to.size() && to[i + 1] >= L'1' && to[i + 1] <= L'9' && to[i + 2] == L'}') {
            const size_t n = static_cast<size_t>(to[i + 1] - L'1');
            if (n < args.size()) out += args[n];
            i += 2;
        } else {
            out.push_back(to[i]);
        }
    }
    return out;
}

struct Name {
    const char* name;
    const char* code;
};
// The codes, and the names the games and Steam use for them.
const Name kNames[] = {
    {"en", "en"}, {"english", "en"},
    {"fr", "fr"}, {"french", "fr"},
    {"de", "de"}, {"german", "de"},
    {"it", "it"}, {"italian", "it"},
    {"es", "es"}, {"spanish", "es"},
    {"es-419", "es-419"}, {"nspanish", "es-419"}, {"latam", "es-419"},
    {"pt-br", "pt-BR"}, {"pt", "pt-BR"}, {"portuguese", "pt-BR"}, {"brazilian", "pt-BR"},
    {"pl", "pl"}, {"polish", "pl"},
    {"ru", "ru"}, {"russian", "ru"},
    {"ja", "ja"}, {"jp", "ja"}, {"japanese", "ja"},
    {"ko", "ko"}, {"korean", "ko"}, {"koreana", "ko"},
    {"zh-tw", "zh-TW"}, {"tchinese", "zh-TW"},
    {"zh-cn", "zh-CN"}, {"schinese", "zh-CN"},
};

}  // namespace

void lang_register(const LangBlob* blobs) {
    std::lock_guard<std::mutex> lock(g_lock);
    for (const LangBlob* s : g_sets) {
        if (s == blobs) return;
    }
    g_sets.push_back(blobs);
    if (g_set && g_table && std::strcmp(g_code, "en") != 0) load_blobs(blobs);  // the file's lines are in already
    InterlockedIncrement(&g_generation);
}

void lang_set(const char* code, const wchar_t* game_dir) {
    const char* known = lang_from_name(code);
    if (!known) known = "en";
    int built_in = 0, from_file = -1;
    {
        std::lock_guard<std::mutex> lock(g_lock);
        bool has_own = false;
        for (const LangBlob* s : g_sets) has_own = has_own || s == kFpsUnlockLang;
        if (!has_own) g_sets.insert(g_sets.begin(), kFpsUnlockLang);
        if (game_dir) g_dir = game_dir;
        if (g_set && std::strcmp(g_code, known) == 0) return;
        if (g_table) g_retired.push_back(g_table);
        g_table = new std::unordered_map<std::wstring, std::wstring>();
        g_templates.clear();
        g_templates_made = false;
        lstrcpynA(g_code, known, sizeof(g_code));
        g_set = true;
        InterlockedIncrement(&g_generation);
        from_file = load_file();  // first: its lines win. English too: a file may reword the mod's own text
        if (std::strcmp(g_code, "en") != 0) {
            for (const LangBlob* s : g_sets) built_in += load_blobs(s);
        }
    }
    if (from_file >= 0) {
        LOG_INFO("Language: %s (%d lines built in, %d from Translations\\%s.txt)", known, built_in, from_file, known);
    } else {
        LOG_INFO("Language: %s (%d lines built in)", known, built_in);
    }
}

const char* lang_code() { return g_code; }

unsigned lang_generation() { return static_cast<unsigned>(g_generation); }

const wchar_t* tr(const wchar_t* english) {
    if (!english || !g_table) return english;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_table->empty()) return english;
    const auto it = g_table->find(english);
    return it == g_table->end() ? english : it->second.c_str();
}

std::wstring tr_line(const std::wstring& english) {
    if (!g_table || english.empty()) return english;
    std::lock_guard<std::mutex> lock(g_lock);
    if (g_table->empty()) return english;
    const auto it = g_table->find(english);
    if (it != g_table->end()) return it->second;
    if (!g_templates_made) make_templates();
    std::vector<std::wstring> args;
    for (const Template& t : g_templates) {
        if (match(t, english, &args)) return fill(*t.to, args);
    }
    return english;
}

const wchar_t* lang_font(const wchar_t* usual) {
    if (std::strcmp(g_code, "ja") == 0) return L"Yu Gothic UI";
    if (std::strcmp(g_code, "ko") == 0) return L"Malgun Gothic";
    if (std::strcmp(g_code, "zh-TW") == 0) return L"Microsoft JhengHei UI";
    if (std::strcmp(g_code, "zh-CN") == 0) return L"Microsoft YaHei UI";
    return usual;
}

const char* lang_from_name(const char* name) {
    if (!name) return nullptr;
    char low[24] = "";
    size_t n = 0;
    while (*name == ' ' || *name == '\t') ++name;
    for (; name[n] && n < sizeof(low) - 1; ++n) {
        const char c = name[n];
        low[n] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c == '_' ? '-' : c;
    }
    while (n > 0 && (low[n - 1] == ' ' || low[n - 1] == '\t' || low[n - 1] == '\r')) --n;
    low[n] = 0;
    if (!low[0] || std::strcmp(low, "auto") == 0) return nullptr;
    for (const Name& k : kNames) {
        if (std::strcmp(k.name, low) == 0) return k.code;
    }
    return "en";
}
