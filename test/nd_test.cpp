// Test of the online delay ramp patch on a copy of the game exe mapped as an image (nothing of the game runs).
//   nd_test.exe <vsac29_Release.exe>  -> PASS / FAIL lines, exit code = failures
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/nd_test.exe test/nd_test.cpp
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }
#include "../src/netdelay.cpp"

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }
static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

int main(int argc, char **argv) {
    NetDelayConfig s = nd_sanitize({ true, 0, 99, 0, 5, 99999 });
    check(s.max == 12 && s.min == 2 && s.stall == 1 && s.raise_frames == 30 && s.lower_frames == 3600, "sanitize clamps");
    s = nd_sanitize({ true, 9, 6, 4, 60, 300 });
    check(s.min == 6 && s.max == 6, "min above max is lowered to max");
    if (argc < 2) return bad;

    uint8_t *base = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!base) { printf("can't map the exe (%lu)\n", GetLastError()); return 1; }
    uint8_t before[0x100]; memcpy(before, base + 0xDD6000, sizeof(before));
    uint8_t dbg0[10], gate0[8]; memcpy(dbg0, base + 0x86A77F, 10); memcpy(gate0, base + 0x32F465, 8);

    NetDelayConfig off;   // enabled = false
    check(nd_apply(base, off) == ND_OFF && memcmp(before, base + 0xDD6000, sizeof(before)) == 0, "disabled: code untouched");

    NetDelayConfig c; c.enabled = true; c.min = 3; c.max = 9; c.stall = 4; c.raise_frames = 60; c.lower_frames = 240;
    check(nd_apply(base, c) == ND_ON, "applies on this exe");
    printf("status: %s\n", nd_status());
    const uint8_t *t = base + 0xDD6004;
    const float *thr = (const float *)(t + 8 + (int32_t)rd32(t + 4));
    check(t[0] == 0xF3 && t[3] == 0x3D && thr == g_threshold && *thr > 3.0f / 180 && *thr < 4.0f / 180,
          "threshold movss points at our float, between 3/180 and 4/180");
    check(rd32(base + 0xDD6011 + 6) == 60 && rd32(base + 0xDD6051 + 6) == 60, "raise spacing 60 frames (both sites)");
    check(rd32(base + 0xDD601B + 2) == 9 && base[0xDD602A + 3] == 9 && base[0xDD604C + 2] == 9, "cap 9 at the three cap sites");
    check(rd32(base + 0xDD60A0 + 6) == 240, "lower after 240 clean frames");
    check(base[0xDD60BB + 2] == 3, "floor 3 (lowers while delay > 3)");
    // everything outside the immediates is the original code
    const uint32_t imm_off[][2] = { { 0xDD6008, 4 }, { 0xDD6017, 4 }, { 0xDD601D, 4 }, { 0xDD602D, 1 }, { 0xDD604E, 1 },
                                    { 0xDD6057, 4 }, { 0xDD60A6, 4 }, { 0xDD60BD, 1 } };
    int other = 0;
    for (uint32_t a = 0xDD6000; a < 0xDD6100; a++) {
        bool imm = false;
        for (auto &r : imm_off) if (a >= r[0] && a < r[0] + r[1]) imm = true;
        if (!imm && base[a] != before[a - 0xDD6000]) other++;
    }
    check(other == 0, "no other byte changed in 0xDD6000..0xDD6100");
    check(base[0x86A781] == 0xEB && memcmp(base + 0x86A782, dbg0 + 3, 7) == 0 && memcmp(base + 0x86A77F, dbg0, 2) == 0,
          "debug keyDelay start skipped (je -> jmp, rest unchanged)");
    check(base[0x32F46B] == 0x66 && base[0x32F46C] == 0x90 && memcmp(base + 0x32F465, gate0, 6) == 0,
          "debug raise block removed (jne -> nop, rest unchanged)");

    uint8_t after[0x100]; memcpy(after, base + 0xDD6000, sizeof(after));
    check(nd_apply(base, c) == ND_MISMATCH && memcmp(after, base + 0xDD6000, sizeof(after)) == 0,
          "second run sees patched code and writes nothing");

    uint8_t *fake = (uint8_t *)VirtualAlloc(NULL, 0xE00000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    check(nd_apply(fake, c) == ND_MISMATCH && fake[0xDD6004] == 0, "other exe (zeros): nothing written");
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
