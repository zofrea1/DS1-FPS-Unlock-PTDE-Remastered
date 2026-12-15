#include "proxy.h"
#include "onlineguard.h"

#include "extension.h"
#include "log.h"
#include "settings.h"
#include "state.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

using CreateFn = HRESULT(WINAPI*)(HINSTANCE, DWORD, const GUID*, void**, void*);
using CreateDeviceFn = HRESULT(WINAPI*)(void*, const GUID*, void**, void*);
using GetDeviceStateFn = HRESULT(WINAPI*)(void*, DWORD, void*);
using GetDeviceDataFn = HRESULT(WINAPI*)(void*, DWORD, void*, DWORD*, DWORD);

constexpr int kMaxInterfaces = 4;
constexpr int kMaxVtables = 16;
constexpr int kMaxDevices = 32;

struct InterfaceHook {
    void** vtable = nullptr;
    CreateDeviceFn create_device = nullptr;
};

struct VtableHook {
    void** vtable = nullptr;
    GetDeviceStateFn get_state = nullptr;
    GetDeviceDataFn get_data = nullptr;
};

struct MouseDevice {
    void* device = nullptr;
    double x_remainder = 0.0;
    double y_remainder = 0.0;
    int64_t last_state_qpc = 0;  // previous GetDeviceState call
    int64_t last_data_qpc = 0;   // previous consuming GetDeviceData call
    double last_state_step = 0.0;
    double last_data_step = 0.0;
};

CreateFn g_create = nullptr;
HMODULE g_system = nullptr;
INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
InterfaceHook g_interfaces[kMaxInterfaces];
VtableHook g_vtables[kMaxVtables];
MouseDevice g_devices[kMaxDevices];
std::atomic<int> g_interface_lock{0};
std::atomic<int> g_mouse_lock{0};
std::atomic<int> g_mouse_logged{0};
// Mouse statistics for the log (once a minute while the mouse moves): polls with movement, how many came less
// than 4 ms after the previous one (a second poll inside one frame), and the largest scale applied.
std::atomic<uint64_t> g_mouse_polls{0};
std::atomic<uint64_t> g_mouse_short_polls{0};
std::atomic<int64_t> g_mouse_max_scale_x100{0};
std::atomic<uint64_t> g_mouse_report_ms{0};

// GUID_SysMouse. The keyboard and gamepad are left alone.
constexpr GUID kSystemMouse = {
    0x6F1D2B60, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
// GUID_SysKeyboard: only watched for FPS Unlock Settings (its keys; nothing for the game while the page is open).
constexpr GUID kSystemKeyboard = {
    0x6F1D2B61, 0xD5A0, 0x11CF, {0xBF, 0xC7, 0x44, 0x45, 0x53, 0x54, 0x00, 0x00}};
constexpr int kMaxKeyboards = 8;
void* volatile g_keyboards[kMaxKeyboards] = {};
// The slot the next keyboard takes once every slot is taken: the oldest. The game can make a new keyboard device again
// and again, releasing the old one (every 0.34 s on 2026-11-26 while its window was not in front or a virtual pad was
// plugged in): with the slots only filled and never freed, the newest went unwatched and F1 came through only by
// chance (a new device at a released one's address).
int g_keyboard_next = 0;
volatile uint8_t g_keys[256] = {};        // the keyboard as the game last read it (DirectInput key codes, 0x80 = down)
std::atomic<int> g_blank{0};              // the game gets no keyboard or mouse input
std::atomic<int> g_keyboard_logged{0};

void spin_lock(std::atomic<int>& lock) {
    while (lock.exchange(1, std::memory_order_acquire) != 0) {
        Sleep(0);
    }
}

void spin_unlock(std::atomic<int>& lock) {
    lock.store(0, std::memory_order_release);
}

bool same_guid(const GUID* guid, const GUID& want = kSystemMouse) {
    return guid && guid->Data1 == want.Data1 && guid->Data2 == want.Data2 && guid->Data3 == want.Data3 &&
           memcmp(guid->Data4, want.Data4, sizeof(guid->Data4)) == 0;
}

bool is_keyboard(void* device) {
    for (void* k : g_keyboards) {
        if (k && k == device) return true;
    }
    return false;
}

bool executable(const void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT) {
        return false;
    }
    const DWORD protect = info.Protect & 0xFF;
    return protect == PAGE_EXECUTE || protect == PAGE_EXECUTE_READ ||
           protect == PAGE_EXECUTE_READWRITE || protect == PAGE_EXECUTE_WRITECOPY;
}

