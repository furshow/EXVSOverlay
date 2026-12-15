// Online input delay from the measured ping (phase 2 of the adaptive delay design; net_delay_ping=1, needs net_delay=1).
//
// The game starts every online battle at delay 4 and only raises it after frames have already frozen (the ramp of
// 0xDD5F92, retuned by netdelay.cpp). With a far rival that means the first seconds of the match stutter. Here:
//  - The RUDP pings the PCs already exchange (C1 05 {link, counter, request flag}; ~120 requests a second, also
//    before the battle) are timed in the sendto / recvfrom import hooks: request out -> response with the same
//    counter back = one round trip. Only pings sent while battle inputs (C4 channel 0) flow with that peer count,
//    and in a battle only those sent from 1 s after its frames start moving: while loading, the game answers pings
//    late (tests: 200-850 ms before the battle, 17 ms in it on LAN), and the last loading pings are still coming back
//    when the frames start (a LAN test started at 7 from a p90 of 184 ms). Peers with battle inputs in the last 3 s
//    are the battle peers (the Live Monitor uses other channels and is left out).
//  - The answer leaves with the rival's next frame (~1 frame later), so the network part of the round trip is
//    p90 - 16.7 ms. Target delay = 1 + ceil(((p90 - 16.7) / 2 + net_delay_ping_ms) / 16.67 ms) over the last 5 s,
//    the worst battle peer counts (LAN -> 2, 100 ms -> 4, 200 ms -> 7).
//  - Once per battle frame (call of the local-input step at 0xDD5E03, battle controller) the delay goes up by one
//    while it is below the target: right away in the first 10 s after the battle frames start moving, later only
//    if the target stayed above for 2 s, at most once a second, never above net_delay_max. Raising is exactly what the game's own PadDelayInc
//    (0x32F440) does: `inc [PadSync+4]`, with its peer check (more than one peer), but also in LAN / In Store battles, where the game
//    locks its own raise (+0xC4 set, see np_tick).
//  - Lowering: the game's PadDelayDec (0x32F490) skips the `dec` as soon as one rival's inputs for the next `delay`
//    frames are all here, which on a good connection is always: in the tests the game's ramp never lowered, so one
//    LAN hiccup kept a battle at 8. Here, after the first 10 s: down by one (the same `dec [PadSync+4]`) when the
//    ping asks for at least 2 fewer frames and no frame froze in the last 5 s, at most once every 5 s, never below
//    net_delay_min, and never within 10 s of a raise (ours or the game's ramp: a hold, so a late input doesn't make
//    the delay bounce). A mid-battle raise is +2 at once when the ping asks for 3 or more above the delay. If 4+ frames freeze in the 10 s after a lowering, it doesn't go below that delay again in that
//    battle. A lowered delay only means one frame with no new local input sampled; the inputs keep their frames.
//  - At the battle start (first 10 s) it also goes DOWN from the game's 4 to what the ping asks, one frame a second,
//    never below net_delay_min (2 by default): LAN and close rivals play at 2-3 instead of 4.
//  - If the game's ramp lowered the delay below what the ping asked, the connection proved good at that delay:
//    from then on in that battle it only raises again when the ping asks for 2 more.
//  - Jitter: the margin also grows with the ping's spread: + net_delay_jitter % (100) of (p95 - p50) / 2, at most
//    33 ms more. A steady connection keeps its delay; one with spikes (Wi-Fi, mobile data) asks for a frame or two more.
//  - Agreed delay (net_delay_agree=1): each PC's delay protects its RIVALS (its inputs leave `delay` frames ahead), so
//    one PC at 2 and the other at 5 means the second keeps freezing for the first's late inputs. What this PC asks for
//    travels in the bytes of the game's own pings that the game never reads (see put_want); the target is the highest
//    asked by this PC and its battle rivals in the last 2 s. In 2v2 every PC pings every other, so all end up at the
//    same delay. Rivals without this overlay send nothing and change nothing.
// Inputs are tagged with their frame, so each PC can do this on its own (no desync).
// Idea: ServerOmega's exvs2-client hook ("SmartDelay" / "StartDelayFromPing" / "AgreedStartDelay" / "JitterAwareDelay");
// own code.
#include <winsock2.h>
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <math.h>
#include "netping.h"
#include "netreport.h"
#include "netdelay.h"
#include "nettrace.h"
#include "framepacer.h"

void ov_log(const char *fmt, ...);

