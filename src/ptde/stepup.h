#pragma once

// FixStepUp: lips a little higher than the step height climbed as at 30 FPS (see stepup.cpp).
// STEP_UP false: installed for FixStepDown alone (the wrapper hands each frame's time step to its reach), the fix off.
bool stepup_install(bool step_up = true);
void stepup_set_enabled(bool on);
bool stepup_enabled();
void stepup_set_mode(int mode);  // 0 off, 1 boost (the first version), 2 window (the default)
int stepup_mode();
long stepup_boosted_frames();
float stepup_last_boost();
long stepup_redone_windows();
long stepup_blocked_entries();
