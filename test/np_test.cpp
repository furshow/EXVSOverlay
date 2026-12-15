// Test of the delay from ping: the formula; the hook on a copy of the game exe mapped as an image (call site
// rewritten, the stub runs our step and then the game's real local-input step on a fake PadSync); pings over UDP
// loopback through this exe's own sendto / recvfrom imports giving the RTT; pings from before the battle frames move
// (+1 s) ignored; raises at battle start, cap, offline, LAN / In Store (+0xC4 lock); lowers after 10 s when the ping allows it, with
// a floor after frames froze. Takes ~45 s (real time). "ultra" mode: delay 1 at a LAN ping with the rescue (~50 s).
//   np_test.exe <vsac29_Release.exe>
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/np_test.exe test/np_test.cpp src/netping.cpp src/netreport.cpp src/framepacer.cpp src/nettrace.cpp -lws2_32 -lwinhttp
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "netping.h"
#include "netdelay.h"
#include "netreport.h"
static char g_dir[MAX_PATH];
const char *ov_dir(void) { return g_dir; }
const char *ov_cfg_dir(void) { return g_dir; }
static NrItem g_rep[16]; static int g_rep_n, g_rep_calls;
static void on_report(const NrItem *it, int n) { g_rep_calls++; g_rep_n = n; memcpy(g_rep, it, sizeof(NrItem) * (n < 16 ? n : 16)); }
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  log: "); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int bad;
static int g_to;   // the short wait rescue's timeouts in the asked window (ultra mode)
static int test_timeouts(long long) { return g_to; }
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }

static const uint32_t L = 0x56e670f6;
static int ping(uint8_t *o, uint64_t counter, bool request) {
    memset(o, 0, 24); o[0] = 0xC1; o[1] = 5; o[2] = 1; memcpy(o + 4, &L, 4); memcpy(o + 8, &counter, 8); o[16] = request; return 24;
}
static int input(uint8_t *o, uint32_t seq) {
    memset(o, 0, 28); o[0] = 0xC4; memcpy(o + 4, &seq, 4); uint16_t len = 8; memcpy(o + 12, &len, 2); memcpy(o + 16, &L, 4); return 28;
}

struct Node { Node *next; };
struct FakePad { uint8_t b[0xC8]; };
static uint32_t &u32(FakePad &p, int off) { return *(uint32_t *)(p.b + off); }

