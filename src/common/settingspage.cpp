#include "settingspage.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "lang.h"
#include "log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <string>
#include <vector>

#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

// FPS Unlock Settings: a page drawn over the game with the settings a player would reasonably change while playing
// (each game lists its own; a bundled mod adds its own page). The fixes, speed-ups and diagnostics stay in the INI
// only. Opened with a key (SettingsMenuKey, F1 by default) or, on a controller, with Y while the game's PC settings
// screen is up; while it is open the game gets no controller, keyboard or mouse input. Every change is written to the
// INI at once (only the value on that key's line changes); a row the mod can apply while the game runs takes effect
// at once, the others say they apply after a restart.
//
// This part is the same in both games: the page is text drawn with GDI into a 32-bit picture that the game's own
// code then draws over its finished frame (src/ptde/settingsmenu.cpp with Direct3D 9, src/dsr/settingsmenu.cpp with
// Direct3D 11).
namespace {

// ---------------------------------------------------------------- model
struct Row {
    SettingsMenuRow def{};
    std::vector<SettingsMenuChoice> choices;
    std::string custom;          // an INI value not among the choices (custom_place: where it is kept)
    std::wstring custom_label;
    int custom_at = 0;
    int current = 0;
    bool restart = false;        // changed, applies after a restart
    std::string text;            // text rows
};
struct Page {
    std::wstring title;
    std::vector<Row> rows;
};

std::recursive_mutex g_lock;  // pages, rows, the INI file
std::vector<Page> g_pages;
std::wstring g_ini;
int g_key = VK_F1;
bool g_enabled = false;
void (*g_blank)(bool) = nullptr;

volatile LONG g_open = 0;
volatile LONG g_swallow = 0;  // after closing: the game gets no input until every button is let go
int g_page = 0, g_row = 0, g_scroll = 0;

// A row is there unless its shown() says otherwise. nearest_row: `row` if it is there, else the next one that is
// (then the one before), so the chosen row never rests on one that went away.
bool row_there(const Row& r) { return !r.def.shown || r.def.shown(); }
int nearest_row(const Page& p, int row) {
    const int rows = static_cast<int>(p.rows.size());
    if (rows <= 0) return 0;
    if (row < 0 || row >= rows) row = 0;
    for (int i = row; i < rows; ++i) {
        if (row_there(p.rows[i])) return i;
    }
    for (int i = row - 1; i >= 0; --i) {
        if (row_there(p.rows[i])) return i;
    }
    return row;
}
// The chosen row kept on a row that is there (the drawing and the input both call it); g_row_handed: when the choice
// was last handed on from a row that went away.
ULONGLONG g_row_handed = 0;
void settle_row(const Page& p) {
    const int chosen = g_row;
    g_row = nearest_row(p, g_row);
    if (g_row != chosen) ++g_row_handed;
}
bool g_editing = false;
std::string g_edit;
int g_edit_page = -1, g_edit_row = -1;  // the row being typed into
bool g_was_key[0x5B] = {};
bool g_was_space = false, g_was_minus = false;
bool g_pad_keys = false;  // SettingsPageInput::pad_has_keys, as last given

volatile LONG g_dirty = 1;
std::wstring g_hint_words = TR(L"Y: FPS Unlock Settings"), g_hint_whole;  // settingspage_hint_line
std::wstring g_title = TR(L"FPS Unlock Settings");

std::string lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
std::wstring widen(const std::string& s) {
    std::wstring w(s.size(), L' ');
    for (size_t i = 0; i < s.size(); ++i) w[i] = static_cast<unsigned char>(s[i]);
    return w;
}

// ---------------------------------------------------------------- the INI
bool read_ini(std::string* text) {
    HANDLE f = CreateFileW(g_ini.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    const DWORD size = GetFileSize(f, nullptr);
    text->assign(size, '\0');
    DWORD got = 0;
    const BOOL ok = size == 0 || ReadFile(f, &(*text)[0], size, &got, nullptr);
    CloseHandle(f);
    text->resize(got);
    return ok != FALSE;
}

// The line of KEY (the first that is not a comment or a section): its start and the start/end of its value.
bool find_key(const std::string& text, const char* key, size_t* value_at, size_t* value_end) {
    const std::string want = lower(key);
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        size_t p = at;
        while (p < end && (text[p] == ' ' || text[p] == '\t')) ++p;
        if (p < end && text[p] != '#' && text[p] != ';' && text[p] != '[') {
            const size_t eq = text.find('=', p);
            if (eq != std::string::npos && eq < end && lower(trim(text.substr(p, eq - p))) == want) {
                size_t v = eq + 1;
                while (v < end && (text[v] == ' ' || text[v] == '\t')) ++v;
                size_t e = end;
                // '#' starts a comment behind a value too (settings_read): no part of the value, and kept.
                const size_t hash = text.find('#', v);
                if (hash != std::string::npos && hash < e) e = hash;
                while (e > v && (text[e - 1] == '\r' || text[e - 1] == ' ' || text[e - 1] == '\t')) --e;
                *value_at = v;
                *value_end = e;
                return true;
            }
        }
        at = end + 1;
    }
    return false;
}

bool ini_value(const std::string& text, const char* key, std::string* out) {
    size_t v = 0, e = 0;
    if (!find_key(text, key, &v, &e)) return false;
    *out = text.substr(v, e - v);
    return true;
}

// Writes KEY = VALUE: the value on the key's line is replaced, or the line is added at the end.
// Changes not yet in the INI, in the order made. Another program (an antivirus scan of the file just written, an
// editor) can hold the INI for a moment so that it cannot be replaced (seen: Win32 5 while a row was changed several
// times a second); what could not be written is kept and tried again every frame until it is (flush_ini).
std::vector<std::pair<std::string, std::string>> g_pending;
ULONGLONG g_retry_at = 0;
DWORD g_failing = 0;        // the Win32 error of the current run of failures (0: none), logged once per run
ULONGLONG g_fail_since = 0;  // when that run began; still failing 5 s later is an error
bool g_fail_reported = false;

bool flush_ini() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_pending.empty()) return true;
    std::string text;
    DWORD err = 0;
    const char* step = "read";
    if (read_ini(&text)) {
        for (const auto& kv : g_pending) {
            size_t v = 0, e = 0;
            if (find_key(text, kv.first.c_str(), &v, &e)) {
                text.replace(v, e - v, kv.second);
            } else {
                const bool crlf = text.find("\r\n") != std::string::npos;
                if (!text.empty() && text.back() != '\n') text += crlf ? "\r\n" : "\n";
                text += kv.first + " = " + kv.second + (crlf ? "\r\n" : "\n");
            }
        }
        const std::wstring tmp = g_ini + L".settingsmenu.tmp";
        HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        step = "write";
        if (f == INVALID_HANDLE_VALUE) {
            err = GetLastError();
        } else {
            DWORD put = 0;
            const BOOL ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &put, nullptr);
            if (!ok || put != text.size()) err = ok ? ERROR_WRITE_FAULT : GetLastError();
            CloseHandle(f);
            if (!err) {
                step = "replace";
                if (!MoveFileExW(tmp.c_str(), g_ini.c_str(), MOVEFILE_REPLACE_EXISTING)) err = GetLastError();
            }
            if (err) DeleteFileW(tmp.c_str());
        }
    } else {
        err = ERROR_READ_FAULT;
    }
    if (err) {
        const ULONGLONG now = GetTickCount64();
        if (!g_failing) {
            g_fail_since = now;
            g_fail_reported = false;
        }
        if (g_failing != err) {
            LOG_INFO("FPS Unlock Settings: could not %s the INI (Win32=%lu; another program may hold it for a "
                     "moment); %zu change(s) kept and tried again",
                     step, err, g_pending.size());
        }
        if (!g_fail_reported && now - g_fail_since > 5000) {
            LOG_ERROR("FPS Unlock Settings: the INI could not be written for 5 s (Win32=%lu); %zu change(s) are not "
                      "saved yet (still trying)",
                      err, g_pending.size());
            g_fail_reported = true;
        }
        g_failing = err;
        g_retry_at = now + 100;
        return false;
    }
    for (const auto& kv : g_pending) {
        // A password is not for the log (3.4.0: logs are shared for help).
        const bool secret = lower(kv.first).find("password") != std::string::npos;
        LOG_INFO("FPS Unlock Settings: %s = %s written to the INI%s", kv.first.c_str(),
                 secret ? (kv.second.empty() ? "(empty)" : "(not shown)") : kv.second.c_str(),
                 g_failing ? " (on a later try)" : "");
    }
    g_pending.clear();
    g_failing = 0;
    return true;
}

