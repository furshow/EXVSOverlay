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
    FramePacerConfig c; c.enabled = true; c.time_sync = true; c.max_us = 1000; c.catch_up = true;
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

    // sub-frame sync nudge: -167 us -> 60.6 Hz, +167 us -> 59.4 Hz, stale (0.3 s) -> 60
    fp_set_extra_us(0);
    { double avg2, w2; int i;
      fp_feed_phase_us(-500); check(fp_phase_us() == -167, "nudge clamped to -167 us");
      fp_wait(); double t0 = now_ms(); for (i = 0; i < 120; i++) { fp_feed_phase_us(-167); fp_wait(); } avg2 = (now_ms() - t0) / 120;
      printf("  nudge -167 us: avg %.4f ms\n", avg2);
      check(fabs(avg2 - (1000.0 / 60 - 0.167)) < 0.03, "nudge -167 us: frames 16.50 ms (60.6 Hz)");
      fp_wait(); t0 = now_ms(); for (i = 0; i < 120; i++) { fp_feed_phase_us(167); fp_wait(); } avg2 = (now_ms() - t0) / 120;
      printf("  nudge +167 us: avg %.4f ms\n", avg2);
      check(fabs(avg2 - (1000.0 / 60 + 0.167)) < 0.03, "nudge +167 us: frames 16.83 ms (59.4 Hz)");
      Sleep(300); check(fp_phase_us() == 0, "no feed for 0.3 s: no nudge"); (void)w2; }
    fp_set_extra_us(-1);

    // late frame start: fp_wait (the loader's wait, before the Present) returns at once; the wait is after the
    // "Present"; frames still start every 16.667 ms; input (frame start) to present (fp_wait) = the work only
    fp_set_late_start(true);
    fp_wait(); fp_after_present();
    {
        const int n = 300; const double work = 4.0;
        double t0 = now_ms(), last = t0, worst = 0, pre_max = 0, in2pre = 0;
        for (int i = 0; i < n; i++) {
            const double start = now_ms();
            { double s0 = now_ms(); while (now_ms() - s0 < work) {} }   // the frame's work (pad read at its start)
            const double a = now_ms(); fp_wait(); const double pre = now_ms() - a;   // the loader's hook
            if (pre > pre_max) pre_max = pre;
            in2pre += now_ms() - start;                                              // = input to present
            fp_after_present();                                                       // overlay's hook after Present
            const double t = now_ms(), d = t - last; last = t;
            if (fabs(d - 1000.0 / 60) > worst) worst = fabs(d - 1000.0 / 60);
        }
        const double avg = (last - t0) / n;
        printf("  late start, 300 frames with 4 ms of work: avg %.4f ms, worst %.3f, wait before Present max %.3f ms, input->present %.2f ms\n",
               avg, worst, pre_max, in2pre / n);
        check(fabs(avg - 1000.0 / 60) < 0.02 && worst < 1.0, "late start: still 60.000 Hz, every frame within 1 ms");
        check(pre_max < 0.2, "late start: no wait before the Present");
        check(in2pre / n < 4.6, "late start: input to present ~ the work (4 ms), not 16.7");
    }
    // a Present without the call after it (overlay hook missing): back to the wait before the Present
    fp_wait(); { double t = now_ms(); fp_wait(); double d = now_ms() - t;
        printf("  two loader waits without the call after the Present: second waited %.2f ms\n", d);
        check(d > 10, "missing call after a Present: back to waiting before the Present"); }
    check(strstr(fp_status(), "late frame start OFF") != nullptr, "status says late frame start went off");
    { double t = now_ms(); fp_after_present(); check(now_ms() - t < 0.2, "after that, the call after the Present does nothing"); }

    printf("status: %s\n", fp_status());
    // catch-up: 6 s at 2 inputs in hand (the usual), then 4 frames behind; what is won back lowers the inputs in hand
    fp_set_late_start(false); fp_set_extra_us(0);
    {
        fp_wait();
        for (int i = 0; i < 360; i++) { fp_feed_hand(2, 4); fp_wait(); }
        check(fp_catch_up_us() == 0, "6 s at the usual inputs in hand: no catch-up");
        for (int i = 0; i < 70; i++) { fp_feed_hand(6, 4); fp_wait(); }   // the rivals' delay moved: more in hand, no hitch here
        check(fp_catch_up_us() == 0, "4 more inputs in hand but no long frame here: no catch-up");
        Sleep(60); fp_wait();                                              // a hitch here (60 ms frame)
        double behind = 4, won = 0, first_ms = 0, max_us = 0; int short_frames = 0;
        double last = now_ms();
        for (int i = 0; i < 180; i++) {
            fp_feed_hand(2 + (int)(behind - won + 0.5), 4);
            if (fp_catch_up_us() > max_us) max_us = fp_catch_up_us();
            fp_wait();
            const double t = now_ms(), d = t - last; last = t;
            if (d < 16.0) { short_frames++; if (!first_ms) first_ms = d; }
            won += (1000.0 / 60 - d) / (1000.0 / 60);
        }
        printf("  4 behind: %d shorter frames (first %.2f ms, most -%.0f us), %.2f frames won back, now -%d us\n", short_frames, first_ms, max_us, won, fp_catch_up_us());
        check(max_us > 4100 && max_us <= 4170 && first_ms > 12.3 && first_ms < 12.8, "frames 25% shorter at most (12.5 ms)");
        check(won > 3.0 && won < 4.6 && fp_catch_up_us() == 0, "about the 4 frames won back, then 60 Hz again");
        for (int i = 0; i < 30; i++) { fp_feed_hand(9, 6); fp_wait(); }
        check(fp_catch_up_us() == 0, "the delay changed: the usual is measured again first (no catch-up for 5 s)");
        for (int i = 0; i < 330; i++) { fp_feed_hand(6, 6); fp_wait(); }
        Sleep(60); fp_wait();   // a hitch
        double t0 = now_ms(); int n = 0;
        for (int i = 0; i < 150; i++) { fp_feed_hand(26, 6); fp_wait(); n++; }   // 20 behind and nothing changes
        const double won2 = (n * 1000.0 / 60 - (now_ms() - t0)) / (1000.0 / 60);
        printf("  20 behind, stuck: %.2f frames won in 2.5 s, now -%d us\n", won2, fp_catch_up_us());
        check(won2 > 10.5 && won2 < 13.5 && fp_catch_up_us() == 0, "at most catch_up_max (12) frames in one go, then a pause");
        for (int i = 0; i < 30; i++) { fp_feed_hand(1, 6); }
        check(fp_catch_up_us() == 0, "never with fewer than 2 inputs in hand");
        const FpCatchUp st = fp_catch_up_stats();
        check(st.episodes == 2, "2 catch-ups counted");
    }
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
