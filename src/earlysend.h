#pragma once
#include <stdint.h>

// earlysend.cpp: send this PC's newest battle input right after the game writes it (net_early_send=1)
int es_apply(uint8_t *exe_base, bool enabled);   // ND_ON / ND_OFF / ND_MISMATCH / ND_FAILED (netdelay.h)
const char *es_status(void);
void es_set_send_for_test(void (*fn)(void *holder, void *session));   // tests: replace the game's send loop
