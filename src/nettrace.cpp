// Online traffic trace (read only; for the input-redundancy work). net_trace=1 in EXVSOverlay.ini.
//
// The exe's sendto / recvfrom (ws2_32 ordinals 20 / 17) are swapped in its import table for wrappers that pass every
// datagram through untouched and only count it. The game talks the same "RUDP" as the Live Monitor (LiteMonitor
// rudp/chunk.*): a datagram is a row of chunks - C4 reliable message {seq +4, channel +8, len +12, link +16, data},
// C0 fragment, C1 control (01 ack {link, cumulative}, 02 connect, 03 accept, 04 close, 05 ping).
// Once a second, per peer address, EXVSOverlay_net.log gets: datagrams / bytes each way, chunk counts, channels seen,
// seq ranges, how many C4 arrived again (retransmissions) or after a gap (a lost datagram), acks, and the time from
// sending a seq to its ack. The first datagrams of each new peer are also dumped in hex.
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "nettrace.h"

void ov_log(const char *fmt, ...);
const char *ov_dir(void);

namespace {
typedef int (WSAAPI *SendToFn)(SOCKET, const char *, int, int, const sockaddr *, int);
typedef int (WSAAPI *RecvFromFn)(SOCKET, char *, int, int, sockaddr *, int *);
SendToFn real_sendto;
RecvFromFn real_recvfrom;
CRITICAL_SECTION g_cs;
char g_path[MAX_PATH];

constexpr int kPeers = 16, kChannels = 8, kDumps = 12, kSent = 256;
struct Dir { uint32_t dgrams, bytes, c4, c0, ack, ping, other, bad; };
struct Chan { uint32_t channel, lo, hi, again, gaps, count; bool used; };
struct Sent { uint32_t seq; LARGE_INTEGER t; };
struct Peer {
    uint32_t ip; uint16_t port; bool used;
    Dir out, in;
    Chan chin[kChannels], chout[kChannels];
    uint32_t last_in_seq[kChannels];       // highest C4 seq received per channel (index = chin slot)
    uint32_t ack_hi;                       // highest cumulative ack received
    Sent sent[kSent]; int sent_n;          // C4 seq sent, for ack timing
    double ack_ms_sum, ack_ms_max; uint32_t ack_ms_n;
    int dumps, battle_dumps, bad_dumps;
};
Peer g_peers[kPeers];
LARGE_INTEGER g_freq, g_last_flush;

uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

int chunk_size(const uint8_t *p, int n) {
    if (n < 2) return -1;
    if (p[0] == 0xC1) { switch (p[1]) { case 1: return 12; case 2: return 8; case 3: return 36; case 4: return 8; case 5: return 24; default: return -1; } }
    if (p[0] == 0xC4 && n >= 20) return 20 + rd16(p + 12);
    if (p[0] == 0xC0 && n >= 36) return 36 + rd16(p + 24);
    return -1;
}

Peer *peer_of(const sockaddr *a) {
    if (!a || a->sa_family != AF_INET) return nullptr;
    const sockaddr_in *s = (const sockaddr_in *)a;
    Peer *freep = nullptr;
    for (Peer &p : g_peers) {
        if (p.used && p.ip == s->sin_addr.s_addr && p.port == s->sin_port) return &p;
        if (!p.used && !freep) freep = &p;
    }
    if (!freep) return nullptr;
    memset(freep, 0, sizeof(*freep));
    freep->used = true; freep->ip = s->sin_addr.s_addr; freep->port = s->sin_port;
    return freep;
}

Chan *chan_of(Chan *tab, uint32_t channel) {
    for (int i = 0; i < kChannels; i++) if (tab[i].used && tab[i].channel == channel) return &tab[i];
    for (int i = 0; i < kChannels; i++) if (!tab[i].used) { tab[i].used = true; tab[i].channel = channel; tab[i].lo = 0xFFFFFFFF; return &tab[i]; }
    return nullptr;
}

void name_of(const Peer &p, char *out, size_t n) {
    const uint8_t *b = (const uint8_t *)&p.ip;
    snprintf(out, n, "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], ntohs(p.port));
}

// first kDumps datagrams of a peer, the first 8 carrying a C4 on channel 0 (battle inputs), the first 4 unparsable
bool has_c4_ch0(const uint8_t *d, int n, bool *unparsable) {
    bool c4 = false; int off = 0; *unparsable = false;
    while (off < n) {
        int sz = chunk_size(d + off, n - off);
        if (sz <= 0 || off + sz > n) { *unparsable = true; return c4; }
        if (d[off] == 0xC4 && rd32(d + off + 8) == 0) c4 = true;
        off += sz;
    }
    return c4;
}

void dump(Peer &p, const char *dir, const uint8_t *d, int n) {
    bool unparsable, battle = has_c4_ch0(d, n, &unparsable);
    if (p.dumps < kDumps) p.dumps++;
    else if (battle && p.battle_dumps < 8) p.battle_dumps++;
    else if (unparsable && p.bad_dumps < 4) p.bad_dumps++;
    else return;
    char who[32]; name_of(p, who, sizeof(who));
    FILE *f = fopen(g_path, "a"); if (!f) return;
    fprintf(f, "DUMP %s %s %d bytes:", dir, who, n);
    for (int i = 0; i < n && i < 160; i++) fprintf(f, "%s%02x", i % 32 ? " " : "\n  ", d[i]);
    fprintf(f, "\n"); fclose(f);
}

void parse(Peer &p, bool out, const uint8_t *d, int n) {
    Dir &dir = out ? p.out : p.in;
    dir.dgrams++; dir.bytes += (uint32_t)n;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    int off = 0;
    while (off < n) {
        int sz = chunk_size(d + off, n - off);
        if (sz <= 0 || off + sz > n) { dir.bad++; break; }
        const uint8_t *c = d + off;
        if (c[0] == 0xC4) {
            dir.c4++;
            uint32_t seq = rd32(c + 4), ch = rd32(c + 8);
            Chan *t = chan_of(out ? p.chout : p.chin, ch);
            if (t) {
                if (!out && t->count) {
                    int slot = (int)(t - p.chin);
                    uint32_t last = p.last_in_seq[slot];
                    if (seq <= last) t->again++;
                    else if (seq > last + 1) t->gaps++;
                    if (seq > last) p.last_in_seq[slot] = seq;
                } else if (!out) p.last_in_seq[t - p.chin] = seq;
                t->count++;
                if (seq < t->lo) t->lo = seq;
                if (seq > t->hi) t->hi = seq;
            }
            if (out && p.sent_n < kSent) { p.sent[p.sent_n].seq = seq; p.sent[p.sent_n].t = now; p.sent_n++; }
        } else if (c[0] == 0xC0) dir.c0++;
        else if (c[1] == 1) {
            dir.ack++;
            if (!out) {
                uint32_t cum = rd32(c + 8);
                if (cum > p.ack_hi) p.ack_hi = cum;
                int keep = 0;
                for (int i = 0; i < p.sent_n; i++) {
                    if (p.sent[i].seq <= cum) {   // acked: time it
                        double ms = (now.QuadPart - p.sent[i].t.QuadPart) * 1000.0 / g_freq.QuadPart;
                        p.ack_ms_sum += ms; p.ack_ms_n++; if (ms > p.ack_ms_max) p.ack_ms_max = ms;
                    } else p.sent[keep++] = p.sent[i];
                }
                p.sent_n = keep;
            }
        } else if (c[1] == 5) dir.ping++;
        else dir.other++;
        off += sz;
    }
}

void flush_if_due(void) {
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (now.QuadPart - g_last_flush.QuadPart < g_freq.QuadPart) return;
    g_last_flush = now;
    FILE *f = fopen(g_path, "a"); if (!f) return;
    SYSTEMTIME st; GetLocalTime(&st);
    for (Peer &p : g_peers) {
        if (!p.used || (!p.out.dgrams && !p.in.dgrams)) continue;
        char who[32]; name_of(p, who, sizeof(who));
        fprintf(f, "%02d:%02d:%02d %-21s out %u dg %u B (c4 %u c0 %u ack %u ping %u ?%u) | in %u dg %u B (c4 %u c0 %u ack %u ping %u ?%u bad %u)",
                st.wHour, st.wMinute, st.wSecond, who, p.out.dgrams, p.out.bytes, p.out.c4, p.out.c0, p.out.ack, p.out.ping, p.out.other,
                p.in.dgrams, p.in.bytes, p.in.c4, p.in.c0, p.in.ack, p.in.ping, p.in.other, p.in.bad);
        for (int i = 0; i < kChannels; i++) if (p.chout[i].used && p.chout[i].count)
            fprintf(f, " | out ch %x seq %u..%u n %u", p.chout[i].channel, p.chout[i].lo, p.chout[i].hi, p.chout[i].count);
        for (int i = 0; i < kChannels; i++) if (p.chin[i].used && p.chin[i].count)
            fprintf(f, " | in ch %x seq %u..%u n %u again %u gaps %u", p.chin[i].channel, p.chin[i].lo, p.chin[i].hi, p.chin[i].count, p.chin[i].again, p.chin[i].gaps);
        if (p.ack_ms_n) fprintf(f, " | ack %.1f ms avg %.1f max (unacked %d)", p.ack_ms_sum / p.ack_ms_n, p.ack_ms_max, p.sent_n);
        fprintf(f, "\n");
        memset(&p.out, 0, sizeof(p.out)); memset(&p.in, 0, sizeof(p.in));
        for (int i = 0; i < kChannels; i++) {
            p.chout[i].count = 0; p.chout[i].lo = 0xFFFFFFFF; p.chout[i].hi = 0;
            p.chin[i].count = 0; p.chin[i].lo = 0xFFFFFFFF; p.chin[i].hi = 0; p.chin[i].again = p.chin[i].gaps = 0;
            if (p.chin[i].used) p.chin[i].count = 0;
        }
        p.ack_ms_sum = p.ack_ms_max = 0; p.ack_ms_n = 0;
    }
    fclose(f);
}

int WSAAPI hook_sendto(SOCKET s, const char *buf, int len, int flags, const sockaddr *to, int tolen) {
    int r = real_sendto(s, buf, len, flags, to, tolen);
    if (r > 0) {
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer_of(to)) { dump(*p, "out", (const uint8_t *)buf, r); parse(*p, true, (const uint8_t *)buf, r); }
        flush_if_due();
        LeaveCriticalSection(&g_cs);
    }
    return r;
}

int WSAAPI hook_recvfrom(SOCKET s, char *buf, int len, int flags, sockaddr *from, int *fromlen) {
    int r = real_recvfrom(s, buf, len, flags, from, fromlen);
    if (r > 0 && from) {
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer_of(from)) { dump(*p, "in", (const uint8_t *)buf, r); parse(*p, false, (const uint8_t *)buf, r); }
        flush_if_due();
        LeaveCriticalSection(&g_cs);
    }
    return r;
}

}  // namespace

