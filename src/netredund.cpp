// Input redundancy for online battles (net_redundancy=1 in EXVSOverlay.ini, off by default).
//
// In battle each PC sends its pad input once per frame to every other PC, directly: one reliable RUDP message
// (C4 chunk, channel 0, 8-byte payload) per datagram, ~60 a second (see nettrace.cpp for the format). When a datagram
// is lost the game only notices after its retransmit timer, and every PC waits for that input (a freeze / "stall").
// Here, each outgoing datagram that carries a channel-0 input also carries copies of the previous inputs to that peer
// that it hasn't acknowledged yet and the datagram doesn't already carry (oldest first, at most `copies`, none older than `max_age_ms`, the datagram never
// past `max_bytes`). A single lost datagram then costs nothing: the next one, 16 ms later, brings the input again.
//
// Why it is safe: the copies are the game's own chunks, byte for byte, placed before the game's datagram. The
// receiver already handles a message it has seen before (that is what a retransmission is: it drops it and acks again),
// one that comes before an earlier one (the game's own retransmissions arrive that way) and a datagram holding several chunks (input + ack + pings already travel together). The game's own send buffer,
// retransmissions and acks are untouched; only datagrams that parse completely are changed, and if a bigger datagram
// can't be sent the original goes out instead. Each PC can turn it on by itself (the other side needs nothing).
// Acks (C1 01 {link, last in-order seq}) coming back from the peer drop the inputs it already has.
// Idea: ServerOmega's exvs2-client hook ("InputRedundancy"); own code.
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "netredund.h"
#include "nettrace.h"

void ov_log(const char *fmt, ...);

