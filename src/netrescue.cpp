// Short wait rescue (net_rescue_ms=N, 0 = off): a frame that would freeze for a rival's late input waits up to N ms,
// reading the network again, instead of freezing a whole frame (16.7 ms).
//
// How the game gets the rivals' inputs: once per engine frame the task CP2PSignalingTerminalSlavePre (vtable
// 0x2053AD8, exec = slot 11, 0x34DB80) runs the RUDP receive step (0x231590 on [[[[task+0x490]]]]: every datagram
// waiting on the sockets goes to its channel handler, which writes the inputs into the pad records) and then the
// signaling queue. The battle controller (0xDD5D40) then asks the pad sync whether an input is missing (0x32F630 ->
// 0x352850, at 0xDD5E1F: stall statistics, and again at 0xDD6238: pause the battle for this frame). An input that
// arrives 1 ms after the receive step waits for the next frame's receive step: the battle freezes a full frame for it.
// Here the check at 0xDD5E1F goes to rescue(): if an input is missing in an online battle, the SlavePre exec is run
// again (same task, under a lock shared with the game's own runs of it) every ~0.25 ms and the check repeated, for
// at most N ms. Found -> the battle goes on this frame (both checks see the input). Not found -> the frame freezes as
// before, only N ms later. With the 60 fps limiter the wait comes out of the frame's idle time, so a frame that
// isn't busy keeps its 16.7 ms.
// Guards: the SlavePre task must have run in the last 100 ms (else nothing is called), an online battle (2+ PCs in
// the pad sync), bytes checked at every site; any mismatch leaves the game as it was.
// The log says per battle (and every 30 s) how many frames were rescued / timed out and how long the waits took.
// Idea: ServerOmega's exvs2-client hook 1.3.11 ("ShortWaitRescueMs"); own code.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "netrescue.h"

void ov_log(const char *fmt, ...);

namespace {
const uint32_t kCheckSite = 0xDD5E1F;                                     // battle controller: call 0x32F630
const uint8_t kCheckSiteOrig[5] = { 0xE8, 0x0C, 0x98, 0x55, 0xFF };
const uint32_t kCheck = 0x32F630;                                         // mov rcx,[rcx] / jmp 0x352850
const uint8_t kCheckOrig[8] = { 0x48, 0x8B, 0x09, 0xE9, 0x18, 0x32, 0x02, 0x00 };
const uint32_t kSlavePreSlot = 0x2053B30;                                 // vtable 0x2053AD8 slot 11
const uint32_t kSlavePre = 0x34DB80;
const uint8_t kSlavePreOrig[16] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0x90, 0x04, 0x00 };

typedef bool (*CheckFn)(void **holder);
typedef uint64_t (*ExecFn)(void *task);
CheckFn g_check;
ExecFn g_exec;
int g_ms;
char g_status[220] = "off";
LARGE_INTEGER g_freq;
SRWLOCK g_lock = SRWLOCK_INIT;
void *volatile g_task;            // last SlavePre task
volatile LONGLONG g_task_t;       // when it last ran
volatile DWORD g_task_tid;
void *g_pad;                      // battle seen last (PadSync)
// stats: per 30 s window and per battle
struct Stats { LONG checks, missing, rescued, timed_out, runs, skipped; double wait_sum, wait_max; } g_win, g_bat;
int g_streak;   // rescues in a row that timed out; at kGiveUp no more waiting until a frame has all its inputs
constexpr int kGiveUp = 6;
LONGLONG g_win_t0;
LONG g_total_rescued, g_total_timed_out;
LONGLONG g_to_t[8]; LONG g_to_n;   // QPC times of the last timeouts (nrs_timeouts_since)

LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
double ms(LONGLONG d) { return d * 1000.0 / (double)g_freq.QuadPart; }

DWORD image_size(const uint8_t *base) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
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

void report(const Stats &s, const char *why) {
    if (!s.checks) return;
    ov_log("net rescue %s: %ld frames checked, %ld missing an input, %ld rescued, %ld froze anyway (waited %d ms), "
           "receive runs %ld, wait mean %.2f / max %.2f ms; %ld more not waited for (%d timed out in a row: rival gone / loading)",
           why, s.checks, s.missing, s.rescued, s.timed_out, g_ms, s.runs,
           s.missing ? s.wait_sum / s.missing : 0.0, s.wait_max, s.skipped, kGiveUp);
}

void add(Stats &s, bool missing, bool rescued, int runs, double w) {
    s.checks++;
    if (!missing) return;
    s.missing++; s.runs += runs; s.wait_sum += w; if (w > s.wait_max) s.wait_max = w;
    if (rescued) s.rescued++; else s.timed_out++;
}

// the game's SlavePre exec, wrapped: shares the lock with the rescue runs and remembers the task
uint64_t slave_pre(void *task) {
    AcquireSRWLockExclusive(&g_lock);
    const uint64_t r = g_exec(task);
    ReleaseSRWLockExclusive(&g_lock);
    g_task = task; g_task_tid = GetCurrentThreadId(); g_task_t = qpc();
    return r;
}

