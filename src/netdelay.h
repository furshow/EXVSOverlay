// netdelay.cpp: online input delay (retuned game delay ramp). Read once at game start from EXVSOverlay.ini.
#pragma once
#include <stdint.h>

struct NetDelayConfig {
    bool enabled = false;
    int min = 4;               // net_delay_min: lowest delay it goes back down to (game: never below 6)
    int max = 12;              // net_delay_max: highest delay (game: 8; 200+ ms ping asks 9, LatAm<->Mexico/US more)
    int stall = 4;             // net_delay_stall: stalled frames out of 180 that raise it (game: 8)
    int raise_frames = 60;     // net_delay_raise: frames between raises (game: 300)
    int lower_frames = 300;    // net_delay_lower: frames without a stall before lowering one (game: 300)
};

enum { ND_OFF, ND_ON, ND_MISMATCH, ND_FAILED };
NetDelayConfig nd_sanitize(NetDelayConfig c);
int nd_apply(uint8_t *exe_base, const NetDelayConfig &c);   // patches the code; once, before a battle
const char *nd_status(void);
