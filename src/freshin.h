// freshin.cpp: fresher input (tap latch for XInput, fresh JVS sample, raw input pump). See the top of freshin.cpp.
#pragma once
#include <windows.h>

struct FreshInputConfig {
    bool tap_latch = false;       // tap_latch: XInput taps shorter than a frame reach the game
    bool jvs_fresh = false;       // jvs_fresh_input: stick / keyboard sampled at the frame start
    bool raw_input_pump = false;  // raw_input_pump: DirectInput sticks' queued reports handed over before each sample
};
struct XINPUT_GAMEPAD_;
void fi_init(const FreshInputConfig &c);           // DllMain (menu disabled too)
void fi_tap_apply(DWORD real_index, XINPUT_GAMEPAD_ *g);   // our XInputGetState export, the game's read
const char *fi_status(void);
