#pragma once

#include "settings.h"

// True when DARKSOULS.exe is the build every address in this mod was read from (the Steam build of 2015-06-15).
// Reads the image's headers only and writes no log, so DllMain can ask. The two outputs may be nullptr.
bool patches_supported_build(unsigned long* timestamp = nullptr, unsigned long* image_size = nullptr);

// Validates the executable and reports what the mod can see. Phase 1 only observes:
// no game memory is modified yet.
bool patches_probe(const Settings& settings);
