// netv6.cpp: IPv6 path between two overlays (net_ipv6 in EXVSOverlay.ini, on by default).
#pragma once
#include <stdint.h>

struct NetV6Config {
    bool enabled = false;
    char force_addr[64] = "";   // net_ipv6_addr: use this address instead of finding one (tests: "::1")
    int margin_ms = 5;          // IPv6 is used while its ping is at most this much above the IPv4 path's
};
// hooks sendto / recvfrom of the exe (iat_base): install it BEFORE the other net hooks (it must see the datagrams
// exactly as they go out / come in). Returns true when on.
bool nv6_apply(uint8_t *iat_base, const NetV6Config &c);
const char *nv6_status(void);

// connection bar: how the game's datagrams to this IPv4 rival go. 0 = no overlay seen there (plain IPv4),
// 1 = the rival has this overlay, IPv4 path, 2 = over IPv6 now
int nv6_path(uint32_t ip, uint16_t port);   // network order

// for the tests
struct NetV6Stats { int peers_overlay, peers_up; long sent6, recv6, injected; };
NetV6Stats nv6_stats(void);
void nv6_test_ignore_v6(bool on);           // drop everything that comes in over IPv6 (to see the fall back to IPv4)
bool nv6_test_detect(char *out, int cap);   // the public IPv6 this PC would use (no packet is sent)
