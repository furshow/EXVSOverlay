// Frame pacer and time sync (phase 3 of the adaptive delay design; frame_pacer=1, time_sync=1).
//
// The game's 60 fps limiter is in the loader, bngrw.dll (config.ini [display] FramerateLimit=True): its own Present
// hook calls a wait (0x44270 in the build of 2025-08-30) that sleeps with SleepEx(1) until 16.67 ms have passed
// since the END of the previous wait. Every SleepEx overshoot adds up, so each PC runs a little below 60 fps, by its
// own amount (timer resolution, load). In lockstep the faster PC then freezes now and then to wait for the slower.
//  - Pacer: the call to that wait is pointed at ours: a deadline every 1/60 s on QPC (60.000 Hz on every PC), a
//    high-resolution waitable timer for most of the wait and a short spin for the end. Never catches up: more than
//    one frame late (a long frame, a load, a rollback later) -> the deadline starts again from now.
//  - Time sync: when the rivals' inputs run short at the start of battle frames (fp_feed_in_hand, from the battle
//    step in netping.cpp: frames of every rival's inputs already here, the same check PadDelayDec 0x32F490 makes),
//    this PC is ahead: each frame waits a little longer (smoothed, at most time_sync_max_us, 1 ms) instead of a whole
//    frozen frame later. Never shorter than 1/60 s. Rollback can feed its own measure later (fp_set_extra_us).
//  - Catch-up (catch_up=1): after a hitch on this PC (disk, shaders, antivirus) it runs a few frames behind the rivals;
//    lockstep then makes THEM wait for each of its inputs just in time, and every bit of jitter freezes their game.
//    Behind shows as more of the rivals' inputs in hand at the start of a battle frame than this PC usually has (the
//    usual = the low 20% of the last 10 s, so ping and delay need no formula; a delay change starts it again).
//    Only after a hitch of THIS PC (a frame that ended past its deadline, in the last 3 s): the rivals' own delay
//    changes also bring more of their inputs in hand, and catching up then would only make THEM wait (seen in game:
//    a false start every 15 s, at the game's delay ramp, with no late frame here).
//    1.5 frames above it for 0.25 s: frames get shorter (in proportion, at most catch_up_pct, 25% = 12.5 ms) until it
//    is under 0.5 again, at most catch_up_max frames won in one go (then 5 s pause). A frame is only shortened while
//    the inputs of the next 2 frames are already here: it never predicts and never makes this PC freeze.
//  - Late frame start (late_frame_start=1): the loader waits BEFORE the Present (its hook: wait, then the real
//    Present), and the game reads the pad as soon as that returns, so a frame's input reaches the Present a whole
//    period (16.7 ms) later, whatever the frame's work. Here fp_wait (the loader's wait) returns at once and the same
//    60.000 Hz deadline is waited for AFTER the real Present (fp_after_present, from the overlay's Present hook, which
//    runs after the real Present whichever of the two hooks is outermost). The next frame then starts on the
//    deadline: input to present = that frame's work (a few ms) instead of 16.7 ms. If a Present goes by without
//    fp_after_present (the overlay's hook not in the chain), it goes back to the wait before the Present.
// Nothing of the game's memory is written by the pacer (its state is ours); the only patch is the call in bngrw.dll,
// found by its bytes, so other loader builds just leave it off.
// Idea: ServerOmega's exvs2-client hook ("FramePacer" / "TimeSync" / "LateFrameStart"); own code.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "framepacer.h"
#include "netdelay.h"

