// netv6 between two processes on this PC: each one is a "game" with a UDP socket on 127.0.0.1, both with the
// overlay's IPv6 path on ::1. They send inputs + marked pings like a battle; the rival's datagrams must arrive
// exactly as sent and from its IPv4 address, first over IPv4, then over IPv6, and over IPv4 again when the IPv6 path
// stops answering.
//   nv6_test.exe            (runs both: A here, B as a child process)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mmsystem.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "netv6.h"

static char g_dir[MAX_PATH] = ".\\";
const char *ov_dir(void) { return g_dir; }
static char g_who = 'A';
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  %c log: ", g_who); vprintf(fmt, ap); va_end(ap); printf("\n"); fflush(stdout); }

static int bad;
static void check(bool ok, const char *what) { printf("%c %s %s\n", g_who, ok ? "PASS" : "FAIL", what); fflush(stdout); if (!ok) bad++; }

static int datagram(uint8_t *o, uint32_t seq) {   // an input (C4, channel 0, 8 bytes) + a ping with the overlay's mark
    memset(o, 0, 52);
    o[0] = 0xC4; memcpy(o + 4, &seq, 4); uint16_t len = 8; memcpy(o + 12, &len, 2); memcpy(o + 20, &seq, 4); o[24] = 0x5A;
    uint8_t *c = o + 28; c[0] = 0xC1; c[1] = 5; memcpy(c + 8, &seq, 4);
    c[17] = 'X'; c[18] = 'D'; c[19] = 1; c[20] = 3; c[21] = 0; c[22] = 0;
    uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ c[i]) * 31 + 7); c[23] = x;
    return 52;
}

static int run(uint16_t me, uint16_t other, bool child) {
    NetV6Config cfg; cfg.enabled = true; strcpy(cfg.force_addr, "::1");
    check(nv6_apply((uint8_t *)GetModuleHandleW(NULL), cfg), "applies");
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(me);
    bind(s, (sockaddr *)&a, sizeof(a));
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(other); to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const DWORD t0 = GetTickCount();
    uint32_t seq = 0, got = 0, got_late = 0, wrong = 0, last = 0; bool order = true;
    int up_at = -1, down_at = -1, path_up = -1, path_before = nv6_path(to.sin_addr.s_addr, to.sin_port); bool ignoring = false; uint32_t per[10] = {}, sent_per[10] = {};
    NetV6Stats at6{};
    while (GetTickCount() - t0 < 10000) {
        const DWORD t = GetTickCount() - t0;
        uint8_t d[64]; int n = datagram(d, ++seq);
        sendto(s, (const char *)d, n, 0, (sockaddr *)&to, sizeof(to)); sent_per[t / 1000 < 10 ? t / 1000 : 9]++;
        for (;;) {
            char rx[256]; sockaddr_in f{}; int fl = sizeof(f);
            int r = recvfrom(s, rx, sizeof(rx), 0, (sockaddr *)&f, &fl);
            if (r <= 0) break;
            uint32_t rs; memcpy(&rs, rx + 20, 4);
            uint8_t want[64]; datagram(want, rs);
            if (r != 52 || memcmp(rx, want, 52) || f.sin_port != htons(other) || f.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) { wrong++; continue; }
            if (rs < last) order = false;   // (a switch may reorder a few; counted, not failed)
            last = rs; got++; per[t / 1000 < 10 ? t / 1000 : 9]++;
            if (t >= 9000) got_late++;
        }
        NetV6Stats st = nv6_stats();
        if (up_at < 0 && st.peers_up) { up_at = (int)t; at6 = st; path_up = nv6_path(to.sin_addr.s_addr, to.sin_port); }
        if (up_at >= 0 && down_at < 0 && !st.peers_up) down_at = (int)t;
        if (child && t >= 6000 && !ignoring) { ignoring = true; nv6_test_ignore_v6(true); printf("  B: from now on B drops what comes over IPv6\n"); }
        Sleep(child ? 17 : 15);   // like two PCs: frames not in step
    }
    NetV6Stats st = nv6_stats();
    printf("  %c per second got/sent:", g_who); for (int i = 0; i < 10; i++) printf(" %u/%u", per[i], sent_per[i]); printf("\n");
    printf("  %c: up at %d ms, down at %d ms, got %u (last 1.5 s: %u), wrong %u, in order %d; sent6 %ld recv6 %ld injected %ld\n",
           g_who, up_at, down_at, got, got_late, wrong, order, st.sent6, st.recv6, st.injected);
    printf("  %c status: %s\n", g_who, nv6_status());
    check(st.peers_overlay == 1, "the rival is known to have the overlay (marked pings)");
    check(path_before == 0 && path_up == 2, "connection bar: no overlay seen before it spoke, then path IPv6");
    if (!child) check(nv6_path(to.sin_addr.s_addr, to.sin_port) == 1, "connection bar: path back to IPv4, rival with the overlay");
    check(nv6_path(to.sin_addr.s_addr, (uint16_t)(to.sin_port + 1)) == 0, "connection bar: an address it never saw is plain IPv4");
    check(up_at > 0 && up_at < 3000, "over IPv6 within 3 s");
    check(wrong == 0, "every datagram arrived exactly as sent, from the rival's IPv4 address");
    check(got > 450, "the rival's datagrams kept coming");
    check(st.recv6 > 20 && st.injected == st.recv6, "datagrams came over IPv6 and were all handed to the game");
    check(got_late > 20, "still coming at the end (over IPv4 after the IPv6 path broke for A)");
    if (!child) check(down_at > 6000 && down_at < 7200, "A back to IPv4 within a second of B no longer answering over IPv6");
    return bad;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    timeBeginPeriod(1);   // Sleep(15) ~ 15 ms like a game's frame, not one 15.6 ms timer tick more
    if (argc >= 2 && !strcmp(argv[1], "detect")) { char t[64]; bool ok = nv6_test_detect(t, sizeof(t)); printf("public IPv6: %s (%s...)\n", ok ? "yes" : "no", ok ? (t[4] = 0, t) : "-"); return !ok; }
    if (argc >= 2 && !strcmp(argv[1], "peer")) { g_who = 'B'; freopen("build/nv6_b.txt", "w", stdout); setvbuf(stdout, NULL, _IONBF, 0); return run(47602, 47601, true); }
    char self[MAX_PATH]; GetModuleFileNameA(NULL, self, MAX_PATH);
    char line[MAX_PATH + 16]; snprintf(line, sizeof(line), "\"%s\" peer", self);
    STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
    if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) { printf("can't start B\n"); return 1; }
    int ra = run(47601, 47602, false);
    WaitForSingleObject(pi.hProcess, 20000);
    DWORD rb = 1; GetExitCodeProcess(pi.hProcess, &rb);
    printf("%s\n", ra == 0 && rb == 0 ? "ALL PASS" : "FAILED");
    return ra || rb;
}
