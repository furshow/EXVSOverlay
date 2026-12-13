// Test of the short wait rescue: on a copy of the game exe mapped as an image, the check site and the SlavePre slot
// are rewritten; the game's real stall check (0x352850) runs on a fake PadSync whose rival input arrives after a few
// receive runs (a test exec stands in for the game's SlavePre exec, which needs the real RUDP manager).
//   nrs_test.exe <vsac29_Release.exe>
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/nrs_test.exe test/nrs_test.cpp src/netrescue.cpp
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "netrescue.h"
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  log: "); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }

// pad records the game's check asks: source->vtbl[1]() = buffer, buffer->vtbl[1](frame) = has the input
struct Buf;
struct BufVt { void *a; bool (*has)(Buf *, uint32_t); };
struct Buf { BufVt *vt; bool remote; };
struct Src;
struct SrcVt { void *a; Buf *(*get)(Src *); };
struct Src { SrcVt *vt; Buf *buf; };
static int g_arrive_after = 1 << 30, g_runs;
static bool has(Buf *b, uint32_t) { return !b->remote || g_runs >= g_arrive_after; }
static Buf *get(Src *s) { return s->buf; }
static BufVt bvt = { nullptr, has };
static SrcVt svt = { nullptr, get };
struct Node { Node *next, *prev; uint32_t id, pad_; Src *src; };
static uint64_t test_exec(void *) { g_runs++; return 0; }

int main(int argc, char **argv) {
    if (argc < 2) { printf("need the exe\n"); return 1; }
    uint8_t *exe = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!exe) { printf("can't map the exe (%lu)\n", GetLastError()); return 1; }
    uint8_t site0[5]; memcpy(site0, exe + 0xDD5E1F, 5);
    void *slot0 = *(void **)(exe + 0x2053B30);
    check(nrs_apply(exe, 0) == 0 && memcmp(site0, exe + 0xDD5E1F, 5) == 0 && *(void **)(exe + 0x2053B30) == slot0, "net_rescue_ms=0: nothing hooked");
    check(nrs_apply(exe, 4) == 1, "applies on this exe");
    uint8_t *site = exe + 0xDD5E1F, *stub = site + 5 + *(int32_t *)(site + 1);
    check(site[0] == 0xE8 && stub != exe + 0x32F630 && stub[0] == 0xFF && stub[1] == 0x25, "check site -> our stub");
    check(*(void **)(exe + 0x2053B30) != slot0, "SlavePre exec slot -> our wrapper");
    nrs_set_exec_for_test(test_exec);

    // fake PadSync: local id 0 (has everything), one rival id 1, frame 100, delay 2, 2 PCs
    static uint8_t pad[0xC8]; static uint32_t frame = 100;
    static Buf bl = { &bvt, false }, br = { &bvt, true };
    static Src sl = { &svt, &bl }, sr = { &svt, &br };
    static Node head, nl, nr;
    head.next = &nl; nl.next = &nr; nr.next = &head; head.prev = &nr; nr.prev = &nl; nl.prev = &head;
    nl.id = 0; nl.src = &sl; nr.id = 1; nr.src = &sr;
    *(uint32_t *)(pad + 4) = 2; *(uint32_t **)(pad + 8) = &frame; *(Node **)(pad + 0x20) = &head; *(uint64_t *)(pad + 0x28) = 2;
    void *holder = pad;
    auto chk = (bool (*)(void **))stub;
    auto pre = *(uint64_t (**)(void *))(exe + 0x2053B30);
    static uint8_t task[0x500];
    LARGE_INTEGER fq, t0, t1; QueryPerformanceFrequency(&fq);
    auto msnow = [&](LARGE_INTEGER a) { QueryPerformanceCounter(&t1); return (t1.QuadPart - a.QuadPart) * 1000.0 / fq.QuadPart; };

    g_arrive_after = 0; g_runs = 0;
    check(chk(&holder) == false && g_runs == 0, "input here: no wait, no receive run (before SlavePre ever ran)");
    g_arrive_after = 1 << 30;
    check(chk(&holder) == true && g_runs == 0, "missing, but SlavePre never ran: freezes as before, nothing called");
    pre(task);   // the game's SlavePre runs (our wrapper records the task)
    check(g_runs == 1, "wrapper runs the game's SlavePre exec");
    g_runs = 0; g_arrive_after = 3;
    QueryPerformanceCounter(&t0);
    bool r = chk(&holder); double w = msnow(t0);
    printf("  rescued after %d runs, %.2f ms\n", g_runs, w);
    check(r == false && g_runs == 3 && w < 2.5, "input arrives on the 3rd receive run: rescued (battle goes on), < 2.5 ms");
    pre(task); g_runs = 0; g_arrive_after = 1 << 30;
    QueryPerformanceCounter(&t0);
    r = chk(&holder); w = msnow(t0);
    printf("  timed out after %d runs, %.2f ms\n", g_runs, w);
    check(r == true && w >= 3.9 && w < 6 && g_runs >= 10, "input never arrives: freezes after ~4 ms of receive runs");
    long resc, to; nrs_totals(&resc, &to);
    check(resc == 1 && to == 1, "totals: 1 rescued, 1 timed out");
    *(uint64_t *)(pad + 0x28) = 1; g_runs = 0; pre(task); g_runs = 0;
    check(chk(&holder) == true && g_runs == 0, "offline (1 PC): no wait");
    *(uint64_t *)(pad + 0x28) = 2; Sleep(150); g_runs = 0;
    check(chk(&holder) == true && g_runs == 0, "SlavePre not run for 150 ms: no wait");
    static uint8_t pad2[0xC8]; memcpy(pad2, pad, sizeof(pad)); void *h2 = pad2; pre(task); g_runs = 0; g_arrive_after = 2;
    check(chk(&h2) == false && g_runs == 2, "new battle: works the same");
    g_arrive_after = 1 << 30;   // the rival is gone: 6 timeouts in a row, then no more waiting
    for (int i = 0; i < 6; i++) { pre(task); g_runs = 0; chk(&h2); }
    pre(task); g_runs = 0; QueryPerformanceCounter(&t0); r = chk(&h2); w = msnow(t0);
    check(r == true && g_runs == 0 && w < 0.5, "6 timeouts in a row: the next missing frame doesn't wait (rival gone / loading)");
    g_arrive_after = 0; pre(task); g_runs = 0;
    check(chk(&h2) == false, "a frame with all its inputs");
    g_arrive_after = 1 << 30; pre(task); g_runs = 0; QueryPerformanceCounter(&t0); r = chk(&h2); w = msnow(t0);
    check(r == true && w >= 3.9 && g_runs >= 10, "after it, a missing input is waited for again");
    printf("status: %s\n", nrs_status());
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
