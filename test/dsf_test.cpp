// desync finder test (no game needed): fake units in memory, the rival played by socket b through ws2_32's own
// sendto / recvfrom (not hooked). It echoes this PC's frame hashes back: the same (in sync), with another unit count
// for frames 20..25 (not comparable), changed from frame 60 on (desync at 60).
//   dsf_test.exe <folder for DesyncLogs>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "desync.h"

static char g_dir[MAX_PATH];
static int g_logs_desync, g_logs_units;
void ov_log(const char *fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap);
    if (strstr(b, "DESYNC")) g_logs_desync++;
    if (strstr(b, "units:")) g_logs_units++;
    printf("  log: %s\n", b);
}
const char *ov_dir(void) { return g_dir; }
int fd_unit_list(uintptr_t *, char (*)[16], int) { return 0; }
void fd_units_ping(void) {}
void fd_units_rescan(void) {}
int np_desync_rivals(uint32_t *, uint16_t *, int) { return 0; }

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }

struct FakeUnit { uint8_t *m; uint8_t status[0x400], ctrl[0x600]; };

int main(int argc, char **argv) {
    snprintf(g_dir, sizeof(g_dir), "%s\\", argc > 1 ? argv[1] : ".");
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    HMODULE ws = GetModuleHandleA("ws2_32.dll");
    auto raw_send = (int (WSAAPI *)(SOCKET, const char *, int, int, const sockaddr *, int))GetProcAddress(ws, "sendto");
    auto raw_recv = (int (WSAAPI *)(SOCKET, char *, int, int, sockaddr *, int *))GetProcAddress(ws, "recvfrom");

    DesyncConfig c; c.enabled = true; c.file = true;
    check(dsf_apply((uint8_t *)GetModuleHandleW(NULL), c), "applies (hooks this exe's sendto / recvfrom)");

    SOCKET a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in sa{}, sb{}; sa.sin_family = sb.sin_family = AF_INET;
    sa.sin_addr.s_addr = sb.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(a, (sockaddr *)&sa, sizeof(sa)); bind(b, (sockaddr *)&sb, sizeof(sb));
    int l = sizeof(sa); getsockname(a, (sockaddr *)&sa, &l); l = sizeof(sb); getsockname(b, (sockaddr *)&sb, &l);
    u_long nb = 1; ioctlsocket(a, FIONBIO, &nb); ioctlsocket(b, FIONBIO, &nb);
    dsf_test_rival(sb.sin_addr.s_addr, sb.sin_port);

    // two live units and a pooled leftover (its clock never moves)
    static FakeUnit fu[3]; uintptr_t addr[3]; char code[3][16] = { "069GQUUUX", "001RX78", "001RX78" };
    for (int i = 0; i < 3; i++) {
        fu[i].m = (uint8_t *)VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        uintptr_t st = (uintptr_t)fu[i].status, ct = (uintptr_t)fu[i].ctrl;
        memcpy(fu[i].m + 0x31b8, &st, 8); memcpy(fu[i].m + 0x3218, &ct, 8);
        float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, (float)i * 10, 0, 0, 1 }; memcpy(fu[i].m + 0x490, m, 64);
        int hp = 600; memcpy(fu[i].m + 0x2f48, &hp, 4);
        addr[i] = (uintptr_t)fu[i].m;
    }
    dsf_test_units(addr, code, 3);
    void *pad = (void *)0x1234;
    int echoed = 0, details = 0, detail_n = -1, game_got = 0, ours_leaked = 0;
    uint32_t detail_frame = 0;
    for (uint32_t frame = 1; frame <= 150; frame++) {
        for (int i = 0; i < 2; i++) {   // the battle moves (units 0, 1)
            uint32_t clk; memcpy(&clk, fu[i].m + 0x448, 4); clk += 26; memcpy(fu[i].m + 0x448, &clk, 4);
            float x; memcpy(&x, fu[i].m + 0x4c0, 4); x += 0.25f * (i + 1); memcpy(fu[i].m + 0x4c0, &x, 4);
            uint32_t ser = frame / 10; memcpy(fu[i].ctrl + 0x560, &ser, 4);
        }
        dsf_frame(pad, frame);
        const char game[] = "\xC4game";
        sendto(a, game, sizeof(game), 0, (sockaddr *)&sb, sizeof(sb));   // the game's own datagram (hooked: socket noted)
        uint8_t rx[2048]; sockaddr_in from; int fl;
        for (;;) {   // the rival
            fl = sizeof(from);
            int r = raw_recv(b, (char *)rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            if (r <= 0) break;
            if (r >= 12 && rx[0] == 'X' && rx[1] == 'D' && rx[2] == 'F' && rx[3] == 'H') {
                const int k = rx[5]; uint32_t last; memcpy(&last, rx + 8, 4);
                for (int i = 0; i < k; i++) {
                    const uint32_t f = last - (k - 1 - i);
                    if (f >= 20 && f <= 25 && rx[12 + i * 5 + 4]) rx[12 + i * 5 + 4]++;   // another unit count
                    if (f >= 60) rx[12 + i * 5] ^= 1;                                      // another state
                }
                raw_send(b, (const char *)rx, r, 0, (sockaddr *)&sa, sizeof(sa));
                raw_send(b, game, sizeof(game), 0, (sockaddr *)&sa, sizeof(sa));        // and a game datagram
                echoed++;
            } else if (r >= 12 && rx[0] == 'X' && rx[1] == 'D' && rx[2] == 'F' && rx[3] == 'D') {
                if (!details++) { detail_n = rx[5]; memcpy(&detail_frame, rx + 8, 4); }   // the first one
            }
        }
        for (;;) {   // the game reads its socket (hooked)
            fl = sizeof(from);
            int r = recvfrom(a, (char *)rx, sizeof(rx), 0, (sockaddr *)&from, &fl);
            if (r <= 0) break;
            if (r >= 3 && rx[0] == 'X' && rx[1] == 'D' && rx[2] == 'F') ours_leaked++; else game_got++;
        }
        Sleep(16);
    }
    const DsfStats s = dsf_stats();
    printf("  echoed %d, compared %d, differ %d, not comparable %d, first bad %u, details %d (n %d, frame %u), game datagrams %d\n",
           echoed, s.compared, s.mismatches, s.not_comparable, s.first_bad, details, detail_n, detail_frame, game_got);
    check(echoed >= 6, "this PC sent its frame hashes about 4 times a second");
    check(ours_leaked == 0 && game_got >= echoed, "the game never got one of the finder's datagrams, and got all of its own");
    check(s.rivals == 1 && s.compared >= 40, "frames compared with the rival");
    check(s.not_comparable >= 6, "frames with another unit count: not comparable, not a desync");
    check(s.first_bad == 60, "first frame that differs = 60");
    check(s.mismatches >= 30, "every frame after it differs too");
    check(details >= 1 && detail_n == 2 && detail_frame == 60, "the units of frame 60 went to the rival (2: the leftover doesn't count)");
    check(g_logs_desync >= 1 && g_logs_units >= 1, "logged: DESYNC + the units of this PC");
    dsf_frame(pad, 1);   // the same PadSync used again for the next battle: its frames start over
    check(dsf_stats().compared == 0 && dsf_stats().first_bad == 0, "frames starting over on the same PadSync: a new battle (counts reset)");
    char pat[MAX_PATH]; snprintf(pat, sizeof(pat), "%sDesyncLogs\\battle-*.csv", g_dir);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd); int files = 0;
    if (h != INVALID_HANDLE_VALUE) { do files++; while (FindNextFileA(h, &fd)); FindClose(h); }
    check(files == 2, "DesyncLogs\\battle-*.csv written, one per battle");
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