namespace {
typedef int (WSAAPI *SendToFn)(SOCKET, const char *, int, int, const sockaddr *, int);
typedef int (WSAAPI *RecvFromFn)(SOCKET, char *, int, int, sockaddr *, int *);
SendToFn real_sendto;
RecvFromFn real_recvfrom;
CRITICAL_SECTION g_cs;
NetPingConfig g_cfg;
bool g_hooked;
char g_status[200] = "off";
LARGE_INTEGER g_freq;

constexpr int kPeers = 16, kReq = 64, kSamples = 512;
struct Req { uint64_t counter; LONGLONG t; bool used; };
struct Sample { LONGLONG t, sent; float ms; };   // answer time, request time
struct Peer {
    uint32_t ip; uint16_t port; bool used; LONGLONG last_seen, last_input;
    int want; LONGLONG want_t;   // the delay this rival's overlay asks for (agreed delay), when it last said so
    bool v2;                     // its overlay reads the v2 ping bytes (sub-frame sync)
    LONGLONG dsf_t;              // its overlay has the desync finder on (when it last said so)
    struct Ph { LONGLONG t; float d; } ph[64]; int ph_next;   // D = our battle clock at arrival - its clock at sending
    float peer_d; LONGLONG peer_d_t;                          // the D it measures towards us (its min of 2 s)
    Req req[kReq]; int req_next;
    Sample s[kSamples]; int s_next, s_n;
};
Peer g_peers[kPeers];

uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
LONGLONG qpc(void) { LARGE_INTEGER t; QueryPerformanceCounter(&t); return t.QuadPart; }

int chunk_size(const uint8_t *p, int n) {
    if (n < 2) return -1;
    if (p[0] == 0xC1) { switch (p[1]) { case 1: return 12; case 2: return 8; case 3: return 36; case 4: return 8; case 5: return 24; default: return -1; } }
    if (p[0] == 0xC4 && n >= 20) return 20 + rd16(p + 12);
    if (p[0] == 0xC0 && n >= 36) return 36 + rd16(p + 24);
    return -1;
}

Peer *peer_of(const sockaddr *a, bool create, LONGLONG now) {
    if (!a || a->sa_family != AF_INET) return nullptr;
    const sockaddr_in *s = (const sockaddr_in *)a;
    Peer *slot = nullptr;
    for (Peer &p : g_peers) {
        if (p.used && p.ip == s->sin_addr.s_addr && p.port == s->sin_port) { p.last_seen = now; return &p; }
        if (!slot || (!p.used && slot->used) || (p.used && slot->used && p.last_seen < slot->last_seen)) slot = &p;
    }
    if (!create) return nullptr;
    memset(slot, 0, sizeof(*slot));   // a free slot, or the peer heard from the longest ago
    slot->used = true; slot->ip = s->sin_addr.s_addr; slot->port = s->sin_port; slot->last_seen = now;
    return slot;
}

// Agreed delay: the delay this PC asks for travels in the pings the game already sends (C1 05, 24 bytes). Bytes
// 17..23 of a ping are never read by the game: it sends whatever was on its stack there (captures show random values,
// even different in a request and its answer), so a rival without this overlay ignores them like it always did.
//   +17 'X' +18 'D' +19 version 1 +20 delay asked (2..12) +21 flags (bit 0: fixed delay) +22 0 +23 checksum
// v1 flags bit 1: "this overlay reads v2". To a rival that said so (or sent v2) the pings carry v2 (sub-frame time
// sync, net_subframe_sync=1; an old overlay checks +18 'D' and ignores it):
//   +17 'X' +18 2 +19 delay asked (bits 0-3) | fixed (bit 4) +20 battle frame (low 8 bits) +21 how far into that frame
//   (1/256) +22 the D this PC measures towards the receiver (signed, 1/16 frame; -128 = none) +23 checksum
// D = receiver's battle clock at arrival - sender's at sending = clock offset + one-way trip. Both ways known, the
// offset is (D_ours - D_theirs) / 2: the trip cancels, no round trip needed.
volatile LONG g_want, g_want_fixed;   // what this PC asks for (0 = nothing yet)
bool g_sub;                           // net_subframe_sync
bool g_dsf;                           // desync finder on (said in the ping bytes)
void (*g_frame_cb)(void *pad, uint32_t frame);   // desync finder: called once per new battle frame
CRITICAL_SECTION g_clk_cs; uint32_t g_clk_frame; LONGLONG g_clk_t; bool g_clk_ok;   // battle clock (np_tick)
bool battle_clock(LONGLONG now, double *c) {   // battle frame + fraction since it started (< 1: frozen = behind)
    EnterCriticalSection(&g_clk_cs);
    const bool ok = g_clk_ok; const uint32_t f = g_clk_frame; const LONGLONG t = g_clk_t;
    LeaveCriticalSection(&g_clk_cs);
    if (!ok) return false;
    double frac = (now - t) * 60.0 / (double)g_freq.QuadPart;
    if (frac > 0.999) frac = 0.999; if (frac < 0) frac = 0;
    *c = f + frac;
    return true;
}
uint8_t sum2(const uint8_t *c) { uint8_t x = 0x5A; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ c[i]) * 29 + 11); return x; }
float min_d(const Peer::Ph *ph, LONGLONG now, int *n) {   // min D over the last 2 s (the fastest trip), 1e9 = too few
    float m = 1e9f; int k = 0;
    for (int i = 0; i < 64; i++) { const Peer::Ph &h = ph[i]; if (h.t && now - h.t <= g_freq.QuadPart * 2) { k++; if (h.d < m) m = h.d; } }
    if (n) *n = k;
    return k >= 5 ? m : 1e9f;
}
uint8_t want_sum(const uint8_t *c) { uint8_t x = 0xA5; for (int i = 17; i < 23; i++) x = (uint8_t)((x ^ c[i]) * 31 + 7); return x; }
void put_want(uint8_t *c, int want, bool fixed) {
    c[17] = 'X'; c[18] = 'D'; c[19] = 1; c[20] = (uint8_t)want; c[21] = (fixed ? 1 : 0) | (g_sub ? 2 : 0) | (g_dsf ? 4 : 0); c[22] = 0; c[23] = want_sum(c);
}
// v2 (the clock is read here, at sending)
bool put_v2(uint8_t *c, int want, bool fixed, const Peer::Ph *ph, LONGLONG now) {
    double clk;
    if (!battle_clock(now, &clk)) return false;
    const uint32_t f = (uint32_t)clk;
    const float md = min_d(ph, now, nullptr);
    int dq = md > 1e8f ? -128 : (int)(md * 16 + (md >= 0 ? 0.5f : -0.5f));
    if (dq != -128) { if (dq > 127) dq = 127; if (dq < -127) dq = -127; }
    c[17] = 'X'; c[18] = 2; c[19] = (uint8_t)((want & 15) | (fixed ? 16 : 0) | (g_dsf ? 32 : 0)); c[20] = (uint8_t)f;
    c[21] = (uint8_t)((clk - f) * 256); c[22] = (uint8_t)(int8_t)dq; c[23] = sum2(c);
    return true;
}
int get_want(const uint8_t *c) {   // 0 = none
    if (c[17] == 'X' && c[18] == 2 && c[23] == sum2(c)) return c[19] & 15;
    if (c[17] != 'X' || c[18] != 'D' || c[19] != 1 || c[22] != 0 || c[23] != want_sum(c)) return 0;
    return c[20] >= 1 && c[20] <= 15 ? c[20] : 0;
}
// a received ping: v2 -> a D sample and the D the rival reports; v1 with bit 1 -> it reads v2
void got_ping_bytes(Peer &p, const uint8_t *c, LONGLONG now) {
    if (c[17] != 'X') return;
    if (c[18] == 'D' && c[19] == 1 && c[22] == 0 && c[23] == want_sum(c)) { if (c[21] & 2) p.v2 = true; return; }
    if (c[18] != 2 || c[23] != sum2(c)) return;
    p.v2 = true;
    if (c[22] != 0x80) { p.peer_d = (int8_t)c[22] / 16.0f; p.peer_d_t = now; }
    double clk;
    if (!battle_clock(now, &clk)) return;
    const double theirs = c[20] + c[21] / 256.0;
    double d = fmod(clk, 256.0) - theirs;          // their 8 frame bits: unwrap to -128..128
    while (d > 128) d -= 256; while (d < -128) d += 256;
    Peer::Ph &h = p.ph[p.ph_next]; p.ph_next = (p.ph_next + 1) % 64; h.t = now; h.d = (float)d;
}