// exe import table: ws2_32 ordinal (or name) -> our function; *real gets the previous pointer (also used by netredund)
bool ov_patch_iat(uint8_t *base, WORD ordinal, const char *name, void *hook, void **real) {
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        if (_stricmp((const char *)(base + d->Name), "WS2_32.dll") != 0) continue;
        IMAGE_THUNK_DATA64 *names = (IMAGE_THUNK_DATA64 *)(base + (d->OriginalFirstThunk ? d->OriginalFirstThunk : d->FirstThunk));
        IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
        for (size_t i = 0; iat[i].u1.Function; i++) {
            bool match = IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)
                ? IMAGE_ORDINAL64(names[i].u1.Ordinal) == ordinal
                : strcmp((const char *)((IMAGE_IMPORT_BY_NAME *)(base + names[i].u1.AddressOfData))->Name, name) == 0;
            if (!match) continue;
            if (real) *real = (void *)iat[i].u1.Function;   // set before the swap: the hook may run right away
            DWORD old;
            if (!VirtualProtect(&iat[i].u1.Function, sizeof(void *), PAGE_READWRITE, &old)) return false;
            InterlockedExchangePointer((void **)&iat[i].u1.Function, hook);
            VirtualProtect(&iat[i].u1.Function, sizeof(void *), old, &old);
            return true;
        }
    }
    return false;
}

void nettrace_init(void) {
    InitializeCriticalSection(&g_cs);
    QueryPerformanceFrequency(&g_freq);
    QueryPerformanceCounter(&g_last_flush);
    snprintf(g_path, sizeof(g_path), "%sEXVSOverlay_net.log", ov_dir());
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    bool s_ok = ov_patch_iat(base, 20, "sendto", (void *)hook_sendto, (void **)&real_sendto);
    bool r_ok = s_ok && ov_patch_iat(base, 17, "recvfrom", (void *)hook_recvfrom, (void **)&real_recvfrom);
    if (!r_ok) {
        if (s_ok) ov_patch_iat(base, 20, "sendto", (void *)real_sendto, nullptr);   // put the original back
        ov_log("net trace: sendto / recvfrom not in the exe's imports, off");
        return;
    }
    ov_log("net trace: on -> %s (read only, one line per peer per second)", g_path);
}
