#pragma once

// Opens `file_name` next to the DLL (truncating any previous run).
void log_init(const wchar_t* dll_path, const wchar_t* file_name);
void log_write(const char* level, const char* fmt, ...);
// Lines collect in memory and a background thread writes them out every 250 ms, so a slow disk (an SD card under
// Android) never holds up the thread that logs. Error lines are still written at once (with all before them).
void log_set_buffered(bool on);
void log_close();

#include <string>
// Diagnostics (the remote control): while set, every line this thread logs is also appended to `to` (without its time
// and level), so a command's answer can be written where the script reads it. nullptr ends it.
void log_capture(std::string* to);

#define LOG_INFO(...) log_write("info", __VA_ARGS__)
#define LOG_ERROR(...) log_write("error", __VA_ARGS__)