namespace {
typedef int (WSAAPI *SendToFn)(SOCKET, const char *, int, int, const sockaddr *, int);
typedef int (WSAAPI *RecvFromFn)(SOCKET, char *, int, int, sockaddr *, int *);
SendToFn real_sendto;
RecvFromFn real_recvfrom;
CRITICAL_SECTION g_cs;
NetRedundConfig g_cfg;
bool g_on;
char g_status[160] = "off";

constexpr int kPeers = 16, kKeep = 32, kMaxChunk = 64;
struct Kept { uint32_t seq, link; LARGE_INTEGER t; uint8_t len; uint8_t raw[kMaxChunk]; bool used; };
struct Peer { uint32_t ip; uint16_t port; bool used; LARGE_INTEGER last; Kept kept[kKeep]; };
Peer g_peers[kPeers];
LARGE_INTEGER g_freq, g_last_report;
struct Stats { uint32_t dgrams, copies, most, failed; } g_win, g_total;   // last report window / since start

uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

int chunk_size(const uint8_t *p, int n) {
    if (n < 2) return -1;
    if (p[0] == 0xC1) { switch (p[1]) { case 1: return 12; case 2: return 8; case 3: return 36; case 4: return 8; case 5: return 24; default: return -1; } }
    if (p[0] == 0xC4 && n >= 20) return 20 + rd16(p + 12);
    if (p[0] == 0xC0 && n >= 36) return 36 + rd16(p + 24);
    return -1;
}

Peer *peer_of(const sockaddr *a, bool create, LARGE_INTEGER now) {
    const sockaddr_in *s = (const sockaddr_in *)a;
    Peer *oldest = &g_peers[0];
    for (Peer &p : g_peers) {
        if (p.used && p.ip == s->sin_addr.s_addr && p.port == s->sin_port) { p.last = now; return &p; }
        if (!p.used) { if (oldest->used) oldest = &p; }
        else if (oldest->used && p.last.QuadPart < oldest->last.QuadPart) oldest = &p;
    }
    if (!create) return nullptr;
    memset(oldest, 0, sizeof(*oldest));   // a free slot, or the least recently used peer
    oldest->used = true; oldest->ip = s->sin_addr.s_addr; oldest->port = s->sin_port; oldest->last = now;
    return oldest;
}

void keep(Peer &p, const uint8_t *c, int sz, LARGE_INTEGER now) {
    if (sz > kMaxChunk) return;
    const uint32_t seq = rd32(c + 4), link = rd32(c + 16);
    Kept *slot = nullptr;
    for (Kept &k : p.kept) {
        if (k.used && k.seq == seq && k.link == link) return;   // a retransmission of one we already hold
        if (!slot || (!k.used && slot->used) || (k.used && slot->used && k.t.QuadPart < slot->t.QuadPart)) slot = &k;
    }
    slot->used = true; slot->seq = seq; slot->link = link; slot->t = now; slot->len = (uint8_t)sz;
    memcpy(slot->raw, c, sz);
}

void report_if_due(LARGE_INTEGER now) {   // called with g_cs held; logs at most every 30 s, only when it worked
    if (now.QuadPart - g_last_report.QuadPart < g_freq.QuadPart * 30) return;
    g_last_report = now;
    if (!g_win.dgrams && !g_win.failed) return;
    ov_log("net redundancy: last 30 s: %u datagrams carried %u earlier inputs (up to %u in one)%s",
           g_win.dgrams, g_win.copies, g_win.most, g_win.failed ? ", some sent without copies (too big)" : "");
    g_win = Stats{};
}

int WSAAPI hook_sendto(SOCKET s, const char *buf, int len, int flags, const sockaddr *to, int tolen) {
    const uint8_t *d = (const uint8_t *)buf;
    if (!g_on || len <= 0 || len >= g_cfg.max_bytes || !to || to->sa_family != AF_INET || tolen < (int)sizeof(sockaddr_in))
        return real_sendto(s, buf, len, flags, to, tolen);
    // which channel-0 inputs does it carry? anything unparsable -> leave it alone
    uint32_t has[16], link = 0; int inputs = 0;
    for (int off = 0, sz; off < len; off += sz) {
        sz = chunk_size(d + off, len - off);
        if (sz <= 0 || off + sz > len) return real_sendto(s, buf, len, flags, to, tolen);
        if (d[off] != 0xC4 || rd32(d + off + 8) != 0) continue;
        const uint32_t l = rd32(d + off + 16);
        if (inputs && l != link) return real_sendto(s, buf, len, flags, to, tolen);
        if (inputs == 16) return real_sendto(s, buf, len, flags, to, tolen);
        link = l; has[inputs++] = rd32(d + off + 4);
    }
    if (!inputs) return real_sendto(s, buf, len, flags, to, tolen);

    uint8_t out[1024];
    int extra = 0, copies = 0;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    const LONGLONG max_age = g_freq.QuadPart * g_cfg.max_age_ms / 1000;
    EnterCriticalSection(&g_cs);
    Peer *p = peer_of(to, true, now);
    // inputs still unacked that this datagram doesn't carry, oldest first (the receiver delivers them in order).
    // Not only the ones before its lowest seq: with high ping the game puts its own retransmissions of old inputs
    // in the datagram too, and the inputs between those and the new one were left without a copy.
    const Kept *pick[kKeep]; int n = 0;
    for (const Kept &k : p->kept) {
        if (!k.used || k.link != link || now.QuadPart - k.t.QuadPart > max_age) continue;
        bool in_dgram = false;
        for (int i = 0; i < inputs; i++) if (has[i] == k.seq) in_dgram = true;
        if (!in_dgram) pick[n++] = &k;
    }
    for (int i = 1; i < n; i++) for (int j = i; j > 0 && pick[j]->seq < pick[j - 1]->seq; j--) { const Kept *t = pick[j]; pick[j] = pick[j - 1]; pick[j - 1] = t; }
    for (int i = 0; i < n && copies < g_cfg.copies && len + extra + pick[i]->len <= g_cfg.max_bytes; i++) {
        memcpy(out + extra, pick[i]->raw, pick[i]->len); extra += pick[i]->len; copies++;
    }
    for (int off = 0, sz; off < len; off += sz) {   // remember this datagram's inputs for the next ones
        sz = chunk_size(d + off, len - off);
        if (d[off] == 0xC4 && rd32(d + off + 8) == 0) keep(*p, d + off, sz, now);
    }
    LeaveCriticalSection(&g_cs);
    if (!copies) return real_sendto(s, buf, len, flags, to, tolen);

    memcpy(out + extra, buf, len);
    int r = real_sendto(s, (const char *)out, extra + len, flags, to, tolen);
    EnterCriticalSection(&g_cs);
    if (r == extra + len) {
        g_win.dgrams++; g_win.copies += copies; if ((uint32_t)copies > g_win.most) g_win.most = copies;
        g_total.dgrams++; g_total.copies += copies; if ((uint32_t)copies > g_total.most) g_total.most = copies;
    } else if (r == SOCKET_ERROR) { g_win.failed++; g_total.failed++; }
    report_if_due(now);
    LeaveCriticalSection(&g_cs);
    if (r != SOCKET_ERROR) return len;   // the game sees exactly what it asked for
    return real_sendto(s, buf, len, flags, to, tolen);   // too big or refused: send the game's own datagram
}

int WSAAPI hook_recvfrom(SOCKET s, char *buf, int len, int flags, sockaddr *from, int *fromlen) {
    int r = real_recvfrom(s, buf, len, flags, from, fromlen);
    if (r <= 0 || !g_on || !from || from->sa_family != AF_INET) return r;
    const uint8_t *d = (const uint8_t *)buf;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    EnterCriticalSection(&g_cs);
    if (Peer *p = peer_of(from, false, now)) {
        for (int off = 0, sz; off < r; off += sz) {   // acks: {link, last seq received in order}
            sz = chunk_size(d + off, r - off);
            if (sz <= 0 || off + sz > r) break;
            if (d[off] != 0xC1 || d[off + 1] != 1) continue;
            const uint32_t link = rd32(d + off + 4), cum = rd32(d + off + 8);
            for (Kept &k : p->kept) if (k.used && k.link == link && k.seq <= cum) k.used = false;
        }
    }
    LeaveCriticalSection(&g_cs);
    return r;
}
}  // namespace

