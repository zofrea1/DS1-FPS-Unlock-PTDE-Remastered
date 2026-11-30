#pragma once

#include <cstdint>

// Makes the follow camera's per-frame smoothing frame-rate independent.
//
// ChrFollowCam::Update (0xF02720) smooths the camera toward its target with blend weights that
// are applied once per frame and were tuned for 30 FPS: the yaw/pitch state uses [camera+0x238],
// the camera distance [camera+0x1BC], the look-at point [+0x1C0]/[+0x1C4] (locked on) and
// [+0x1A4]/[+0x1B0], plus the pivot, yaw settling, automatic turn, stick smoothing and parameter
// changes (see camera.cpp). At 120 FPS the same per-frame weights finish a pan in a fraction of
// the time, so switching lock-on targets snaps. Each weight is replaced by the equivalent for this
// frame's duration: a per-frame weight k applied n = dt * 30 times has the weight 1 - (1 - k)^n.
bool camera_install();
void camera_set_enabled(bool on);
void camera_set_hold(bool on);  // diagnostics: the follow camera left where it is (RemoteControl `camhold`)
uint32_t camera_follow_ptr();
void camera_set_spin(float deg_per_frame, float dx = 0.0f, float dy = 0.0f, float dz = 0.0f);  // diagnostics: the held camera turned about the vertical each frame   // diagnostics: the follow camera object last updated
bool camera_enabled();
// Diagnostics (RemoteControl): the yaw settle as a kept share (fixed, 1) or as a blend weight (up to 3.2.0, 0); the
// follow camera after each update recorded for `seconds` to fpsu-camrec-NAME.csv in the game folder.
void camera_set_settle_kept(bool on);
void camera_record(double seconds, const char* name);
