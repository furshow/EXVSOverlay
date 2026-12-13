// desync.cpp: desync finder (desync_finder=1 in EXVSOverlay.ini, off by default). Testers' tool.
#pragma once
#include <stdint.h>

struct DesyncConfig {
    bool enabled = false;
    bool file = true;      // desync_finder_file: one CSV per online battle in DesyncLogs\ (every battle frame)
};
// hooks sendto / recvfrom of the exe (after np_apply: its frame step drives the hashing). Returns true when on.
bool dsf_apply(uint8_t *iat_base, const DesyncConfig &c);
const char *dsf_status(void);

struct DsfStats { int compared, mismatches, not_comparable, rivals; uint32_t first_bad; };
DsfStats dsf_stats(void);   // this battle

// the battle frame step (netping.cpp np_tick calls it once per new battle frame, on the game's battle thread)
void dsf_frame(void *pad, uint32_t frame);

// for the tests: a fixed unit list instead of the heap scan, a rival that reads the hashes (instead of the pings)
void dsf_test_units(const uintptr_t *addr, const char (*code)[16], int n);
void dsf_test_rival(uint32_t ip, uint16_t port);   // network order
