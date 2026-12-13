// Desync finder (desync_finder=1 in EXVSOverlay.ini, off by default): a testers' tool for online battles.
//
// Lockstep only works while every PC computes exactly the same battle. When one PC drifts (a different float
// result, a missed input) the battle goes on but each player sees something else. This finds the first frame where
// that happened:
//   1. Once per battle frame, on the game's battle thread (netping.cpp's frame step, before the frame's simulation),
//      the state of each unit is READ and hashed: world matrix, locomotion state, guard, hit timer, HP, combo damage,
//      down value, velocity, facing, current action and its serial (the fields of the RAM map, nothing else: a
//      field that is not part of the simulation would differ for nothing). Units come from the heap scan of the
//      Training tools (framedata.cpp); only units whose clock moved since the last frame count (pooled leftovers
//      don't). The frame's hash = hash of the sorted unit hashes (the PCs find the units in a different order).
//   2. Four times a second each PC sends its last 30 frame hashes to every battle rival whose overlay also has this
//      on (it says so in the ping bytes, netping.cpp), in its own small datagram ("XDFH"), which the other overlay
//      takes out before the game sees it. The game never gets one of these.
//   3. Both sides compare the frames they both have (same unit count only). The first frame that differs is logged
//      with the state of each unit on this PC, and sent ("XDFD") so the rival's log gets it too; up to 3 per battle.
//   4. desync_finder_file=1 (default): DesyncLogs\battle-<date>-<time>.csv, one line per battle frame with each unit.
// Everything is read only: nothing in the game changes.
// Idea from ServerOmega's exvs2-client DesyncFinder; own code.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include "desync.h"
#include "nettrace.h"   // ov_patch_iat

void ov_log(const char *fmt, ...);
const char *ov_dir(void);
// framedata.cpp: the units of the last heap scan (any mode), keep the scan going, scan again now
int fd_unit_list(uintptr_t *addr, char (*code)[16], int max);
void fd_units_ping(void);
void fd_units_rescan(void);
// netping.cpp: battle rivals whose overlay has the desync finder on
int np_desync_rivals(uint32_t *ip, uint16_t *port, int cap);

namespace {

typedef int (WSAAPI *SendTo)(SOCKET, const char *, int, int, const sockaddr *, int);
typedef int (WSAAPI *RecvFrom)(SOCKET, char *, int, int, sockaddr *, int *);
SendTo real_sendto;
RecvFrom real_recvfrom;

constexpr int kRing = 256, kMaxU = 8, kPeers = 8, kSend = 30, kDetails = 3;
constexpr uint8_t M0 = 'X', M1 = 'D', M2 = 'F';

#pragma pack(push, 1)
struct URec {             // one unit at one frame (also the wire format of "XDFD")
    char code[12];        // e.g. "069GQUUUX"
    float pos[3];
    int32_t hp, hit;      // HP, hit timer
    uint32_t act, serial, loco;
    uint32_t g[4];        // part hashes: 0 matrix, 1 state (loco/guard/hit/HP/combo/down), 2 velocity + facing, 3 action
    uint32_t h;           // the unit's hash
};
#pragma pack(pop)
static_assert(sizeof(URec) == 64, "URec wire size");

struct Fr { uint32_t frame, hash; uint8_t n; bool used; URec u[kMaxU]; };
struct RFr { uint32_t frame, hash; uint8_t n; bool used, done; };
struct Peer {
    uint32_t ip; uint16_t port; bool used; SOCKET s; LONGLONG seen;
    RFr r[kRing];
    int compared, bad, nc, details; uint32_t first_bad; LONGLONG last_detail;
};

bool g_on, g_file = true;
CRITICAL_SECTION g_cs;
LARGE_INTEGER g_freq;
char g_status[200] = "off";
Fr g_ring[kRing];
Peer g_peers[kPeers];
void *g_pad; uint32_t g_frames, g_last_sent_frame, g_prev_frame; LONGLONG g_last_send, g_t0, g_last_report;
FILE *g_csv;
// units: last clock per address (live = it moved)
struct Clk { uintptr_t a; uint32_t c; };
Clk g_clk[32]; int g_nclk;
// tests
bool g_test_units; uintptr_t g_tu[kMaxU]; char g_tc[kMaxU][16]; int g_tn;
uint32_t g_test_ip; uint16_t g_test_port;

LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

bool rd(uintptr_t a, void *out, size_t n) {
    SIZE_T got = 0;
    return a > 0x10000 && ReadProcessMemory(GetCurrentProcess(), (LPCVOID)a, out, n, &got) && got == n;
}
uintptr_t rp(uintptr_t a) { uintptr_t v = 0; return rd(a, &v, 8) ? v : 0; }

uint32_t fnv(uint32_t h, const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 16777619u; }
    return h;
}
constexpr uint32_t kSeed = 2166136261u;