// one datagram, either way: pings timed, battle inputs mark the peer
void scan(Peer &p, bool out, const uint8_t *d, int n, LONGLONG now) {
    for (int off = 0, sz; off < n; off += sz) {
        sz = chunk_size(d + off, n - off);
        if (sz <= 0 || off + sz > n) return;
        const uint8_t *c = d + off;
        if (c[0] == 0xC4 && rd32(c + 8) == 0) { p.last_input = now; continue; }
        if (c[0] != 0xC1 || c[1] != 5) continue;
        const uint64_t counter = rd64(c + 8);
        const bool request = c[16] != 0;
        if (!out) {
            const int w = get_want(c); if (w) { p.want = w; p.want_t = now; }
            if (c[17] == 'X' && ((c[18] == 'D' && c[19] == 1 && c[22] == 0 && c[23] == want_sum(c) && (c[21] & 4)) ||
                                 (c[18] == 2 && c[23] == sum2(c) && (c[19] & 32)))) p.dsf_t = now;   // desync finder on there
            if (g_sub) got_ping_bytes(p, c, now);
        }
        if (out && request) {   // our ping; only timed while battle inputs flow (see the top)
            if (!p.last_input || now - p.last_input > g_freq.QuadPart) continue;
            Req &r = p.req[p.req_next]; p.req_next = (p.req_next + 1) % kReq;
            r.counter = counter; r.t = now; r.used = true;
        } else if (!out && !request) {   // the answer to one of ours
            for (Req &r : p.req) {
                if (!r.used || r.counter != counter) continue;
                r.used = false;
                Sample &s = p.s[p.s_next]; p.s_next = (p.s_next + 1) % kSamples; if (p.s_n < kSamples) p.s_n++;
                s.t = now; s.sent = r.t; s.ms = (float)((now - r.t) * 1000.0 / g_freq.QuadPart);
                break;
            }
        }
    }
}

int WSAAPI hook_sendto(SOCKET s, const char *buf, int len, int flags, const sockaddr *to, int tolen) {
    if (len > 0) {
        LONGLONG now = qpc();
        bool rival = false;   // a battle rival (inputs in the last 3 s): only its pings carry the ask, never the Live Monitor's
        static thread_local Peer::Ph pc[64]; bool v2 = false;   // the peer's D samples, for put_v2 outside the lock
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer_of(to, true, now)) {
            scan(*p, true, (const uint8_t *)buf, len, now);
            rival = p->last_input && now - p->last_input <= g_freq.QuadPart * 3;
            v2 = g_sub && rival && p->v2;
            if (v2) memcpy(pc, p->ph, sizeof(pc));
        }
        LeaveCriticalSection(&g_cs);
        const int want = g_want;
        if (rival && (v2 || (g_cfg.agree && want > 0) || g_sub || g_dsf) && len <= 1500) {   // our bytes in every ping (see put_want / put_v2)
            const uint8_t *d = (const uint8_t *)buf;
            uint8_t out[1500]; bool any = false;
            for (int off = 0, sz; off < len; off += sz) {
                sz = chunk_size(d + off, len - off);
                if (sz <= 0 || off + sz > len) { any = false; break; }
                if (d[off] == 0xC1 && d[off + 1] == 5) {
                    if (!any) memcpy(out, buf, len);
                    any = true;
                    const int w = g_cfg.agree ? want : 0;
                    if (!v2 || !put_v2(out + off, w, g_want_fixed != 0, pc, now)) put_want(out + off, w, g_want_fixed != 0);
                }
            }
            if (any) return real_sendto(s, (const char *)out, len, flags, to, tolen);
        }
    }
    return real_sendto(s, buf, len, flags, to, tolen);
}

// the highest delay a battle rival's overlay asked for in the last 2 s (0 = none)
int peers_want(LONGLONG now, int *who) {
    int best = 0, n = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) {
        if (!p.used || !p.want || now - p.want_t > g_freq.QuadPart * 2 || !p.last_input || now - p.last_input > g_freq.QuadPart * 3) continue;
        n++;
        if (p.want > best) best = p.want;
    }
    LeaveCriticalSection(&g_cs);
    if (who) *who = n;
    return best;
}

int WSAAPI hook_recvfrom(SOCKET s, char *buf, int len, int flags, sockaddr *from, int *fromlen) {
    int r = real_recvfrom(s, buf, len, flags, from, fromlen);
    if (r > 0 && !(flags & MSG_PEEK)) {
        LONGLONG now = qpc();
        EnterCriticalSection(&g_cs);
        if (Peer *p = peer_of(from, false, now)) scan(*p, false, (const uint8_t *)buf, r, now);
        LeaveCriticalSection(&g_cs);
    }
    return r;
}

// ---- per battle frame
void *g_pad;                       // PadSync of the current battle
LONGLONG g_t0, g_last_raise, g_above_since, g_last_target_t;
uint32_t g_last_delay;
bool g_ceded;
int g_target; double g_p50, g_p90, g_p95; int g_peers_n; bool g_have;
LONGLONG g_two_since;   // since when the target has asked for 2 or less without a break (0 = it isn't)
int g_own, g_peer_want, g_peer_n;   // g_target = max(g_own: this PC's ping, g_peer_want: what the rivals ask)
int g_start_delay;
LONGLONG g_since;                  // only pings sent from then on count (battle frames moving + 1 s; under g_cs)
LONGLONG g_last_frozen, g_last_change, g_lowered_at, g_last_up;   // g_last_up: last raise (ours or the game's)
int g_floor, g_lowered_from, g_frozen_after_lower;
// delay 1 (net_delay_ultra_ms): on now, when it last left, how often it entered / left in this battle
bool g_ultra; LONGLONG g_ultra_left; int g_ultra_enters, g_ultra_leaves;
int (*g_rescue_to)(long long);
// what happened, for the log every 30 s of a battle: ticks, frozen ticks (battle frame didn't move), delay range,
// the game's ramp moves
struct Window { LONGLONG t0; uint32_t ticks, frozen, lo, hi; int up, down; int ph_n; double ph_sum, ph_max; } g_win;
// sub-frame time sync: offset to the rivals (frames, + = this PC ahead), the nudge fed to the pacer
double g_theta; int g_theta_peers; int g_nudge_us; LONGLONG g_phase_t;
uint32_t g_last_frame;
int g_rivals;   // rival PCs in the battle by the game's own PadSync (its peer count - 1)
void win_reset(LONGLONG now, uint32_t delay) { g_win = Window{}; g_win.t0 = now; g_win.lo = g_win.hi = delay; }
void win_report(const char *why) {
    if (!g_win.ticks) return;
    ov_log("net delay %s: %.0f s, delay %u..%u, %u of %u frames frozen (%.1f%%), game ramp +%d / -%d, ping p50 %.0f / p90 %.0f ms (asks %d), rival PCs %d, timed %d",
           why, g_win.ticks / 60.0, g_win.lo, g_win.hi, g_win.frozen, g_win.ticks, 100.0 * g_win.frozen / g_win.ticks,
           g_win.up, g_win.down, g_have ? g_p50 : 0.0, g_have ? g_p90 : 0.0, g_have ? g_target : 0, g_rivals, g_have ? g_peers_n : 0);
    if (g_win.ph_n)
        ov_log("sub-frame sync %s: clock offset to the rivals mean %+.2f ms, largest %.2f ms (+ = this PC ahead), %d readings",
               why, g_win.ph_sum / g_win.ph_n * 16.667, g_win.ph_max * 16.667, g_win.ph_n);
}

