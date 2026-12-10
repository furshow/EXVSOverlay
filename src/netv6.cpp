// IPv6 path between two overlays (net_ipv6 in EXVSOverlay.ini, on by default; 0 = off).
//
// The game only speaks IPv4: behind a CGNAT or a mobile network two players often can't reach each other and go
// through the relay (VPS), which costs ping. With IPv6 there is no NAT. When both PCs have a public IPv6 and this
// overlay, the battle's datagrams travel over IPv6 between them; the game doesn't know, it still sends to and hears
// from the IPv4 address it was given (the rival's, or the relay's).
//
//   1. A rival with this overlay is known by the mark of the agreed delay in its pings (netping.cpp put_want).
//   2. Over the IPv4 path the game already uses, each overlay says its IPv6 address and port ("XV6H", every second).
//   3. Both send probes ("XV6P", answered with "XV6A") four times a second over IPv6 AND over the IPv4 path, and time
//      the answers (lowest of the last 8). IPv6 is used once it answers and its ping is at most net_ipv6_margin ms (5)
//      above IPv4's. The probes go on four times a second while on IPv6.
//   4. From then on what the game sends to that IPv4 address goes out over IPv6 instead; what comes in over IPv6 from
//      that rival is handed to the game's own socket through the loopback, with a 12-byte "XV6I" header that the
//      recvfrom hook takes off again (the game then sees the datagram exactly as sent, from the IPv4 address).
//   5. IPv6 not answering for 0.7 s, or slower than IPv4 by more than a frame for 3 s: back to IPv4 at once (tried again after 10 s) (the game's reliable messages
//      and the input redundancy cover what was in flight). The probes go on, so it can come back.
// The control datagrams ("XV6H/P/A") only go to rivals whose pings carry the mark, and are always taken out before
// the game sees them. Each PC decides by itself; a rival without IPv6 or without the overlay changes nothing.
// Idea: none of the ServerOmega client; own code.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include "netv6.h"
#include "nettrace.h"   // ov_patch_iat

void ov_log(const char *fmt, ...);

