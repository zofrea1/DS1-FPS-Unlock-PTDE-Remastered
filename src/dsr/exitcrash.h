#pragma once

// A crash as the game closes (not a frame-rate bug). The physics manager ([0x1C74870]) gives the Havok world its
// collision filters (0x2A38A0): a filter list (+0x38) holding a constraint collision filter (+0x40,
// hkpConstraintCollisionFilter) and the game's own filter (+0x48). Set on the world, the constraint filter adds itself
// to the world's constraint listeners (hkpWorld+0x1C8, count +0x1D0; its init 0x9B8C50 adds filter+0x60 through
// hkpWorld::addConstraintListener 0x9B4510), and nothing takes it out again. When the game closes, the manager's
// teardown (0x2A3450, from 0x15D740 and 0x15CC9F) first releases the filters (0x2A3970, called at 0x2A3475), which
// frees the constraint filter, and only then destroys the world. The world's destructor (0x9B6790) removes the
// constraints still in it (ragdolls) and tells each listener (0x9DDEF0, call at 0x9DDF90), the freed filter too. Most
// times the freed memory still holds the filter's vtable; when something has taken it over by then, the call goes into
// whatever is there and the game crashes on its way out (dumps: rip on the heap, the return address 0x9DDF93).
// With FixExitCrash the call at 0x2A3475 goes through a relay that first takes the filter out of the world's
// constraint listeners (as hkpWorld::removeConstraintListener, 0x9B4570, would), then runs the game's 0x2A3970.
// Applies whether or not FPSUnlock is on. Needs the supported executable (recognized before this is called).
bool exitcrash_install(bool fix);
