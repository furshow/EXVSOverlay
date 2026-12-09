// framepacer.cpp: 60.000 Hz frame pacer in place of bngrw.dll's limiter, plus time sync (frame_pacer=1, time_sync=1).
#pragma once
#include <stdint.h>

struct FramePacerConfig {
    bool enabled = false;      // frame_pacer: replace bngrw.dll's FramerateLimit wait with a deadline pacer
    bool time_sync = false;    // time_sync: wait a little longer per frame while the rivals' inputs run short
    int max_us = 1000;         // time_sync_max_us: most extra wait per frame (1 ms = 6% slower at most)
};
int fp_apply(const FramePacerConfig &c);   // ND_ON / ND_OFF / ND_MISMATCH / ND_FAILED (netdelay.h)
const char *fp_status(void);
// bngrw.dll's 60 fps limiter is on (config.ini FramerateLimit=True): the game can't run faster than 60 without vsync
bool fp_limiter_on(void);

// Time sync inputs (pluggable: lockstep feeds frames in hand from the battle step; rollback can feed its own).
void fp_feed_in_hand(int frames);      // frames of the rivals' inputs already here at the start of a battle frame
void fp_battle_over(void);             // outside a battle: no extra wait
void fp_set_extra_us(int us);          // direct override of the extra wait (rollback / tests); < 0 = back to auto

// for the tests: the pacer's wait on its own, and the module it would patch
void fp_wait(void);
int fp_apply_ex(uint8_t *bngrw_base, const FramePacerConfig &c);
int fp_extra_us(void);
