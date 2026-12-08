// Online input delay: retunes the game's own delay ramp (phase 1 of the adaptive delay design).
//
// The game plays online in lockstep with an input delay (frames) kept in the battle's pad-sync object (+4, ctor
// 0x352920). Inputs travel tagged with their frame, so each PC can use its own delay without breaking the sync
// (stall check 0x352850: wait for the local input of frame+delay and every remote input of frame).
// The battle controller (0xDD5F92) already adapts it, but slowly and one way:
//   - raise (PadDelayInc 0x32F440) when more than 4% of the last 180 frames stalled (8+), at most every 300 frames,
//     up to 8 (or start + 4 in the fight phase);
//   - lower (PadDelayDec 0x32F490, which only lowers when every remote input is already here) after 300 frames
//     without a stall, but only while the delay is above 6.
// So a match starts at 4, climbs with lag and stays up. This module changes only those numbers:
//   net_delay_stall   stalled frames out of 180 that raise the delay      (stock 8)
//   net_delay_raise   frames between two raises                           (stock 300)
//   net_delay_max     highest delay                                       (stock 8, ours 12)
//   net_delay_lower   frames without a stall before it goes down one      (stock 300)
//   net_delay_min     lowest delay it goes back down to                   (stock: never below 6)
// It also stops the test-mode debug value from taking over: with the debug switch (flag bit 12) on, the battle
// starts with debugParam.keyDelay (0x86A783; some setups have 8, 9 or even 12 there) and the raise is blocked
// (0x32F46B). With this module on, the battle starts with the normal delay and the raise works again.
// No new logic runs in the game; the raise / lower themselves are still the game's own functions.
// Idea and confirmation of the sites: ServerOmega's exvs2-client hook ("DynamicInputDelay"); own code.
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "netdelay.h"

void ov_log(const char *fmt, ...);

namespace {
struct Site { uint32_t rva; uint8_t orig[10]; uint8_t len; };
// Bytes of 1.13.30 (stock and .fpfix exes share this code).
const Site kThreshold = { 0xDD6004, { 0xF3, 0x0F, 0x10, 0x3D, 0xB0, 0x4C, 0x31, 0x01 }, 8 };             // movss xmm7, [0.04]
const Site kWaitReset = { 0xDD6011, { 0xC7, 0x83, 0xBC, 0x05, 0, 0, 0x2C, 0x01, 0, 0 }, 10 };            // mov [rbx+5BC], 300 (outside the fight: no wait)
const Site kCapOther  = { 0xDD601B, { 0x41, 0xBE, 0x08, 0, 0, 0 }, 6 };                                  // mov r14d, 8
const Site kCapFight  = { 0xDD602A, { 0x41, 0x83, 0xC6, 0x04 }, 4 };                                     // add r14d, 4 (start + 4)
const Site kCapHard   = { 0xDD604C, { 0x83, 0xF8, 0x08 }, 3 };                                           // cmp eax, 8
const Site kWaitRaise = { 0xDD6051, { 0x81, 0xBB, 0xBC, 0x05, 0, 0, 0x2C, 0x01, 0, 0 }, 10 };            // cmp [rbx+5BC], 300
const Site kWaitLower = { 0xDD60A0, { 0x81, 0x3D, 0x8E, 0x61, 0x68, 0x01, 0x2C, 0x01, 0, 0 }, 10 };      // cmp [no-stall frames], 300
const Site kFloor     = { 0xDD60BB, { 0x83, 0xF8, 0x06 }, 3 };                                           // cmp eax, 6
const Site kDebugStart = { 0x86A77F, { 0x84, 0xC0, 0x74, 0x07, 0x44, 0x8B, 0xB3, 0xF8, 0x04, 0 }, 10 };    // test al,al / je / mov r14d,[keyDelay]
const Site kDebugRaise = { 0x32F465, { 0x48, 0xC1, 0xE8, 0x0C, 0xA8, 0x01, 0x75, 0x13 }, 8 };             // shr rax,12 / test al,1 / jne skip
const Site *const kSites[] = { &kThreshold, &kWaitReset, &kCapOther, &kCapFight, &kCapHard, &kWaitRaise, &kWaitLower, &kFloor,
                               &kDebugStart, &kDebugRaise };

char g_status[160] = "off";
float *g_threshold;   // our copy of the stall threshold, within +-2 GB of the exe

bool write_code(uint8_t *at, const void *bytes, size_t n) {
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}

float *alloc_float_near(uint8_t *base) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity;
    for (uintptr_t off = 0x10000000; off < 0x70000000; off += 0x01000000) {
        for (int dir = 0; dir < 2; dir++) {
            uintptr_t a = dir ? ((uintptr_t)base - off) & ~(gran - 1) : ((uintptr_t)base + off) & ~(gran - 1);
            void *p = VirtualAlloc((void *)a, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
            if (p) return (float *)p;
        }
    }
    return nullptr;
}

void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
}  // namespace

