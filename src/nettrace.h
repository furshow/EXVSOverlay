// nettrace.cpp: read-only trace of the online traffic (net_trace=1 in EXVSOverlay.ini) -> EXVSOverlay_net.log
#pragma once
void nettrace_init(void);   // DllMain, before the game opens its sockets
