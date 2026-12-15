// netping.cpp: online input delay from the measured ping (net_delay_ping=1, with net_delay=1). Read at game start.
#pragma once
#include <stdint.h>

struct NetPingConfig {
    bool enabled = false;
    int max = 12;        // never above this (net_delay_max)
    int min = 2;         // never lowers below this (net_delay_min; the game starts at 4, the ping can take it down)
    int extra_ms = 8;    // net_delay_ping_ms: safety margin added to half the ping
    int fixed = 0;       // net_delay_fixed: > 0 = the delay never goes under this (2..12); the ping or a rival can raise it
    bool agree = true;   // net_delay_agree: tell the rivals what delay this PC asks for and use the highest asked
    int jitter_pct = 100; // net_delay_jitter: % of the ping's spread ((p95 - p50) / 2) added to the margin, 0 = off
    bool subframe = false; // net_subframe_sync: time the rivals' battle clocks through the pings, nudge the frame pacer
    int ultra_ms = 0;    // net_delay_ultra_ms: > 0 = may go 2 -> 1 while the ping (p95, minus the pong's frame) stays
                         // at or under this; needs the short wait rescue (np_set_rescue_probe) and net_delay_min <= 2
};
// the short wait rescue's timed-out rescues after a QPC time (netrescue.cpp nrs_timeouts_since); without it no delay 1
void np_set_rescue_probe(int (*timeouts_since)(long long qpc_time));
// frames of delay the ping asks for: 1 + ceil(((p90 - 16.7) / 2 + extra) / 16.67)  (p50 unused, logged)
int np_frames_for(double p50_ms, double p90_ms, int extra_ms);
// with the ping's spread: + jitter_pct % of (p95 - p50) / 2, at most 2 frames (33 ms) more
int np_frames_jit(double p50_ms, double p90_ms, double p95_ms, int extra_ms, int jitter_pct);
// what the rivals' overlays ask for (agreed delay): highest in the last 2 s, 0 = none
int np_peers_want(int *rivals);
int np_apply(uint8_t *exe_base, const NetPingConfig &c);   // ND_ON / ND_OFF / ND_MISMATCH / ND_FAILED (netdelay.h)
const char *np_status(void);
// a minute into each online battle: the ping to each rival (p50 / p90 of the battle so far), for netreport
struct NrItem;
void np_set_report(void (*fn)(const NrItem *items, int n), int after_ms = 60000);

// connection bar (menu.cpp): each battle rival of the last 3 s, its ping over the last 5 s of this battle
struct NpLink { uint32_t ip; uint16_t port; float p50, p90; float loss; int n; };   // ip / port in network order; loss 0..1
int np_links(NpLink *out, int cap);

// desync finder (desync.cpp): say it in the ping bytes, call frame_cb once per new battle frame (battle thread);
// the battle rivals whose overlay says it has it on (last 3 s)
void np_set_desync(bool on, void (*frame_cb)(void *pad, uint32_t frame));
int np_desync_rivals(uint32_t *ip, uint16_t *port, int cap);

// for the tests: the per-frame step on a PadSync holder, and the RTT the hooks measured so far
void np_tick(void **holder);
bool np_target(int *frames, double *p50, double *p90, int *peers);
bool np_phase(double *theta_frames, int *peers);   // sub-frame sync: offset to the rivals (+ = ahead), last 0.25 s
int np_phase_us(void);                              // the nudge it gives the pacer
int np_apply_ex(uint8_t *iat_base, uint8_t *code_base, const NetPingConfig &c);   // imports of one module, code of another