namespace {

typedef int (WSAAPI *SendTo)(SOCKET, const char *, int, int, const sockaddr *, int);
typedef int (WSAAPI *RecvFrom)(SOCKET, char *, int, int, sockaddr *, int *);
SendTo real_sendto;
RecvFrom real_recvfrom;

constexpr int kPeers = 16, kRtt = 8, kPend = 32, kHdr = 12;
constexpr uint8_t M0 = 'X', M1 = 'V', M2 = '6';

struct Rtt { float v[kRtt]; int n, next; };
void rtt_add(Rtt &r, float ms) { r.v[r.next] = ms; r.next = (r.next + 1) % kRtt; if (r.n < kRtt) r.n++; }
// the lowest of the last 8: the path itself, without the wait for the game to read its socket (0..16 ms each side)
float rtt_min(const Rtt &r) { float m = 1e9f; for (int i = 0; i < r.n; i++) if (r.v[i] < m) m = r.v[i]; return r.n ? m : 0; }

struct Peer {
    bool used;
    uint32_t ip; uint16_t port;          // the IPv4 address the game uses for it (network order)
    SOCKET s;                            // the game's socket that talks to it
    sockaddr_in local;                   // that socket's address: where the datagrams that came over IPv6 go in
    LONGLONG seen, mark;                 // last datagram either way / last ping with the overlay's mark
    bool have6; sockaddr_in6 a6;         // its IPv6 address and port, from its hello
    LONGLONG hello_sent, probe_sent, last_a6, last_a4, up_since, down_at, slow_since;
    Rtt r4, r6;
    bool up; bool logged_have;
    struct { uint32_t seq; LONGLONG t; bool v6, used; } pend[kPend]; int pend_next;
    uint32_t seq;
    long sent6, recv6;
};

CRITICAL_SECTION g_cs;
LARGE_INTEGER g_freq;
Peer g_peers[kPeers];
NetV6Config g_cfg;
char g_status[200] = "off";
volatile SOCKET g_game = INVALID_SOCKET;   // the game's UDP socket (first one that sends to a rival)
sockaddr_in g_game_local;                   // where the loopback hands datagrams in
SOCKET g6 = INVALID_SOCKET, ginj = INVALID_SOCKET;
sockaddr_in g_inj_addr;                     // our loopback socket's own address (only it may send "XV6I")
in6_addr g_my6; uint16_t g_my6port; bool g_have_my6;
uint32_t g_nonce;
volatile LONG g_ignore6;
volatile long g_sent6, g_recv6, g_injected;

LONGLONG qpc() { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }
LONGLONG ms(int m) { return g_freq.QuadPart * m / 1000; }
uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

Peer *peer4(uint32_t ip, uint16_t port, bool create) {
    Peer *slot = nullptr;
    for (Peer &p : g_peers) {
        if (p.used && p.ip == ip && p.port == port) return &p;
        if (!slot || (!p.used && slot->used) || (p.used && slot->used && p.seen < slot->seen)) slot = &p;
    }
    if (!create) return nullptr;
    memset(slot, 0, sizeof(*slot));
    slot->used = true; slot->ip = ip; slot->port = port; slot->s = INVALID_SOCKET; slot->seen = qpc();
    return slot;
}
void set_sock(Peer &p, SOCKET s) {
    if (p.s == s) return;
    p.s = s;
    sockaddr_in l{}; int n = sizeof(l);
    if (getsockname(s, (sockaddr *)&l, &n) == 0 && l.sin_family == AF_INET) {
        if (l.sin_addr.s_addr == htonl(INADDR_ANY)) l.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        p.local = l;
    }
}
Peer *peer6(const sockaddr_in6 &a) {
    for (Peer &p : g_peers)
        if (p.used && p.have6 && p.a6.sin6_port == a.sin6_port && !memcmp(&p.a6.sin6_addr, &a.sin6_addr, 16)) return &p;
    return nullptr;
}

// the mark of netping.cpp put_want in a C1 05 ping: 'X' 'D' 1 ... checksum
bool has_mark(const uint8_t *c) {
    if (c[17] != 'X' || c[18] != 'D' || c[19] != 1 || c[22] != 0) return false;
    uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ c[i]) * 31 + 7);
    return c[23] == x;
}
int chunk_size(const uint8_t *p, int n) {
    if (n < 2) return -1;
    if (p[0] == 0xC1) { switch (p[1]) { case 1: return 12; case 2: return 8; case 3: return 36; case 4: return 8; case 5: return 24; default: return -1; } }
    if (p[0] == 0xC4 && n >= 20) return 20 + rd16(p + 12);
    if (p[0] == 0xC0 && n >= 36) return 36 + rd16(p + 24);
    return -1;
}
bool marked(const uint8_t *d, int n) {
    for (int off = 0, sz; off < n; off += sz) {
        sz = chunk_size(d + off, n - off);
        if (sz <= 0 || off + sz > n) return false;
        if (d[off] == 0xC1 && d[off + 1] == 5 && has_mark(d + off)) return true;
    }
    return false;
}

void send4(Peer &p, const uint8_t *b, int n) {
    SOCKET s = p.s != INVALID_SOCKET ? p.s : g_game;
    if (s == INVALID_SOCKET) return;
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_addr.s_addr = p.ip; to.sin_port = p.port;
    real_sendto(s, (const char *)b, n, 0, (sockaddr *)&to, sizeof(to));
}
void send6(Peer &p, const uint8_t *b, int n) {
    if (g6 != INVALID_SOCKET && p.have6) sendto(g6, (const char *)b, n, 0, (const sockaddr *)&p.a6, sizeof(p.a6));
}