void ov_log(const char *fmt, ...);

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace {
FramePacerConfig g_cfg;
char g_status[200] = "off";
LARGE_INTEGER g_freq;
LONGLONG g_period, g_next;
HANDLE g_timer;
volatile LONG g_override = -1;    // fp_set_extra_us
volatile LONG g_auto_us;          // time sync's extra wait (µs)
double g_ema = -1;                // smoothed frames in hand
volatile LONGLONG g_last_feed;    // last fp_feed_in_hand (no battle step for 0.25 s -> no extra wait)
volatile LONG g_phase_us;         // sub-frame time sync's nudge (signed)
volatile LONGLONG g_phase_t;      // last fp_feed_phase_us
LONG g_nudged; double g_nudge_sum_us;
// catch-up (fp_feed_hand on the battle thread; pace on the Present thread)
struct Hand { uint8_t ring[600]; int head, n; int cnt[64]; int delay; double ema; LONGLONG above_since, pause_until; bool on; int raw; } g_hand;
volatile LONG g_catch_us;          // shortening for the next frames (us)
volatile LONGLONG g_catch_t;       // last fp_feed_hand
volatile LONG g_catch_stop;        // pace: this go reached catch_up_max
double g_won_us; LONG g_episodes; double g_won_total_us;   // pace thread
volatile LONGLONG g_hitch_t; volatile LONG g_hitch_us;     // last frame of this PC that ended past its deadline (pace)
LONG g_no_hitch;                                           // catch-ups not started: behind, but no hitch here
LONG g_catch_frames; double g_catch_sum_us;                // stats for the log
// stats for the log
LONG g_frames, g_late_frames, g_resyncs, g_slowed;
double g_extra_sum_us;
LONGLONG g_stats_t0;
// late frame start
volatile bool g_late;             // on (config, and nothing went wrong)
bool g_late_armed;                // fp_wait returned without waiting: the wait is due after the Present
LONGLONG g_start_t;               // when the current frame started (end of the last wait)
double g_work_sum, g_work_max; LONG g_work_n;

LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

DWORD image_size(const uint8_t *base) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

// the limiter: `sub rsp,48h / movaps [rsp+30h],xmm6`, and a rip-relative double 16.666.. in its first 0x120 bytes
bool is_limiter(const uint8_t *base, DWORD size, uint32_t rva) {
    static const uint8_t pro[9] = { 0x48, 0x83, 0xEC, 0x48, 0x0F, 0x29, 0x74, 0x24, 0x30 };
    if (rva + 0x120 > size || memcmp(base + rva, pro, 9) != 0) return false;
    for (uint32_t o = rva; o < rva + 0x118; o++) {
        // comisd xmm0, [rip+d] = 66 0F 2F 05 d32
        if (base[o] == 0x66 && base[o + 1] == 0x0F && base[o + 2] == 0x2F && base[o + 3] == 0x05) {
            const int64_t t = (int64_t)o + 8 + (int32_t)rd32(base + o + 4);
            if (t < 0 || t + 8 > (int64_t)size) continue;
            double v; memcpy(&v, base + t, 8);
            if (fabs(v - 1000.0 / 60) < 1e-6) return true;
        }
    }
    return false;
}

// `movzx eax, byte [rip+d] / test eax,eax / je +6 / call limiter`: returns the rva of the call (0 = not found);
// *flag = the byte it tests (config.ini [display] FramerateLimit)
uint32_t find_call(const uint8_t *base, DWORD size, const uint8_t **flag = nullptr) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER *sec = IMAGE_FIRST_SECTION(nt);
    uint32_t found = 0; int hits = 0;
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++) {
        if (!(sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
        const uint32_t a = sec[i].VirtualAddress, end = a + sec[i].Misc.VirtualSize;
        for (uint32_t o = a; o + 16 <= end && o + 16 <= size; o++) {
            const uint8_t *p = base + o;
            if (p[0] != 0x0F || p[1] != 0xB6 || p[2] != 0x05 || p[7] != 0x85 || p[8] != 0xC0 || p[9] != 0x74 ||
                p[10] != 0x06 || p[11] != 0xE8) continue;
            const int64_t t = (int64_t)o + 16 + (int32_t)rd32(p + 12);
            if (t > 0 && t < (int64_t)size && is_limiter(base, size, (uint32_t)t)) {
                found = o + 11; hits++;
                const int64_t f = (int64_t)o + 7 + (int32_t)rd32(p + 3);
                if (flag) *flag = (f > 0 && f < (int64_t)size) ? base + f : nullptr;
            }
        }
    }
    return hits == 1 ? found : 0;
}

uint8_t *alloc_exec_near(uint8_t *near_) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t off = 0x01000000; off < 0x70000000; off += 0x01000000)
        for (int dir = 0; dir < 2; dir++) {
            uintptr_t a = dir ? ((uintptr_t)near_ - off) & ~(gran - 1) : ((uintptr_t)near_ + off) & ~(gran - 1);
            if (void *p = VirtualAlloc((void *)a, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (uint8_t *)p;
        }
    return nullptr;
}

const uint8_t *g_limit_flag;   // bngrw.dll's FramerateLimit byte (found once; the pacer's patch hides the limiter)
bool g_limit_searched;

void stats_report(LONGLONG now) {
    if (!g_frames) return;
    ov_log("frame pacer: last %.0f s: %ld frames, %ld late, %ld restarted; time sync slowed %ld frames (avg +%.0f us)",
           (now - g_stats_t0) / (double)g_freq.QuadPart, g_frames, g_late_frames, g_resyncs, g_slowed,
           g_slowed ? g_extra_sum_us / g_slowed : 0.0);
    if (g_nudged) ov_log("sub-frame sync: nudged %ld frames, mean %+.0f us", g_nudged, g_nudge_sum_us / g_nudged);
    if (g_catch_frames) ov_log("catch-up: %ld shorter frames (mean -%.0f us), %.1f frames won back", g_catch_frames, g_catch_sum_us / g_catch_frames, g_catch_sum_us / 16667.0);
    if (g_no_hitch) ov_log("catch-up: %ld times behind with no long frame here (the rivals' delay moved): left alone", g_no_hitch);
    g_catch_frames = 0; g_catch_sum_us = 0; g_no_hitch = 0;
    if (g_work_n) ov_log("late frame start: input to present = the frame's work: mean %.2f / max %.2f ms (with the wait before the Present: ~16.7)",
                         g_work_sum / g_work_n, g_work_max);
    g_frames = g_late_frames = g_resyncs = g_slowed = 0; g_extra_sum_us = 0; g_stats_t0 = now;
    g_work_sum = g_work_max = 0; g_work_n = 0; g_nudged = 0; g_nudge_sum_us = 0;
}
}  // namespace

