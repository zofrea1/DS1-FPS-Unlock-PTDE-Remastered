#pragma once

// FollowDefaultAudioDevice (both games). The game's FMOD Ex (PTDE 4.28, Remastered 4.44) opens the Windows default
// playback device when the game starts and keeps that device: set another default while the game runs (Windows sound
// settings, SoundSwitch) and its sound stays where it was, or stops when that device goes away. Remastered calls
// System::setDriver(0) from its FMOD system callback when FMOD reports a changed device list or a lost device
// (0x14103F2F0), but a new default changes neither, so FMOD reports nothing; PTDE has no such callback.
//
// With follow true, a notification client (IMMNotificationClient) is told when the default playback device changes,
// and on the game's own audio thread, in FMOD::System::update (hooked in the import table of fmod_event(64).dll, which
// EventSystem::update calls it through), the next update after the change has settled calls System::setDriver(0):
// FMOD closes its output and opens the default device again, with every sound playing on. Only when the game plays on
// driver 0 (the default), which both games do.
//
// The speaker layout: FMOD fixes its mixer's layout at init (from the device's channels then: 7.1 on a 7.1 device, and
// some audio drivers show 7.1 to games on stereo speakers, Realtek's to DARKSOULS.exe and DarkSoulsRemastered.exe
// here), and setDriver refuses a device that would change it: its WASAPI output takes the new device's channel count,
// the speaker mode follows, setDriver sees the change, closes the output and fails (OUTPUT_INIT: 62 in 4.28, 60 in
// 4.44), and the game is silent. So while FMOD opens its output on the audio thread, IAudioClient (hooked in its table)
// shows FMOD the device with the mixer's channel count, the device is opened with its own, and the mix is folded into
// the device's channels as FMOD writes it (keeplayout below): front left and right as they are, centre and the back
// and side speakers into them at -3 dB, the LFE dropped, no overall scaling, so the game keeps its loudness. Measured
// 2026-12-13 outside the game with both FMOD versions under the games' names: 7.1 to the stereo DAC and back, the tone
// at the same level on each.
bool audiodevice_install(bool follow);
