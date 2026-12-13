// Low latency present (low_latency=1, default on; only while vsync_off=1 at game start).
//
// The game lets the swap chain queue up to 3 frames (DXGI's default MaximumFrameLatency). With vsync off a frame
// normally shows at once, but whenever the GPU or the presentation falls a little behind, finished frames wait in
// that queue: the pad was read for a frame that reaches the screen 1-2 frames later. With a latency of 1 the CPU
// can't start the next frame (and read the pad) until the last one has left the queue.
//  - vkd3d-proton (the game's d3d12 on these setups, behind DXVK's dxgi): its swap chain takes the latency from the
//    environment variable VKD3D_SWAPCHAIN_LATENCY_FRAMES when the swap chain is created, and keeps it with
//    KHR_present_wait (it blocks in Present). Set here in DllMain, before the game creates its swap chain, unless the
//    player already set it. Native d3d12 ignores it.
//  - Any d3d12: if the game's swap chain was created with DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT,
//    IDXGISwapChain2::SetMaximumFrameLatency(1) and one bounded wait (17 ms) on its latency object after each
//    present. 3 waits in a row timing out (window hidden, no frame released) -> back to the old latency.
//    Without that flag DXGI refuses SetMaximumFrameLatency: only the environment path applies.
//  - The log says which path is on, and every 60 s the time spent inside Present and between presents, to compare
//    with low_latency=0.
// Idea: ServerOmega's exvs2-client hook 1.3.11 ("LowLatencyPresent"); own code.
#include <windows.h>
#include <dxgi1_4.h>
#include <stdio.h>
#include <string.h>
#include "lowlat.h"

void ov_log(const char *fmt, ...);

#ifndef DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
#define DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT 64
#endif

namespace {
const char kEnv[] = "VKD3D_SWAPCHAIN_LATENCY_FRAMES";
bool g_want;                 // low_latency=1 and vsync_off=1 at game start
bool g_env_set;              // this DLL set the variable
char g_env_user[16];         // the player's own value, if any
char g_status[200] = "off";
LARGE_INTEGER g_freq;

IDXGISwapChain *g_sc;        // swap chain seen last (not referenced: only compared)
IDXGISwapChain2 *g_sc2;      // waitable path
HANDLE g_wait;
UINT g_old_latency;
int g_timeouts_row;
bool g_wait_off;

// stats (Present thread only)
LONGLONG g_t_last, g_stats_t0;
double g_in_sum, g_in_max, g_gap_sum, g_wait_sum;
long g_n, g_waits, g_wait_to;

LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double ms(LONGLONG d) { return d * 1000.0 / (double)g_freq.QuadPart; }

void drop_waitable(void) {
    if (g_wait) { CloseHandle(g_wait); g_wait = NULL; }
    if (g_sc2) { g_sc2->Release(); g_sc2 = NULL; }
}

void new_swapchain(IDXGISwapChain *sc) {
    drop_waitable();
    g_sc = sc; g_timeouts_row = 0; g_wait_off = false;
    DXGI_SWAP_CHAIN_DESC d;
    const bool desc = SUCCEEDED(sc->GetDesc(&d));
    const UINT flags = desc ? d.Flags : 0;
    char env[16] = "";
    GetEnvironmentVariableA(kEnv, env, sizeof(env));
    if (!desc || !(flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT)) {
        snprintf(g_status, sizeof(g_status), "on through %s=%s (swap chain flags 0x%x, no latency object; works on vkd3d-proton only)",
                 kEnv, env[0] ? env : "?", flags);
        ov_log("low latency present: %s", g_status);
        return;
    }
    IDXGISwapChain2 *sc2 = NULL;
    if (FAILED(sc->QueryInterface(IID_PPV_ARGS(&sc2))) || !sc2) {
        snprintf(g_status, sizeof(g_status), "latency object flag set, but no IDXGISwapChain2; %s=%s", kEnv, env[0] ? env : "?");
        ov_log("low latency present: %s", g_status);
        return;
    }
    UINT old = 0;
    sc2->GetMaximumFrameLatency(&old);
    const HRESULT hr = sc2->SetMaximumFrameLatency(1);
    HANDLE h = SUCCEEDED(hr) ? sc2->GetFrameLatencyWaitableObject() : NULL;
    if (!h) {
        if (SUCCEEDED(hr)) sc2->SetMaximumFrameLatency(old ? old : 3);
        sc2->Release();
        snprintf(g_status, sizeof(g_status), "SetMaximumFrameLatency(1) -> 0x%08lx%s; %s=%s", (unsigned long)hr,
                 SUCCEEDED(hr) ? ", no latency object" : "", kEnv, env[0] ? env : "?");
        ov_log("low latency present: %s", g_status);
        return;
    }
    g_sc2 = sc2; g_wait = h; g_old_latency = old ? old : 3;
    snprintf(g_status, sizeof(g_status), "on: MaximumFrameLatency %u -> 1, waits on the latency object after each present (at most 17 ms)", old);
    ov_log("low latency present: %s", g_status);
}

void stats(LONGLONG now) {
    if (!g_stats_t0) { g_stats_t0 = now; return; }
    if (now - g_stats_t0 < g_freq.QuadPart * 60 || !g_n) return;
    ov_log("low latency present, last 60 s: %ld presents, %.1f ms apart, %.2f ms inside Present (max %.1f)",
           g_n, g_gap_sum / g_n, g_in_sum / g_n, g_in_max);
    if (g_waits) ov_log("low latency present: latency object waits %ld, mean %.2f ms, %ld timed out", g_waits, g_wait_sum / g_waits, g_wait_to);
    g_stats_t0 = now; g_n = 0; g_in_sum = g_in_max = g_gap_sum = g_wait_sum = 0; g_waits = g_wait_to = 0;
}
}  // namespace

