#pragma once
#include <stdint.h>
#include <stddef.h>
// Path ping report: a minute into an online battle, the ping measured to each rival (netping) goes to the card
// server (POST /ui/net/rtt), which learns per pair of players how fast the direct path and each relay are and
// sends the next room of that pair the fastest way (EXVSServer PathRtt.cs). net_report=0 turns it off.
struct NrItem { uint32_t ip; uint16_t port; float p50, p90; int n; };   // ip / port in network order (as sockaddr_in)
void nr_set_enabled(bool on);
void nr_send(const NrItem *items, int n);   // writes EXVSOverlay.netrtt.txt and starts the helper (not blocking)
// the request body: {"serial":"...","rivals":[{"ip":"1.2.3.4","port":48001,"p50":150.0,"p90":160.0,"n":40},...]}
int nr_json(char *out, size_t cap, const char *serial, const NrItem *items, int n);
// Rival names for the overlay's connection bar: the card server (POST /ui/net/names, same helper process) says whose
// card plays at each address the game talks to. Off with net_report=0 like the path report.
struct NnName { uint32_t ip; uint16_t port; char name[48]; };   // ip / port in network order
int nn_parse(const char *body, NnName *out, int cap);    // the answer: "a.b.c.d port name" per line (empty name = unknown)
void nn_lookup(const uint32_t *ips, const uint16_t *ports, int n);   // the rivals on the bar now (asks in the background)
bool nn_name(uint32_t ip, uint16_t port, char *out, size_t cap);     // false = not known (yet)