// one unit (false = unreadable)
bool read_unit(uintptr_t u, const char *code, URec &r) {
    memset(&r, 0, sizeof(r));
    strncpy(r.code, code, sizeof(r.code) - 1);
    float m[16];
    struct { uint32_t loco; int32_t guard, hit, hp, combo, down; } st;
    if (!rd(u + 0x490, m, sizeof(m)) || !rd(u + 0x514, &st.loco, 4) || !rd(u + 0x580, &st.guard, 4) ||
        !rd(u + 0x2ee0, &st.hit, 4) || !rd(u + 0x2f48, &st.hp, 4) || !rd(u + 0x2f50, &st.combo, 4) || !rd(u + 0x2f84, &st.down, 4))
        return false;
    uint8_t vf[32] = {};
    const uintptr_t status = rp(u + 0x31b8);
    if (status) { rd(status + 0x300, vf, 16); rd(status + 0x350, vf + 16, 16); }
    uint32_t act[2] = {};
    const uintptr_t ctrl = rp(u + 0x3218);
    if (ctrl) rd(ctrl + 0x55c, act, 8);
    r.g[0] = fnv(kSeed, m, sizeof(m));
    r.g[1] = fnv(kSeed, &st, sizeof(st));
    r.g[2] = fnv(kSeed, vf, sizeof(vf));
    r.g[3] = fnv(kSeed, act, sizeof(act));
    r.h = fnv(kSeed, r.g, sizeof(r.g));
    r.pos[0] = m[12]; r.pos[1] = m[13]; r.pos[2] = m[14];
    r.hp = st.hp; r.hit = st.hit; r.loco = st.loco; r.act = act[0]; r.serial = act[1];
    return true;
}

void log_units(const char *who, uint32_t frame, const URec *u, int n) {
    ov_log("desync finder: %s, battle frame %u, %d units:", who, frame, n);
    for (int i = 0; i < n; i++)
        ov_log("desync finder:   %-11.11s pos %.4f %.4f %.4f  HP %d  action %08X #%u  move %u  hit %d  | matrix %08X state %08X speed %08X action %08X",
               u[i].code, u[i].pos[0], u[i].pos[1], u[i].pos[2], u[i].hp, u[i].act, u[i].serial, u[i].loco, u[i].hit,
               u[i].g[0], u[i].g[1], u[i].g[2], u[i].g[3]);
}

const char *ipstr(uint32_t ip, uint16_t port, char *b) {
    const uint8_t *q = (const uint8_t *)&ip; sprintf(b, "%u.%u.%u.%u:%u", q[0], q[1], q[2], q[3], ntohs(port)); return b;
}

Peer *peer_of(uint32_t ip, uint16_t port, bool create) {
    for (Peer &p : g_peers) if (p.used && p.ip == ip && p.port == port) return &p;
    if (!create) return nullptr;
    for (Peer &p : g_peers) if (!p.used) { memset(&p, 0, sizeof(p)); p.used = true; p.ip = ip; p.port = port; p.s = INVALID_SOCKET; return &p; }
    return nullptr;
}

void send_raw(Peer &p, const uint8_t *b, int n) {
    if (p.s == INVALID_SOCKET) return;
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_addr.s_addr = p.ip; to.sin_port = p.port;
    real_sendto(p.s, (const char *)b, n, 0, (const sockaddr *)&to, sizeof(to));
}

void send_detail(Peer &p, const Fr &f) {   // under g_cs
    uint8_t b[12 + kMaxU * sizeof(URec)];
    b[0] = M0; b[1] = M1; b[2] = M2; b[3] = 'D'; b[4] = 1; b[5] = f.n; b[6] = b[7] = 0;
    memcpy(b + 8, &f.frame, 4);
    memcpy(b + 12, f.u, f.n * sizeof(URec));
    send_raw(p, b, 12 + f.n * (int)sizeof(URec));
}