int fp_extra_us(void) {
    const LONG o = g_override;
    if (o >= 0) return o > g_cfg.max_us ? g_cfg.max_us : (int)o;
    if (!g_cfg.time_sync || !g_last_feed || qpc() - g_last_feed > g_freq.QuadPart / 4) return 0;
    return (int)g_auto_us;
}

void fp_set_extra_us(int us) { InterlockedExchange(&g_override, us < 0 ? -1 : us); }

void fp_feed_in_hand(int frames) {
    // smoothed frames in hand; below 1 the next frames will freeze for the rivals' inputs: wait a bit longer, in
    // proportion (1 frame short -> max), and come back to 0 when there are 1+ again
    g_last_feed = qpc();
    if (g_ema < 0) g_ema = frames;
    g_ema += (frames - g_ema) * 0.05;
    const double short_by = 1.0 - g_ema;
    const int us = short_by <= 0 ? 0 : (int)(short_by * g_cfg.max_us);
    InterlockedExchange(&g_auto_us, us > g_cfg.max_us ? g_cfg.max_us : us);
}

void fp_battle_over(void) { g_ema = -1; InterlockedExchange(&g_auto_us, 0); InterlockedExchange(&g_catch_us, 0); }

// catch-up (battle thread)
static void hand_reset(int delay) { memset(&g_hand, 0, sizeof(g_hand)); g_hand.delay = delay; g_hand.ema = -1; }
void fp_feed_hand(int in_hand, int delay) {
    if (!g_cfg.catch_up || in_hand < 0) return;
    const LONGLONG now = qpc();
    Hand &h = g_hand;
    if (delay != h.delay || !g_catch_t || now - g_catch_t > g_freq.QuadPart / 2) hand_reset(delay);   // delay moved / new battle
    g_catch_t = now;
    const int v = in_hand > 63 ? 63 : in_hand;
    if (h.n == 600) h.cnt[h.ring[h.head]]--; else h.n++;
    h.ring[h.head] = (uint8_t)v; h.cnt[v]++; h.head = (h.head + 1) % 600;
    h.raw = v;
    if (h.ema < 0) h.ema = v;
    h.ema += (v - h.ema) * 0.1;
    int us = 0;
    if (h.n >= 300) {   // 5 s of this delay
        int base = 0;
        for (int k = 0, acc = 0; k < 64; k++) { acc += h.cnt[k]; if (acc * 5 >= h.n) { base = k; break; } }   // low 20%
        // smoothed to start (one late packet is not "behind"), the frame's own value as soon as it is lower: what
        // was won back shows at once (the smoothed one lags and would overshoot: then the rivals wait for this PC)
        const double behind = (v < h.ema ? v : h.ema) - base;
        if (InterlockedExchange(&g_catch_stop, 0)) { h.on = false; h.pause_until = now + g_freq.QuadPart * 5; }
        if (!h.on) {
            if (behind >= 1.5 && now >= h.pause_until) { if (!h.above_since) h.above_since = now; }
            else h.above_since = 0;
            if (h.above_since && now - h.above_since >= g_freq.QuadPart / 4) {
                h.above_since = 0;
                const LONGLONG ht = g_hitch_t;
                if (ht && now - ht <= g_freq.QuadPart * 3) {
                    h.on = true;
                    ov_log("catch-up: this PC is %.1f frames behind the rivals (%d of their inputs in hand, usually %d) after a long frame here "
                           "(%.1f ms late, %.1f s ago): shorter frames", behind, v, base, g_hitch_us / 1000.0, (now - ht) / (double)g_freq.QuadPart);
                } else {
                    g_no_hitch++;
                    h.pause_until = now + g_freq.QuadPart;   // ask again in 1 s
                }
            }
        } else if (behind < 0.5) h.on = false;
        if (h.on && v >= 2) {   // the next 2 frames' inputs are here: a shorter frame can't freeze
            const double f = (behind - 0.5) * 0.25;   // 1 frame behind past the dead band -> 25%
            const double cap = g_cfg.catch_up_pct / 100.0;
            us = (int)((f > cap ? cap : f) * 16667);
            if (us < 0) us = 0;
        }
    }
    InterlockedExchange(&g_catch_us, us);
}
int fp_catch_up_us(void) {
    if (!g_cfg.catch_up || !g_catch_t || qpc() - g_catch_t > g_freq.QuadPart / 4) return 0;
    return (int)g_catch_us;
}
FpCatchUp fp_catch_up_stats(void) {
    FpCatchUp s{}; s.episodes = (int)g_episodes; s.frames_won = g_won_total_us / 16667.0;
    if (g_hand.n) { s.behind = g_hand.ema; for (int k = 0, acc = 0; k < 64; k++) { acc += g_hand.cnt[k]; if (acc * 5 >= g_hand.n) { s.baseline = k; s.behind -= k; break; } } }
    return s;
}

