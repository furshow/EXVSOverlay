// Fresher input (ideas from the Omega hook 1.3.13 list, own code):
//
//  tap_latch=1: an XInput button tap shorter than one frame is kept for the game's next read. The game reads the
//    pad once per frame (exe 0x292330 -> XInputGetState, through bngrw.dll's detour 0x4c350 to our export when the
//    loader is in xinput-native mode). A press and release that both fall between two reads was never seen. A
//    thread reads the real pad every 1 ms (only slots the game read in the last 3 s) and remembers every NEW press
//    (up before, down now) and the highest trigger of a new pull; the game's next read gets them added, then they are cleared. A button already held is not remembered: its release
//    would reach the game one frame late.
//
//  jvs_fresh_input=1: the stick / keyboard (JVS through wajvio.dll and bngrw.dll's emulated serial port) is
//    sampled at the start of the frame, not at the end of the one before. Per frame the game (exe 0x22ad70) does
//    WAJVEndUpdateWait (finish the exchange started last frame) -> WAJVGetInput -> ... -> WAJVSetOutput ->
//    WAJVBeginUpdate (start the next one). bngrw samples the keys and HID pads when that exchange is written
//    (its WriteFile hook 0x4df20 -> 0x4d520 -> 0x4a4b0), so the game used a sample ~1 frame old. After the game's
//    own WAJVEndUpdateWait we run one more Begin + EndWait (emulated: no real wire), so GetInput reads a sample
//    taken now. Coin subtract commands are a state machine inside wajvio (sent once), so an extra exchange
//    doesn't repeat them. Turns itself off if the extra exchange is ever slow (real JVS board, busy PC).
//
//  raw_input_pump=1: DirectInput-mode sticks reach bngrw.dll as WM_INPUT on its message-only window
//    "POCRawInput" (window proc 0x4c2c0), which only runs when the game's thread pumps messages. Right before
//    each JVS sample (the extra one above and the game's own BeginUpdate) the queued WM_INPUT of that window
//    are handed to it, so the sample has the stick's newest report.
//
// Offsets are for bngrw.dll / wajvio.dll / exe 1.13.30; only exports and the exe's import table are patched.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "menu.h"
#include "freshin.h"

static FreshInputConfig g_cfg;

// ---------------------------------------------------------------------------------------------
// Tap latch (XInput)
// ---------------------------------------------------------------------------------------------
struct TapSlot {
    SRWLOCK lock;
    WORD down;              // buttons pressed (up -> down) since the game's last read
    BYTE lt, rt;            // highest triggers since then, only if the trigger was pulled (under 30 -> 30+) since then
    WORD prev;              // buttons down in the poll thread's last read, or already given to the game
    BYTE plt, prt;          // same for the triggers
    volatile ULONGLONG read_tick;   // last game read (GetTickCount64), 0 = never
};
static TapSlot g_tap[4] = { { SRWLOCK_INIT }, { SRWLOCK_INIT }, { SRWLOCK_INIT }, { SRWLOCK_INIT } };
static volatile LONG g_tap_thread;     // 1 once the poll thread runs
static volatile LONG g_tap_saved;      // game reads that got a tap they would have missed
static volatile LONG g_tap_polls;

static DWORD WINAPI tap_thread(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002 /*CREATE_WAITABLE_TIMER_HIGH_RESOLUTION*/, TIMER_ALL_ACCESS);
    if (!timer) ov_log("tap latch: no high resolution timer, polling with Sleep(1)");
    ov_log("tap latch: polling the controller every 1 ms");
    for (;;) {
        ULONGLONG now = GetTickCount64();
        for (DWORD i = 0; i < 4; i++) {
            ULONGLONG t = g_tap[i].read_tick;
            if (!t || now - t > 3000) continue;   // the game doesn't read this slot (anymore)
            XINPUT_STATE_ s;
            if (ov_real_xinput_get_state(i, &s) != ERROR_SUCCESS) continue;
            InterlockedIncrement(&g_tap_polls);
            AcquireSRWLockExclusive(&g_tap[i].lock);
            TapSlot &p = g_tap[i];
            const BYTE lt = s.Gamepad.bLeftTrigger, rt = s.Gamepad.bRightTrigger;
            p.down |= (WORD)(s.Gamepad.wButtons & ~p.prev);
            if ((p.lt || (lt >= 30 && p.plt < 30)) && lt > p.lt) p.lt = lt;
            if ((p.rt || (rt >= 30 && p.prt < 30)) && rt > p.rt) p.rt = rt;
            p.prev = s.Gamepad.wButtons; p.plt = lt; p.prt = rt;
            ReleaseSRWLockExclusive(&g_tap[i].lock);
        }
        if (timer) {
            LARGE_INTEGER due; due.QuadPart = -10000;   // 1 ms
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE)) WaitForSingleObject(timer, 20);
            else Sleep(1);
        } else Sleep(1);
    }
}