// both sides have this frame (under g_cs)
void compare(Peer &p, RFr &r, const Fr &f, LONGLONG now) {
    r.done = true;
    if (r.n != f.n || f.n < 2) { p.nc++; return; }
    p.compared++;
    if (r.hash == f.hash) return;
    p.bad++;
    char a[32];
    if (!p.first_bad) {
        p.first_bad = f.frame;
        ov_log("desync finder: DESYNC with %s: battle frame %u is the first that differs (%u frames into the battle, %d compared before it)",
               ipstr(p.ip, p.port, a), f.frame, g_frames, p.compared - 1);
        snprintf(g_status, sizeof(g_status), "DESYNC with a rival at battle frame %u (details in EXVSOverlay.log)", f.frame);
    }
    if (p.details < kDetails && (!p.last_detail || now - p.last_detail > g_freq.QuadPart)) {
        p.details++; p.last_detail = now;
        log_units("this PC", f.frame, f.u, f.n);
        send_detail(p, f);
    }
}

void report(const char *why) {   // under g_cs
    for (Peer &p : g_peers) {
        if (!p.used || (!p.compared && !p.nc)) continue;
        char a[32];
        ov_log("desync finder %s: %s: %d frames compared, %d differ%s, %d not comparable (unit count)",
               why, ipstr(p.ip, p.port, a), p.compared, p.bad, p.bad ? "" : " (in sync)", p.nc);
    }
}

void new_battle(void *pad) {   // under g_cs
    if (g_pad) report("end of the last battle");
    g_pad = pad; g_frames = 0; g_last_send = 0; g_last_sent_frame = 0; g_t0 = qpc(); g_last_report = g_t0; g_nclk = 0;
    memset(g_ring, 0, sizeof(g_ring));
    for (Peer &p : g_peers) p.used = false;
    if (g_csv) { fclose(g_csv); g_csv = nullptr; }
    if (g_file) {
        char dir[MAX_PATH], path[MAX_PATH]; SYSTEMTIME t; GetLocalTime(&t);
        snprintf(dir, sizeof(dir), "%sDesyncLogs", ov_dir());
        CreateDirectoryA(dir, NULL);
        snprintf(path, sizeof(path), "%s\\battle-%04u%02u%02u-%02u%02u%02u.csv", dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        for (int k = 2; GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES && k < 10; k++)   // two battles in one second
            snprintf(path, sizeof(path), "%s\\battle-%04u%02u%02u-%02u%02u%02u-%d.csv", dir, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, k);
        if ((g_csv = fopen(path, "w"))) {
            setvbuf(g_csv, NULL, _IOFBF, 1 << 18);
            fprintf(g_csv, "frame,hash,units,unit,pos_x,pos_y,pos_z,hp,action,serial,move,hit,matrix,state,speed,action_h\n");
        }
    }
    snprintf(g_status, sizeof(g_status), "on: online battle, no rival with this on yet");
    if (!g_test_units) fd_units_rescan();
}

// the rival list from the pings (or the test's), sockets from the game's own sends (under g_cs)
void refresh_peers(void) {
    uint32_t ip[kPeers]; uint16_t port[kPeers]; int n = 0;
    if (g_test_ip) { ip[0] = g_test_ip; port[0] = g_test_port; n = 1; }
    else n = np_desync_rivals(ip, port, kPeers);
    for (int i = 0; i < n; i++) {
        Peer *p = peer_of(ip[i], port[i], true);
        if (p && !p->seen) { char a[32]; ov_log("desync finder: rival %s has it on, comparing", ipstr(ip[i], port[i], a)); p->seen = qpc(); }
    }
}

void send_hashes(LONGLONG now) {   // under g_cs
    uint8_t b[12 + kSend * 5];
    const uint32_t last = g_ring[g_last_sent_frame % kRing].frame;
    int k = 0;
    for (uint32_t f = last - (kSend - 1); k < kSend; f++) {   // oldest first; holes as unit count 0
        const Fr &e = g_ring[f % kRing];
        const bool ok = e.used && e.frame == f;
        const uint32_t h = ok ? e.hash : 0; const uint8_t n = ok ? e.n : 0;
        memcpy(b + 12 + k * 5, &h, 4); b[12 + k * 5 + 4] = n; k++;
    }
    b[0] = M0; b[1] = M1; b[2] = M2; b[3] = 'H'; b[4] = 1; b[5] = kSend; b[6] = b[7] = 0;
    memcpy(b + 8, &last, 4);
    for (Peer &p : g_peers) if (p.used && p.seen) send_raw(p, b, 12 + kSend * 5);
    g_last_send = now;
}

void got(uint32_t ip, uint16_t port, const uint8_t *d, int n) {
    if (n < 12 || d[4] != 1) return;
    const LONGLONG now = qpc();
    EnterCriticalSection(&g_cs);
    Peer *p = peer_of(ip, port, false);
    if (p && d[3] == 'H') {
        const int k = d[5]; const uint32_t last = rd32(d + 8);
        if (n >= 12 + k * 5)
            for (int i = 0; i < k; i++) {
                const uint8_t cnt = d[12 + i * 5 + 4];
                if (!cnt) continue;
                const uint32_t f = last - (uint32_t)(k - 1 - i);
                RFr &r = p->r[f % kRing];
                if (r.used && r.frame == f) continue;
                r = RFr{ f, rd32(d + 12 + i * 5), cnt, true, false };
                const Fr &mine = g_ring[f % kRing];
                if (mine.used && mine.frame == f) compare(*p, r, mine, now);
            }
    } else if (p && d[3] == 'D') {
        const int k = d[5] < kMaxU ? d[5] : kMaxU;
        if (n >= 12 + k * (int)sizeof(URec)) {
            URec u[kMaxU]; memcpy(u, d + 12, k * sizeof(URec));
            for (int i = 0; i < k; i++) u[i].code[sizeof(u[i].code) - 1] = 0;
            char a[32], who[64]; snprintf(who, sizeof(who), "rival %s", ipstr(ip, port, a));
            log_units(who, rd32(d + 8), u, k);
        }
    }
    LeaveCriticalSection(&g_cs);
}

int WSAAPI hook_sendto(SOCKET s, const char *buf, int len, int flags, const sockaddr *to, int tolen) {
    if (to && to->sa_family == AF_INET) {
        const sockaddr_in *a = (const sockaddr_in *)to;
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer_of(a->sin_addr.s_addr, a->sin_port, false)) p->s = s;
        LeaveCriticalSection(&g_cs);
    }
    return real_sendto(s, buf, len, flags, to, tolen);
}

