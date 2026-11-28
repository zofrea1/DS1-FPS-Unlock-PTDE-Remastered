#pragma once

// SfxExposurePtde: effects follow the scene's exposure as in the original game (see sfxexposure.cpp).

// Installs the hooks. MODE: 1 the original game's rule, 0 Remastered's (each area's fixed effect gain; the hooks are
// then only installed for the diagnostics build's readings). Returns false on another executable.
bool sfx_exposure_install(int mode);

// What the last frames used (for the log and the diagnostics build's `sfxexp`).
struct SfxExposureState {
    int installed = 0;           // 1 once the hooks are in
    int mode = 0;                // the rule in use (as sfx_exposure_install)
    float lum = -1.0f;           // Remastered's adapted scene luminance, read back from the GPU (-1: none yet)
    unsigned long long reads = 0;  // luminance values read back
    unsigned long long misses = 0;  // tone-map passes where the luminance target could not be found
    unsigned format = 0;         // the luminance target's DXGI format
    float key = 0.0f;            // the frame's tone map: gray key, adapted luminance limits, effect gain
    float min_lum = 0.0f;
    float max_lum = 0.0f;
    float gain_in = 0.0f;        // the area's effect gain (DrawParam inverseToneMapMul)
    float gain_out = 0.0f;       // the gain sent to the effect shaders
    float exposure = 0.0f;       // the original game's exposure the rule estimated (0 when not used)
    int bank_a = -1;             // the ToneMapBank rows blended ((set << 8) | row, -1 none) and the second's weight
    int bank_b = -1;
    float bank_t = 0.0f;
};
bool sfx_exposure_state(SfxExposureState* out);

// Once a frame in Present, on the render thread (the thread that owns the immediate context): reads the luminance
// copy made a few frames before.
void sfx_exposure_present();

// Diagnostics: change the rule or its constants while the game runs. NAME is one of mode, scale, power, gain,
// calib, fixed (see sfxexposure.cpp); returns false for an unknown name.
bool sfx_exposure_set(const char* name, float value);
