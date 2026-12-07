// nettrace.cpp: read-only trace of the online traffic (net_trace=1 in EXVSOverlay.ini) -> EXVSOverlay_net.log
#pragma once
void nettrace_init(void);   // DllMain, before the game opens its sockets
#include <windows.h>
#include <stdint.h>
// swaps a ws2_32 import of the exe (ordinal, or name) for hook; *real gets the previous pointer before the swap
bool ov_patch_iat(uint8_t *base, WORD ordinal, const char *name, void *hook, void **real);