void fp_feed_phase_us(int us) {
    if (us > 167) us = 167; if (us < -167) us = -167;
    g_phase_t = qpc(); InterlockedExchange(&g_phase_us, us);
}
int fp_phase_us(void) {
    if (!g_phase_t || qpc() - g_phase_t > g_freq.QuadPart / 4) return 0;
    return (int)g_phase_us;
}

static void pace(void);
void fp_wait(void) {
    if (g_late) {
        if (!g_late_armed) {   // present now; the wait comes after it
            g_late_armed = true;
            if (g_start_t) {
                const double w = (qpc() - g_start_t) * 1000.0 / (double)g_freq.QuadPart;
                g_work_sum += w; g_work_n++; if (w > g_work_max) g_work_max = w;
            }
            return;
        }
        g_late = false; g_late_armed = false;   // the last Present had no fp_after_present
        snprintf(g_status + strlen(g_status), sizeof(g_status) - strlen(g_status), "; late frame start OFF (no call after a Present)");
        ov_log("late frame start: a Present went by without the call after it (the overlay's Present hook isn't in the chain); "
               "back to the wait before the Present");
    }
    pace();
}

void fp_after_present(void) {
    if (!g_late || !g_late_armed) return;
    g_late_armed = false;
    pace();
    g_start_t = qpc();
}

void fp_set_late_start(bool on) { g_late = on; g_late_armed = false; g_start_t = 0; }

static void pace(void) {
    const LONGLONG now = qpc();
    if (!g_stats_t0) g_stats_t0 = now;
    if (now - g_stats_t0 >= g_freq.QuadPart * 60) stats_report(now);
    g_frames++;
    const int extra = fp_extra_us(), nudge = fp_phase_us(), catch_us = fp_catch_up_us();
    if (extra > 0) { g_slowed++; g_extra_sum_us += extra; }
    if (nudge) { g_nudged++; g_nudge_sum_us += nudge; }
    if (catch_us > 0) {
        if (g_won_us == 0) g_episodes++;
        g_catch_frames++; g_catch_sum_us += catch_us; g_won_us += catch_us; g_won_total_us += catch_us;
        if (g_won_us >= g_cfg.catch_up_max * 16667.0) {
            ov_log("catch-up: won back %d frames in one go, the most (catch_up_max): pause 5 s", g_cfg.catch_up_max);
            InterlockedExchange(&g_catch_stop, 1); InterlockedExchange(&g_catch_us, 0); g_won_us = 0;
        }
    } else if (g_won_us > 0) {
        ov_log("catch-up: back in step, %.1f frames won back", g_won_us / 16667.0);
        g_won_us = 0;
    }
    const LONGLONG period = g_period + (LONGLONG)(extra + nudge - catch_us) * g_freq.QuadPart / 1000000;
    if (!g_next) { g_next = now + period; }
    else {
        g_next += period;
        if (now > g_next + g_period) {   // > 1 frame late: start again (the catch-up's own, from the inputs in hand, may follow)
            g_hitch_us = (LONG)((now - g_next) * 1000000 / g_freq.QuadPart); g_hitch_t = now;
            g_next = now; g_resyncs++; return;
        }
        if (now > g_next) {
            if (now - g_next > g_period / 4) { g_hitch_us = (LONG)((now - g_next) * 1000000 / g_freq.QuadPart); g_hitch_t = now; }
            g_late_frames++; return;
        }
    }
    // most of the wait on the timer (alertable, like the loader's SleepEx), the last ~1.2 ms spinning
    const LONGLONG spin = g_freq.QuadPart * 12 / 10000;
    for (;;) {
        const LONGLONG left = g_next - qpc();
        if (left <= spin) break;
        if (g_timer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - spin) * 10000000.0 / g_freq.QuadPart);   // 100 ns units
            if (SetWaitableTimer(g_timer, &due, 0, NULL, NULL, FALSE)) { WaitForSingleObjectEx(g_timer, 50, TRUE); continue; }
        }
        SleepEx(1, TRUE);
    }
    while (qpc() < g_next) YieldProcessor();
}