uint8_t *alloc_exec_near(uint8_t *near_) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t off = 0x01000000; off < 0x70000000; off += 0x01000000)
        for (int dir = 0; dir < 2; dir++) {
            uintptr_t a = dir ? ((uintptr_t)near_ - off) & ~(gran - 1) : ((uintptr_t)near_ + off) & ~(gran - 1);
            if (void *p = VirtualAlloc((void *)a, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) return (uint8_t *)p;
        }
    return nullptr;
}

// call site `E8 rel32` -> stub: keeps the argument registers, calls fn(rcx), then jumps to the original target
bool hook_call(uint8_t *site, void (*fn)(void **)) {
    if (site[0] != 0xE8) return false;
    uint8_t *orig = site + 5 + (int32_t)rd32(site + 1);
    uint8_t *stub = alloc_exec_near(site);
    if (!stub) return false;
    static const uint8_t code[] = {
        0x51, 0x52, 0x41, 0x50, 0x41, 0x51,        // push rcx / rdx / r8 / r9
        0x48, 0x83, 0xEC, 0x28,                    // sub rsp, 0x28 (shadow space, 16-byte aligned call)
        0xFF, 0x15, 0x10, 0, 0, 0,                 // call [rip+0x10] -> fn
        0x48, 0x83, 0xC4, 0x28,                    // add rsp, 0x28
        0x41, 0x59, 0x41, 0x58, 0x5A, 0x59,        // pop r9 / r8 / rdx / rcx
        0xFF, 0x25, 0x08, 0, 0, 0,                 // jmp [rip+8] -> original
    };   // 32 bytes, then fn at +32, original at +40
    memcpy(stub, code, sizeof(code));
    void *fnp = (void *)fn; memcpy(stub + 32, &fnp, 8); memcpy(stub + 40, &orig, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, 48);
    const int64_t rel = (int64_t)(uintptr_t)stub - (int64_t)(uintptr_t)(site + 5);
    if (rel != (int32_t)rel) { VirtualFree(stub, 0, MEM_RELEASE); return false; }
    uint8_t call[5] = { 0xE8 }; int32_t r32 = (int32_t)rel; memcpy(call + 1, &r32, 4);
    DWORD old;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &old)) { VirtualFree(stub, 0, MEM_RELEASE); return false; }
    memcpy(site, call, 5);
    VirtualProtect(site, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

const uint32_t kSite = 0xDD5E03;                                           // battle controller: call 0x32F780
const uint8_t kSiteOrig[5] = { 0xE8, 0x78, 0x99, 0x55, 0xFF };
const uint32_t kLocalStep = 0x32F780;                                      // PadSync local-input step
const uint8_t kLocalStepOrig[10] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10 };
const uint32_t kInc = 0x32F474;                                            // PadDelayInc: freeze gate, then inc [rbx+4]
const uint8_t kIncOrig[12] = { 0x80, 0xBB, 0xC4, 0, 0, 0, 0, 0x75, 0x03, 0xFF, 0x43, 0x04 };
const uint32_t kDec = 0x32F51A;                                            // PadDelayDec's own lowering
const uint8_t kDecOrig[4] = { 0x41, 0xFF, 0x4E, 0x04 };                     // dec dword [r14+4]
// PadDelayDec's check of a rival's inputs: r15 = [node+18h]; obj = r15->vf[1](); obj->vf[1](frame + i)
const uint32_t kDecPeer = 0x32F4D4;
const uint8_t kDecPeerOrig[4] = { 0x4C, 0x8B, 0x7B, 0x18 };
const uint32_t kDecHas = 0x32F4E7;
const uint8_t kDecHasOrig[27] = { 0x49, 0x8B, 0x07, 0x49, 0x8B, 0xCF, 0xFF, 0x50, 0x08, 0x49, 0x8B, 0x4E, 0x08, 0x4C, 0x8B, 0x00,
                                  0x8B, 0x11, 0x48, 0x8B, 0xC8, 0x03, 0xD6, 0x41, 0xFF, 0x50, 0x08 };
bool g_in_hand_ok;   // those bytes matched: the same calls are safe to make

// frames of every rival's inputs already here from the current frame on (min over rivals, at most `most`; -1 = none)
int in_hand(uint8_t *pad, uint32_t frame, int most) {
    typedef void *(*GetFn)(void *);
    typedef bool (*HasFn)(void *, uint32_t);
    uint8_t *head = *(uint8_t **)(pad + 0x20);
    if (!head) return -1;
    int best = -1;
    for (uint8_t *node = *(uint8_t **)head; node && node != head; node = *(uint8_t **)node) {
        void *peer = *(void **)(node + 0x18);
        if (!peer) continue;
        void *obj = (*(GetFn *)(*(uint8_t **)peer + 8))(peer);
        if (!obj) continue;
        HasFn has = *(HasFn *)(*(uint8_t **)obj + 8);
        int n = 0;
        while (n < most && has(obj, frame + n)) n++;
        if (best < 0 || n < best) best = n;
    }
    return best;
}
}  // namespace

