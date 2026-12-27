#include "savewait.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cwchar>

namespace savewait {
namespace {

constexpr int kFiles = 16;                         // accounts of this PC
constexpr unsigned long long kQuiet = 10'000'000;  // one second, in the file system's 100 ns

// How long ago the file was written last. Asked of its folder, so nothing is opened and no save is disturbed.
bool quiet(const wchar_t* path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &d)) return true;  // it is gone: nothing to spoil
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    const auto whole = [](const FILETIME& t) { return static_cast<unsigned long long>(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
    // (a time that lies ahead of the clock says nothing)
    return whole(d.ftLastWriteTime) > whole(now) || whole(now) - whole(d.ftLastWriteTime) >= kQuiet;
}

}  // namespace

bool until_saved(const wchar_t* folder, const wchar_t* name, unsigned limit_ms) {
    static wchar_t paths[kFiles][MAX_PATH];
    int files = 0;
    wchar_t look[MAX_PATH];
    if (swprintf_s(look, L"%ls\\*", folder) < 0) return false;
    WIN32_FIND_DATAW f{};
    const HANDLE find = FindFirstFileW(look, &f);
    if (find == INVALID_HANDLE_VALUE) return true;
    do {
        if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || f.cFileName[0] == L'.') continue;
        if (std::wcslen(folder) + std::wcslen(f.cFileName) + std::wcslen(name) + 3 > MAX_PATH) continue;
        swprintf_s(paths[files], L"%ls\\%ls\\%ls", folder, f.cFileName, name);
        if (GetFileAttributesW(paths[files]) != INVALID_FILE_ATTRIBUTES) ++files;
    } while (files < kFiles && FindNextFileW(find, &f));
    FindClose(find);

    bool held[kFiles] = {};
    const ULONGLONG begun = GetTickCount64();
    for (;;) {
        int left = 0;
        for (int i = 0; i < files; ++i) {
            if (held[i]) continue;
            // (shared with nobody: refused while anyone has it open, and from then on nobody can open it)
            held[i] = quiet(paths[i]) && CreateFileW(paths[i], GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr) != INVALID_HANDLE_VALUE;
            left += !held[i];
        }
        if (!left) return true;
        if (GetTickCount64() - begun >= limit_ms) return false;
        Sleep(20);
    }
}

void before_the_end() {
    // Documents, wherever Windows has it (OneDrive moves it).
    using FolderFn = HRESULT(WINAPI*)(HWND, int, HANDLE, DWORD, LPWSTR);
    const HMODULE shell = LoadLibraryW(L"shell32.dll");
    const auto folder_of = shell ? reinterpret_cast<FolderFn>(GetProcAddress(shell, "SHGetFolderPathW")) : nullptr;
    constexpr int kDocuments = 0x0005;  // CSIDL_PERSONAL
    wchar_t folder[MAX_PATH] = L"";
    if (!folder_of || folder_of(nullptr, kDocuments, nullptr, 0, folder) != S_OK) return;
    if (wcscat_s(folder, L"\\NBGI\\DARK SOULS REMASTERED") != 0) return;
    until_saved(folder, L"DRAKS0005.sl2", 3000);
}

}  // namespace savewait