void hello(Peer &p, LONGLONG now) {
    if (!g_have_my6) return;
    uint8_t b[26] = { M0, M1, M2, 'H' };
    memcpy(b + 4, &g_my6, 16); memcpy(b + 20, &g_my6port, 2); memcpy(b + 22, &g_nonce, 4);
    send4(p, b, sizeof(b)); p.hello_sent = now;
}
void probe(Peer &p, bool v6, LONGLONG now) {
    uint8_t b[20] = { M0, M1, M2, 'P' };
    const uint32_t seq = ++p.seq;
    memcpy(b + 4, &g_nonce, 4); memcpy(b + 8, &seq, 4); memcpy(b + 12, &now, 8);
    auto &pe = p.pend[p.pend_next]; p.pend_next = (p.pend_next + 1) % kPend;
    pe.seq = seq; pe.t = now; pe.v6 = v6; pe.used = true;
    if (v6) send6(p, b, sizeof(b)); else send4(p, b, sizeof(b));
}

const char *txt6(const in6_addr &a, char *buf) { inet_ntop(AF_INET6, (void *)&a, buf, 64); return buf; }

// a control datagram from a peer (over IPv4: p from its address; over IPv6: p from its IPv6 address)
void control(Peer &p, bool v6, const uint8_t *b, int n, LONGLONG now) {
    if (n < 4) return;
    switch (b[3]) {
    case 'H':
        if (v6 || n < 26) return;
        {
            sockaddr_in6 a{}; a.sin6_family = AF_INET6; memcpy(&a.sin6_addr, b + 4, 16); memcpy(&a.sin6_port, b + 20, 2);
            const bool changed = !p.have6 || memcmp(&a.sin6_addr, &p.a6.sin6_addr, 16) || a.sin6_port != p.a6.sin6_port;
            p.have6 = true; p.a6 = a;
            if (changed) {
                char t[64]; const uint8_t *ip = (const uint8_t *)&p.ip;
                ov_log("net ipv6: rival %u.%u.%u.%u:%u has IPv6 [%s]:%u%s", ip[0], ip[1], ip[2], ip[3], ntohs(p.port),
                       txt6(a.sin6_addr, t), ntohs(a.sin6_port), g_have_my6 ? ", trying it" : " (this PC has none)");
                if (now - p.hello_sent > ms(200)) hello(p, now);   // answer at once: both start probing sooner
            }
        }
        break;
    case 'P':
        if (n < 20) return;
        {
            uint8_t a[20]; memcpy(a, b, 20); a[3] = 'A';
            if (v6) send6(p, a, 20); else send4(p, a, 20);
        }
        break;
    case 'A':
        if (n < 20 || rd32(b + 4) != g_nonce) return;
        {
            const uint32_t seq = rd32(b + 8);
            for (auto &pe : p.pend)
                if (pe.used && pe.seq == seq && pe.v6 == v6) {
                    pe.used = false;
                    const float m = (float)((now - pe.t) * 1000.0 / g_freq.QuadPart);
                    if (v6) { rtt_add(p.r6, m); p.last_a6 = now; } else { rtt_add(p.r4, m); p.last_a4 = now; }
                    break;
                }
        }
        break;
    }
}

int WSAAPI hook_sendto(SOCKET s, const char *buf, int len, int flags, const sockaddr *to, int tolen) {
    if (to && to->sa_family == AF_INET && len > 0) {
        const sockaddr_in *a = (const sockaddr_in *)to;
        bool via6 = false; sockaddr_in6 a6;
        EnterCriticalSection(&g_cs);
        if (g_game == INVALID_SOCKET) g_game = s;
        Peer *p = peer4(a->sin_addr.s_addr, a->sin_port, false);
        if (p) { set_sock(*p, s); p->seen = qpc(); if (p->up) { via6 = true; a6 = p->a6; p->sent6++; } }
        LeaveCriticalSection(&g_cs);
        if (via6 && g6 != INVALID_SOCKET) {
            const int r = sendto(g6, buf, len, 0, (const sockaddr *)&a6, sizeof(a6));
            if (r == len) { InterlockedIncrement(&g_sent6); return len; }
        }
    }
    return real_sendto(s, buf, len, flags, to, tolen);
}