int np_frames_for(double p50, double p90, int extra_ms) {
    (void)p50;
    const double frame = 1000.0 / 60;
    double net = p90 - frame; if (net < 0) net = 0;
    double ms = net / 2 + extra_ms;
    int f = (int)(ms / frame);
    if (f * frame < ms) f++;
    return f + 1;
}

int np_frames_jit(double p50, double p90, double p95, int extra_ms, int jitter_pct) {
    double jit = p95 > p50 ? (p95 - p50) / 2 * jitter_pct / 100.0 : 0;
    if (jit > 33.4) jit = 33.4;
    return np_frames_for(p50, p90, extra_ms + (int)(jit + 0.5));
}

int np_peers_want(int *rivals) { return peers_want(qpc(), rivals); }

static void (*g_report)(const NrItem *, int);
static bool g_reported;   // this battle's path report went out
static int g_report_ms = 60000;
void np_set_report(void (*fn)(const NrItem *, int), int after_ms) { g_report = fn; g_report_ms = after_ms; }
void np_set_rescue_probe(int (*fn)(long long)) { g_rescue_to = fn; }

// the ping of the battle so far to each rival that sent inputs in the last 3 s (at least 20 answered pings)
static int battle_rtt(NrItem *out, int cap, LONGLONG now) {
    static float v[kSamples];
    int k = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) {
        if (k >= cap || !p.used || !p.last_input || now - p.last_input > g_freq.QuadPart * 3) continue;
        int n = 0;
        for (int i = 0; i < p.s_n; i++) if (p.s[i].sent >= g_since) v[n++] = p.s[i].ms;
        if (n < 20) continue;
        std::sort(v, v + n);
        out[k++] = NrItem{ p.ip, p.port, v[n / 2], v[(n * 9) / 10], n };
    }
    LeaveCriticalSection(&g_cs);
    return k;
}

// the connection bar: ping (p50 / p90) of the last 5 s and the share of pings sent 1..5 s ago that got no answer
int np_links(NpLink *out, int cap) {
    if (!g_hooked) return 0;
    const LONGLONG now = qpc(), win = g_freq.QuadPart * 5, recent = g_freq.QuadPart * 3, late = g_freq.QuadPart;
    static float v[kSamples];
    int k = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) {
        if (k >= cap || !p.used || !p.last_input || now - p.last_input > recent) continue;
        int n = 0, answered = 0, lost = 0;
        for (int i = 0; i < p.s_n; i++) {
            const Sample &s = p.s[i];
            if (s.sent < g_since) continue;
            if (now - s.t <= win) v[n++] = s.ms;
            if (now - s.sent <= win && now - s.sent > late) answered++;
        }
        for (const Req &r : p.req)
            if (r.used && r.t >= g_since && now - r.t <= win && now - r.t > late) lost++;
        if (n < 5) continue;
        std::sort(v, v + n);
        out[k++] = NpLink{ p.ip, p.port, v[n / 2], v[(n * 9) / 10], answered + lost ? (float)lost / (answered + lost) : 0.0f, n };
    }
    LeaveCriticalSection(&g_cs);
    return k;
}

void np_set_desync(bool on, void (*frame_cb)(void *pad, uint32_t frame)) { g_dsf = on; g_frame_cb = on ? frame_cb : nullptr; }

int np_desync_rivals(uint32_t *ip, uint16_t *port, int cap) {
    if (!g_hooked) return 0;
    const LONGLONG now = qpc(), recent = g_freq.QuadPart * 3;
    int k = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers)
        if (k < cap && p.used && p.dsf_t && now - p.dsf_t <= recent && p.last_input && now - p.last_input <= recent) { ip[k] = p.ip; port[k] = p.port; k++; }
    LeaveCriticalSection(&g_cs);
    return k;
}

bool np_target(int *frames, double *p50o, double *p90o, int *peers) {
    const LONGLONG now = qpc(), win = g_freq.QuadPart * 5, recent = g_freq.QuadPart * 3;
    static float v[kSamples];
    int best = -1; double bp50 = 0, bp90 = 0, bp95 = 0; int n_peers = 0;
    EnterCriticalSection(&g_cs);
    for (Peer &p : g_peers) {
        if (!p.used || !p.last_input || now - p.last_input > recent) continue;
        int n = 0;
        for (int i = 0; i < p.s_n; i++) if (now - p.s[i].t <= win && p.s[i].sent >= g_since) v[n++] = p.s[i].ms;
        if (n < 10) continue;
        n_peers++;
        std::sort(v, v + n);
        double p50 = v[n / 2], p90 = v[(n * 9) / 10], p95 = v[(n * 19) / 20];
        int f = np_frames_jit(p50, p90, p95, g_cfg.extra_ms, g_cfg.jitter_pct);
        if (f > best) { best = f; bp50 = p50; bp90 = p90; bp95 = p95; }
    }
    LeaveCriticalSection(&g_cs);
    if (best < 0) return false;
    *frames = best; *p50o = bp50; *p90o = bp90; *peers = n_peers; g_p95 = bp95;
    return true;
}

