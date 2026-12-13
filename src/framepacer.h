// framepacer.cpp: 60.000 Hz frame pacer in place of bngrw.dll's limiter, plus time sync (frame_pacer=1, time_sync=1).
#pragma once
#include <stdint.h>

struct FramePacerConfig {
    bool enabled = false;      // frame_pacer: replace bngrw.dll's FramerateLimit wait with a deadline pacer
    bool time_sync = false;    // time_sync: wait a little longer per frame while the rivals' inputs run short
    int max_us = 1000;         // time_sync_max_us: most extra wait per frame (1 ms = 6% slower at most)
    bool late_start = false;   // late_frame_start: the wait goes after the Present (the next frame reads the pad
                               // just before its work), not before it: input to present = the frame's work only
    bool catch_up = false;     // catch_up: this PC fell behind the rivals (more of their inputs in hand than usual):
                               // shorter frames until it is back, only while their inputs for the next frames are here
    int catch_up_pct = 25;     // catch_up_pct: most a frame is shortened (25% = 12.5 ms frames, 80 fps), 5..50
    int catch_up_max = 12;     // catch_up_max: most frames won back in one go (then 5 s pause)
};
int fp_apply(const FramePacerConfig &c);   // ND_ON / ND_OFF / ND_MISMATCH / ND_FAILED (netdelay.h)
const char *fp_status(void);
// bngrw.dll's 60 fps limiter is on (config.ini FramerateLimit=True): the game can't run faster than 60 without vsync
bool fp_limiter_on(void);

// Time sync inputs (pluggable: lockstep feeds frames in hand from the battle step; rollback can feed its own).
void fp_feed_in_hand(int frames);      // frames of the rivals' inputs already here at the start of a battle frame
void fp_battle_over(void);             // outside a battle: no extra wait
// catch-up: every battle frame, frames of every rival's inputs here from this frame on (uncapped) and the delay
void fp_feed_hand(int in_hand, int delay);
int fp_catch_up_us(void);              // what the next frame is shortened by now (0 = not catching up)
struct FpCatchUp { int episodes; double frames_won; double behind; int baseline; };
FpCatchUp fp_catch_up_stats(void);
void fp_set_extra_us(int us);          // direct override of the extra wait (rollback / tests); < 0 = back to auto
// sub-frame time sync (netping.cpp): signed nudge of the frame period, -167..+167 us (59.4..60.6 Hz); 0.25 s without
// a feed -> 0
void fp_feed_phase_us(int us);
int fp_phase_us(void);                 // what applies now

// late frame start: called right after the real Present returns (overlay.cpp's Present hooks)
void fp_after_present(void);
void fp_set_late_start(bool on);       // tests (and fp_apply_ex from the config)

// for the tests: the pacer's wait on its own, and the module it would patch
void fp_wait(void);
int fp_apply_ex(uint8_t *bngrw_base, const FramePacerConfig &c);
int fp_extra_us(void);