bool patch_pointer(void** slot, void* value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) {
        return false;
    }
    InterlockedExchangePointer(reinterpret_cast<void* volatile*>(slot), value);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old, &ignored);
    return true;
}

// Mouse deltas are sampled once per displayed frame and then multiplied by the frame step.
// The counts are a displacement over one frame but the game wants a rate, so they are scaled
// by 1 / (60 * step): TargetFPS/60 when the step is the fixed 1/TargetFPS. With a variable step
// the divisor is the time the counts were actually collected over (the time since this device
// was last polled), so a slow frame's larger counts are divided by its longer interval and the
// camera does not jump. The fractional part is carried so that no counts are lost.
LONG scale_axis(LONG value, double* remainder, double step) {
    const double scale = 1.0 / (60.0 * step);
    const double exact = static_cast<double>(value) * scale + *remainder;
    const double whole = std::floor(exact);
    if (whole > static_cast<double>(INT32_MAX)) {
        *remainder = 0.0;
        return INT32_MAX;
    }
    if (whole < static_cast<double>(INT32_MIN)) {
        *remainder = 0.0;
        return INT32_MIN;
    }
    *remainder = exact - whole;
    return static_cast<LONG>(whole);
}

void note_mouse_poll(LONG x, LONG y, double step) {
    if (x == 0 && y == 0) {
        return;
    }
    g_mouse_polls.fetch_add(1, std::memory_order_relaxed);
    if (step < 0.004) {
        g_mouse_short_polls.fetch_add(1, std::memory_order_relaxed);
    }
    const auto scale = static_cast<int64_t>(100.0 / (60.0 * step));
    int64_t seen = g_mouse_max_scale_x100.load(std::memory_order_relaxed);
    while (scale > seen && !g_mouse_max_scale_x100.compare_exchange_weak(seen, scale)) {
    }
    const uint64_t now = GetTickCount64();
    uint64_t last = g_mouse_report_ms.load(std::memory_order_relaxed);
    if (last == 0) {
        g_mouse_report_ms.store(now, std::memory_order_relaxed);
    } else if (now - last >= 60000 && g_mouse_report_ms.compare_exchange_strong(last, now)) {
        LOG_INFO("Mouse: %llu polls with movement in the last minute, %llu less than 4 ms after the previous poll; "
                 "largest scale %.2f",
                 static_cast<unsigned long long>(g_mouse_polls.exchange(0)),
                 static_cast<unsigned long long>(g_mouse_short_polls.exchange(0)),
                 static_cast<double>(g_mouse_max_scale_x100.exchange(0)) / 100.0);
    }
}

