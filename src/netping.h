// netping.cpp: online input delay from the measured ping (net_delay_ping=1, with net_delay=1). Read at game start.
#pragma once
#include <stdint.h>

struct NetPingConfig {
    bool enabled = false;
    int max = 9;         // never above this (net_delay_max)
    int min = 4;         // never lowers below this (net_delay_min)
    int extra_ms = 8;    // net_delay_ping_ms: safety margin added to half the ping
    int fixed = 0;       // net_delay_fixed: > 0 = this delay for the whole online battle (2..12), nothing changes it
};
// frames of delay the ping asks for: 1 + ceil(((p90 - 16.7) / 2 + extra) / 16.67)  (p50 unused, logged)
int np_frames_for(double p50_ms, double p90_ms, int extra_ms);
int np_apply(uint8_t *exe_base, const NetPingConfig &c);   // ND_ON / ND_OFF / ND_MISMATCH / ND_FAILED (netdelay.h)
const char *np_status(void);

// for the tests: the per-frame step on a PadSync holder, and the RTT the hooks measured so far
void np_tick(void **holder);
bool np_target(int *frames, double *p50, double *p90, int *peers);
int np_apply_ex(uint8_t *iat_base, uint8_t *code_base, const NetPingConfig &c);   // imports of one module, code of another
