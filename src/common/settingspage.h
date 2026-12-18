#pragma once

#include <cstdint>

// FPS Unlock Settings, the part both games share (settingspage.cpp): the pages and their rows, the INI they are written
// to, the panel drawn with GDI into a 32-bit picture, and the controls. Each game draws that picture over its frame
// (Prepare to Die Edition: Direct3D 9, src/ptde/settingsmenu.cpp; Remastered: Direct3D 11, src/dsr/settingsmenu.cpp)
// and hands in its controller and keyboard.

// A row: an INI key and its values. A bundled mod (Prepare to Co-op Edition) adds a page of its own.
struct SettingsMenuChoice {
    const char* ini;       // the value written to the INI
    const wchar_t* label;  // shown
    // The value's colour while this choice is the row's, as 0xRRGGBB; 0: the page's own (white, gold on the row
    // chosen). A choice there for completeness that few should pick (Prepare to Co-op's One-time drops "Off", 3.8.0)
    // is drawn in kSettingsChoiceWarn.
    uint32_t rgb = 0;
};
constexpr uint32_t kSettingsChoiceWarn = 0xEB5A46;  // red, readable on the page's dark back and on the chosen row
struct SettingsMenuRow {
    const char* key;  // INI key
    const wchar_t* label;
    const wchar_t* help;
    const SettingsMenuChoice* choices;
    int choice_count;
    // Applied at once (live), else "after a restart". Called on the render thread with the INI value.
    void (*apply)(const char* ini_value);
    bool text;  // free text typed on the keyboard (choices unused), e.g. a password
    const wchar_t* when;  // when it applies, if not the usual ("Applies at once" / "after a restart")
    const char* default_value;  // the choice shown when the INI does not list the key (nullptr: the first choice)
    // Lines of a bundled mod's own (3.4.0), with no INI key (key nullptr, no choices): what is shown comes from the
    // mod each time the page is drawn (settingspage_refresh when it changes).
    void (*live)(wchar_t* out, int size);       // the row's value
    void (*live_help)(wchar_t* out, int size);  // the text under the rows, in place of help
    void (*action)();                           // A or Enter on the row
    // A choice the mod keeps itself: key only names the row (settingspage_set), nothing is read from or written to
    // the INI under it; apply gets each change.
    bool own;
    // A row that is there only at times (a friend who is playing): not drawn and stepped over while this says false.
    // Asked each time the page is drawn or moved in (render thread); nullptr: always there.
    bool (*shown)();
    // The row's label, in place of label, when it is only known as the game runs (a player's name). Not translated.
    void (*live_label)(wchar_t* out, int size);
};

// A picture of the page: 32-bit pixels (B, G, R, A in memory, alpha set), top row first. version changes whenever the
// pixels do.
struct SettingsPageImage {
    int w = 0, h = 0;
    const uint32_t* bits = nullptr;
    unsigned version = 0;
};

// What the game hands in each frame.
struct SettingsPageInput {
    uint16_t pad = 0;           // XInput buttons of every controller together
    int lx = 0, ly = 0;         // the left stick furthest from the middle
    bool keyboard = false;      // the game window has the focus (its keyboard counts)
    bool (*key)(int vk) = nullptr;  // a key down, as the game reads its keyboard (virtual key codes; VK_SHIFT and
                                    // VK_CONTROL: either side)
    bool pad_opens = false;     // Y opens the page now (the game's PC settings screen is up)
    // The controller's buttons come from another mod that also puts keyboard keys into them, by its own mapping
    // (DSfix 3.0's DDTM Controller Fix: E is A, Space is B, Z and C are LB and RB). The page then follows that
    // mapping: its own letter keys (Q and E for the pages) are off, and while a text row is typed the buttons do
    // nothing (a letter would confirm or close it).
    bool pad_has_keys = false;
};

// After the settings are read. key: the virtual key that opens the page (0 = none). blank(on): the game gets no
// controller, keyboard or mouse input while on (from opening until every button is let go after closing).
void settingspage_init(const wchar_t* ini_path, int key, void (*blank)(bool on));
void settingspage_add_page(const wchar_t* title, const SettingsMenuRow* rows, int count);
// The same, as the first page (the one the settings open on).
void settingspage_add_page_first(const wchar_t* title, const SettingsMenuRow* rows, int count);
// Sets the row named key to value, as if chosen or typed there, without its apply: the INI too (not for an own row).
// For a row whose change moves another (a bundled mod's handlers; the render thread).
void settingspage_set(const char* key, const char* value);
// A row's live text changed: the page is drawn again. Any thread.
void settingspage_refresh();
// The panel's title (L"FPS Unlock Settings" until a bundled mod puts its name before it). Drawn smaller when it
// would reach the tabs.
void settingspage_set_title(const wchar_t* title);
// The hint line's words before the key (L"Y: FPS Unlock Settings" until a bundled mod names more).
void settingspage_set_hint_words(const wchar_t* words);
// The whole hint line: the words, and the keyboard's key when it is one of F1 to F12.
const wchar_t* settingspage_hint_line();
bool settingspage_enabled();
int settingspage_key();
bool settingspage_is_open();
void settingspage_set_open(bool open);
// Every frame (the render thread): INI writes that are still owed, then the controls.
void settingspage_frame(const SettingsPageInput& in);
// The panel for a screen SCREEN_W x SCREEN_H (drawn again when something changed), and the hint line LINE.
const SettingsPageImage* settingspage_panel(int screen_w, int screen_h);
const SettingsPageImage* settingspage_hint(int screen_w, int screen_h, const wchar_t* line);