// The interval the counts returned by a poll were collected over. `last` is the previous
// qualifying poll of the same kind; `held_step` remembers the last sane interval so a burst of
// polls inside one frame keeps using it.
double poll_step(int64_t* last, double* held_step) {
    static int64_t freq = 0;
    if (freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        freq = f.QuadPart;
    }
    const double fixed = static_cast<double>(g_frame_dt.load(std::memory_order_relaxed));
    if (g_variable_dt.load(std::memory_order_relaxed) == 0 || freq == 0) {
        return fixed < 1.0 / 2000.0 ? 1.0 / 2000.0 : fixed;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    double step = *held_step > 0.0 ? *held_step : fixed;
    if (*last != 0) {
        const double interval = static_cast<double>(now.QuadPart - *last) / static_cast<double>(freq);
        if (interval >= 0.0015) {  // shorter gaps are repeat polls inside a frame
            // Capped like the game's own step, so the two cancel at any frame rate the game keeps.
            step = interval > kMaxFrameStep ? kMaxFrameStep : interval;
            *held_step = step;
            *last = now.QuadPart;
        }
    } else {
        *last = now.QuadPart;
    }
    return step;
}

MouseDevice* find_mouse(void* device) {
    for (auto& mouse : g_devices) {
        if (mouse.device == device) {
            return &mouse;
        }
    }
    return nullptr;
}

HRESULT WINAPI hook_get_device_state(void* device, DWORD size, void* state) {
    void** vtable = device ? *reinterpret_cast<void***>(device) : nullptr;
    GetDeviceStateFn original = nullptr;
    MouseDevice* mouse = nullptr;
    spin_lock(g_mouse_lock);
    for (const auto& hook : g_vtables) {
        if (hook.vtable == vtable) {
            original = hook.get_state;
        }
    }
    mouse = find_mouse(device);
    spin_unlock(g_mouse_lock);
    if (!original) {
        return E_FAIL;
    }
    const HRESULT result = original(device, size, state);
    if (SUCCEEDED(result) && state && size == 256 && is_keyboard(device)) {
        const auto* keys = static_cast<const uint8_t*>(state);
        for (int i = 0; i < 256; ++i) g_keys[i] = keys[i];
        if (g_keyboard_logged.exchange(1) == 0) LOG_INFO("FPS Unlock Settings: the game reads its keyboard (state)");
        if (g_blank.load(std::memory_order_acquire) != 0) memset(state, 0, size);
        if (const DsrInputMask* mask = dsr_input_mask()) {
            auto* bytes = static_cast<uint8_t*>(state);
            for (int i = 0; i < 256; ++i) {
                if (mask->has_dik(i)) bytes[i] = 0;
            }
        }
        return result;
    }
    if (SUCCEEDED(result) && state && mouse && g_blank.load(std::memory_order_acquire) != 0) {
        memset(state, 0, size);
        return result;
    }
    if (SUCCEEDED(result) && state && mouse && (size == 16 || size == 20) &&
        g_scheduler_active.load(std::memory_order_acquire) != 0) {
        auto* axes = static_cast<LONG*>(state);
        const double step = poll_step(&mouse->last_state_qpc, &mouse->last_state_step);
        note_mouse_poll(axes[0], axes[1], step);
        axes[0] = scale_axis(axes[0], &mouse->x_remainder, step);
        axes[1] = scale_axis(axes[1], &mouse->y_remainder, step);
        if (g_mouse_logged.exchange(1) == 0) {
            LOG_INFO("Mouse scale active (1/(60*step), step %.3f ms)", g_frame_dt.load() * 1000.0f);
        }
    }
    return result;
}

HRESULT WINAPI hook_get_device_data(void* device, DWORD object_size, void* objects, DWORD* count,
                                    DWORD flags) {
    void** vtable = device ? *reinterpret_cast<void***>(device) : nullptr;
    GetDeviceDataFn original = nullptr;
    MouseDevice* mouse = nullptr;
    spin_lock(g_mouse_lock);
    for (const auto& hook : g_vtables) {
        if (hook.vtable == vtable) {
            original = hook.get_data;
        }
    }
    mouse = find_mouse(device);
    spin_unlock(g_mouse_lock);
    if (!original) {
        return E_FAIL;
    }
    const HRESULT result = original(device, object_size, objects, count, flags);
    if (SUCCEEDED(result) && count && is_keyboard(device)) {
        // Buffered key events: the keys follow them (a press and release inside one frame still counts as a press
        // until the next read).
        if (objects && object_size >= 8 && !(flags & 1)) {
            const auto* object = static_cast<const uint8_t*>(objects);
            for (DWORD i = 0; i < *count; ++i, object += object_size) {
                const DWORD offset = *reinterpret_cast<const DWORD*>(object);
                const DWORD data = *reinterpret_cast<const DWORD*>(object + sizeof(DWORD));
                if (offset < 256) g_keys[offset] = (data & 0x80) ? 0x80 : 0;
            }
        }
        if (g_keyboard_logged.exchange(1) == 0) LOG_INFO("FPS Unlock Settings: the game reads its keyboard (buffered)");
        if (g_blank.load(std::memory_order_acquire) != 0) *count = 0;
        // The bundled mod's view (extension.h, D33): events of its keys taken out, the rest moved up.
        const DsrInputMask* mask = objects && object_size >= 8 ? dsr_input_mask() : nullptr;
        if (mask && *count > 0) {
            auto* base = static_cast<uint8_t*>(objects);
            DWORD kept = 0;
            for (DWORD i = 0; i < *count; ++i) {
                uint8_t* object = base + static_cast<size_t>(i) * object_size;
                const DWORD offset = *reinterpret_cast<const DWORD*>(object);
                if (offset < 256 && mask->has_dik(static_cast<int>(offset))) continue;
                if (kept != i) memmove(base + static_cast<size_t>(kept) * object_size, object, object_size);
                ++kept;
            }
            *count = kept;
        }
        return result;
    }
    if (SUCCEEDED(result) && count && mouse && g_blank.load(std::memory_order_acquire) != 0) {
        *count = 0;
        return result;
    }
    if (SUCCEEDED(result) && objects && count && object_size >= 8 && mouse &&
        g_scheduler_active.load(std::memory_order_acquire) != 0) {
        auto* object = static_cast<uint8_t*>(objects);
        // Peeking does not consume the buffer, so it does not start a new collection interval.
        const bool peek = (flags & 1) != 0;  // DIGDD_PEEK
        const double peek_step = mouse->last_data_step;
        const double step = peek ? (peek_step > 0.0 ? peek_step : static_cast<double>(g_frame_dt.load()))
                                 : poll_step(&mouse->last_data_qpc, &mouse->last_data_step);
        if (!peek && *count > 0) {
            note_mouse_poll(1, 0, step);
        }
        for (DWORD i = 0; i < *count; ++i, object += object_size) {
            const DWORD offset = *reinterpret_cast<DWORD*>(object);
            auto* value = reinterpret_cast<LONG*>(object + sizeof(DWORD));
            if (offset == 0) {
                *value = scale_axis(*value, &mouse->x_remainder, step);
            } else if (offset == 4) {
                *value = scale_axis(*value, &mouse->y_remainder, step);
            }
        }
        if (g_mouse_logged.exchange(1) == 0) {
            LOG_INFO("Mouse scale active, buffered (1/(60*step), step %.3f ms)", g_frame_dt.load() * 1000.0f);
        }
    }
    return result;
}

bool hook_mouse_device(void* device, bool keyboard = false) {
    if (!device) {
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(device);
    // IDirectInputDevice8: GetDeviceState is slot 9, GetDeviceData is slot 10.
    if (!vtable || !executable(vtable[9]) || !executable(vtable[10])) {
        return false;
    }
    spin_lock(g_mouse_lock);
    VtableHook* existing = nullptr;
    VtableHook* free_vtable = nullptr;
    for (auto& hook : g_vtables) {
        if (hook.vtable == vtable) {
            existing = &hook;
        } else if (!hook.vtable && !free_vtable) {
            free_vtable = &hook;
        }
    }
    if (!existing) {
        if (!free_vtable) {
            spin_unlock(g_mouse_lock);
            return false;
        }
        existing = free_vtable;
        existing->vtable = vtable;
        existing->get_state = reinterpret_cast<GetDeviceStateFn>(vtable[9]);
        existing->get_data = reinterpret_cast<GetDeviceDataFn>(vtable[10]);
        if (!patch_pointer(vtable + 9, reinterpret_cast<void*>(hook_get_device_state)) ||
            !patch_pointer(vtable + 10, reinterpret_cast<void*>(hook_get_device_data))) {
            existing->vtable = nullptr;
            existing->get_state = nullptr;
            existing->get_data = nullptr;
            spin_unlock(g_mouse_lock);
            return false;
        }
    }
    if (keyboard) {
        // Its reads go through the same hooked methods (the device class's table is shared); kept apart by pointer.
        bool placed = is_keyboard(device);
        for (auto& k : g_keyboards) {
            if (!placed && !k) {
                k = device;
                placed = true;
            }
        }
        if (!placed) {
            g_keyboards[g_keyboard_next] = device;  // in the oldest one's place
            g_keyboard_next = (g_keyboard_next + 1) % kMaxKeyboards;
            placed = true;
        }
        spin_unlock(g_mouse_lock);
        return placed;
    }
    // A mouse at a released keyboard's address is not that keyboard.
    for (auto& k : g_keyboards) {
        if (k == device) k = nullptr;
    }
    for (auto& mouse : g_devices) {
        if (mouse.device == device) {
            spin_unlock(g_mouse_lock);
            return true;
        }
    }
    for (auto& mouse : g_devices) {
        if (!mouse.device) {
            mouse.device = device;
            mouse.x_remainder = 0.0;
            mouse.y_remainder = 0.0;
            mouse.last_state_qpc = 0;
            mouse.last_data_qpc = 0;
            mouse.last_state_step = 0.0;
            mouse.last_data_step = 0.0;
            spin_unlock(g_mouse_lock);
            return true;
        }
    }
    spin_unlock(g_mouse_lock);
    return false;
}

HRESULT WINAPI hook_create_device(void* direct_input, const GUID* guid, void** output, void* outer) {
    void** vtable = direct_input ? *reinterpret_cast<void***>(direct_input) : nullptr;
    CreateDeviceFn original = nullptr;
    spin_lock(g_interface_lock);
    for (const auto& hook : g_interfaces) {
        if (hook.vtable == vtable) {
            original = hook.create_device;
        }
    }
    spin_unlock(g_interface_lock);
    if (!original) {
        return E_FAIL;
    }
    const HRESULT result = original(direct_input, guid, output, outer);
    if (SUCCEEDED(result) && output && *output && same_guid(guid) && !hook_mouse_device(*output)) {
        LOG_ERROR("Could not scale the system mouse (Win32=%lu)", GetLastError());
    }
    if (SUCCEEDED(result) && output && *output && same_guid(guid, kSystemKeyboard) &&
        !hook_mouse_device(*output, true)) {
        void** vt = *reinterpret_cast<void***>(*output);
        LOG_ERROR("Could not watch a system keyboard device for FPS Unlock Settings (device %p, method table %p, "
                  "reads at %p / %p)",
                  *output, static_cast<void*>(vt), vt ? vt[9] : nullptr, vt ? vt[10] : nullptr);
    }
    return result;
}

bool hook_interface(void* direct_input) {
    if (!direct_input) {
        return false;
    }
    void** vtable = *reinterpret_cast<void***>(direct_input);
    // IDirectInput8::CreateDevice is slot 3.
    if (!vtable || !executable(vtable[3])) {
        return false;
    }
    spin_lock(g_interface_lock);
    for (const auto& hook : g_interfaces) {
        if (hook.vtable == vtable) {
            const bool installed = vtable[3] == reinterpret_cast<void*>(hook_create_device);
            spin_unlock(g_interface_lock);
            return installed;
        }
    }
    for (auto& hook : g_interfaces) {
        if (!hook.vtable) {
            hook.vtable = vtable;
            hook.create_device = reinterpret_cast<CreateDeviceFn>(vtable[3]);
            if (!patch_pointer(vtable + 3, reinterpret_cast<void*>(hook_create_device))) {
                hook.vtable = nullptr;
                hook.create_device = nullptr;
                spin_unlock(g_interface_lock);
                return false;
            }
            spin_unlock(g_interface_lock);
            return true;
        }
    }
    spin_unlock(g_interface_lock);
    return false;
}

// ChainDll: another mod that is also a dinput8.dll (Remastered imports only that name, so two such mods cannot both
// carry it). The other mod's file is renamed and named in the INI; this DLL loads it at start, and the game's
// DirectInput8Create goes to it (it passes it on to Windows' own, as it would have under its own name), so both mods
// are in the game. Loaded once: from the worker thread at start, or at the game's first DirectInput8Create if that
// comes first.
HMODULE g_chain = nullptr;
CreateFn g_chain_create = nullptr;
INIT_ONCE g_chain_once = INIT_ONCE_STATIC_INIT;
wchar_t g_chain_path[MAX_PATH] = L"";
DWORD g_chain_error = 0;
int g_chain_state = 0;  // 0 not asked for, 1 loaded, 2 could not be loaded, 3 names this DLL itself

BOOL CALLBACK load_chain(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE self = nullptr;
    wchar_t own[MAX_PATH] = L"";
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&load_chain), &self) ||
        !GetModuleFileNameW(self, own, MAX_PATH)) {
        return TRUE;
    }
    std::string name;
    settings_read_keys(own, [&name](const std::string& key, const std::string& value) {
        if (key != "chaindll") return;
        size_t a = 0, b = value.size();
        while (a < b && (value[a] == ' ' || value[a] == '\t' || value[a] == '"')) ++a;
        while (b > a && (value[b - 1] == ' ' || value[b - 1] == '\t' || value[b - 1] == '\r' || value[b - 1] == '"')) --b;
        name = value.substr(a, b - a);
    });
    if (name.empty()) return TRUE;
    wchar_t wide[MAX_PATH] = L"";
    if (!MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, wide, MAX_PATH)) return TRUE;
    // Beside this DLL unless a whole path is given.
    if (wcschr(wide, L':') || wide[0] == L'\\') {
        lstrcpynW(g_chain_path, wide, MAX_PATH);
    } else {
        lstrcpynW(g_chain_path, own, MAX_PATH);
        wchar_t* slash = wcsrchr(g_chain_path, L'\\');
        if (!slash || (slash - g_chain_path) + 1 + lstrlenW(wide) >= MAX_PATH) return TRUE;
        lstrcpyW(slash + 1, wide);
    }
    if (_wcsicmp(g_chain_path, own) == 0) {
        g_chain_state = 3;
        return TRUE;
    }
    if (GetFileAttributesW(g_chain_path) != INVALID_FILE_ATTRIBUTES) {
        onlineguard::stand_aside("ChainDll loads another mod, whose changes to the game are its own");
    }
    g_chain = LoadLibraryW(g_chain_path);
    if (!g_chain) {
        g_chain_error = GetLastError();
        g_chain_state = 2;
        return TRUE;
    }
    if (g_chain == self) {  // the same file under another spelling
        g_chain = nullptr;
        g_chain_state = 3;
        return TRUE;
    }
    g_chain_create = reinterpret_cast<CreateFn>(GetProcAddress(g_chain, "DirectInput8Create"));
    g_chain_state = 1;
    return TRUE;
}