void ll_early_init(bool low_latency, bool vsync_off) {
    QueryPerformanceFrequency(&g_freq);
    if (!low_latency) { snprintf(g_status, sizeof(g_status), "off (low_latency=0)"); return; }
    if (!vsync_off) { snprintf(g_status, sizeof(g_status), "off: needs Vsync off at game start"); return; }
    g_want = true;
    if (GetEnvironmentVariableA(kEnv, g_env_user, sizeof(g_env_user))) {
        snprintf(g_status, sizeof(g_status), "on; %s=%s set outside the overlay, left as is", kEnv, g_env_user);
    } else {
        g_env_set = SetEnvironmentVariableA(kEnv, "1") != 0;
        snprintf(g_status, sizeof(g_status), "on; %s=1 %s (no swap chain yet)", kEnv, g_env_set ? "set" : "could not be set");
    }
}

bool ll_enabled(void) { return g_want; }

void ll_before_present(IDXGISwapChain *sc) {
    if (!g_want || !sc) return;
    if (sc != g_sc) new_swapchain(sc);
}

void ll_after_present(IDXGISwapChain *sc, LONGLONG t_in, LONGLONG t_out) {
    if (!g_want || sc != g_sc) return;
    if (g_t_last) { g_gap_sum += ms(t_in - g_t_last); g_n++; const double in = ms(t_out - t_in); g_in_sum += in; if (in > g_in_max) g_in_max = in; }
    g_t_last = t_in;
    if (g_wait && !g_wait_off) {
        const LONGLONG w0 = qpc();
        const DWORD r = WaitForSingleObjectEx(g_wait, 17, TRUE);
        g_waits++; g_wait_sum += ms(qpc() - w0);
        if (r == WAIT_TIMEOUT) {
            g_wait_to++;
            if (++g_timeouts_row >= 3) {
                g_wait_off = true;
                if (g_sc2) g_sc2->SetMaximumFrameLatency(g_old_latency);
                snprintf(g_status, sizeof(g_status), "switched off: 3 latency object waits in a row timed out; MaximumFrameLatency back to %u", g_old_latency);
                ov_log("low latency present: %s", g_status);
            }
        } else g_timeouts_row = 0;
    }
    stats(t_out);
}

void ll_swapchain_reset(void) {   // ResizeBuffers: the latency object stays valid, but read the flags again
    g_sc = NULL;
}

LONGLONG ll_now(void) { return qpc(); }

const char *ll_status(void) { return g_status; }