bool write_ini(const char* key, const std::string& value) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    bool found = false;
    for (auto& kv : g_pending) {
        if (kv.first == key) {
            kv.second = value;
            found = true;
        }
    }
    if (!found) g_pending.emplace_back(key, value);
    return flush_ini();
}

bool same_value(const std::string& a, const std::string& b) {
    const std::string x = lower(trim(a)), y = lower(trim(b));
    if (x == y) return true;
    char* ea = nullptr;
    char* eb = nullptr;
    const double da = std::strtod(x.c_str(), &ea), db = std::strtod(y.c_str(), &eb);
    return ea != x.c_str() && eb != y.c_str() && *ea == 0 && *eb == 0 && da == db;
}

bool number(const std::string& s, double* out) {
    const std::string t = trim(s);
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (end == t.c_str() || *end != 0) return false;
    *out = v;
    return true;
}

// Where an INI value that is none of the row's choices is kept: a number among choices that are numbers in order (up
// or down) goes in its place, so left and right step down and up from it (FoliageSwayStrength = 115 between 100% and
// 125%), with the "%" those choices show when each of their labels starts with its value and "%". Anything else
// comes first.
int custom_place(const Row& row, const std::string& value, bool* percent) {
    *percent = false;
    double v = 0;
    if (!number(value, &v) || row.choices.size() < 2) return 0;
    std::vector<double> n;
    bool all_percent = true;
    for (const auto& c : row.choices) {
        double x = 0;
        if (!number(c.ini, &x)) return 0;
        n.push_back(x);
        const std::wstring head = widen(c.ini) + L"%";
        all_percent = all_percent && std::wcsncmp(c.label, head.c_str(), head.size()) == 0;
    }
    bool up = true, down = true;
    for (size_t i = 1; i < n.size(); ++i) {
        up = up && n[i] > n[i - 1];
        down = down && n[i] < n[i - 1];
    }
    if (!up && !down) return 0;
    size_t i = 0;
    while (i < n.size() && (up ? n[i] < v : n[i] > v)) ++i;
    *percent = all_percent;
    return static_cast<int>(i);
}