int WSAAPI hook_recvfrom(SOCKET s, char *buf, int len, int flags, sockaddr *from, int *fromlen) {
    for (;;) {
        int r = real_recvfrom(s, buf, len, flags, from, fromlen);
        if (r < 4 || !from || from->sa_family != AF_INET) return r;
        sockaddr_in *f = (sockaddr_in *)from;
        const uint8_t *d = (const uint8_t *)buf;
        if (d[0] != M0 || d[1] != M1 || d[2] != M2) {
            if (!(flags & MSG_PEEK) && marked(d, r)) {   // a rival with this overlay
                const LONGLONG now = qpc();
                EnterCriticalSection(&g_cs);
                Peer *p = peer4(f->sin_addr.s_addr, f->sin_port, true);
                p->seen = now; if (p->s == INVALID_SOCKET) set_sock(*p, s);
                if (!p->mark) { const uint8_t *ip = (const uint8_t *)&p->ip; ov_log("net ipv6: rival %u.%u.%u.%u:%u has this overlay", ip[0], ip[1], ip[2], ip[3], ntohs(p->port)); }
                p->mark = now;
                LeaveCriticalSection(&g_cs);
            }
            return r;
        }
        if (d[3] == 'I' && r >= kHdr && f->sin_port == g_inj_addr.sin_port && f->sin_addr.s_addr == g_inj_addr.sin_addr.s_addr) {
            // a datagram that came over IPv6: give it to the game as the IPv4 rival sent it
            f->sin_addr.s_addr = rd32(d + 4); memcpy(&f->sin_port, d + 8, 2);
            if (r - kHdr >= 4 && d[kHdr] == M0 && d[kHdr + 1] == M1 && d[kHdr + 2] == M2) {   // our control, over IPv6
                uint8_t tmp[64]; int n = r - kHdr;
                if (flags & MSG_PEEK) {
                    uint8_t full[80]; sockaddr_in f2; int fl2 = sizeof(f2);
                    int m = real_recvfrom(s, (char *)full, sizeof(full), flags & ~MSG_PEEK, (sockaddr *)&f2, &fl2);
                    if (m <= kHdr) continue;
                    n = m - kHdr; memcpy(tmp, full + kHdr, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp));
                } else memcpy(tmp, d + kHdr, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp));
                if (n > (int)sizeof(tmp)) n = sizeof(tmp);
                const LONGLONG now = qpc();
                EnterCriticalSection(&g_cs);
                if (Peer *p = peer4(f->sin_addr.s_addr, f->sin_port, false)) control(*p, true, tmp, n, now);
                LeaveCriticalSection(&g_cs);
                continue;
            }
            memmove(buf, buf + kHdr, r - kHdr);
            return r - kHdr;
        }
        // our control datagram over the IPv4 path: never for the game
        uint8_t tmp[64]; int n = r;
        if (flags & MSG_PEEK) {   // take it off the socket for real
            sockaddr_in f2; int fl2 = sizeof(f2);
            n = real_recvfrom(s, (char *)tmp, sizeof(tmp), flags & ~MSG_PEEK, (sockaddr *)&f2, &fl2);
            if (n <= 0) return n;
        } else memcpy(tmp, d, n < (int)sizeof(tmp) ? n : (int)sizeof(tmp));
        if (n > (int)sizeof(tmp)) n = sizeof(tmp);
        const LONGLONG now = qpc();
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer4(f->sin_addr.s_addr, f->sin_port, tmp[3] == 'H')) {
            p->seen = now; if (p->s == INVALID_SOCKET) set_sock(*p, s);
            if (tmp[3] == 'H' && !p->mark) p->mark = now;   // it saw our mark: it has the overlay too
            control(*p, false, tmp, n, now);
        }
        LeaveCriticalSection(&g_cs);
        // next datagram (a non-blocking socket says "would block" when there is none)
    }
}