int WSAAPI hook_recvfrom(SOCKET s, char *buf, int len, int flags, sockaddr *from, int *fromlen) {
    for (;;) {
        int r = real_recvfrom(s, buf, len, flags, from, fromlen);
        if (r < 4 || !from || from->sa_family != AF_INET) return r;
        const uint8_t *d = (const uint8_t *)buf;
        if (d[0] != M0 || d[1] != M1 || d[2] != M2 || (d[3] != 'H' && d[3] != 'D')) return r;
        // ours: never for the game
        const sockaddr_in f = *(const sockaddr_in *)from;
        static thread_local uint8_t tmp[12 + kMaxU * sizeof(URec)];
        int n = r;
        if (flags & MSG_PEEK) {   // take it off the socket for real
            sockaddr_in f2; int fl2 = sizeof(f2);
            n = real_recvfrom(s, (char *)tmp, sizeof(tmp), flags & ~MSG_PEEK, (sockaddr *)&f2, &fl2);
            if (n <= 0) return n;
        } else memcpy(tmp, d, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp));
        if (n > (int)sizeof(tmp)) n = sizeof(tmp);
        got(f.sin_addr.s_addr, f.sin_port, tmp, n);
    }
}

}  // namespace

void dsf_frame(void *pad, uint32_t frame) {
    if (!g_on) return;
    const LONGLONG now = qpc();
    if (!g_test_units) fd_units_ping();
    uintptr_t addr[kMaxU * 2]; char code[kMaxU * 2][16]; int n;
    if (g_test_units) { n = g_tn; memcpy(addr, g_tu, n * sizeof(uintptr_t)); memcpy(code, g_tc, n * 16); }
    else n = fd_unit_list(addr, code, kMaxU * 2);
    // live units: their clock moved since the last sampled frame
    Fr f{}; f.frame = frame; f.used = true;
    Clk next[32]; int nn = 0;
    for (int i = 0; i < n && nn < 32; i++) {
        uint32_t c;
        if (!rd(addr[i] + 0x448, &c, 4)) continue;
        bool live = false;
        for (int j = 0; j < g_nclk; j++) if (g_clk[j].a == addr[i]) { live = g_clk[j].c != c; break; }
        next[nn++] = Clk{ addr[i], c };
        if (live && f.n < kMaxU && read_unit(addr[i], code[i], f.u[f.n])) f.n++;
    }
    // order: by unit hash for the frame hash (the PCs find the units in another order)
    std::sort(f.u, f.u + f.n, [](const URec &a, const URec &b) { return a.h < b.h; });
    uint32_t h = kSeed;
    for (int i = 0; i < f.n; i++) h = fnv(h, &f.u[i].h, 4);
    f.hash = h;

    EnterCriticalSection(&g_cs);
    // a new battle: another PadSync, or the same one used again (seen in game: the frames start over from 1)
    if (pad != g_pad || (g_frames && frame + 120 < g_prev_frame)) new_battle(pad);
    g_prev_frame = frame;
    memcpy(g_clk, next, nn * sizeof(Clk)); g_nclk = nn;
    g_frames++;
    g_ring[frame % kRing] = f;
    g_last_sent_frame = frame;
    if (g_frames % 15 == 1) refresh_peers();
    for (Peer &p : g_peers) {
        if (!p.used) continue;
        RFr &r = p.r[frame % kRing];
        if (r.used && r.frame == frame && !r.done) compare(p, r, f, now);
    }
    if (now - g_last_send >= g_freq.QuadPart / 4) send_hashes(now);
    if (now - g_last_report >= g_freq.QuadPart * 30) { report("(30 s)"); g_last_report = now; }
    int rivals = 0, cmp = 0, bad = 0; uint32_t first = 0;
    for (Peer &p : g_peers) if (p.used && p.seen) { rivals++; cmp += p.compared; bad += p.bad; if (p.first_bad && (!first || p.first_bad < first)) first = p.first_bad; }
    if (rivals && !bad) snprintf(g_status, sizeof(g_status), "on: %d rival(s), %d frames compared, all the same", rivals, cmp);
    if (g_csv) {
        if (!f.n) fprintf(g_csv, "%u,%08X,0\n", f.frame, f.hash);
        for (int i = 0; i < f.n; i++) {
            const URec &u = f.u[i];
            fprintf(g_csv, "%u,%08X,%d,%s,%.5f,%.5f,%.5f,%d,%08X,%u,%u,%d,%08X,%08X,%08X,%08X\n", f.frame, f.hash, f.n, u.code,
                    u.pos[0], u.pos[1], u.pos[2], u.hp, u.act, u.serial, u.loco, u.hit, u.g[0], u.g[1], u.g[2], u.g[3]);
        }
    }
    LeaveCriticalSection(&g_cs);
}