NetDelayConfig nd_sanitize(NetDelayConfig c) {
    c.max = clampi(c.max, 4, 12);   // 12: the game's own top (test-mode keyDelay ran matches at 12)
    c.min = clampi(c.min, 2, c.max);
    c.stall = clampi(c.stall, 1, 60);
    c.raise_frames = clampi(c.raise_frames, 30, 300);   // above 300 the outside-the-fight raise would never happen
    c.lower_frames = clampi(c.lower_frames, 60, 3600);
    return c;
}

// size of the PE image at base (0 if it isn't one): the sites are only read inside it (the overlay can be loaded
// into other exes, e.g. the CI focus test)
static DWORD image_size(const uint8_t *base) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    if (!base || dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    return nt->Signature == IMAGE_NT_SIGNATURE ? nt->OptionalHeader.SizeOfImage : 0;
}

int nd_apply(uint8_t *base, const NetDelayConfig &in) {
    if (!in.enabled) { snprintf(g_status, sizeof(g_status), "off"); return ND_OFF; }
    const NetDelayConfig c = nd_sanitize(in);
    const DWORD image = image_size(base);
    for (const Site *s : kSites) {
        MEMORY_BASIC_INFORMATION mi{};
        if (s->rva + s->len > image || !VirtualQuery(base + s->rva + s->len, &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            memcmp(base + s->rva, s->orig, s->len) != 0) {
            snprintf(g_status, sizeof(g_status), "not this game version (0x%X differs), off", s->rva);
            ov_log("net delay: %s", g_status);
            return ND_MISMATCH;
        }
    }
    if (!g_threshold) g_threshold = alloc_float_near(base);
    uint8_t *thr_ins = base + kThreshold.rva;
    const int64_t disp = (int64_t)(uintptr_t)g_threshold - (int64_t)(uintptr_t)(thr_ins + kThreshold.len);
    if (!g_threshold || disp != (int32_t)disp) {
        snprintf(g_status, sizeof(g_status), "no memory near the game, off");
        ov_log("net delay: %s", g_status);
        return ND_FAILED;
    }
    // stalled fraction must be > threshold: halfway below n/180 so n stalls raise and n-1 don't
    *g_threshold = ((float)c.stall - 0.5f) / 180.0f;

    uint8_t thr[8], wreset[10], cap_other[6], cap_fight[4], cap_hard[3], wraise[10], wlower[10], floor_[3];
    memcpy(thr, kThreshold.orig, 8); put32(thr + 4, (uint32_t)(int32_t)disp);
    memcpy(wreset, kWaitReset.orig, 10); put32(wreset + 6, (uint32_t)c.raise_frames);
    memcpy(cap_other, kCapOther.orig, 6); put32(cap_other + 2, (uint32_t)c.max);
    memcpy(cap_fight, kCapFight.orig, 4); cap_fight[3] = (uint8_t)c.max;      // start + max: the hard cap decides
    memcpy(cap_hard, kCapHard.orig, 3); cap_hard[2] = (uint8_t)c.max;
    memcpy(wraise, kWaitRaise.orig, 10); put32(wraise + 6, (uint32_t)c.raise_frames);
    memcpy(wlower, kWaitLower.orig, 10); put32(wlower + 6, (uint32_t)c.lower_frames);
    memcpy(floor_, kFloor.orig, 3); floor_[2] = (uint8_t)c.min;               // lowers while delay > min
    uint8_t dstart[10], draise[8];
    memcpy(dstart, kDebugStart.orig, 10); dstart[2] = 0xEB;                    // je -> jmp: never the keyDelay
    memcpy(draise, kDebugRaise.orig, 8); draise[6] = 0x66; draise[7] = 0x90;   // jne -> 2-byte nop: raise allowed
    struct { const Site *s; const uint8_t *b; } w[] = { { &kWaitReset, wreset }, { &kCapOther, cap_other },
        { &kCapFight, cap_fight }, { &kCapHard, cap_hard }, { &kWaitRaise, wraise }, { &kWaitLower, wlower },
        { &kFloor, floor_ }, { &kDebugStart, dstart }, { &kDebugRaise, draise }, { &kThreshold, thr } };
    for (auto &x : w) {
        if (!write_code(base + x.s->rva, x.b, x.s->len)) {
            for (const Site *s : kSites) write_code(base + s->rva, s->orig, s->len);   // all or nothing
            snprintf(g_status, sizeof(g_status), "VirtualProtect failed, off");
            ov_log("net delay: %s", g_status);
            return ND_FAILED;
        }
    }
    snprintf(g_status, sizeof(g_status), "on: %d..%d frames, raise at %d/180 stalled (every %.1f s), lower after %.1f s clean",
             c.min, c.max, c.stall, c.raise_frames / 60.0, c.lower_frames / 60.0);
    ov_log("net delay: %s", g_status);
    return ND_ON;
}

const char *nd_status(void) { return g_status; }