// ---- the worker: IPv6 socket, hellos, probes, the switch
bool my_ipv6(in6_addr *out) {
    if (g_cfg.force_addr[0]) return inet_pton(AF_INET6, g_cfg.force_addr, out) == 1;
    // the address Windows would use to reach the IPv6 internet (connect sends nothing on UDP)
    SOCKET t = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (t == INVALID_SOCKET) return false;
    sockaddr_in6 g{}; g.sin6_family = AF_INET6; g.sin6_port = htons(53);
    inet_pton(AF_INET6, "2001:4860:4860::8888", &g.sin6_addr);
    bool ok = false;
    if (connect(t, (sockaddr *)&g, sizeof(g)) == 0) {
        sockaddr_in6 me{}; int l = sizeof(me);
        if (getsockname(t, (sockaddr *)&me, &l) == 0) {
            const uint8_t *b = me.sin6_addr.s6_addr;
            // a public address (2000::/3), not one tunnelled over IPv4 (Teredo 2001::/32, 6to4 2002::/16)
            const bool teredo = b[0] == 0x20 && b[1] == 0x01 && b[2] == 0 && b[3] == 0, six2four = b[0] == 0x20 && b[1] == 0x02;
            if ((b[0] & 0xE0) == 0x20 && !teredo && !six2four) { *out = me.sin6_addr; ok = true; }
        }
    }
    closesocket(t);
    return ok;
}

bool open_sockets(void) {
    sockaddr_in gl{}; int l = sizeof(gl);
    if (getsockname(g_game, (sockaddr *)&gl, &l) != 0 || gl.sin_family != AF_INET) return false;
    g_game_local = gl;
    if (g_game_local.sin_addr.s_addr == htonl(INADDR_ANY)) g_game_local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ginj = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in il{}; il.sin_family = AF_INET; il.sin_addr = g_game_local.sin_addr;
    if (ginj == INVALID_SOCKET || bind(ginj, (sockaddr *)&il, sizeof(il)) != 0) return false;
    l = sizeof(g_inj_addr); getsockname(ginj, (sockaddr *)&g_inj_addr, &l);
    g_have_my6 = my_ipv6(&g_my6);
    if (!g_have_my6) { snprintf(g_status, sizeof(g_status), "on, but this PC has no public IPv6: IPv4 only"); ov_log("net ipv6: %s", g_status); return true; }
    g6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (g6 == INVALID_SOCKET) { g_have_my6 = false; return true; }
    DWORD on = 1; setsockopt(g6, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&on, sizeof(on));
    sockaddr_in6 b{}; b.sin6_family = AF_INET6; b.sin6_port = gl.sin_port;   // the game's port number, else any
    if (bind(g6, (sockaddr *)&b, sizeof(b)) != 0) { b.sin6_port = 0; if (bind(g6, (sockaddr *)&b, sizeof(b)) != 0) { closesocket(g6); g6 = INVALID_SOCKET; g_have_my6 = false; return true; } }
    sockaddr_in6 me{}; l = sizeof(me); getsockname(g6, (sockaddr *)&me, &l); g_my6port = me.sin6_port;
    u_long nb = 1; ioctlsocket(g6, FIONBIO, &nb);   // recv6_all reads until there is nothing left
    char t[64];
    snprintf(g_status, sizeof(g_status), "on: this PC [%s]:%u; no rival with IPv6 and this overlay yet", txt6(g_my6, t), ntohs(g_my6port));
    ov_log("net ipv6: %s", g_status);
    return true;
}

