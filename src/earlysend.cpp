// Early input send (net_early_send=1 in EXVSOverlay.ini, off by default).
//
// Two separate steps of an online battle frame touch this PC's input:
//  - the battle controller (0xDD5D40) writes the input for frame + delay into the pad records (local step 0x32F780,
//    called at 0xDD5E03; it advances the record count, records +0x18);
//  - the network update (0xDD6370, its own functor) sends every record a rival PC hasn't been sent yet: send loop
//    0x32F7F0 (called at 0xDD651F) -> per rival node, lambda 0x359650 enqueues frames [node+18h] .. count-1 on the
//    RUDP link (0x23C240) and moves [node+18h] on.
// When the network update runs before the controller in a frame, the newest input waits a whole frame (16.7 ms)
// before it leaves. Here the same send loop is called once more, right after the local step (pre-hook of the next
// call, 0xDD5E0F), with the session the network update last used. The records are not changed: the loop only sends
// what each rival hasn't been sent, so the regular call later just finds nothing new (or the next input).
// Guards: only in an online battle (2+ PCs in the pad sync), only on the thread the network update runs on, only
// with the session it used in this same frame (since the last local step, less than 100 ms ago) for this same battle,
// and only when the session's rival list reads as a sound list (committed readable memory, next/prev agree, closes on
// its head): at a battle start the game can rebuild it between the two steps, and a remembered pointer to the old
// one read freed memory (a crash on a friend's PC, 2026-12-09). A list that doesn't look right turns the early send
// off until the next battle. Anything else: the game runs as before.
// The log says every 30 s how many inputs left early, so it can be measured (if none do, the order is already the
// good one on this PC and the option does nothing).
// Idea: ServerOmega's exvs2-client hook ("EarlyInputSend"); own code.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "earlysend.h"
#include "netdelay.h"

void ov_log(const char *fmt, ...);

namespace {
const uint32_t kNetCall = 0xDD651F;    // network update: call send loop (rcx = pad holder, rdx = session)
const uint32_t kSendLoop = 0x32F7F0;
const uint8_t kSendLoopOrig[16] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57 };
const uint32_t kAfterLocal = 0xDD5E08;  // lea rcx,[rip+..] / call 0xDD5C40 right after the local step (rbx = battle)
const uint8_t kAfterLocalOrig[7] = { 0x48, 0x8D, 0x0D, 0x45, 0x61, 0x68, 0x01 };
const uint32_t kAfterLocalCall = 0xDD5E0F;
const uint32_t kAfterLocalTarget = 0xDD5C40;

typedef void (*SendLoopFn)(void *holder, void *session);
SendLoopFn g_send;
char g_status[200] = "off";
LARGE_INTEGER g_freq;

// last network update (written and read on the game's thread only; the thread check keeps it so)
void *volatile g_holder, *volatile g_session;
volatile DWORD g_tid;
volatile LONGLONG g_when;
volatile bool g_fresh;         // the network update ran since the last local step (this frame)
void *g_bad_holder;            // the battle whose rival list didn't look right: no early send in it
// stats
LONG g_ticks, g_early_frames, g_inputs, g_other_thread, g_stale;
LONG g_tot_frames, g_tot_inputs, g_bad_lists;
LONGLONG g_report_t;

LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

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

// committed, readable memory for [p, p+n)? One region remembered (rival nodes sit on the same heap); forgotten at
// every local step, so a region freed since then is asked again
uintptr_t g_rlo, g_rhi;
bool readable(const void *p, size_t n) {
    const uintptr_t a = (uintptr_t)p;
    if (a < 0x10000 || (a & 7) || a + n < a) return false;
    if (a >= g_rlo && a + n <= g_rhi) return true;
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) ||
        !(mi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                        PAGE_EXECUTE_WRITECOPY))) return false;
    const uintptr_t lo = (uintptr_t)mi.BaseAddress, hi = lo + mi.RegionSize;
    if (a + n > hi) return false;
    g_rlo = lo; g_rhi = hi;
    return true;
}