bool rescue(void **holder) {
    const bool missing = g_check(holder);
    uint8_t *pad = holder ? (uint8_t *)*holder : nullptr;
    if (!pad) return missing;
    const LONGLONG now = qpc();
    if (pad != g_pad) {   // a new battle
        if (g_pad) { report(g_bat, "battle"); report(g_win, "end of the last battle (its last part)"); }
        g_pad = pad; g_bat = Stats{}; g_win = Stats{}; g_win_t0 = now; g_streak = 0;
    }
    if (*(uint64_t *)(pad + 0x28) <= 1) return missing;   // offline
    if (now - g_win_t0 >= g_freq.QuadPart * 30) { report(g_win, "last 30 s"); g_win = Stats{}; g_win_t0 = now; }
    void *task = g_task;
    if (!missing) g_streak = 0;
    if (missing && g_streak >= kGiveUp) {   // the rival is gone / loading / a long outage: waiting would only add 4 ms
        g_win.checks++; g_bat.checks++; g_win.skipped++; g_bat.skipped++;
        return missing;
    }
    if (!missing || !task || now - g_task_t > g_freq.QuadPart / 10) { add(g_win, missing, false, 0, 0); add(g_bat, missing, false, 0, 0); return missing; }
    static DWORD logged_tid;
    if (logged_tid != g_task_tid) {
        logged_tid = g_task_tid;
        ov_log("net rescue: receive step runs on thread %lu, battle controller on thread %lu", g_task_tid, GetCurrentThreadId());
    }
    const LONGLONG end = now + g_freq.QuadPart * g_ms / 1000, step = g_freq.QuadPart / 4000;   // 0.25 ms
    bool still = true; int runs = 0;
    LONGLONG t = now;
    while (still && t < end) {
        const LONGLONG next = t + step;
        while (qpc() < next) YieldProcessor();
        if (TryAcquireSRWLockExclusive(&g_lock)) {   // the game's own run on another thread: just check again
            g_exec(task);
            ReleaseSRWLockExclusive(&g_lock);
            runs++;
        }
        still = g_check(holder);
        t = qpc();
    }
    const double w = ms(t - now);
    add(g_win, true, !still, runs, w); add(g_bat, true, !still, runs, w);
    if (still) { InterlockedIncrement(&g_total_timed_out); g_to_t[g_to_n++ & 7] = t; g_streak++; }
    else { InterlockedIncrement(&g_total_rescued); g_streak = 0; }
    return still;
}
}  // namespace

int nrs_apply(uint8_t *base, int ms_) {
    QueryPerformanceFrequency(&g_freq);
    if (ms_ <= 0) { snprintf(g_status, sizeof(g_status), "off"); return 0; }
    g_ms = ms_ > 8 ? 8 : ms_;
    const DWORD image = image_size(base);
    if (kCheckSite + 5 > image || kCheck + 8 > image || kSlavePreSlot + 8 > image || kSlavePre + 16 > image ||
        memcmp(base + kCheckSite, kCheckSiteOrig, 5) != 0 || memcmp(base + kCheck, kCheckOrig, 8) != 0 ||
        memcmp(base + kSlavePre, kSlavePreOrig, 16) != 0 ||
        *(uint8_t **)(base + kSlavePreSlot) != base + kSlavePre) {
        snprintf(g_status, sizeof(g_status), "not this game version, off");
        ov_log("net rescue: %s", g_status);
        return -1;
    }
    g_check = (CheckFn)(base + kCheck);
    g_exec = (ExecFn)(base + kSlavePre);
    // check site -> near stub `jmp [rip+0]` -> rescue()
    uint8_t *stub = alloc_exec_near(base + kCheckSite);
    if (!stub) { snprintf(g_status, sizeof(g_status), "no memory near the exe, off"); ov_log("net rescue: %s", g_status); return -1; }
    static const uint8_t jmp[6] = { 0xFF, 0x25, 0, 0, 0, 0 };
    memcpy(stub, jmp, 6); void *fn = (void *)rescue; memcpy(stub + 6, &fn, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 14);
    const int64_t rel = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(base + kCheckSite + 5);
    if (rel != (int32_t)rel) { VirtualFree(stub, 0, MEM_RELEASE); snprintf(g_status, sizeof(g_status), "stub out of reach, off"); return -1; }
    // SlavePre exec slot -> slave_pre() first (so the task is known before any check goes to rescue)
    DWORD old;
    if (!VirtualProtect(base + kSlavePreSlot, 8, PAGE_READWRITE, &old)) { snprintf(g_status, sizeof(g_status), "VirtualProtect failed, off"); return -1; }
    void *sp = (void *)slave_pre; memcpy(base + kSlavePreSlot, &sp, 8);
    VirtualProtect(base + kSlavePreSlot, 8, old, &old);
    uint8_t call[5] = { 0xE8 }; int32_t r32 = (int32_t)rel; memcpy(call + 1, &r32, 4);
    if (!VirtualProtect(base + kCheckSite, 5, PAGE_EXECUTE_READWRITE, &old)) { snprintf(g_status, sizeof(g_status), "VirtualProtect failed, off"); return -1; }
    memcpy(base + kCheckSite, call, 5);
    VirtualProtect(base + kCheckSite, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), base + kCheckSite, 5);
    snprintf(g_status, sizeof(g_status), "on: a frame missing a rival's input reads the network again for up to %d ms before it freezes", g_ms);
    ov_log("net rescue: %s", g_status);
    return 1;
}

int nrs_timeouts_since(LONGLONG t) {   // rescues that timed out after QPC time t (last 8 kept)
    int n = 0;
    for (int i = 0; i < 8; i++) if (g_to_t[i] && g_to_t[i] > t) n++;
    return n;
}

void nrs_set_exec_for_test(uint64_t (*fn)(void *)) { g_exec = (ExecFn)fn; }   // test/nrs_test.cpp only

void nrs_totals(long *rescued, long *timed_out) { *rescued = g_total_rescued; *timed_out = g_total_timed_out; }

const char *nrs_status(void) {
    static char buf[300];
    snprintf(buf, sizeof(buf), "%s", g_status);
    if (g_exec && (g_total_rescued || g_total_timed_out))
        snprintf(buf, sizeof(buf), "%s. This session: %ld frames rescued, %ld froze anyway", g_status, g_total_rescued, g_total_timed_out);
    return buf;
}