void load_row(Row& row, const std::string& text) {
    if (!row.def.key || row.def.own) return;  // a live line or the mod's own choice: nothing in the INI
    std::string value;
    const bool found = ini_value(text, row.def.key, &value);
    if (row.def.text) {
        row.text = found ? value : "";
        return;
    }
    row.current = 0;
    if (!found) {  // the default: the first choice, or the row's own
        for (size_t i = 0; row.def.default_value && i < row.choices.size(); ++i) {
            if (same_value(row.choices[i].ini, row.def.default_value)) row.current = static_cast<int>(i);
        }
        return;
    }
    for (size_t i = 0; i < row.choices.size(); ++i) {
        if (same_value(row.choices[i].ini, value)) {
            row.current = static_cast<int>(i);
            return;
        }
    }
    bool percent = false;
    row.custom_at = custom_place(row, value, &percent);
    row.custom = trim(value);
    row.custom_label = widen(row.custom) + (percent ? L"%" : L"");
    row.choices.insert(row.choices.begin() + row.custom_at,
                       SettingsMenuChoice{row.custom.c_str(), row.custom_label.c_str()});
    row.current = row.custom_at;
}

void add_page(const wchar_t* title, const SettingsMenuRow* rows, int count, bool first) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::string text;
    read_ini(&text);
    Page page;
    page.title = title;
    page.rows.reserve(count);
    for (int i = 0; i < count; ++i) {
        Row row;
        row.def = rows[i];
        row.choices.assign(rows[i].choices, rows[i].choices + rows[i].choice_count);
        page.rows.push_back(row);
    }
    Page& placed = *g_pages.insert(first ? g_pages.begin() : g_pages.end(), std::move(page));
    for (Row& row : placed.rows) {
        load_row(row, text);
        // custom points into the row's own string: fix up after the row has its final place
        if (!row.custom.empty()) {
            row.choices[row.custom_at].ini = row.custom.c_str();
            row.choices[row.custom_at].label = row.custom_label.c_str();
        }
    }
    InterlockedExchange(&g_dirty, 1);
}

void change(Row& row, int step) {
    if (!row.def.key || row.def.text || row.choices.empty()) return;
    const int n = static_cast<int>(row.choices.size());
    row.current = ((row.current + step) % n + n) % n;
    const char* value = row.choices[row.current].ini;
    if (!row.def.own) write_ini(row.def.key, value);
    if (row.def.apply) {
        row.def.apply(value);
    } else {
        row.restart = true;
    }
    InterlockedExchange(&g_dirty, 1);
}

// ---------------------------------------------------------------- drawing
struct Surface {
    int w = 0, h = 0;
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ old = nullptr;
    uint32_t* bits = nullptr;
    SettingsPageImage image;
};
Surface g_panel, g_hint;
int g_built_w = 0, g_built_h = 0;
std::wstring g_hint_line;

bool make_surface(Surface& s, int w, int h) {
    if (s.w == w && s.h == h && s.dc) return true;
    if (s.dc) {
        SelectObject(s.dc, s.old);
        DeleteObject(s.bmp);
        DeleteDC(s.dc);
        s.dc = nullptr;
    }
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    s.dc = CreateCompatibleDC(nullptr);
    s.bmp = s.dc ? CreateDIBSection(s.dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0) : nullptr;
    if (!s.bmp) {
        if (s.dc) DeleteDC(s.dc);
        s.dc = nullptr;
        return false;
    }
    s.old = SelectObject(s.dc, s.bmp);
    s.bits = static_cast<uint32_t*>(bits);
    s.w = w;
    s.h = h;
    return true;
}

// The picture handed out: the surface's pixels, a new version.
void publish(Surface& s) {
    GdiFlush();
    s.image.w = s.w;
    s.image.h = s.h;
    s.image.bits = s.bits;
    ++s.image.version;
}

HFONT font(int px, bool bold) {
    return CreateFontW(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                       OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, VARIABLE_PITCH | FF_ROMAN,
                       lang_font(L"Georgia"));
}

void fill(Surface& s, int x, int y, int w, int h, COLORREF c) {
    RECT r{x, y, x + w, y + h};
    HBRUSH b = CreateSolidBrush(c);
    FillRect(s.dc, &r, b);
    DeleteObject(b);
}

void text(Surface& s, HFONT f, COLORREF c, int x, int y, int w, int h, const wchar_t* str, UINT flags) {
    HGDIOBJ was = SelectObject(s.dc, f);
    SetTextColor(s.dc, c);
    SetBkMode(s.dc, TRANSPARENT);
    RECT r{x, y, x + w, y + h};
    DrawTextW(s.dc, str, -1, &r, flags | DT_NOPREFIX);
    SelectObject(s.dc, was);
}