NetRedundConfig nr_sanitize(NetRedundConfig c) {
    if (c.copies < 1) c.copies = 1; if (c.copies > 16) c.copies = 16;
    if (c.max_age_ms < 50) c.max_age_ms = 50; if (c.max_age_ms > 1000) c.max_age_ms = 1000;
    if (c.max_bytes < 128) c.max_bytes = 128; if (c.max_bytes > 1024) c.max_bytes = 1024;
    return c;
}

void netredund_init(const NetRedundConfig &in) {
    if (!in.enabled) { snprintf(g_status, sizeof(g_status), "off"); return; }
    g_cfg = nr_sanitize(in);
    InitializeCriticalSection(&g_cs);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_last_report);
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    bool s_ok = ov_patch_iat(base, 20, "sendto", (void *)hook_sendto, (void **)&real_sendto);
    bool r_ok = s_ok && ov_patch_iat(base, 17, "recvfrom", (void *)hook_recvfrom, (void **)&real_recvfrom);
    if (!r_ok) {
        if (s_ok) ov_patch_iat(base, 20, "sendto", (void *)real_sendto, nullptr);
        snprintf(g_status, sizeof(g_status), "sendto / recvfrom not in the exe's imports, off");
        ov_log("net redundancy: %s", g_status);
        return;
    }
    g_on = true;
    snprintf(g_status, sizeof(g_status), "on: up to %d earlier inputs per datagram, %d ms back, datagrams up to %d bytes",
             g_cfg.copies, g_cfg.max_age_ms, g_cfg.max_bytes);
    ov_log("net redundancy: %s", g_status);
}

const char *nr_status(void) {
    static char s[256];
    if (!g_on) return g_status;
    EnterCriticalSection(&g_cs);
    Stats t = g_total;
    LeaveCriticalSection(&g_cs);
    snprintf(s, sizeof(s), "%s. Sent so far: %u datagrams with %u earlier inputs%s", g_status, t.dgrams, t.copies,
             t.failed ? " (some too big, sent plain)" : "");
    return s;
}
