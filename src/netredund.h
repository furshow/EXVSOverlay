// netredund.cpp: input redundancy for online battles (net_redundancy=1 in EXVSOverlay.ini, off by default)
#pragma once
struct NetRedundConfig {
    bool enabled = false;
    int copies = 8;        // most earlier inputs added to one datagram
    int max_age_ms = 250;  // inputs older than this are not repeated
    int max_bytes = 512;   // a datagram never grows past this (the game's own largest one is a 548-byte fragment)
};
NetRedundConfig nr_sanitize(NetRedundConfig c);
void netredund_init(const NetRedundConfig &c);   // DllMain, before nettrace_init (the trace then sees the game's datagrams)
const char *nr_status(void);