bool fp_limiter_on(void) {
    if (!g_limit_searched) {
        g_limit_searched = true;
        const uint8_t *b = (const uint8_t *)GetModuleHandleW(L"bngrw.dll");
        const DWORD size = image_size(b);
        if (size) find_call(b, size, &g_limit_flag);
    }
    return g_limit_flag && *g_limit_flag != 0;
}

int fp_apply(const FramePacerConfig &c) {
    return fp_apply_ex((uint8_t *)GetModuleHandleW(L"bngrw.dll"), c);
}

int fp_apply_ex(uint8_t *base, const FramePacerConfig &in) {
    g_cfg = in;
    if (g_cfg.max_us < 0) g_cfg.max_us = 0;
    if (g_cfg.max_us > 4000) g_cfg.max_us = 4000;
    if (g_cfg.catch_up_pct < 5) g_cfg.catch_up_pct = 5; if (g_cfg.catch_up_pct > 50) g_cfg.catch_up_pct = 50;
    if (g_cfg.catch_up_max < 1) g_cfg.catch_up_max = 1; if (g_cfg.catch_up_max > 60) g_cfg.catch_up_max = 60;
    if (!in.enabled) { snprintf(g_status, sizeof(g_status), "off"); return ND_OFF; }
    QueryPerformanceFrequency(&g_freq);
    g_period = (g_freq.QuadPart + 30) / 60;
    const DWORD size = image_size(base);
    const uint8_t *flag = nullptr;
    const uint32_t call = size ? find_call(base, size, &flag) : 0;
    if (call && !g_limit_searched) { g_limit_flag = flag; g_limit_searched = true; }
    if (!call) {
        snprintf(g_status, sizeof(g_status), base ? "the loader's frame limiter wasn't found (other bngrw.dll build), off"
                                                  : "bngrw.dll isn't loaded, off");
        ov_log("frame pacer: %s", g_status);
        return ND_MISMATCH;
    }
    g_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!g_timer) g_timer = CreateWaitableTimerW(NULL, FALSE, NULL);   // older Windows: ~1 ms timer, longer spin
    uint8_t *site = base + call;
    uint8_t *stub = alloc_exec_near(site);   // jmp [rip+0] -> fp_wait (the call returns to the loader as before)
    if (!stub) { snprintf(g_status, sizeof(g_status), "no memory near bngrw.dll, off"); ov_log("frame pacer: %s", g_status); return ND_FAILED; }
    stub[0] = 0xFF; stub[1] = 0x25; memset(stub + 2, 0, 4);
    void *fn = (void *)fp_wait; memcpy(stub + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);
    const int64_t rel = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(site + 5);
    DWORD old;
    if (rel != (int32_t)rel || !VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        snprintf(g_status, sizeof(g_status), "couldn't patch bngrw.dll, off"); ov_log("frame pacer: %s", g_status);
        return ND_FAILED;
    }
    int32_t r32 = (int32_t)rel; memcpy(site + 1, &r32, 4);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    snprintf(g_status, sizeof(g_status), "on: 60.000 Hz deadline (bngrw.dll+0x%X)%s; time sync %s", call,
             g_timer ? "" : " (no high-resolution timer)", g_cfg.time_sync ? "on" : "off");
    if (g_cfg.time_sync) { size_t n = strlen(g_status); snprintf(g_status + n, sizeof(g_status) - n, " (up to +%d us a frame)", g_cfg.max_us); }
    if (g_cfg.late_start) { size_t n = strlen(g_status); snprintf(g_status + n, sizeof(g_status) - n, "; late frame start on (the wait after the Present)"); }
    if (g_cfg.catch_up) { size_t n = strlen(g_status); snprintf(g_status + n, sizeof(g_status) - n, "; catch-up on (up to %d%% shorter frames)", g_cfg.catch_up_pct); }
    fp_set_late_start(g_cfg.late_start);
    ov_log("frame pacer: %s", g_status);
    return ND_ON;
}

const char *fp_status(void) { return g_status; }
