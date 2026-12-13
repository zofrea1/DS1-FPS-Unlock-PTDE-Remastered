#pragma once

// Reads of game memory that cannot raise an exception. ReadProcessMemory on our own process copies in the kernel and
// returns failure for a page that is gone or protected instead of raising an access violation. A structured guard
// (__try) catches such a fault too, but only after every vectored exception handler has seen it as a first-chance
// exception, and a handler that ends the process on any access violation (PvP Overhaul's crash handler does) closes the
// game right there. Each call is a system call (about a microsecond): meant for lookups through the game's globals and
// for memory scans, not for per-character loops on pointers the game itself just handed us (those keep plain reads).
//
// Writes are only made after a safe read of the same address succeeded (the page is there); the write itself keeps its
// structured guard for the rare case of a page released between the two.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>

inline bool safe_read(const void* from, void* to, size_t size) {
    SIZE_T done = 0;
    return from && ReadProcessMemory(GetCurrentProcess(), from, to, size, &done) && done == size;
}

inline bool safe_read(uintptr_t from, void* to, size_t size) {
    return safe_read(reinterpret_cast<const void*>(from), to, size);
}

template <typename T>
inline bool safe_get(uintptr_t from, T* out) {
    return safe_read(from, out, sizeof(T));
}

// The value at FROM, or 0 when it cannot be read.
template <typename T>
inline T safe_value(uintptr_t from) {
    T value{};
    return safe_get(from, &value) ? value : T{};
}

template <typename T>
inline bool safe_set(uintptr_t to, T value) {
    T before{};
    if (!safe_get(to, &before)) {
        return false;
    }
    __try {
        *reinterpret_cast<volatile T*>(to) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