// Called by our XInputGetState export with the game's real read (real slot index), before the menu filter.
void fi_tap_apply(DWORD i, XINPUT_GAMEPAD_ *g) {
    if (!g_cfg.tap_latch || i >= 4 || !g) return;
    TapSlot &t = g_tap[i];
    if (!t.read_tick && InterlockedCompareExchange(&g_tap_thread, 1, 0) == 0) {
        HANDLE h = CreateThread(NULL, 0, tap_thread, NULL, 0, NULL);
        if (h) CloseHandle(h); else ov_log("tap latch: could not start the poll thread");
    }
    t.read_tick = GetTickCount64();
    AcquireSRWLockExclusive(&t.lock);
    t.prev |= g->wButtons;   // the game sees these now: not a new press for the poll thread
    if (g->bLeftTrigger > t.plt) t.plt = g->bLeftTrigger;
    if (g->bRightTrigger > t.prt) t.prt = g->bRightTrigger;
    WORD extra = (WORD)(t.down & ~g->wButtons);
    g->wButtons |= t.down;
    bool trig = false;
    if (t.lt > g->bLeftTrigger) { trig = t.lt >= 30 && g->bLeftTrigger < 30; g->bLeftTrigger = t.lt; }
    if (t.rt > g->bRightTrigger) { trig = trig || (t.rt >= 30 && g->bRightTrigger < 30); g->bRightTrigger = t.rt; }
    t.down = 0; t.lt = t.rt = 0;
    ReleaseSRWLockExclusive(&t.lock);
    if (extra || trig) InterlockedIncrement(&g_tap_saved);
}

// ---------------------------------------------------------------------------------------------
// Raw input pump (bngrw.dll's "POCRawInput" window)
// ---------------------------------------------------------------------------------------------
static HWND g_poc;                 // found lazily
static DWORD g_poc_tid;
static ULONGLONG g_poc_next_look;
static bool g_poc_other_logged;
static volatile LONG g_pumped;     // WM_INPUT handed over early

static void raw_pump(void) {
    if (!g_cfg.raw_input_pump) return;
    if (!g_poc) {
        ULONGLONG now = GetTickCount64();
        if (now < g_poc_next_look) return;
        g_poc_next_look = now + 2000;
        HWND w = NULL;
        while ((w = FindWindowExA(HWND_MESSAGE, w, "POCRawInput", NULL)) != NULL) {
            DWORD pid = 0, tid = GetWindowThreadProcessId(w, &pid);
            if (pid != GetCurrentProcessId()) continue;
            g_poc = w; g_poc_tid = tid;
            ov_log("raw input pump: loader window %p (thread %lu), game input thread %lu%s", (void *)w, tid,
                   GetCurrentThreadId(), tid == GetCurrentThreadId() ? "" : ": other thread, pump off");
            break;
        }
        if (!g_poc) return;
    }
    if (g_poc_tid != GetCurrentThreadId()) {   // only the window's own thread can take its messages
        if (!g_poc_other_logged) { g_poc_other_logged = true; ov_log("raw input pump: called on thread %lu, window is on %lu: skipped", GetCurrentThreadId(), g_poc_tid); }
        return;
    }
    MSG m;
    for (int n = 0; n < 64 && PeekMessageA(&m, g_poc, WM_INPUT, WM_INPUT, PM_REMOVE); n++) {
        DispatchMessageA(&m);
        InterlockedIncrement(&g_pumped);
    }
}

// ---------------------------------------------------------------------------------------------
// JVS fresh sample (wajvio.dll imports of the exe)
// ---------------------------------------------------------------------------------------------
typedef void (*PEndUpdateWait)(void);
typedef char (*PBeginUpdate)(void);
static PEndUpdateWait rEndUpdateWait;
static PBeginUpdate rBeginUpdate;
static bool g_jvs_off;                   // turned itself off (slow)
static int g_jvs_slow_row, g_jvs_slow_total;
static volatile LONG g_jvs_fresh, g_jvs_skipped;
static LONGLONG g_qpf;
static double g_jvs_max_ms, g_jvs_sum_ms; static int g_jvs_n;   // this minute
static ULONGLONG g_jvs_log_tick;
static char g_jvs_off_reason[96];

