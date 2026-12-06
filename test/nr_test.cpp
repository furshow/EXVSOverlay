// Test of the input redundancy: hooks this exe's own sendto / recvfrom imports, sends RUDP-shaped battle datagrams
// over UDP loopback and checks what the other socket receives.
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/nr_test.exe test/nr_test.cpp src/netredund.cpp src/nettrace.cpp -lws2_32
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <vector>
#include "netredund.h"
static char g_dir[MAX_PATH];
const char *ov_dir(void) { return g_dir; }
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

static const uint32_t L = 0x56e670f6;
static int c4(uint8_t *o, uint32_t seq, uint32_t ch, uint32_t link = L, uint16_t len = 8) {
    memset(o, 0, 20 + len); o[0] = 0xC4; o[1] = 0xf9; o[2] = 0x2f; o[3] = 0xf1;
    memcpy(o + 4, &seq, 4); memcpy(o + 8, &ch, 4); memcpy(o + 12, &len, 2); memcpy(o + 16, &link, 4);
    for (int i = 0; i < len; i++) o[20 + i] = (uint8_t)(seq * 7 + i);
    return 20 + len;
}
static int ping(uint8_t *o) { memset(o, 0, 24); o[0] = 0xC1; o[1] = 5; o[2] = 1; memcpy(o + 4, &L, 4); return 24; }
static int ack(uint8_t *o, uint32_t cum) { memset(o, 0, 12); o[0] = 0xC1; o[1] = 1; o[2] = 1; memcpy(o + 4, &L, 4); memcpy(o + 8, &cum, 4); return 12; }

static SOCKET a, b; static sockaddr_in sa, sb;
static uint8_t rx[2048]; static int rxn;
// a -> b; returns what sendto told the game, fills rx with what b got
static int a_send(const uint8_t *d, int n) {
    int r = sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));
    sockaddr_in from; int fl = sizeof(from);
    rxn = recvfrom(b, (char *)rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
    return r;
}
static void b_ack(uint32_t cum) {
    uint8_t d[16]; int n = ack(d, cum);
    sendto(b, (const char *)d, n, 0, (sockaddr *)&sa, sizeof(sa));
    sockaddr_in from; int fl = sizeof(from); char buf[64];
    recvfrom(a, buf, sizeof(buf), 0, (sockaddr *)&from, &fl);   // through the hook: the ack trims a's copies
}
// C4 seqs on channel 0 in rx, in order
static std::vector<uint32_t> seqs_got(void) {
    std::vector<uint32_t> v;
    for (int off = 0; off < rxn;) {
        if (rx[off] == 0xC4) { if (rd32(rx + off + 8) == 0) v.push_back(rd32(rx + off + 4)); off += 20 + (rx[off + 12] | rx[off + 13] << 8); }
        else if (rx[off] == 0xC1) off += rx[off + 1] == 1 ? 12 : 24;
        else break;
    }
    return v;
}
static bool is(const std::vector<uint32_t> &v, std::initializer_list<uint32_t> want) { return v == std::vector<uint32_t>(want); }
static int input_dgram(uint8_t *d, uint32_t seq) { int n = c4(d, seq, 0); return n + ping(d + n); }

int main() {
    GetFullPathNameA("build\\", MAX_PATH, g_dir, NULL);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    NetRedundConfig cfg; cfg.enabled = true;   // 8 copies, 250 ms, 512 bytes
    netredund_init(cfg);

    a = socket(AF_INET, SOCK_DGRAM, 0); b = socket(AF_INET, SOCK_DGRAM, 0);
    sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK); sb = sa;
    sa.sin_port = htons(48781); sb.sin_port = htons(48782);
    bind(a, (sockaddr *)&sa, sizeof(sa)); bind(b, (sockaddr *)&sb, sizeof(sb));
    uint8_t d[1024]; int n;

    n = input_dgram(d, 1);
    check(a_send(d, n) == n && rxn == n && memcmp(rx, d, n) == 0, "first input goes out untouched");
    uint8_t second[64]; n = input_dgram(second, 2);
    check(a_send(second, n) == n, "sendto returns the game's own length");
    uint8_t copy1[28]; c4(copy1, 1, 0);
    check(is(seqs_got(), { 1, 2 }) && rxn == 28 + n && memcmp(rx, copy1, 28) == 0 && memcmp(rx + 28, second, n) == 0,
          "second datagram = copy of input 1 (byte for byte) + the game's datagram");
    b_ack(1);
    n = input_dgram(d, 3); a_send(d, n);
    check(is(seqs_got(), { 2, 3 }), "after ack 1: only input 2 is repeated");
    b_ack(3);
    n = input_dgram(d, 4); a_send(d, n);
    check(is(seqs_got(), { 4 }) && rxn == n, "everything acked: no copies");

    n = c4(d, 5, 0x204); n += ping(d + n); a_send(d, n);
    check(rxn == n && memcmp(rx, d, n) == 0, "other channel (0x204): untouched");
    n = input_dgram(d, 5); memcpy(d + n, "\xff\x1a\x68", 3); a_send(d, n + 3);
    check(rxn == n + 3 && memcmp(rx, d, n + 3) == 0, "unparsable datagram: untouched");
    n = c4(d, 6, 0, 0x11111111); a_send(d, n);
    check(is(seqs_got(), { 6 }), "other link: no copies of this link's inputs");

    for (uint32_t s = 7; s <= 20; s++) { n = input_dgram(d, s); a_send(d, n); }   // no acks: 4..19 pile up
    check(is(seqs_got(), { 4, 7, 8, 9, 10, 11, 12, 13, 20 }), "no acks: 8 copies at most, oldest first, then the new one (5 went out unparsable, not kept)");
    // a retransmission of 9 by the game itself: copies only of the inputs before it
    n = input_dgram(d, 9); a_send(d, n);
    check(is(seqs_got(), { 4, 7, 8, 10, 11, 12, 13, 14, 9 }), "game retransmits 9: copies of the other unacked inputs, 9 not twice");
    // the game's datagram carries its retransmission of 4 and the new input 21: the ones in between get copies
    n = c4(d, 4, 0); n += c4(d + n, 21, 0); n += ping(d + n); a_send(d, n);
    check(is(seqs_got(), { 7, 8, 9, 10, 11, 12, 13, 14, 4, 21 }), "datagram with 4 + 21: copies of 7..14, nothing of 4 or 21 twice");

    Sleep(300);
    n = input_dgram(d, 22); a_send(d, n);
    check(is(seqs_got(), { 22 }), "inputs older than 250 ms are not repeated");

    // a datagram that is already near the cap only gets what fits
    for (uint32_t s = 23; s <= 26; s++) { n = input_dgram(d, s); a_send(d, n); }
    n = c4(d, 27, 0); int pad = c4(d + n, 1, 0x20e, L, 400); n += pad; a_send(d, n);
    check(is(seqs_got(), { 22, 23, 27 }) && rxn <= 512, "near 512 bytes: only the copies that fit");

    printf("status: %s\n", nr_status());
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