int main(int argc, char **argv) {
    check(np_frames_for(17, 17, 8) == 2, "LAN (pong 1 frame later, 17 ms): 2 frames (the game starts at 4-5)");
    check(np_frames_for(17, 83, 8) == 4, "LAN with a spike to 83 ms p90: 4 (seen in a test, must not raise from 5)");
    check(np_frames_for(90, 100, 8) == 4, "100 ms: 1 + ceil((41.7+8)/16.7) = 4");
    check(np_frames_for(184, 200, 8) == 7, "200 ms (mobile data via the relay): 7");
    check(np_frames_jit(17, 17, 18, 8, 100) == 2, "jitter: steady LAN (p95 18) stays at 2");
    check(np_frames_jit(40, 60, 120, 8, 100) == 5 && np_frames_for(40, 60, 8) == 3, "jitter: spiky Wi-Fi (p50 40 / p95 120) 3 -> 5");
    check(np_frames_jit(40, 60, 400, 8, 100) == 5, "jitter: at most 33 ms more");
    check(np_frames_jit(40, 60, 120, 8, 0) == 3, "jitter: net_delay_jitter=0 is the old formula");
    if (argc < 2) { printf("need the exe\n"); return 1; }
    uint8_t *exe = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!exe) { printf("can't map the exe (%lu)\n", GetLastError()); return 1; }
    uint8_t site0[5]; memcpy(site0, exe + 0xDD5E03, 5);

    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    NetPingConfig off;
    check(np_apply_ex((uint8_t *)GetModuleHandleW(NULL), exe, off) == ND_OFF && memcmp(site0, exe + 0xDD5E03, 5) == 0, "disabled: nothing hooked");
    const bool fixed = argc > 2 && strcmp(argv[2], "fixed") == 0;   // np_test.exe <exe> fixed: the minimum delay (~20 s)
    const bool ultra = argc > 2 && strcmp(argv[2], "ultra") == 0;   // np_test.exe <exe> ultra: delay 1 (~45 s)
    const bool phase = argc > 2 && strcmp(argv[2], "phase") == 0;   // np_test.exe <exe> phase: sub-frame sync (~15 s)
    NetPingConfig c; c.enabled = true; c.max = 6; c.extra_ms = 8; if (fixed) { c.fixed = 7; c.max = 9; c.ultra_ms = 26; } if (ultra) c.ultra_ms = 26; if (phase) c.subframe = true;
    check(np_apply_ex((uint8_t *)GetModuleHandleW(NULL), exe, c) == ND_ON, "applies on this exe");
    uint8_t *site = exe + 0xDD5E03;
    uint8_t *stub = site + 5 + *(int32_t *)(site + 1);
    check(site[0] == 0xE8 && stub != exe + 0x32F780 && *(uint8_t **)(stub + 40) == exe + 0x32F780,
          "call site -> our stub -> the game's local-input step");

    // fake PadSync, enough for the game's step 0x32F780: no remotes in its list, frame 100, local input frame 100
    static FakePad pad; static Node head; head.next = &head; static uint32_t frame = 100;
    u32(pad, 4) = 4; *(uint32_t **)(pad.b + 8) = &frame; u32(pad, 0x10) = 100; *(Node **)(pad.b + 0x20) = &head;
    *(uint64_t *)(pad.b + 0x28) = 2;
    void *holder = &pad;
    auto step = (void (*)(void **))stub;
    step((void **)&holder);
    check(u32(pad, 0x10) == 101 && u32(pad, 4) == 4, "stub ran the game's step (local input frame 101), no ping yet: delay stays 4");

    // pings a -> b with ~150 ms round trip, a battle input each time so b counts as the rival
    static SOCKET a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    static sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    static sockaddr_in sb = sa; sa.sin_port = htons(48791); sb.sin_port = htons(48792);
    bind(a, (sockaddr *)&sa, sizeof(sa)); bind(b, (sockaddr *)&sb, sizeof(sb));
    static uint64_t k = 0;
    auto pings = [](int count, int rtt_ms) {   // count pings a -> b answered after rtt_ms, each with a battle input
        uint8_t d[64]; char rx[256]; sockaddr_in from; int fl;
        for (int i = 0; i < count; i++) {
            k++;
            int n = input(d, (uint32_t)k); n += ping(d + n, k, true);
            sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));
            fl = sizeof(from); recvfrom(b, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            if (rtt_ms) Sleep(rtt_ms);
            n = ping(d, k, false);
            sendto(b, (const char *)d, n, 0, (sockaddr *)&sa, sizeof(sa));
            fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
        }
    };
    if (fixed) {   // net_delay_fixed=7, max 9: never under 7, above it as usual
        auto fresh = [&](FakePad &p, uint32_t d) { p = pad; u32(p, 4) = d; p.b[0xC4] = 0; holder = &p; step((void **)&holder); frame++; step((void **)&holder); };
        static FakePad f1, f2, f3, f4, off1;
        fresh(f1, 4);
        check(u32(f1, 4) == 7, "minimum: 4 -> 7 when the battle frames move, no ping needed");
        u32(f1, 4) = 5; frame++; step((void **)&holder);
        check(u32(f1, 4) == 7, "minimum: the game's ramp lowered it to 5, back to 7");
        u32(f1, 4) = 8; frame++; step((void **)&holder);
        check(u32(f1, 4) == 8, "minimum: the game's ramp raised it to 8 (late inputs), left there");
        u32(f1, 4) = 4; f1.b[0xC4] = 1; frame++; step((void **)&holder);
        check(u32(f1, 4) == 7, "minimum: LAN / In Store battle (game's raise locked, +0xC4 set): 7 too");
        fresh(f2, 9);
        for (int i = 0; i < 700; i++) { pings(1, 0); frame++; step((void **)&holder); Sleep(10); }
        check(u32(f2, 4) == 7, "minimum: LAN pings bring 9 down to 7 and not under");
        {   // what we tell the rivals, and a rival that asks for 9
            uint8_t d[64]; char rx[256]; sockaddr_in from; int fl = sizeof(from);
            k++; int n = input(d, (uint32_t)k); n += ping(d + n, k, true);
            sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));
            int r = recvfrom(b, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            check(r == 52 && (uint8_t)rx[28 + 17] == 'X' && rx[28 + 20] == 7, "minimum: the ping asks 2, the rivals are told 7");
            auto raw_sendto = (int (WSAAPI *)(SOCKET, const char *, int, int, const sockaddr *, int))GetProcAddress(GetModuleHandleA("ws2_32.dll"), "sendto");
            fresh(f3, 4);
            Sleep(1100); pings(12, 5);
            uint8_t ans[24]; ping(ans, k, false);
            ans[17] = 'X'; ans[18] = 'D'; ans[19] = 1; ans[20] = 9; ans[21] = 0; ans[22] = 0;
            uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ ans[i]) * 31 + 7); ans[23] = x;
            raw_sendto(b, (const char *)ans, 24, 0, (sockaddr *)&sa, sizeof(sa));
            fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            for (int i = 0; i < 40; i++) { frame++; step((void **)&holder); Sleep(10); }
            check(u32(f3, 4) == 9, "minimum: a rival asks 9 -> raised to 9");
        }
        Sleep(2100);   // the rival's ask is old now
        fresh(f4, 4);
        Sleep(1100); pings(12, 230);
        int f = 0, pe = 0; double p5, p9; np_target(&f, &p5, &p9, &pe);
        for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
        printf("  far ping: p50 %.0f ms asks %d, delay %u\n", p5, f, u32(f4, 4));
        check(f >= 8 && u32(f4, 4) == (uint32_t)(f < 9 ? f : 9), "minimum: a far ping raises it over 7 (up to net_delay_max)");
        off1 = pad; u32(off1, 4) = 4; *(uint64_t *)(off1.b + 0x28) = 1; holder = &off1;
        for (int i = 0; i < 5; i++) { frame++; step((void **)&holder); }
        check(u32(off1, 4) == 4, "minimum: offline (no rival PC) not touched");
        printf("status: %s\n", np_status());
        printf("%s\n", bad ? "FAILED" : "ALL PASS");
        return bad;
    }
    if (phase) {   // the rival's overlay is played by socket b through ws2_32's own sendto / recvfrom (not hooked)
        HMODULE ws = GetModuleHandleA("ws2_32.dll");
        auto raw_send = (int (WSAAPI *)(SOCKET, const char *, int, int, const sockaddr *, int))GetProcAddress(ws, "sendto");
        auto raw_recv = (int (WSAAPI *)(SOCKET, char *, int, int, sockaddr *, int *))GetProcAddress(ws, "recvfrom");
        static FakePad pp; pp = pad; u32(pp, 4) = 3; holder = &pp;
        LARGE_INTEGER fq; QueryPerformanceFrequency(&fq);
        auto qnow = []() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; };
        LONGLONG t_frame = qnow();
        auto our_clock = [&](LONGLONG t) { double fr = (t - t_frame) * 60.0 / fq.QuadPart; if (fr > 0.999) fr = 0.999; return frame + fr; };
        uint8_t last_out[64] = {}; int sent_v1_cap = 0, sent_v2 = 0;
        // one frame: our step, a ping a -> b (hooked: our bytes), b answers with the rival's bytes from a clock `lag` frames behind ours
        auto frame_go = [&](double lag, int mode /* 0 old overlay, 1 v1 + reads v2, 2 v2 */, double their_d) {
            frame++; step((void **)&holder); t_frame = qnow();
            uint8_t d[64]; static uint64_t kk = 1000; kk++;
            int n = input(d, (uint32_t)kk); n += ping(d + n, kk, true);
            sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));
            char rx[256]; sockaddr_in from; int fl = sizeof(from);
            int r = raw_recv(b, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            if (r >= 52) { memcpy(last_out, rx + 28, 24); if (last_out[18] == 'D' && (last_out[21] & 2)) sent_v1_cap++; if (last_out[18] == 2) sent_v2++; }
            uint8_t o[24]; ping(o, kk, false);
            if (mode == 1) { o[17] = 'X'; o[18] = 'D'; o[19] = 1; o[20] = 3; o[21] = 2; o[22] = 0; uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ o[i]) * 31 + 7); o[23] = x; }
            if (mode == 2) {
                const double rc = our_clock(qnow()) - lag; const uint32_t f = (uint32_t)rc;
                o[17] = 'X'; o[18] = 2; o[19] = 3; o[20] = (uint8_t)f; o[21] = (uint8_t)((rc - f) * 256); o[22] = (uint8_t)(int8_t)(int)(their_d * 16);
                uint8_t x = 0x5A; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ o[i]) * 29 + 11); o[23] = x;
            }
            raw_send(b, (const char *)o, 24, 0, (sockaddr *)&sa, sizeof(sa));
            fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);   // hooked: reads the rival's bytes
            while ((qnow() - t_frame) * 1000.0 / fq.QuadPart < 16.0) YieldProcessor();
        };
        for (int i = 0; i < 30; i++) frame_go(0, 0, 0);
        double th; int np_ = 0;
        check(last_out[17] == 'X' && last_out[18] == 'D' && sent_v1_cap > 20, "old-overlay rival: our pings stay v1 (and say we read v2)");
        check(!np_phase(&th, &np_), "old-overlay rival: no clock offset");
        for (int i = 0; i < 10; i++) frame_go(0, 1, 0);
        sent_v2 = 0;
        for (int i = 0; i < 150; i++) frame_go(0.5, 2, -0.5);   // rival half a frame behind: it measures D = -0.5 + trip
        const int dq = (int8_t)last_out[22];
        printf("  our v2 ping: frame byte %u (ours %u), D sent %d/16 frame\n", last_out[20], (uint8_t)frame, dq);
        check(sent_v2 > 100 && last_out[18] == 2, "rival reads v2: our pings are v2");
        check(dq >= 6 && dq <= 10, "the D we report is ~+0.5 frame (8/16): its clock was half a frame behind ours");
        check(np_phase(&th, &np_) && np_ == 1 && th > 0.42 && th < 0.58, "offset to the rival ~ +0.5 frame (this PC ahead)");
        printf("  offset %+.3f frames, nudge %+d us\n", th, np_phase_us());
        check(np_phase_us() > 55 && np_phase_us() < 80, "nudge: ~+69 us a frame (longer frames, ~2 s to close)");
        for (int i = 0; i < 150; i++) frame_go(-0.5, 2, 0.5);
        check(np_phase(&th, &np_) && th < -0.42 && th > -0.58 && np_phase_us() < -55, "rival half a frame ahead: offset -0.5, shorter frames");
        for (int i = 0; i < 150; i++) frame_go(3.0, 2, -3.0);
        check(np_phase_us() == 167, "3 frames apart: nudge capped at +167 us (59.4 Hz)");
        for (int i = 0; i < 150; i++) frame_go(0.01, 2, -0.01);
        check(np_phase_us() == 0, "0.01 frame apart: inside the dead band, no nudge");
        printf("%s\n", bad ? "FAILED" : "ALL PASS");
        return bad;
    }
    if (ultra) {   // LAN-like pings (loopback), the short wait rescue stood in by g_to
        np_set_rescue_probe(test_timeouts);
        static FakePad pu; pu = pad; u32(pu, 4) = 2; holder = &pu;
        frame++; step((void **)&holder);   // frames start moving at delay 2
        auto run = [&](int ms) { for (int t = 0; t < ms; t += 50) { pings(1, 0); frame++; step((void **)&holder); Sleep(50); } };
        run(10000);
        check(u32(pu, 4) == 2, "first 10 s: stays at 2 (start never goes below 3 by itself, 2 -> 1 not in the start)");
        g_to = 1; run(6000);
        check(u32(pu, 4) == 2, "15 s steady at 2, but a rescue timed out in the last 10 s: stays at 2");
        g_to = 0; run(1000);
        check(u32(pu, 4) == 1, "15 s steady, low ping, no rescue timeout: 2 -> 1");
        run(2000);
        check(u32(pu, 4) == 1, "stays at 1 while the ping asks for 2 or less (the normal raise doesn't take it back)");
        g_to = 2; run(200);
        check(u32(pu, 4) == 2, "2 rescues timed out within 10 s: 1 -> 2");
        g_to = 0; run(16000);
        check(u32(pu, 4) == 2, "not again within 30 s of leaving");
        run(15000);
        check(u32(pu, 4) == 1, "after 30 s, steady again: 2 -> 1");
        u32(pu, 4) = 3; run(200);
        check(u32(pu, 4) >= 2, "the game's ramp moved it: not held at 1");
        printf("status: %s\n", np_status());
        printf("%s\n", bad ? "FAILED" : "ALL PASS");
        return bad;
    }
    pings(12, 150);
    int f = 0, peers = 0; double p50 = 0, p90 = 0;
    bool got = np_target(&f, &p50, &p90, &peers);
    printf("  measured: p50 %.1f p90 %.1f ms -> %d frames, %d peer(s)\n", p50, p90, f, peers);
    check(got && peers == 1 && p50 >= 140 && p50 < 200 && f >= 5, "RTT from the pings: ~150 ms -> 5+ frames, 1 rival");
    NpLink lk[4]; int nl = np_links(lk, 4);
    printf("  connection bar: %d link(s), p50 %.1f p90 %.1f lost %.0f%% n %d\n", nl, nl ? lk[0].p50 : 0, nl ? lk[0].p90 : 0, nl ? lk[0].loss * 100 : 0, nl ? lk[0].n : 0);
    check(nl == 1 && lk[0].p50 >= 140 && lk[0].p50 < 200 && lk[0].p90 >= lk[0].p50 && lk[0].loss < 0.01f && lk[0].n >= 5,
          "connection bar: one rival, its ping of the last 5 s, nothing lost");

    // a new battle (other PadSync): the pings above were before it; raises one per frame up to min(target, max 6)
    static FakePad pad2; pad2 = pad; u32(pad2, 4) = 4; holder = &pad2;
    for (int i = 0; i < 5; i++) step((void **)&holder);
    check(u32(pad2, 4) == 4, "still loading (battle frame not moving): untouched");
    frame++; step((void **)&holder);   // the battle frames start moving
    Sleep(1100);
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    int f2; double q50, q90; int pe2;
    check(u32(pad2, 4) == 4 && !np_target(&f2, &q50, &q90, &pe2), "pings sent before the frames moved (+1 s) don't count: untouched");
    pings(12, 150);
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    check(u32(pad2, 4) == (uint32_t)(f < 6 ? f : 6), "battle start: raised to the target, capped at max 6");
    static FakePad pad3; pad3 = pad; u32(pad3, 4) = 4; *(uint64_t *)(pad3.b + 0x28) = 1; holder = &pad3;
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    check(u32(pad3, 4) == 4, "offline (one peer): untouched");
    // LAN / In Store: the battle setup sets +0xC4 (the game's own raise locked); this raises it all the same
    static FakePad pad4; pad4 = pad; u32(pad4, 4) = 4; pad4.b[0xC4] = 1; holder = &pad4;
    step((void **)&holder); frame++; step((void **)&holder); Sleep(1100); pings(12, 150);
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    check(u32(pad4, 4) == (uint32_t)(f < 6 ? f : 6), "LAN / In Store battle (game's raise locked, +0xC4 set): raised to the target too");
    // the game's ramp lowered pad2 below the target: only raise again if the ping asks for 2 more
    static FakePad pad5; pad5 = pad; u32(pad5, 4) = 4; holder = &pad5;   // same battle all along
    step((void **)&holder); frame++; step((void **)&holder); Sleep(1100); pings(12, 150);   // registered, then frames move
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    const uint32_t top = u32(pad5, 4);
    u32(pad5, 4) = top - 1;   // what PadDelayDec does
    for (int i = 0; i < 10; i++) { frame++; step((void **)&holder); }
    check(top == 6 && u32(pad5, 4) == 5, "after the ramp lowered it (6 -> 5): not raised back for 1 frame of difference");

    // lowering: a battle that starts at 6 (the game's own ramp), LAN pings (target 2): in the first 10 s it goes down
    // one a second (from 1.5 s in) to net_delay_min 2 and stays there; frozen frames right after a lowering set a floor
    static FakePad pad6; pad6 = pad; u32(pad6, 4) = 6; holder = &pad6;
    frame++; step((void **)&holder);
    const DWORD t0 = GetTickCount();
    uint32_t at1 = 0, at3 = 0, at9 = 0;
    while (GetTickCount() - t0 < 21000) {
        pings(1, 0); frame++; step((void **)&holder); Sleep(10);
        if (!at1 && GetTickCount() - t0 >= 1000) at1 = u32(pad6, 4);
        if (!at3 && GetTickCount() - t0 >= 3000) at3 = u32(pad6, 4);
        if (!at9 && GetTickCount() - t0 >= 9000) at9 = u32(pad6, 4);
    }
    printf("  lowering: at 1 s %u, at 3 s %u, at 9 s %u, at 21 s %u\n", at1, at3, at9, u32(pad6, 4));
    check(at1 == 6 && at3 >= 4 && at3 <= 5 && at9 == 3 && u32(pad6, 4) == 2,
          "LAN ping: battle start goes down one a second (not before 1.5 s) to 3, then to 2 after 15 s of steady ping");
    static FakePad pad7; pad7 = pad; u32(pad7, 4) = 6; holder = &pad7;
    frame++; step((void **)&holder);
    const DWORD t1 = GetTickCount();
    while (u32(pad7, 4) == 6 && GetTickCount() - t1 < 12000) { pings(1, 0); frame++; step((void **)&holder); Sleep(10); }
    for (int i = 0; i < 5; i++) step((void **)&holder);   // frames freeze right after the lowering
    const DWORD t2 = GetTickCount();
    while (GetTickCount() - t2 < 6500) { pings(1, 0); frame++; step((void **)&holder); Sleep(10); }
    check(u32(pad7, 4) == 5, "frozen frames right after 6 -> 5: no further lowering in that battle");

    // hold: the game's ramp raises 6 -> 7 a second in; LAN pings would lower it at 10 s, the hold waits until 11 s
    static FakePad pad8; pad8 = pad; u32(pad8, 4) = 6; holder = &pad8;
    step((void **)&holder); frame++; step((void **)&holder);
    const DWORD t3 = GetTickCount();
    uint32_t at105 = 0;
    bool raised = false;
    while (GetTickCount() - t3 < 12500) {
        pings(1, 0); frame++;
        if (!raised && GetTickCount() - t3 >= 1000) { u32(pad8, 4) = 7; raised = true; }   // what PadDelayInc does
        step((void **)&holder); Sleep(10);
        if (!at105 && GetTickCount() - t3 >= 10500) at105 = u32(pad8, 4);
    }
    printf("  hold: at 10.5 s %u, at 12.5 s %u\n", at105, u32(pad8, 4));
    check(at105 == 7 && u32(pad8, 4) == 6, "hold: no lowering within 10 s of the game's raise, then 7 -> 6");

    // agreed delay: a battle at 4 on LAN, max 6 for this test
    np_set_report(on_report, 1500);
    static FakePad pad9; pad9 = pad; u32(pad9, 4) = 4; holder = &pad9;
    frame++; step((void **)&holder);
    for (int i = 0; i < 200; i++) { pings(1, 0); frame++; step((void **)&holder); Sleep(10); }   // ~2 s: the ping is known
    {   // this PC's pings now carry what it asks for (LAN: 2)
        uint8_t d[64]; char rx[256]; sockaddr_in from; int fl = sizeof(from);
        k++; int n = input(d, (uint32_t)k); n += ping(d + n, k, true);
        sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));
        int r = recvfrom(b, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
        const uint8_t *pg = (const uint8_t *)rx + 28;
        check(r == 52 && pg[0] == 0xC1 && pg[17] == 'X' && pg[18] == 'D' && pg[19] == 1 && pg[20] == 2,
              "agreed: this PC's pings carry the delay it asks for (2) in the bytes the game doesn't read");
        check(memcmp(rx, d, 28) == 0 && memcmp(rx + 28, d + 28, 17) == 0, "agreed: the rest of the datagram is the game's, byte for byte");
        // answer the ping like a rival with the overlay that asks for 5 (raw sendto: our hook would stamp our own value)
        static auto raw_sendto = (int (WSAAPI *)(SOCKET, const char *, int, int, const sockaddr *, int))GetProcAddress(GetModuleHandleA("ws2_32.dll"), "sendto");
        uint8_t ans[24]; ping(ans, k, false);
        ans[17] = 'X'; ans[18] = 'D'; ans[19] = 1; ans[20] = 5; ans[21] = 0; ans[22] = 0;
        uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ ans[i]) * 31 + 7); ans[23] = x;
        raw_sendto(b, (const char *)ans, 24, 0, (sockaddr *)&sa, sizeof(sa));
        fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
        int riv = 0;
        check(np_peers_want(&riv) == 5 && riv >= 1, "agreed: the rival's ask (5) is read from its answer");   // (on loopback the other socket hears our 2 too)
        uint8_t bad_ans[24]; memcpy(bad_ans, ans, 24); bad_ans[23] ^= 1; bad_ans[20] = 9;   // random stack bytes: wrong checksum
        raw_sendto(b, (const char *)bad_ans, 24, 0, (sockaddr *)&sa, sizeof(sa));
        fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
        check(np_peers_want(&riv) == 5, "agreed: bytes with a wrong checksum (the game's stack junk) are ignored");
    }
    for (int i = 0; i < 30; i++) { frame++; step((void **)&holder); Sleep(10); }
    check(u32(pad9, 4) == 5, "agreed: LAN ping asks 2, the rival asks 5 -> raised to 5 at the battle start");
    Sleep(2100);   // the rival's ask is older than 2 s: no longer counts, the start lowering takes it back down
    for (int i = 0; i < 300; i++) { pings(1, 0); frame++; step((void **)&holder); Sleep(10); }
    check(np_peers_want(nullptr) < 5, "agreed: an ask older than 2 s doesn't count");
    check(g_rep_calls == 1 && g_rep_n >= 1 && g_rep[0].n >= 20 && g_rep[0].p50 < 50, "path report: once per battle, the rival's ping of the battle so far");
    {
        char js[512]; NrItem it{ 0x0100007f, htons(48001), 150.0f, 162.5f, 40 };
        nr_json(js, sizeof(js), "PAB\"C1-2", &it, 1);
        check(!strcmp(js, "{\"serial\":\"PABC1-2\",\"rivals\":[{\"ip\":\"127.0.0.1\",\"port\":48001,\"p50\":150.0,\"p90\":162.5,\"n\":40}]}"),
              "path report: the JSON body (serial cleaned)");
        printf("  %s\n", js);
    }

    printf("status: %s\n", np_status());
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