void np_tick(void **holder) {
    uint8_t *pad = holder ? (uint8_t *)*holder : nullptr;
    if (!pad) return;
    const LONGLONG now = qpc();
    uint32_t &delay = *(uint32_t *)(pad + 4);
    const uint32_t frame = **(uint32_t **)(pad + 8);
    if (pad != g_pad) {   // a new battle
        if (g_pad && g_t0) win_report("end of the last battle (its last part)");
        g_pad = pad; g_t0 = 0; g_ceded = false; g_last_raise = g_above_since = g_last_target_t = 0; g_have = false;
        g_last_frozen = g_last_change = g_lowered_at = g_last_up = 0; g_floor = g_lowered_from = g_frozen_after_lower = 0;
        g_ultra = false; g_ultra_left = 0; g_ultra_enters = g_ultra_leaves = 0;
        g_theta = 0; g_theta_peers = 0; g_nudge_us = 0; g_phase_t = 0;
        if (g_sub) { EnterCriticalSection(&g_clk_cs); g_clk_ok = false; LeaveCriticalSection(&g_clk_cs); }
        g_last_delay = delay; g_start_delay = (int)delay; g_last_frame = frame;
        g_own = g_peer_want = g_peer_n = 0; g_two_since = 0; g_reported = false;
        InterlockedExchange(&g_want, g_cfg.fixed); InterlockedExchange(&g_want_fixed, g_cfg.fixed ? 1 : 0);
    }
    g_rivals = (int)*(uint64_t *)(pad + 0x28) - 1;
    if (*(uint64_t *)(pad + 0x28) <= 1) return;   // offline: the game's PadDelayInc doesn't raise either
    if (g_in_hand_ok && g_t0) {   // time sync (capped at delay + 2, as before) and catch-up (up to delay + 12)
        const int h = in_hand(pad, frame, (int)delay + 12);
        if (h >= 0) { fp_feed_in_hand(h < (int)delay + 2 ? h : (int)delay + 2); fp_feed_hand(h, (int)delay); }
    }
    if (!g_t0) {   // still loading: wait until the battle frames move
        g_last_delay = delay;
        if (frame == g_last_frame) return;
        g_t0 = now; g_start_delay = (int)delay; g_last_change = now;
        EnterCriticalSection(&g_cs); g_since = now + g_freq.QuadPart; LeaveCriticalSection(&g_cs);
        win_reset(now, delay);
    }
    g_win.ticks++;
    if (g_frame_cb && frame != g_last_frame) g_frame_cb(pad, frame);   // desync finder: once per new battle frame
    if (g_sub && (frame != g_last_frame || !g_clk_ok)) {   // battle clock: this frame started now
        EnterCriticalSection(&g_clk_cs); g_clk_frame = frame; g_clk_t = now; g_clk_ok = true; LeaveCriticalSection(&g_clk_cs);
    }
    if (frame == g_last_frame) {
        g_win.frozen++; g_last_frozen = now;
        if (g_lowered_at && now - g_lowered_at < g_freq.QuadPart * 10 && ++g_frozen_after_lower == 4 && g_floor < g_lowered_from) {
            g_floor = g_lowered_from;
            ov_log("net ping delay: frames froze after lowering to %d, it stays at %d or more this battle", g_lowered_from - 1, g_floor);
        }
    }
    g_last_frame = frame;
    if (delay != g_last_delay) {                  // only the game's ramp changes it between our ticks
        ov_log("net delay: game ramp %u -> %u (%.0f s into the battle)", g_last_delay, delay, (now - g_t0) / (double)g_freq.QuadPart);
        if (delay < g_last_delay) { g_ceded = true; g_win.down++; } else { g_win.up++; g_last_up = now; }   // lowered: fine at this delay
        g_last_change = now;
    }
    g_last_delay = delay;
    if (delay < g_win.lo) g_win.lo = delay;
    if (delay > g_win.hi) g_win.hi = delay;
    if (now - g_win.t0 >= g_freq.QuadPart * 30) { win_report("last 30 s"); win_reset(now, delay); }
    if (!g_reported && g_report && g_t0 && now - g_t0 >= g_freq.QuadPart * g_report_ms / 1000) {   // the path report (netreport.h)
        g_reported = true;
        NrItem it[kPeers]; const int k = battle_rtt(it, kPeers, now);
        if (k) g_report(it, k);
    }
    if (g_sub) {   // sub-frame time sync: every 0.25 s the offset to the rivals; the pacer gets the nudge every frame
        if (now - g_phase_t >= g_freq.QuadPart / 4) {
            g_phase_t = now;
            double sum = 0; int n = 0;
            EnterCriticalSection(&g_cs);
            for (Peer &p : g_peers) {
                if (!p.used || !p.v2 || !p.last_input || now - p.last_input > g_freq.QuadPart * 3 ||
                    !p.peer_d_t || now - p.peer_d_t > g_freq.QuadPart) continue;
                const float md = min_d(p.ph, now, nullptr);
                if (md > 1e8f) continue;
                sum += (md - p.peer_d) / 2.0; n++;
            }
            LeaveCriticalSection(&g_cs);
            g_theta_peers = n;
            if (n) {
                g_theta = sum / n;
                // + = ahead: longer frames. ~2 s to close the gap, both PCs do it; inside 0.5 ms nothing
                const double us = fabs(g_theta) < 0.03 ? 0 : g_theta * 16667.0 / 120.0;
                g_nudge_us = (int)(us > 167 ? 167 : us < -167 ? -167 : us);
                g_win.ph_n++; g_win.ph_sum += g_theta; if (fabs(g_theta) > g_win.ph_max) g_win.ph_max = fabs(g_theta);
            } else g_nudge_us = 0;
        }
        fp_feed_phase_us(g_nudge_us);
    }
    // pad+0xC4 is NOT a freeze: the battle setup (0x86B6F1..0x86B712 -> 0x32FAB0) sets it once per battle when the mode
    // flag [[battle+0x5E8]+0x528] is 1 (LAN / In Store, what EasyTier and Radmin players use) and it only blocks the
    // game's own raise (PadDelayInc). Up to 1.4.0 this returned here too, so in those battles nothing moved the delay:
    // stuck at 4 (the debug keyDelay start is skipped by netdelay.cpp), net_delay_fixed ignored, no ping timed, 38%
    // frozen frames over EasyTier. Inputs are frame-tagged, so setting the delay here is as safe as in any battle; with
    // the game's raise locked, this is the only thing that adapts it.
    // minimum delay (net_delay_fixed; up to 1.6.0 it was the delay no matter what, so 2 on a far ping froze both PCs):
    // up to it at the battle start, and back to it if the game's ramp goes under. Above it everything goes as usual.
    if ((int)delay < g_cfg.fixed) {
        ov_log("net delay minimum: %u -> %d (%s)", delay, g_cfg.fixed, now - g_t0 < g_freq.QuadPart * 2 ? "battle start" : "the game's ramp went under it");
        delay = (uint32_t)g_cfg.fixed; g_last_delay = delay; g_last_change = now; g_ceded = false;
        if (delay > g_win.hi) g_win.hi = delay;
    }
    if (!g_last_target_t || now - g_last_target_t >= g_freq.QuadPart / 4) {
        g_last_target_t = now;
        g_have = np_target(&g_own, &g_p50, &g_p90, &g_peers_n);
        if (g_have) {   // agreed delay: what this PC asks for goes out in its pings; the highest asked is the target
            InterlockedExchange(&g_want, g_own > g_cfg.fixed ? g_own : g_cfg.fixed);
            const int pw = g_cfg.agree ? peers_want(now, &g_peer_n) : 0;
            if (pw > g_own && g_peer_want != pw) ov_log("net delay agreed: a rival PC asks %d, this PC's ping %d", pw, g_own);
            g_peer_want = pw;
            g_target = pw > g_own ? (pw < g_cfg.max ? pw : g_cfg.max) : g_own;
        }
    }
    if (!g_have) return;
    const bool start = now - g_t0 < g_freq.QuadPart * 10;
    const int low = g_cfg.min > g_floor ? g_cfg.min : g_floor;
    const int start_low = low < 3 ? 3 : low;
    if (g_target > 2) g_two_since = 0; else if (!g_two_since) g_two_since = now;
    // battle start: the game starts every battle at 4. When the ping asks for fewer (LAN, close rivals) it goes down
    // one frame a second to that, never below 3 there (a test on LAN: straight to 2, the first ping spike froze 10% of
    // the first 30 s), only while nothing froze in the last second and nothing raised it in this battle. Frames
    // freezing right after it bring it back up (the floor below).
    if (start && g_target < (int)delay && (int)delay > start_low && now - g_t0 >= g_freq.QuadPart * 3 / 2 && !g_last_up &&
        now - g_last_change >= g_freq.QuadPart && (!g_last_frozen || now - g_last_frozen >= g_freq.QuadPart)) {
        delay--;
        g_last_delay = delay; g_last_change = now; g_above_since = 0;
        g_lowered_at = now; g_lowered_from = (int)delay + 1; g_frozen_after_lower = 0;
        if (delay < g_win.lo) g_win.lo = delay;
        ov_log("net ping delay: %u -> %u (battle start; ping p50 %.0f / p90 %.0f ms asks %d)", delay + 1, delay, g_p50, g_p90, g_target);
        return;
    }
    // 3 -> 2 (net_delay_min 2): only once the ping has asked for 2 or less for 15 s in a row with no frame frozen in
    // that time, nothing changed the delay in it and no lowering to 2 already froze frames in this battle (g_floor)
    if (!start && delay == 3 && low <= 2 && g_target <= 2 && g_two_since && now - g_two_since >= g_freq.QuadPart * 15 &&
        now - g_last_change >= g_freq.QuadPart * 15 && (!g_last_frozen || now - g_last_frozen >= g_freq.QuadPart * 15)) {
        delay = 2;
        g_last_delay = delay; g_last_change = now; g_above_since = 0;
        g_lowered_at = now; g_lowered_from = 3; g_frozen_after_lower = 0;
        if (delay < g_win.lo) g_win.lo = delay;
        ov_log("net ping delay: 3 -> 2 (ping steady for 15 s: p50 %.0f / p90 %.0f / p95 %.0f ms asks %d)", g_p50, g_p90, g_p95, g_target);
        return;
    }
    // delay 1 (net_delay_ultra_ms; idea: ServerOmega's "UltraLowDelayRttMs"): at 2, when the ping's p95 minus the
    // pong's frame stays at or under the limit, the ping and every rival ask for 2 or less, nothing froze and nothing
    // changed the delay for 15 s, and the short wait rescue had no timeout in the last 10 s: 2 -> 1. Back to 2 when
    // the ping goes 4 ms above the limit, 2 rescues time out within 10 s, frames freeze right after (the floor), or
    // the ping asks for more than 2. Not again for 30 s after it left, and not after leaving twice in a battle.
    const double net95 = g_p95 - 16.7;
    if (g_ultra && delay != 1) g_ultra = false;   // the game's ramp moved it
    if (g_ultra) {
        const int to = g_rescue_to ? g_rescue_to(now - g_freq.QuadPart * 10) : 99;
        const char *why = net95 > g_cfg.ultra_ms + 4 ? "the ping went up" : to >= 2 ? "2 rescues timed out within 10 s" :
                          g_floor >= 2 ? "frames froze right after" : g_target > 2 ? "the ping asks for more" : nullptr;
        if (why) {
            delay = 2; g_ultra = false; g_ultra_left = now; g_ultra_leaves++;
            g_last_delay = delay; g_last_change = now; g_last_up = now; g_above_since = 0;
            if (delay > g_win.hi) g_win.hi = delay;
            ov_log("net ping delay: 1 -> 2 (%s; ping p95 %.0f ms, limit %d)", why, g_p95, g_cfg.ultra_ms);
            return;
        }
        return;   // stays at 1: the raise / lower rules below are for 2 and up
    }
    if (g_cfg.ultra_ms && g_rescue_to && !start && delay == 2 && g_target <= 2 && g_floor < 2 && g_ultra_leaves < 2 &&
        net95 <= g_cfg.ultra_ms && now - g_last_change >= g_freq.QuadPart * 15 &&
        (!g_last_frozen || now - g_last_frozen >= g_freq.QuadPart * 15) &&
        (!g_ultra_left || now - g_ultra_left >= g_freq.QuadPart * 30) && g_rescue_to(now - g_freq.QuadPart * 10) == 0) {
        delay = 1; g_ultra = true; g_ultra_enters++;
        g_last_delay = delay; g_last_change = now; g_above_since = 0;
        g_lowered_at = now; g_lowered_from = 2; g_frozen_after_lower = 0;
        if (delay < g_win.lo) g_win.lo = delay;
        ov_log("net ping delay: 2 -> 1 (ping p95 %.0f ms <= %d + one frame, steady for 15 s, no rescue timed out)", g_p95, g_cfg.ultra_ms);
        return;
    }
    // hold: after a raise (frames were late or the ping went up) the delay stays for 10 s before it may come down
    if (!start && g_target <= (int)delay - 2 && (int)delay > low && now - g_last_change >= g_freq.QuadPart * 5 &&
        (!g_last_up || now - g_last_up >= g_freq.QuadPart * 10) &&
        (!g_last_frozen || now - g_last_frozen >= g_freq.QuadPart * 5)) {
        delay--;
        g_last_delay = delay; g_last_change = now; g_above_since = 0;
        g_lowered_at = now; g_lowered_from = (int)delay + 1; g_frozen_after_lower = 0;
        if (delay < g_win.lo) g_win.lo = delay;
        ov_log("net ping delay: %u -> %u (5 s without frozen frames; ping p50 %.0f / p90 %.0f ms asks %d)", delay + 1, delay,
               g_p50, g_p90, g_target);
        return;
    }
    const int need = (int)delay + (g_ceded ? 2 : 1);
    if (g_target < need || (int)delay >= g_cfg.max) { g_above_since = 0; return; }
    if (!start) {
        if (!g_above_since) { g_above_since = now; return; }
        if (now - g_above_since < g_freq.QuadPart * 2 || now - g_last_raise < g_freq.QuadPart) return;
    }
    const uint32_t before = delay;
    delay++;
    if (!start && g_target >= (int)before + 3 && (int)delay < g_cfg.max) delay++;   // a big jump in the ping: +2 at once
    g_last_delay = delay; g_last_raise = now; g_above_since = 0; g_last_change = now; g_last_up = now;
    if (delay > g_win.hi) g_win.hi = delay;
    ov_log("net ping delay: %u -> %u (%s; ping p50 %.0f / p90 %.0f / p95 %.0f ms, %d rival PC%s%s)", before, delay,
           start ? "battle start" : g_target > g_own ? "a rival asks more" : "ping went up", g_p50, g_p90, g_p95, g_peers_n,
           g_peers_n == 1 ? "" : "s", g_target > g_own ? ", agreed with the rival's overlay" : "");
    snprintf(g_status, sizeof(g_status), "on (+%d ms margin, up to %d). Last battle: started at %d, ping asked %d (p50 %.0f / p90 %.0f / p95 %.0f ms)%s",
             g_cfg.extra_ms, g_cfg.max, g_start_delay, g_own, g_p50, g_p90, g_p95, g_peer_want > g_own ? ", a rival asked more" : "");
}