void recv6_all(LONGLONG now) {
    uint8_t buf[2048];
    for (;;) {
        sockaddr_in6 f{}; int fl = sizeof(f);
        const int n = recvfrom(g6, (char *)buf + kHdr, sizeof(buf) - kHdr, 0, (sockaddr *)&f, &fl);
        if (n <= 0) return;
        if (g_ignore6) continue;
        EnterCriticalSection(&g_cs);
        Peer *p = peer6(f);
        if (!p) { LeaveCriticalSection(&g_cs); continue; }   // not a rival that said hello
        const uint8_t *d = buf + kHdr;
        // control datagrams go through the game's socket too: the probes over IPv6 then wait for the game to read
        // its socket like the ones over IPv4 (and like the game's own data), so the two pings compare fairly
        const bool ctl = n >= 4 && d[0] == M0 && d[1] == M1 && d[2] == M2;
        if (!ctl) { p->recv6++; if (marked(d, n)) p->mark = now; }   // its pings come this way now
        p->seen = now;
        uint8_t *h = buf; h[0] = M0; h[1] = M1; h[2] = M2; h[3] = 'I';
        memcpy(h + 4, &p->ip, 4); memcpy(h + 8, &p->port, 2); h[10] = h[11] = 0;
        const sockaddr_in to = p->local.sin_family == AF_INET ? p->local : g_game_local;
        LeaveCriticalSection(&g_cs);
        if (!ctl) InterlockedIncrement(&g_recv6);
        if (sendto(ginj, (const char *)buf, n + kHdr, 0, (const sockaddr *)&to, sizeof(to)) == n + kHdr && !ctl) InterlockedIncrement(&g_injected);
    }
}

void tick(LONGLONG now) {
    int overlay = 0, up = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) {
        if (!p.used || !p.mark) continue;
        if (now - p.mark > ms(5000)) {   // no marked ping for 5 s: the battle is over (or the rival is gone)
            if (p.up) { p.up = false; p.r6 = Rtt{}; p.r4 = Rtt{}; }
            continue;
        }
        overlay++;
        if (!g_have_my6) continue;
        if (now - p.hello_sent >= ms(p.up ? 5000 : 1000)) hello(p, now);
        if (!p.have6) continue;
        if (now - p.probe_sent >= ms(250)) { probe(p, true, now); probe(p, false, now); p.probe_sent = now; }
        const uint8_t *ip = (const uint8_t *)&p.ip;
        const float m6 = rtt_min(p.r6), m4 = rtt_min(p.r4);
        if (!p.up) {
            if (p.r6.n >= 3 && p.r4.n >= 3 && now - p.last_a6 < ms(500) && m6 <= m4 + g_cfg.margin_ms &&
                (!p.down_at || now - p.down_at >= ms(10000))) {   // after a fall back, 10 s before trying again
                p.up = true; p.up_since = now;
                ov_log("net ipv6: rival %u.%u.%u.%u:%u now over IPv6 (ping %.0f ms, IPv4 path %.0f ms)", ip[0], ip[1], ip[2], ip[3], ntohs(p.port), m6, m4);
            }
        } else {
            // slower = more than one game frame (16.7 ms) above the margin for 3 s: the game reads its socket once a frame,
            // so a ping moves in frame steps (17 / 33 ms on a LAN) and one step alone is not a slower path
            const bool slow = p.r4.n >= 3 && m6 > m4 + g_cfg.margin_ms + 20;
            if (!slow) p.slow_since = 0; else if (!p.slow_since) p.slow_since = now;
            char slower[80];
            snprintf(slower, sizeof(slower), "IPv6 slower than IPv4 for 3 s: %.0f vs %.0f ms", m6, m4);
            const char *why = now - p.last_a6 > ms(700) ? "IPv6 stopped answering"
                            : slow && now - p.slow_since >= ms(3000) ? slower : nullptr;
            if (why) {
                p.slow_since = 0;
                p.up = false; p.r6 = Rtt{}; p.down_at = now;
                ov_log("net ipv6: rival %u.%u.%u.%u:%u back to IPv4 (%s; %ld datagrams went over IPv6, %ld came)", ip[0], ip[1], ip[2], ip[3], ntohs(p.port), why, p.sent6, p.recv6);
            }
        }
        if (p.up) up++;
    }
    LeaveCriticalSection(&g_cs);
    if (g_have_my6 && overlay) {
        char t[64];
        snprintf(g_status, sizeof(g_status), "on: this PC [%s]:%u; %d of %d rival%s with this overlay over IPv6", txt6(g_my6, t), ntohs(g_my6port),
                 up, overlay, overlay == 1 ? "" : "s");
    }
}

