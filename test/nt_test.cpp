// Test of the read-only traffic trace: hooks this exe's own sendto / recvfrom imports, sends RUDP-shaped datagrams
// over UDP loopback (C4 messages with a gap and a repeat, acks, pings) and checks EXVSOverlay_net.log.
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/nt_test.exe test/nt_test.cpp -lws2_32
#include <winsock2.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <string>
static char g_dir[MAX_PATH];
const char *ov_dir(void) { return g_dir; }
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }
#include "../src/nettrace.cpp"

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }

static int c4(uint8_t *o, uint32_t seq, uint32_t ch, uint16_t len) {
    memset(o, 0, 20 + len); o[0] = 0xC4; memcpy(o + 4, &seq, 4); memcpy(o + 8, &ch, 4); memcpy(o + 12, &len, 2);
    uint32_t link = 1; memcpy(o + 16, &link, 4); return 20 + len;
}
static int ack(uint8_t *o, uint32_t cum) { memset(o, 0, 12); o[0] = 0xC1; o[1] = 1; uint32_t link = 1; memcpy(o + 4, &link, 4); memcpy(o + 8, &cum, 4); return 12; }

int main(int argc, char **argv) {
    GetFullPathNameA("build\\", MAX_PATH, g_dir, NULL);
    char log[MAX_PATH]; snprintf(log, sizeof(log), "%sEXVSOverlay_net.log", g_dir); DeleteFileA(log);
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    nettrace_init();
    check(real_sendto && real_recvfrom, "sendto / recvfrom hooked in the import table");

    SOCKET a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sockaddr_in sb = sa; sb.sin_port = htons(48777); sa.sin_port = htons(48778);
    bind(a, (sockaddr *)&sa, sizeof(sa)); bind(b, (sockaddr *)&sb, sizeof(sb));
    uint8_t d[256]; char rx[2048]; sockaddr_in from; int fl;
    // a -> b: seq 1, 2, 4 (gap), 4 again (repeat), each with a 16-byte payload, then b -> a acks 4
    uint32_t seqs[] = { 1, 2, 4, 4 };
    for (uint32_t s : seqs) {
        int n = c4(d, s, 0x201, 16);
        int sent = sendto(a, (const char *)d, n, 0, (sockaddr *)&sb, sizeof(sb));   // through the IAT -> hook
        check(sent == n, "sendto passes the datagram through");
        fl = sizeof(from); int r = recvfrom(b, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
        check(r == n && memcmp(rx, d, n) == 0, "recvfrom returns it untouched");
    }
    int n = ack(d, 4); sendto(b, (const char *)d, n, 0, (sockaddr *)&sa, sizeof(sa));
    fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
    Sleep(1100);
    n = ack(d, 4); sendto(b, (const char *)d, n, 0, (sockaddr *)&sa, sizeof(sa));   // triggers the 1 s flush
    fl = sizeof(from); recvfrom(a, rx, sizeof(rx), 0, (sockaddr *)&from, &fl);

    std::string text; FILE *f = fopen(log, "rb");
    if (f) { char buf[4096]; size_t k; while ((k = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, k); fclose(f); }
    printf("---- log\n%s----\n", text.c_str());
    check(text.find("DUMP out 127.0.0.1:48777") != std::string::npos, "first datagrams dumped");
    check(text.find("127.0.0.1:48777       out 4 dg") != std::string::npos, "4 datagrams out to b");
    check(text.find("in ch 201 seq 1..4 n 4 again 1 gaps 1") != std::string::npos, "b side: 1 repeat, 1 gap on channel 201");
    check(text.find("out ch 201 seq 1..4 n 4") != std::string::npos, "a side: seq range sent");
    check(text.find("ack ") != std::string::npos && text.find("(unacked 0)") != std::string::npos, "ack timing, nothing left unacked");
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
