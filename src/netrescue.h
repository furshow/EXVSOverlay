// netrescue.cpp: short wait rescue (net_rescue_ms): a frame missing a rival's input reads the network again for a
// few ms before the battle freezes.
#pragma once
#include <windows.h>
#include <stdint.h>

int nrs_apply(uint8_t *base, int ms);              // DllMain; 1 on, 0 off, -1 couldn't
int nrs_timeouts_since(LONGLONG qpc_time);         // rescues that timed out after that time (last 8 kept)
void nrs_totals(long *rescued, long *timed_out);
const char *nrs_status(void);
void nrs_set_exec_for_test(uint64_t (*fn)(void *));   // test only: stands in for the game's SlavePre exec
