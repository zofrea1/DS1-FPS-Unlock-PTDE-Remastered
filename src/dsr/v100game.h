#pragma once

// Dark Souls 1.0 rules, Remastered's side (src/common/v100.h): where the game keeps its params, and the three rules in
// its code. OWN: the DarkSouls10 setting. While no bundled mod runs the online play (the FPS Unlock alone, or Prepare
// to Co-op switched off) the rules apply only in a run that stays offline: it starts offline with them on.
void v100game_install(bool own);

// DarkSouls10 on and no bundled mod running the online play: the game must not log in (StartOffline's login step).
bool v100game_holds_offline();
// The boot flow is installed (StartOffline's hold on the login step, or none): until then the FPS Unlock alone does
// not know whether this run can go online, and the rules wait.
void v100game_note_boot_flow();
// StartOffline holds the login step (patches.cpp), so a login of this run is seen: without that the run may be online,
// and the rules wait for the next start.
void v100game_note_login_hooked();
// The game logged in to the online play in this run (the login step went ahead).
void v100game_note_login();
// Prepare to Co-op's own hook on the event dispatcher's call runs the 1.0 rules' event swap (v100::event_pre and
// event_post around the dispatcher): ours stands aside, and is taken out if it went in first.
void v100game_events_external();