DWORD WINAPI worker(LPVOID) {
    while (g_game == INVALID_SOCKET) Sleep(200);
    Sleep(100);
    if (!open_sockets()) { snprintf(g_status, sizeof(g_status), "couldn't open its sockets: IPv4 only"); ov_log("net ipv6: %s", g_status); return 0; }
    for (;;) {
        const LONGLONG now = qpc();
        if (g6 != INVALID_SOCKET) {
            fd_set rs; FD_ZERO(&rs); FD_SET(g6, &rs);
            timeval tv{ 0, 20000 };
            if (select(0, &rs, nullptr, nullptr, &tv) > 0) recv6_all(qpc());
        } else Sleep(50);
        tick(qpc());
        (void)now;
    }
}

}  // namespace

bool nv6_apply(uint8_t *iat_base, const NetV6Config &c) {
    if (!c.enabled) { snprintf(g_status, sizeof(g_status), "off"); return false; }
    g_cfg = c;
    if (g_cfg.margin_ms < 0) g_cfg.margin_ms = 0; if (g_cfg.margin_ms > 50) g_cfg.margin_ms = 50;
    InitializeCriticalSection(&g_cs);
    QueryPerformanceFrequency(&g_freq);
    LARGE_INTEGER t; QueryPerformanceCounter(&t);
    g_nonce = (uint32_t)(t.QuadPart ^ (GetCurrentProcessId() * 2654435761u)) | 1;
    bool s_ok = ov_patch_iat(iat_base, 20, "sendto", (void *)hook_sendto, (void **)&real_sendto);
    bool r_ok = s_ok && ov_patch_iat(iat_base, 17, "recvfrom", (void *)hook_recvfrom, (void **)&real_recvfrom);
    if (!r_ok) {
        if (s_ok) ov_patch_iat(iat_base, 20, "sendto", (void *)real_sendto, nullptr);
        snprintf(g_status, sizeof(g_status), "sendto / recvfrom not in the exe's imports, off");
        ov_log("net ipv6: %s", g_status);
        return false;
    }
    snprintf(g_status, sizeof(g_status), "on: waiting for the game's socket");
    if (HANDLE h = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr)) CloseHandle(h);
    ov_log("net ipv6: on (margin %d ms%s%s)", g_cfg.margin_ms, g_cfg.force_addr[0] ? ", address " : "", g_cfg.force_addr);
    return true;
}

const char *nv6_status(void) { return g_status; }

int nv6_path(uint32_t ip, uint16_t port) {
    if (!g_freq.QuadPart) return 0;   // off (nv6_apply never ran)
    int r = 0;
    EnterCriticalSection(&g_cs);
    if (Peer *p = peer4(ip, port, false)) r = p->up ? 2 : (p->mark ? 1 : 0);
    LeaveCriticalSection(&g_cs);
    return r;
}

NetV6Stats nv6_stats(void) {
    NetV6Stats s{};
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) if (p.used && p.mark) { s.peers_overlay++; if (p.up) s.peers_up++; }
    LeaveCriticalSection(&g_cs);
    s.sent6 = g_sent6; s.recv6 = g_recv6; s.injected = g_injected;
    return s;
}

bool nv6_test_detect(char *out, int cap) {
    in6_addr a; if (!my_ipv6(&a)) return false;
    inet_ntop(AF_INET6, &a, out, cap); return true;
}

void nv6_test_ignore_v6(bool on) { InterlockedExchange(&g_ignore6, on ? 1 : 0); }