// sum of the "next frame to send" counters of every rival node of the session (what the send loop moves on).
// The session's rival list is an MSVC std::list (node: next +0, prev +8; the counter at +0x18): false when it doesn't
// read as one (unreadable node, next/prev don't agree, no way back to the head in 64 nodes)
bool sent_sum(void *session, uint64_t *out) {
    if (!readable((uint8_t *)session + 8, 8)) return false;
    uint8_t *head = *(uint8_t **)((uint8_t *)session + 8);
    if (!readable(head, 16)) return false;
    uint64_t s = 0;
    uint8_t *prev = head, *node = *(uint8_t **)head;
    for (int n = 0; node != head; n++) {
        if (n >= 64 || !readable(node, 0x1C) || *(uint8_t **)(node + 8) != prev) return false;
        s += rd32(node + 0x18);
        prev = node; node = *(uint8_t **)node;
    }
    if (*(uint8_t **)(head + 8) != prev) return false;
    *out = s;
    return true;
}

void report_if_due(LONGLONG now) {
    if (!g_report_t) { g_report_t = now; return; }
    if (now - g_report_t < g_freq.QuadPart * 30) return;
    g_report_t = now;
    if (!g_ticks && !g_other_thread) return;
    ov_log("net early send: last 30 s: %ld battle frames, %ld sent inputs early (%ld inputs)%s%s", g_ticks, g_early_frames,
           g_inputs, g_other_thread ? "; the network update runs on another thread, so it was skipped" : "",
           g_stale ? "; no recent network update on some frames" : "");
    g_ticks = g_early_frames = g_inputs = g_other_thread = g_stale = 0;
}

// pre-hook of the send loop call in the network update: remember what it was called with
void on_net(void *holder, void *session) {
    g_holder = holder; g_session = session; g_tid = GetCurrentThreadId(); g_when = qpc(); g_fresh = true;
}

// pre-hook of the call right after the local step (rcx = the battle, from rbx)
void after_local(uint8_t *battle) {
    if (!battle) return;
    void *holder = *(void **)(battle + 0x510);
    if (!holder) return;
    uint8_t *pad = *(uint8_t **)holder;
    if (!pad || *(uint64_t *)(pad + 0x28) <= 1) return;   // offline: nothing to send
    const LONGLONG now = qpc();
    report_if_due(now);
    const bool fresh = g_fresh;                            // a network update since the last local step?
    g_fresh = false;
    if (holder != g_holder || !g_session) return;          // no network update seen for this battle yet
    g_ticks++;
    if (GetCurrentThreadId() != g_tid) { g_other_thread++; return; }
    if (!fresh || now - g_when > g_freq.QuadPart / 10) { g_stale++; return; }
    if (holder == g_bad_holder) return;
    g_rlo = g_rhi = 0;
    uint64_t before = 0, after = 0;
    if (!sent_sum(g_session, &before)) {
        g_bad_holder = holder; g_bad_lists++;
        ov_log("net early send: the game's rival list didn't look right, off for this battle (the game sends as usual)");
        return;
    }
    g_send(holder, g_session);
    if (sent_sum(g_session, &after) && after > before) {
        g_early_frames++; g_inputs += (LONG)(after - before);
        g_tot_frames++; g_tot_inputs += (LONG)(after - before);
    }
}