static void h_EndUpdateWait(void) {
    rEndUpdateWait();   // the game's exchange from the end of the last frame
    if (!g_cfg.jvs_fresh || g_jvs_off) return;   // (the raw input pump still runs before the game's own BeginUpdate)
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    raw_pump();
    if (!rBeginUpdate()) { InterlockedIncrement(&g_jvs_skipped); return; }   // not in async mode (closed / starting)
    rEndUpdateWait();
    QueryPerformanceCounter(&b);
    double ms = (double)(b.QuadPart - a.QuadPart) * 1000.0 / (double)g_qpf;
    InterlockedIncrement(&g_jvs_fresh);
    g_jvs_sum_ms += ms; g_jvs_n++; if (ms > g_jvs_max_ms) g_jvs_max_ms = ms;
    if (ms > 3.0) {
        g_jvs_slow_row++; g_jvs_slow_total++;
        if (g_jvs_slow_row >= 3 || g_jvs_slow_total >= 10) {
            g_jvs_off = true;
            snprintf(g_jvs_off_reason, sizeof(g_jvs_off_reason), "off: the extra read took %.1f ms (%d slow)", ms, g_jvs_slow_total);
            ov_log("jvs fresh input: turned off, the extra read is slow (%.2f ms, %d in a row, %d in all)", ms, g_jvs_slow_row, g_jvs_slow_total);
        }
    } else g_jvs_slow_row = 0;
    ULONGLONG now = GetTickCount64();
    if (now - g_jvs_log_tick >= 60000) {
        if (g_jvs_log_tick)
            ov_log("jvs fresh input: %d fresh samples in the last minute, extra read avg %.3f ms max %.3f ms; raw input handed early %ld; taps kept %ld",
                   g_jvs_n, g_jvs_n ? g_jvs_sum_ms / g_jvs_n : 0.0, g_jvs_max_ms, g_pumped, g_tap_saved);
        g_jvs_log_tick = now; g_jvs_n = 0; g_jvs_sum_ms = 0; g_jvs_max_ms = 0;
    }
}

static char h_BeginUpdate(void) {
    raw_pump();   // the sample this exchange takes gets the stick's newest report
    return rBeginUpdate();
}

// Points the exe's imports of wajvio.dll at the hooks. True when both are patched.
static bool patch_exe(HMODULE wajv) {
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    void *want_end = (void *)GetProcAddress(wajv, "WAJVEndUpdateWait");
    void *want_begin = (void *)GetProcAddress(wajv, "WAJVBeginUpdate");
    if (!want_end || !want_begin) { ov_log("jvs fresh input: wajvio.dll has no WAJVEndUpdateWait / WAJVBeginUpdate"); return true; }
    void **slot_end = NULL, **slot_begin = NULL;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp((const char *)(base + d->Name), "wajvio.dll") != 0) continue;
        IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
        for (size_t i = 0; iat[i].u1.Function; i++) {
            void *f = (void *)iat[i].u1.Function;
            if (f == want_end) slot_end = (void **)&iat[i].u1.Function;
            else if (f == want_begin) slot_begin = (void **)&iat[i].u1.Function;
        }
    }
    if (!slot_end || !slot_begin) return false;   // not bound yet
    rEndUpdateWait = (PEndUpdateWait)want_end;
    rBeginUpdate = (PBeginUpdate)want_begin;
    void *hooks[2] = { (void *)h_EndUpdateWait, (void *)h_BeginUpdate };
    void **slots[2] = { slot_end, slot_begin };
    for (int k = 0; k < 2; k++) {
        DWORD old;
        if (!VirtualProtect(slots[k], sizeof(void *), PAGE_READWRITE, &old)) { ov_log("jvs fresh input: VirtualProtect failed (%lu)", GetLastError()); return true; }
        InterlockedExchangePointer(slots[k], hooks[k]);
        VirtualProtect(slots[k], sizeof(void *), old, &old);
    }
    ov_log("jvs fresh input: exe imports of wajvio.dll patched (fresh sample %s, raw input pump %s)",
           g_cfg.jvs_fresh ? "on" : "off", g_cfg.raw_input_pump ? "on" : "off");
    return true;
}

static DWORD WINAPI jvs_thread(LPVOID) {
    for (int t = 0; t < 600; t++) {   // wajvio.dll is an import of the exe: normally there at once
        HMODULE w = GetModuleHandleW(L"wajvio.dll");
        if (w && patch_exe(w)) return 0;
        Sleep(100);
    }
    ov_log("jvs fresh input: wajvio.dll imports not found in this exe: off");
    return 0;
}

void fi_init(const FreshInputConfig &c) {
    g_cfg = c;
    LARGE_INTEGER f; QueryPerformanceFrequency(&f); g_qpf = f.QuadPart;
    ov_log("fresh input: tap latch %s, jvs fresh input %s, raw input pump %s",
           c.tap_latch ? "on" : "off", c.jvs_fresh ? "on" : "off", c.raw_input_pump ? "on" : "off");
    if (c.jvs_fresh || c.raw_input_pump) {
        HANDLE h = CreateThread(NULL, 0, jvs_thread, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
}

const char *fi_status(void) {
    static char s[256];
    char jvs[128];
    if (!g_cfg.jvs_fresh) snprintf(jvs, sizeof(jvs), "stick fresh sample off");
    else if (g_jvs_off) snprintf(jvs, sizeof(jvs), "stick fresh sample %s", g_jvs_off_reason);
    else if (!rEndUpdateWait) snprintf(jvs, sizeof(jvs), "stick fresh sample: waiting for the game");
    else snprintf(jvs, sizeof(jvs), "stick fresh samples %ld", g_jvs_fresh);
    snprintf(s, sizeof(s), "%s; taps kept %ld%s; raw input handed early %ld", jvs, g_tap_saved,
             g_cfg.tap_latch ? "" : " (tap latch off)", g_pumped);
    return s;
}
