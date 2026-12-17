#pragma once

// Pages for the hooks' stubs, relays and constants, within reach of the game's code. Remastered is 64-bit: a jump or
// call written into the game's code, and a stub's RIP-relative read of its constants, reach 2 GB either way.
//
// A page given out here is reached from every byte of the game's image and reaches every page given out before it
// (some stubs read another page's constants). It is looked for above the image first, nearest first (the space there
// is normally free, and that is where every page went before the search looked below), then below the image. PvP Overhaul enlarges the
// game's own memory blocks, its largest from 450 MB to almost 2 GB, and Windows can put that one right above the image:
// with the search above alone, every hook that needs a page failed (Win32=487, issue #11).
//
// A 4 KB read/write page in its own 64 KB block, so VirtualFree(page, 0, MEM_RELEASE) gives it back. Null when there is
// no such page (GetLastError() is then ERROR_NOT_ENOUGH_MEMORY); the memory around the image goes into the log once.
void* alloc_near(const void* site);