bool dsf_apply(uint8_t *iat_base, const DesyncConfig &c) {
    if (!c.enabled) { snprintf(g_status, sizeof(g_status), "off"); return false; }
    QueryPerformanceFrequency(&g_freq);
    InitializeCriticalSection(&g_cs);
    g_file = c.file;
    const bool s_ok = ov_patch_iat(iat_base, 20, "sendto", (void *)hook_sendto, (void **)&real_sendto);
    const bool r_ok = s_ok && ov_patch_iat(iat_base, 17, "recvfrom", (void *)hook_recvfrom, (void **)&real_recvfrom);
    if (!s_ok || !r_ok) { snprintf(g_status, sizeof(g_status), "off: sendto / recvfrom not in the exe's imports"); ov_log("desync finder: %s", g_status); return false; }
    g_on = true;
    snprintf(g_status, sizeof(g_status), "on: no online battle yet");
    ov_log("desync finder: on (unit state hashed every battle frame, compared with rivals that have it on%s)",
           g_file ? "; DesyncLogs\\battle-*.csv" : "");
    return true;
}

const char *dsf_status(void) { return g_status; }

DsfStats dsf_stats(void) {
    DsfStats s{};
    if (!g_on) return s;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) if (p.used && p.seen) {
        s.rivals++; s.compared += p.compared; s.mismatches += p.bad; s.not_comparable += p.nc;
        if (p.first_bad && (!s.first_bad || p.first_bad < s.first_bad)) s.first_bad = p.first_bad;
    }
    LeaveCriticalSection(&g_cs);
    return s;
}

void dsf_test_units(const uintptr_t *addr, const char (*code)[16], int n) {
    g_test_units = true; g_tn = n < kMaxU ? n : kMaxU;
    for (int i = 0; i < g_tn; i++) { g_tu[i] = addr[i]; memcpy(g_tc[i], code[i], 16); }
}
void dsf_test_rival(uint32_t ip, uint16_t port) { g_test_ip = ip; g_test_port = port; }
