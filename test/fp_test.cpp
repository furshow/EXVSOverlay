// Test of the frame pacer: finds and patches the loader's limiter call in a copy of bngrw.dll mapped as an image;
// rhythm of fp_wait (60.000 Hz on average, small jitter); no catch-up after a long frame; time sync's extra wait
// (frames in hand short -> longer frames, capped; stale feed -> none; override); another module -> not found.
//   fp_test.exe <bngrw.dll> <any other dll/exe>
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/fp_test.exe test/fp_test.cpp src/framepacer.cpp
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "framepacer.h"
#include "netdelay.h"
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  log: "); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }
static double now_ms(void) { static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f); LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart * 1000.0 / f.QuadPart; }

// n frames of fp_wait (with `work_ms` of "game" before each): average period and worst deviation from it
static void run(int n, double work_ms, double *avg, double *worst, int feed = -1) {  // feed >= 0: frames in hand each frame
    fp_wait();
    double t0 = now_ms(), last = t0, w = 0;
    for (int i = 0; i < n; i++) {
        if (feed >= 0) fp_feed_in_hand(feed);
        if (work_ms > 0) { double s = now_ms(); while (now_ms() - s < work_ms) {} }
        fp_wait();
        double t = now_ms(), d = t - last; last = t;
        if (fabs(d - 1000.0 / 60) > w) w = fabs(d - 1000.0 / 60);
    }
    *avg = (last - t0) / n; *worst = w;
}

int main(int argc, char **argv) {
    if (argc < 3) { printf("fp_test <bngrw.dll> <other module>\n"); return 1; }
    uint8_t *other = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[2], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    FramePacerConfig c; c.enabled = true; c.time_sync = true; c.max_us = 1000;
    check(other && fp_apply_ex(other, c) == ND_MISMATCH, "another module: limiter not found, off");
    FramePacerConfig off;
    check(fp_apply_ex(nullptr, off) == ND_OFF, "disabled: off");

    uint8_t *b = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!b) { printf("can't map %s\n", argv[1]); return 1; }
    uint8_t before[5]; memcpy(before, b + 0x69FCD, 5);
    check(fp_apply_ex(b, c) == ND_ON, "bngrw.dll: limiter call found and patched");
    uint8_t *site = b + 0x69FCD;
    uint8_t *stub = site + 5 + *(int32_t *)(site + 1);
    check(before[0] == 0xE8 && site[0] == 0xE8 && stub[0] == 0xFF && stub[1] == 0x25 && *(void **)(stub + 6) == (void *)fp_wait,
          "the call at bngrw+0x69FCD -> stub -> fp_wait (the rest of the loader's Present hook unchanged)");

    double avg, worst;
    run(300, 4.0, &avg, &worst);
    printf("  300 frames with 4 ms of work: avg %.4f ms, worst deviation %.3f ms\n", avg, worst);
    check(fabs(avg - 1000.0 / 60) < 0.02, "60.000 Hz on average (16.667 ms +- 0.02)");
    check(worst < 1.0, "every frame within 1 ms of 16.667");

    // a 50 ms frame (load / rollback): no burst of short frames afterwards
    fp_wait(); { double s = now_ms(); while (now_ms() - s < 50) {} }
    fp_wait();
    double t = now_ms(); fp_wait(); double d1 = now_ms() - t;
    t = now_ms(); fp_wait(); double d2 = now_ms() - t;
    printf("  after a 50 ms frame: next frames %.2f / %.2f ms\n", d1, d2);
    check(d1 > 16.0 && d2 > 16.0, "after a long frame: starts again from then, no catch-up burst");

    // time sync: rivals' inputs short (0 in hand) -> longer frames, at most +1 ms
    for (int i = 0; i < 200; i++) fp_feed_in_hand(0);
    const int ex = fp_extra_us();
    run(60, 2.0, &avg, &worst, 0);
    printf("  time sync, 0 frames in hand: extra %d us, avg %.4f ms\n", ex, avg);
    check(ex > 900 && ex <= 1000 && avg > 17.5 && avg < 17.8, "0 frames in hand: +~1 ms a frame (capped)");
    for (int i = 0; i < 200; i++) fp_feed_in_hand(2);
    check(fp_extra_us() == 0, "2 frames in hand: no extra wait");
    for (int i = 0; i < 200; i++) fp_feed_in_hand(0);
    Sleep(300);
    check(fp_extra_us() == 0, "no battle step for 0.3 s (battle over): no extra wait");
    fp_set_extra_us(500);
    check(fp_extra_us() == 500, "override (rollback / tests): 500 us");
    fp_set_extra_us(-1);
    check(fp_extra_us() == 0, "override cleared");

    printf("status: %s\n", fp_status());
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