// call site -> stub: save the argument registers, call fn (rcx = rbx when pass_rbx), restore, jump to the original
bool hook_call(uint8_t *site, void *fn, bool pass_rbx) {
    if (site[0] != 0xE8) return false;
    uint8_t *orig = site + 5 + (int32_t)rd32(site + 1);
    uint8_t *stub = alloc_exec_near(site);
    if (!stub) return false;
    uint8_t c[64]; int n = 0;
    const uint8_t head[] = { 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x48, 0x83, 0xEC, 0x28 };   // push rcx/rdx/r8/r9, sub rsp,28h
    memcpy(c + n, head, sizeof(head)); n += sizeof(head);
    if (pass_rbx) { c[n++] = 0x48; c[n++] = 0x89; c[n++] = 0xD9; }                          // mov rcx, rbx
    const int call_at = n; c[n++] = 0xFF; c[n++] = 0x15; n += 4;                              // call [rip+d] -> fn
    const uint8_t tail[] = { 0x48, 0x83, 0xC4, 0x28, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59 };   // add rsp,28h, pop r9/r8/rdx/rcx
    memcpy(c + n, tail, sizeof(tail)); n += sizeof(tail);
    const int jmp_at = n; c[n++] = 0xFF; c[n++] = 0x25; n += 4;                               // jmp [rip+d] -> original
    const int fn_at = 48, orig_at = 56;
    int32_t d = fn_at - (call_at + 6); memcpy(c + call_at + 2, &d, 4);
    d = orig_at - (jmp_at + 6); memcpy(c + jmp_at + 2, &d, 4);
    memcpy(stub, c, n);
    memcpy(stub + fn_at, &fn, 8); memcpy(stub + orig_at, &orig, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 64);
    const int64_t rel = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(site + 5);
    if (rel != (int32_t)rel) { VirtualFree(stub, 0, MEM_RELEASE); return false; }
    uint8_t call[5] = { 0xE8 }; int32_t r32 = (int32_t)rel; memcpy(call + 1, &r32, 4);
    DWORD old;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) { VirtualFree(stub, 0, MEM_RELEASE); return false; }
    memcpy(site, call, 5);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

bool calls(const uint8_t *base, uint32_t site, uint32_t target) {
    return base[site] == 0xE8 && site + 5 + (int32_t)rd32(base + site + 1) == target;
}
}  // namespace

int es_apply(uint8_t *base, bool enabled) {
    if (!enabled) { snprintf(g_status, sizeof(g_status), "off"); return ND_OFF; }
    const DWORD image = image_size(base);
    if (kNetCall + 5 > image || kSendLoop + 16 > image || kAfterLocalCall + 5 > image ||
        memcmp(base + kSendLoop, kSendLoopOrig, 16) != 0 || !calls(base, kNetCall, kSendLoop) ||
        memcmp(base + kAfterLocal, kAfterLocalOrig, 7) != 0 || !calls(base, kAfterLocalCall, kAfterLocalTarget)) {
        snprintf(g_status, sizeof(g_status), "not this game version, off");
        ov_log("net early send: %s", g_status);
        return ND_MISMATCH;
    }
    QueryPerformanceFrequency(&g_freq);
    g_send = (SendLoopFn)(base + kSendLoop);
    if (!hook_call(base + kNetCall, (void *)on_net, false)) {
        snprintf(g_status, sizeof(g_status), "couldn't hook the network update, off");
        ov_log("net early send: %s", g_status);
        return ND_FAILED;
    }
    if (!hook_call(base + kAfterLocalCall, (void *)after_local, true)) {   // the first hook only records: harmless alone
        snprintf(g_status, sizeof(g_status), "couldn't hook the battle step, off");
        ov_log("net early send: %s", g_status);
        return ND_FAILED;
    }
    snprintf(g_status, sizeof(g_status), "on: the newest input is sent right after the game writes it");
    ov_log("net early send: %s", g_status);
    return ND_ON;
}

void es_set_send_for_test(void (*fn)(void *, void *)) { g_send = (SendLoopFn)fn; }

const char *es_status(void) {
    static char s[260];
    if (!g_send) return g_status;
    snprintf(s, sizeof(s), "%s. So far: %ld frames sent inputs early (%ld inputs)%s%s", g_status, g_tot_frames, g_tot_inputs,
             g_other_thread ? "; network update on another thread: skipped" : "",
             g_bad_lists ? "; a rival list didn't look right: off for that battle" : "");
    return s;
}