BOOL CALLBACK load_system(PINIT_ONCE, PVOID, PVOID*) {    wchar_t path[MAX_PATH];
    const UINT length = GetSystemDirectoryW(path, MAX_PATH);
    if (!length || length + 16 >= MAX_PATH) {
        return FALSE;
    }
    lstrcatW(path, L"\\dinput8.dll");
    g_system = LoadLibraryW(path);
    if (!g_system) {
        return FALSE;
    }
    g_create = reinterpret_cast<CreateFn>(GetProcAddress(g_system, "DirectInput8Create"));
    return g_create != nullptr;
}

}  // namespace

bool proxy_key(int dik) { return dik > 0 && dik < 256 && (g_keys[dik] & 0x80) != 0; }
void proxy_set_blank(bool on) { g_blank.store(on ? 1 : 0, std::memory_order_release); }

void proxy_chain_load() {
    InitOnceExecuteOnce(&g_chain_once, load_chain, nullptr, nullptr);
    char path[MAX_PATH * 3] = "";
    WideCharToMultiByte(CP_UTF8, 0, g_chain_path, -1, path, sizeof(path), nullptr, nullptr);
    switch (g_chain_state) {
        case 1:
            LOG_INFO("ChainDll: %s is loaded%s", path,
                     g_chain_create ? "; the game's DirectInput8Create goes through it"
                                    : " (it has no DirectInput8Create of its own; the game's goes to Windows')");
            break;
        case 2:
            LOG_ERROR("ChainDll: %s could not be loaded (Win32=%lu); the other mod is not in the game", path,
                      g_chain_error);
            break;
        case 3:
            LOG_ERROR("ChainDll names this mod's own file (%s); rename the other mod's dinput8.dll and name that", path);
            break;
        default:
            break;
    }
}

extern "C" HRESULT WINAPI DirectInput8Create(HINSTANCE instance, DWORD version,
                                              const GUID* interface_id, void** output, void* outer) {
    InitOnceExecuteOnce(&g_chain_once, load_chain, nullptr, nullptr);
    if (!InitOnceExecuteOnce(&g_once, load_system, nullptr, nullptr) || !g_create) {
        return E_FAIL;
    }
    const CreateFn create = g_chain_create ? g_chain_create : g_create;
    const HRESULT result = create(instance, version, interface_id, output, outer);
    if (SUCCEEDED(result) && output && *output && g_is_game.load(std::memory_order_acquire) != 0 &&
        !hook_interface(*output)) {
        LOG_ERROR("Could not watch DirectInput device creation (Win32=%lu)", GetLastError());
    }
    return result;
}
