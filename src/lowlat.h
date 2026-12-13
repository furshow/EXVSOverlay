// lowlat.cpp: low latency present (swap chain frame latency 1; low_latency=1, only with vsync_off=1 at game start).
#pragma once
#include <windows.h>
struct IDXGISwapChain;

void ll_early_init(bool low_latency, bool vsync_off);   // DllMain, before the game creates its swap chain
bool ll_enabled(void);
void ll_before_present(IDXGISwapChain *sc);
void ll_after_present(IDXGISwapChain *sc, LONGLONG t_in, LONGLONG t_out);
void ll_swapchain_reset(void);   // after ResizeBuffers
LONGLONG ll_now(void);
const char *ll_status(void);