// Every pixel gets the alpha (GDI leaves it 0).
void set_alpha(Surface& s, uint8_t a) {
    GdiFlush();
    const size_t n = static_cast<size_t>(s.w) * s.h;
    for (size_t i = 0; i < n; ++i) s.bits[i] = (s.bits[i] & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
}

constexpr COLORREF kColBack = RGB(14, 12, 10), kEdge = RGB(120, 96, 58), kGold = RGB(214, 186, 128),
                   kWhite = RGB(232, 228, 218), kGrey = RGB(150, 144, 132), kSel = RGB(96, 34, 14),
                   kLive = RGB(150, 196, 140), kLater = RGB(222, 164, 92);

// The page's size on a screen W x H: drawn for 1080 lines, scaled with the screen, and never wider than it (a
// portrait screen).
float scale(int screen_w, int screen_h) {
    const float by_h = static_cast<float>(screen_h) / 1080.0f, by_w = static_cast<float>(screen_w) / 1240.0f;
    return by_w < by_h ? by_w : by_h;
}

void build_panel(int screen_w, int screen_h) {
    const LangPage own_text;  // drawn with a Windows font: the INI's Language (lang.h)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const float k = scale(screen_w, screen_h);
    auto K = [k](int v) { return static_cast<int>(v * k + 0.5f); };
    const int W = K(1160), H = K(860);
    if (!make_surface(g_panel, W, H)) return;
    Surface& s = g_panel;
    fill(s, 0, 0, W, H, kColBack);
    fill(s, 0, 0, W, K(2), kEdge);
    fill(s, 0, H - K(2), W, K(2), kEdge);
    fill(s, 0, 0, K(2), H, kEdge);
    fill(s, W - K(2), 0, K(2), H, kEdge);
    HFONT title = font(K(40), true), tab = font(K(26), false), rowf = font(K(29), false), smallf = font(K(23), false);
    // Page tabs, right-aligned on the title line.
    std::wstring tabs;
    for (size_t i = 0; i < g_pages.size(); ++i) {
        if (i) tabs += L"     ";
        tabs += tr(g_pages[i].title.c_str());
    }
    {
        // The current page in gold: draw all grey, then the current one over it at its place.
        HGDIOBJ was = SelectObject(s.dc, tab);
        SIZE total{};
        GetTextExtentPoint32W(s.dc, tabs.c_str(), static_cast<int>(tabs.size()), &total);
        int x = W - K(40) - total.cx;
        // The title, in what the tabs leave: at its own size when it fits (as it always was), else smaller and
        // level with the tabs.
        {
            const int room = x - K(40) - K(30);
            const int full = K(40), least = K(22), step = K(2) > 0 ? K(2) : 1;
            const std::wstring shown_title = tr(g_title.c_str());
            for (int px = full;; px -= step) {
                HFONT tf = px == full ? title : font(px, true);
                SelectObject(s.dc, tf);
                SIZE ts{};
                GetTextExtentPoint32W(s.dc, shown_title.c_str(), static_cast<int>(shown_title.size()), &ts);
                SelectObject(s.dc, tab);
                const bool fits = ts.cx <= room || px <= least;
                if (fits) {
                    text(s, tf, kGold, K(40), K(22), room > 0 ? room + K(30) : W - K(80), K(56), shown_title.c_str(),
                         px == full ? DT_LEFT | DT_SINGLELINE : DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
                }
                if (tf != title) DeleteObject(tf);
                if (fits) break;
            }
        }
        for (size_t i = 0; i < g_pages.size(); ++i) {
            const std::wstring t = tr(g_pages[i].title.c_str());
            SIZE sz{};
            GetTextExtentPoint32W(s.dc, t.c_str(), static_cast<int>(t.size()), &sz);
            text(s, tab, static_cast<int>(i) == g_page ? kGold : kGrey, x, K(36), sz.cx + K(4), K(36), t.c_str(),
                 DT_LEFT | DT_SINGLELINE);
            if (static_cast<int>(i) == g_page) fill(s, x, K(70), sz.cx, K(2), kGold);
            SIZE gap{};
            GetTextExtentPoint32W(s.dc, L"     ", 5, &gap);
            x += sz.cx + gap.cx;
        }
        SelectObject(s.dc, was);
    }
    fill(s, K(30), K(92), W - K(60), K(1), kEdge);

    const int top = K(110), row_h = K(50), help_top = H - K(210);
    const int visible = (help_top - top) / row_h;
    if (g_page >= 0 && g_page < static_cast<int>(g_pages.size())) {
        Page& p = g_pages[g_page];
        // The rows that are there now (SettingsMenuRow::shown); the chosen one is always among them.
        std::vector<int> there;
        for (int i = 0; i < static_cast<int>(p.rows.size()); ++i) {
            if (row_there(p.rows[i])) there.push_back(i);
        }
        settle_row(p);
        int at = 0;
        for (int i = 0; i < static_cast<int>(there.size()); ++i) {
            if (there[i] == g_row) at = i;
        }
        if (at < g_scroll) g_scroll = at;
        if (at >= g_scroll + visible) g_scroll = at - visible + 1;
        if (g_scroll > 0 && g_scroll + visible > static_cast<int>(there.size())) {
            g_scroll = std::max(0, static_cast<int>(there.size()) - visible);
        }
        for (int n = g_scroll; n < static_cast<int>(there.size()) && n < g_scroll + visible; ++n) {
            const int i = there[n];
            Row& r = p.rows[i];
            const int y = top + (n - g_scroll) * row_h;
            const bool sel = i == g_row;
            if (sel) fill(s, K(30), y, W - K(60), row_h - K(4), kSel);
            std::wstring label = tr(r.def.label);
            if (r.def.live_label) {
                wchar_t name[96] = L"";
                r.def.live_label(name, _countof(name));
                label = name;
            }
            std::wstring value;
            if (r.def.text) {
                // Shown only while it is typed (a password on a stream or a screenshot stays private).
                value = sel && g_editing && g_edit_page == g_page && g_edit_row == i ? widen(g_edit) + L"_"
                        : r.text.empty() ? std::wstring(tr(L"(none)"))
                                         : std::wstring(r.text.size(), L'\x2022');
            } else if (r.def.live) {
                wchar_t live[160] = L"";
                r.def.live(live, _countof(live));
                value = live;
            } else if (!r.choices.empty()) {
                value = std::wstring(sel ? L"\x2039  " : L"") + tr(r.choices[r.current].label) +
                        (sel ? L"  \x203A" : L"");
            }
            // A live line's value may be long: it takes what the label leaves. A label longer than its share (a
            // translation's) takes what a short value leaves.
            int value_x = r.def.live ? W / 3 : W / 2;
            int label_w = value_x - K(60);
            {
                HGDIOBJ was = SelectObject(s.dc, rowf);
                SIZE ls{}, vs{};
                GetTextExtentPoint32W(s.dc, label.c_str(), static_cast<int>(label.size()), &ls);
                GetTextExtentPoint32W(s.dc, value.c_str(), static_cast<int>(value.size()), &vs);
                SelectObject(s.dc, was);
                const int room = W - K(100) - vs.cx - K(30);
                if (!r.restart && ls.cx > label_w && room > label_w) {  // (the "restart" mark keeps its place)
                    label_w = ls.cx < room ? ls.cx + K(4) : room;
                    if (K(50) + label_w + K(20) > value_x) value_x = K(50) + label_w + K(20);
                }
            }
            text(s, rowf, kWhite, K(50), y, label_w, row_h - K(4), label.c_str(),
                 DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            COLORREF value_col = sel ? kGold : r.def.live ? kLive : kWhite;
            if (!r.def.text && !r.def.live && !r.choices.empty() && r.choices[r.current].rgb) {
                const uint32_t c = r.choices[r.current].rgb;  // the choice's own (settingspage.h), chosen row or not
                value_col = RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
            }
            text(s, rowf, value_col, value_x, y, W - value_x - K(50), row_h - K(4), value.c_str(),
                 DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
            if (r.restart) {
                text(s, smallf, kLater, W / 2 - K(140), y, K(160), row_h - K(4), tr(L"restart"), DT_RIGHT | DT_VCENTER |
                     DT_SINGLELINE);
            }
        }
        // More rows above or below the ones shown.
        if (g_scroll > 0) text(s, smallf, kGrey, W - K(60), top - K(20), K(30), K(20), L"\x25B2", DT_CENTER);
        if (g_scroll + visible < static_cast<int>(there.size())) {
            text(s, smallf, kGrey, W - K(60), help_top - K(22), K(30), K(20), L"\x25BC", DT_CENTER);
        }
        fill(s, K(30), help_top, W - K(60), K(1), kEdge);
        if (g_row >= 0 && g_row < static_cast<int>(p.rows.size())) {
            const Row& r = p.rows[g_row];
            wchar_t live_help[480] = L"";
            if (r.def.live_help) r.def.live_help(live_help, _countof(live_help));
            // Room for four lines, in the taller Japanese, Korean and Chinese fonts three (K(84), three and two of
            // them, cut the last line of the longest translations). The line below ends where the keys' line begins.
            text(s, smallf, kWhite, K(50), help_top + K(14), W - K(100), K(110),
                 live_help[0] ? live_help : tr(r.def.help), DT_LEFT | DT_WORDBREAK);
            text(s, smallf, r.def.apply && !r.def.when ? kLive : kLater, K(50), help_top + K(126), W - K(100), K(32),
                 r.def.when  ? tr(r.def.when)
                 : !r.def.key ? L""
                 : r.def.apply ? tr(L"Applies at once")
                               : tr(L"Applies after a restart of the game"),
                 DT_LEFT | DT_SINGLELINE);
        }
    }
    {
        // The keys' line, at its own size when it fits (as it always was), else smaller: a translation's is longer
        // (the Russian one lost both ends).
        const std::wstring keys =
            g_pad_keys ? tr(L"Controller: \x2191\x2193 choose   \x2190\x2192 change   LB/RB page   B close          "
                            L"Keys: arrows   PgUp/PgDn page   Esc close")
                       : tr(L"Controller: \x2191\x2193 choose   \x2190\x2192 change   LB/RB page   B close          "
                            L"Keys: arrows   Q/E page   Esc close");
        const int room = W - K(80), full = K(23), least = K(15);
        HGDIOBJ was = SelectObject(s.dc, smallf);
        for (int px = full;; --px) {
            HFONT kf = px == full ? smallf : font(px, false);
            SelectObject(s.dc, kf);
            SIZE ks{};
            GetTextExtentPoint32W(s.dc, keys.c_str(), static_cast<int>(keys.size()), &ks);
            SelectObject(s.dc, was);
            const bool fits = ks.cx <= room || px <= least;
            if (fits) text(s, kf, kGrey, K(40), H - K(52), room, K(34), keys.c_str(), DT_CENTER | DT_SINGLELINE);
            if (kf != smallf) DeleteObject(kf);
            if (fits) break;
        }
    }
    DeleteObject(title);
    DeleteObject(tab);
    DeleteObject(rowf);
    DeleteObject(smallf);
    set_alpha(s, 238);
    publish(s);
}

void build_hint(int screen_w, int screen_h, const wchar_t* line) {
    const LangPage own_text;
    const float k = scale(screen_w, screen_h);
    auto K = [k](int v) { return static_cast<int>(v * k + 0.5f); };
    const int H = K(44);
    if (g_hint.h == H && g_hint.dc && g_hint_line == line) return;
    // As wide as its words (a bundled mod's line is longer), and never narrower than it was.
    HFONT f = font(K(24), false);
    int W = K(520);
    if (HDC dc = CreateCompatibleDC(nullptr)) {
        HGDIOBJ was = SelectObject(dc, f);
        SIZE sz{};
        if (GetTextExtentPoint32W(dc, line, static_cast<int>(wcslen(line)), &sz) && sz.cx + K(48) > W) W = sz.cx + K(48);
        SelectObject(dc, was);
        DeleteDC(dc);
    }
    if (W > screen_w) W = screen_w;
    if (!make_surface(g_hint, W, H)) {
        DeleteObject(f);
        return;
    }
    g_hint_line = line;
    fill(g_hint, 0, 0, W, H, kColBack);
    text(g_hint, f, kGold, 0, 0, W, H, line, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    DeleteObject(f);
    set_alpha(g_hint, 200);
    publish(g_hint);
}

// ---------------------------------------------------------------- input
constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010, kBack = 0x0020,
                   kLB = 0x0100, kRB = 0x0200, kA = 0x1000, kB = 0x2000, kY = 0x8000;

// One logical control: pressed now, and the time it went down (for repeats).
struct Held {
    bool down = false;
    ULONGLONG since = 0, next = 0;
    bool ignore = false;  // down when its row went away: nothing more from it until it comes up
};
Held g_held[16];
ULONGLONG g_row_handed_seen = 0;  // the g_row_handed the input last acted on
// The page's key went down while Ctrl was held: ignored until it is let go (Prepare to Co-op's keys are Ctrl+F1 to
// Ctrl+F4, and F1 is this page's key by default: Ctrl+F1, hosting, opened the page too).
bool g_key_with_ctrl = false;

// True on the press and then on repeats (after 0.38 s, every 0.11 s) for the arrows.
bool pressed(int i, bool down, bool repeats, ULONGLONG now) {
    Held& h = g_held[i];
    if (!down) {
        h.down = false;
        h.ignore = false;
        return false;
    }
    if (h.ignore) return false;
    if (!h.down) {
        h.down = true;
        h.since = now;
        h.next = now + 380;
        return true;
    }
    if (repeats && now >= h.next) {
        h.next = now + 110;
        return true;
    }
    return false;
}

void open_page(bool open) {
    InterlockedExchange(&g_open, open ? 1 : 0);
    InterlockedExchange(&g_swallow, 1);
    if (g_blank) g_blank(true);
    g_editing = false;
    InterlockedExchange(&g_dirty, 1);
    LOG_INFO("FPS Unlock Settings: %s", open ? "opened" : "closed");
}

void update_input(const SettingsPageInput& in) {
    const ULONGLONG now = GetTickCount64();
    // pad_has_keys: while a text row is typed, the buttons are another mod's reading of the same keys.
    const bool typed_pad = in.pad_has_keys && g_editing;
    const uint16_t pad = typed_pad ? 0 : in.pad;
    const int lx = typed_pad ? 0 : in.lx, ly = typed_pad ? 0 : in.ly;
    if (g_pad_keys != in.pad_has_keys) {
        g_pad_keys = in.pad_has_keys;
        InterlockedExchange(&g_dirty, 1);  // the keys named at the bottom
    }
    const bool kb = in.keyboard && in.key;
    auto key = [&in](int vk) { return in.key(vk); };
    const bool open = g_open != 0;
    // Opening and closing (not with Ctrl: g_key_with_ctrl).
    const bool page_key = kb && g_key != 0 && key(g_key);
    if (!page_key) {
        g_key_with_ctrl = false;
    } else if (key(VK_CONTROL)) {
        g_key_with_ctrl = true;
    }
    const bool open_key = page_key && !g_key_with_ctrl;
    if (pressed(0, open_key, false, now)) {
        open_page(!open);
        return;
    }
    if (!open) {
        if (pressed(1, (pad & kY) != 0, false, now) && in.pad_opens) {
            open_page(true);
        } else {
            // The arrows and A are followed while the page is closed too, and do nothing: one held as the page opens
            // was not meant for it and stays ignored until let go, and one let go while it was closed is new at its
            // next press (review of 2026-12-11: their state was last seen when the page closed, so a stick held
            // through the opening changed the row the page opened on, and a tap after it could be lost).
            const bool held[5] = {(pad & kUp) || ly > 16000 || (kb && key(VK_UP)),
                                  (pad & kDown) || ly < -16000 || (kb && key(VK_DOWN)),
                                  (pad & kLeft) || lx < -16000 || (kb && key(VK_LEFT)),
                                  (pad & kRight) || lx > 16000 || (kb && key(VK_RIGHT)),
                                  (pad & kA) || (kb && key(VK_RETURN))};
            for (int i = 0; i < 5; ++i) g_held[6 + i].down = g_held[6 + i].ignore = held[i];
        }
        if (g_swallow && pad == 0 && !(kb && (key(VK_ESCAPE) || key(VK_BACK) || key(VK_RETURN)))) {
            InterlockedExchange(&g_swallow, 0);
            if (g_blank) g_blank(false);
        }
        return;
    }
    pressed(1, (pad & kY) != 0, false, now);
    if (pressed(2, (pad & (kB | kBack | kStart)) != 0 || (kb && key(VK_ESCAPE)), false, now) ||
        (!g_editing && pressed(3, kb && key(VK_BACK), false, now))) {
        if (g_editing) {
            g_editing = false;
            InterlockedExchange(&g_dirty, 1);
        } else {
            open_page(false);
        }
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_pages.empty()) return;
    bool moved = false;
    if (g_editing) {
        // Typing: only the text, Backspace and Enter (keep it; Escape or B, above, drop it). Nothing else moves, so a
        // letter that is also a key of the page (Q, E) is only a letter.
        if (g_edit_page < 0 || g_edit_page >= static_cast<int>(g_pages.size()) || g_edit_row < 0 ||
            g_edit_row >= static_cast<int>(g_pages[g_edit_page].rows.size())) {
            g_editing = false;
            return;
        }
        Row& r = g_pages[g_edit_page].rows[g_edit_row];
        if (!row_there(r)) {  // the row went away while it was typed in: nothing is kept
            g_editing = false;
            InterlockedExchange(&g_dirty, 1);
            return;
        }
        if (pressed(10, (pad & kA) || (kb && key(VK_RETURN)), false, now)) {
            g_editing = false;
            r.text = g_edit;
            write_ini(r.def.key, r.text);
            if (r.def.apply) r.def.apply(r.text.c_str());
            InterlockedExchange(&g_dirty, 1);
            return;
        }
        if (pressed(3, kb && key(VK_BACK), true, now) && !g_edit.empty()) {
            g_edit.pop_back();
            moved = true;
        }
        const bool shift = kb && key(VK_SHIFT);
        for (int vk = 0x30; vk <= 0x5A; ++vk) {
            if (vk > 0x39 && vk < 0x41) continue;
            const bool d = kb && key(vk);
            if (d && !g_was_key[vk] && g_edit.size() < 63) {
                char c = static_cast<char>(vk);
                if (vk >= 0x41 && !shift) c = static_cast<char>(c + 32);
                g_edit.push_back(c);
                moved = true;
            }
            g_was_key[vk] = d;
        }
        const bool sp = kb && key(VK_SPACE), mi = kb && key(VK_OEM_MINUS);
        if (sp && !g_was_space && g_edit.size() < 63) {
            g_edit.push_back(' ');
            moved = true;
        }
        if (mi && !g_was_minus && g_edit.size() < 63) {
            g_edit.push_back(shift ? '_' : '-');
            moved = true;
        }
        g_was_space = sp;
        g_was_minus = mi;
        if (moved) InterlockedExchange(&g_dirty, 1);
        return;
    }
    const bool up = (pad & kUp) || ly > 16000 || (kb && key(VK_UP));
    const bool down = (pad & kDown) || ly < -16000 || (kb && key(VK_DOWN));
    const bool left = (pad & kLeft) || lx < -16000 || (kb && key(VK_LEFT));
    const bool right = (pad & kRight) || lx > 16000 || (kb && key(VK_RIGHT));
    const bool letters = !in.pad_has_keys;
    const bool prev_page = (pad & kLB) || (kb && ((letters && key('Q')) || key(VK_PRIOR)));
    const bool next_page = (pad & kRB) || (kb && ((letters && key('E')) || key(VK_NEXT)));
    const bool confirm = (pad & kA) || (kb && key(VK_RETURN));
    if (pressed(4, prev_page, false, now)) {
        g_page = (g_page + static_cast<int>(g_pages.size()) - 1) % static_cast<int>(g_pages.size());
        g_row = 0;
        g_scroll = 0;
        moved = true;
    }
    if (pressed(5, next_page, false, now)) {
        g_page = (g_page + 1) % static_cast<int>(g_pages.size());
        g_row = 0;
        g_scroll = 0;
        moved = true;
    }
    Page& page = g_pages[g_page];
    const int rows = static_cast<int>(page.rows.size());
    if (rows > 0) {
        // A chosen row that went away hands the choice to its neighbour: a control held at that moment (up, down,
        // left, right or A) was meant for the row that is gone, so it does nothing more until it is let go; a new
        // press acts at once (review of 2026-12-11: a 250 ms pause swallowed taps and let a held repeat through).
        // Nor does any press act while no row of the page is there.
        settle_row(page);
        if (g_row_handed != g_row_handed_seen) {
            g_row_handed_seen = g_row_handed;
            for (int i = 6; i <= 10; ++i) g_held[i].ignore = g_held[i].down;
        }
        const bool act = row_there(page.rows[g_row]);
        if (pressed(6, up, true, now) && act) {
            for (int n = 0; n < rows; ++n) {
                g_row = (g_row + rows - 1) % rows;
                if (row_there(page.rows[g_row])) break;
            }
            moved = true;
        }
        if (pressed(7, down, true, now) && act) {
            for (int n = 0; n < rows; ++n) {
                g_row = (g_row + 1) % rows;
                if (row_there(page.rows[g_row])) break;
            }
            moved = true;
        }
        Row& r = page.rows[g_row];
        if (pressed(8, left, true, now) && act) change(r, -1);
        if (pressed(9, right, true, now) && act) change(r, +1);
        if (pressed(10, confirm, false, now) && act) {
            if (!r.def.key) {
                if (r.def.action) r.def.action();
            } else if (r.def.text) {
                g_editing = true;
                g_edit = r.text;
                g_edit_page = g_page;
                g_edit_row = g_row;
                // Keys already down (the one that started it) do not type.
                for (int vk = 0x30; vk <= 0x5A; ++vk) g_was_key[vk] = kb && key(vk);
                g_was_space = kb && key(VK_SPACE);
                g_was_minus = kb && key(VK_OEM_MINUS);
            } else {
                change(r, +1);
            }
            moved = true;
        }
    }
    if (moved) InterlockedExchange(&g_dirty, 1);
}

}  // namespace

void settingspage_init(const wchar_t* ini_path, int key, void (*blank)(bool on)) {
    g_ini = ini_path;
    g_key = key;
    g_blank = blank;
    g_enabled = true;
}

void settingspage_add_page(const wchar_t* title, const SettingsMenuRow* rows, int count) {
    if (!g_enabled) return;
    add_page(title, rows, count, false);
}

void settingspage_add_page_first(const wchar_t* title, const SettingsMenuRow* rows, int count) {
    if (!g_enabled) return;
    add_page(title, rows, count, true);
}

void settingspage_refresh() { InterlockedExchange(&g_dirty, 1); }

void settingspage_set(const char* key, const char* value) {
    if (!g_enabled || !key || !value) return;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    for (Page& page : g_pages) {
        for (Row& row : page.rows) {
            if (!row.def.key || std::strcmp(row.def.key, key) != 0) continue;
            if (row.def.text) {
                row.text = value;
            } else {
                for (size_t i = 0; i < row.choices.size(); ++i) {
                    if (same_value(row.choices[i].ini, value)) row.current = static_cast<int>(i);
                }
            }
            if (!row.def.own) write_ini(row.def.key, value);
            InterlockedExchange(&g_dirty, 1);
            return;
        }
    }
    write_ini(key, value);  // a key with no row
}

void settingspage_set_title(const wchar_t* title) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_title = title;
    InterlockedExchange(&g_dirty, 1);
}

void settingspage_set_hint_words(const wchar_t* words) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_hint_words = words;
    g_hint_whole.clear();
}

const wchar_t* settingspage_hint_line() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const LangPage own_text;
    // Made each time: the language may have been set since.
    g_hint_whole = tr(g_hint_words.c_str());
    if (g_key >= VK_F1 && g_key <= VK_F12) {
        wchar_t key[96] = L"";
        _snwprintf_s(key, _TRUNCATE, tr(L"   (keyboard: F%d)"), g_key - VK_F1 + 1);
        g_hint_whole += key;
    }
    return g_hint_whole.c_str();
}

bool settingspage_enabled() { return g_enabled; }
int settingspage_key() { return g_key; }
bool settingspage_is_open() { return g_open != 0; }
void settingspage_set_open(bool open) {
    if (g_enabled && (g_open != 0) != open) open_page(open);
}

void settingspage_frame(const SettingsPageInput& in) {
    if (!g_enabled) return;
    if (g_failing && GetTickCount64() >= g_retry_at) flush_ini();
    update_input(in);
}

const SettingsPageImage* settingspage_panel(int screen_w, int screen_h) {
    if (!g_enabled) return nullptr;
    if (InterlockedExchange(&g_dirty, 0) != 0 || g_built_w != screen_w || g_built_h != screen_h || !g_panel.dc) {
        build_panel(screen_w, screen_h);
        g_built_w = screen_w;
        g_built_h = screen_h;
    }
    return g_panel.dc ? &g_panel.image : nullptr;
}

const SettingsPageImage* settingspage_hint(int screen_w, int screen_h, const wchar_t* line) {
    if (!g_enabled) return nullptr;
    build_hint(screen_w, screen_h, line);
    return g_hint.dc ? &g_hint.image : nullptr;
}