// size of the PE image at base (0 if it isn't one): the sites are only read inside it (the overlay can be loaded
// into other exes, e.g. the CI focus test)
static DWORD image_size(const uint8_t *base) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

int np_apply(uint8_t *base, const NetPingConfig &c) { return np_apply_ex(base, base, c); }

int np_apply_ex(uint8_t *iat_base, uint8_t *base, const NetPingConfig &in) {
    if (!in.enabled) { snprintf(g_status, sizeof(g_status), "off"); return ND_OFF; }
    g_cfg = in;
    if (g_cfg.max < 4) g_cfg.max = 4; if (g_cfg.max > 12) g_cfg.max = 12;
    if (g_cfg.extra_ms < 0) g_cfg.extra_ms = 0; if (g_cfg.extra_ms > 50) g_cfg.extra_ms = 50;
    if (g_cfg.min < 1) g_cfg.min = 1; if (g_cfg.min > g_cfg.max) g_cfg.min = g_cfg.max;
    if (g_cfg.jitter_pct < 0) g_cfg.jitter_pct = 0; if (g_cfg.jitter_pct > 300) g_cfg.jitter_pct = 300;
    if (g_cfg.fixed < 0) g_cfg.fixed = 0; if (g_cfg.fixed == 1) g_cfg.fixed = 2; if (g_cfg.fixed > 12) g_cfg.fixed = 12;
    if (g_cfg.fixed) {   // a minimum: the lowering stops there, no delay 1
        g_cfg.min = g_cfg.fixed; if (g_cfg.max < g_cfg.fixed) g_cfg.max = g_cfg.fixed;
        g_cfg.ultra_ms = 0;
    }
    if (g_cfg.ultra_ms < 0) g_cfg.ultra_ms = 0; if (g_cfg.ultra_ms > 50) g_cfg.ultra_ms = 50;
    if (g_cfg.ultra_ms && g_cfg.min > 2) { ov_log("net ping delay: net_delay_ultra_ms=%d set, but net_delay_min is %d (needs 2 or less): no delay 1", g_cfg.ultra_ms, g_cfg.min); g_cfg.ultra_ms = 0; }
    const DWORD image = image_size(base);
    if (kSite + 5 > image || kLocalStep + 10 > image || kInc + 12 > image || kDec + 4 > image ||
        memcmp(base + kSite, kSiteOrig, 5) != 0 || memcmp(base + kLocalStep, kLocalStepOrig, 10) != 0 ||
        memcmp(base + kInc, kIncOrig, 12) != 0 || memcmp(base + kDec, kDecOrig, 4) != 0) {
        snprintf(g_status, sizeof(g_status), "not this game version, off");
        ov_log("net ping delay: %s", g_status);
        return ND_MISMATCH;
    }
    g_in_hand_ok = kDecHas + 27 <= image && memcmp(base + kDecPeer, kDecPeerOrig, 4) == 0 &&
                   memcmp(base + kDecHas, kDecHasOrig, 27) == 0;
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_clk_cs);
    QueryPerformanceFrequency(&g_freq);
    g_sub = g_cfg.subframe;
    bool s_ok = ov_patch_iat(iat_base, 20, "sendto", (void *)hook_sendto, (void **)&real_sendto);
    bool r_ok = s_ok && ov_patch_iat(iat_base, 17, "recvfrom", (void *)hook_recvfrom, (void **)&real_recvfrom);
    if (!r_ok) {
        if (s_ok) ov_patch_iat(iat_base, 20, "sendto", (void *)real_sendto, nullptr);
        snprintf(g_status, sizeof(g_status), "sendto / recvfrom not in the exe's imports, off");
        ov_log("net ping delay: %s", g_status);
        return ND_FAILED;
    }
    g_hooked = true;
    if (!hook_call(base + kSite, np_tick)) {
        snprintf(g_status, sizeof(g_status), "couldn't hook the battle step, off");   // the ping hooks only measure
        ov_log("net ping delay: %s", g_status);
        return ND_FAILED;
    }
    if (g_cfg.fixed) snprintf(g_status, sizeof(g_status), "on: never under %d frames (net_delay_fixed), up to %d if the ping%s needs it; no online battle yet",
                              g_cfg.fixed, g_cfg.max, g_cfg.agree ? " or a rival" : "");
    else snprintf(g_status, sizeof(g_status), "on (+%d ms margin + %d%% of the jitter, %d..%d%s%s); no online battle yet", g_cfg.extra_ms,
                  g_cfg.jitter_pct, g_cfg.ultra_ms ? 1 : g_cfg.min, g_cfg.max, g_cfg.agree ? ", agreed with the rivals" : "",
                  g_cfg.ultra_ms ? ", 1 frame with a steady low ping and the short wait rescue" : "");
    ov_log("net ping delay: %s", g_status);
    return ND_ON;
}

const char *np_status(void) { return g_status; }
bool np_phase(double *theta_frames, int *peers) { *theta_frames = g_theta; *peers = g_theta_peers; return g_theta_peers > 0; }
int np_phase_us(void) { return g_nudge_us; }
