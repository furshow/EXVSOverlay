// Test of the determinism patch on a copy of the game exe mapped as data (nothing of the game runs).
//   det_test.exe <vsac29_Release.exe> [dump.bin]  -> PASS/FAIL; dump = text section, then the thunk block
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/det_test.exe test/det_test.cpp
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <math.h>
#include <initializer_list>
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); vprintf(fmt, ap); va_end(ap); printf("\n"); }
#include "../src/determinize.cpp"

// Runs one emitted approximation for every dst/src pair, with all 16 xmm registers loaded and checked after.
static int numeric(void) {
    uint8_t *mem = (uint8_t *)VirtualAlloc(NULL, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    for (int i = 0; i < 4; i++) ((float *)mem)[i] = 1.0f;
    int bad = 0;
    for (int op = 0x52; op <= 0x53; op++) for (int d = 0; d < 16; d++) for (int s = 0; s < 16; s++) {
        uint8_t *w = mem + 64;
        auto b = [&](std::initializer_list<int> l) { for (int v : l) *w++ = (uint8_t)v; };
        // rcx = float[16][4]: save xmm6-15 to rdx, load all, run, store all, restore
        for (int k = 6; k < 16; k++) { b({ 0x40 | (k > 7 ? 4 : 0), 0x0F, 0x11, 0x82 | (k & 7) << 3 }); int32_t o = k * 16; memcpy(w, &o, 4); w += 4; }
        for (int k = 0; k < 16; k++) { b({ 0x40 | (k > 7 ? 4 : 0), 0x0F, 0x10, 0x81 | (k & 7) << 3 }); int32_t o = k * 16; memcpy(w, &o, 4); w += 4; }
        uint8_t in[4]; int n = 0, rex = (d > 7 ? 4 : 0) | (s > 7 ? 1 : 0);
        if (rex) in[n++] = (uint8_t)(0x40 | rex);
        in[n++] = 0x0F; in[n++] = (uint8_t)op; in[n++] = (uint8_t)(0xC0 | (d & 7) << 3 | (s & 7));
        w = emit_approx(w, in, n, mem);
        for (int k = 0; k < 16; k++) { b({ 0x40 | (k > 7 ? 4 : 0), 0x0F, 0x11, 0x81 | (k & 7) << 3 }); int32_t o = k * 16; memcpy(w, &o, 4); w += 4; }
        for (int k = 6; k < 16; k++) { b({ 0x40 | (k > 7 ? 4 : 0), 0x0F, 0x10, 0x82 | (k & 7) << 3 }); int32_t o = k * 16; memcpy(w, &o, 4); w += 4; }
        b({ 0xC3 });
        FlushInstructionCache(GetCurrentProcess(), mem, 0x1000);
        float r[16][4], want[16][4]; BYTE save[256];
        for (int k = 0; k < 16; k++) for (int l = 0; l < 4; l++) r[k][l] = 0.37f + k * 3.1f + l * 0.7f;
        memcpy(want, r, sizeof(r));
        for (int l = 0; l < 4; l++) { volatile float x = r[s][l]; want[d][l] = op == 0x53 ? 1.0f / x : 1.0f / sqrtf(x); }
        ((void (*)(float *, BYTE *))(mem + 64))(r[0], save);
        if (memcmp(r, want, sizeof(r))) { bad++; printf("FAIL op %02X dst %d src %d\n", op, d, s); }
    }
    printf("%s numeric: 512 register pairs\n", bad ? "FAIL" : "PASS");
    return bad;
}

int main(int argc, char **argv) {
    int bad = numeric();
    if (argc < 2) return bad;
    uint8_t *base = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!base) { printf("can't map the exe (%lu)\n", GetLastError()); return 1; }
    LARGE_INTEGER f, a, z; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    det_apply(base, argc > 3);
    QueryPerformanceCounter(&z);
    printf("status: %s (%.1f ms)\n", det_status(), (z.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart);
    const uint8_t *p = base + DET_SITES[0].rva;
    int32_t d; memcpy(&d, p + 1, 4);
    const uint8_t *block = p + 5 + d - 16;
    if (argc == 3 && !strcmp(det_status(), "on")) {
        FILE *o = fopen(argv[2], "wb");
        uint64_t hd[2] = { (uint64_t)base, (uint64_t)block };
        fwrite(hd, 8, 2, o); fwrite(base, 1, 0x1395000, o);
        fwrite(block, 1, 16 + sizeof(DET_SITES) / sizeof(DET_SITES[0]) * THUNK_MAX, o); fclose(o);
        uint8_t h0 = *p; det_apply(base, false); printf("second run leaves it alone: %s\n", *p == h0 ? "PASS" : "FAIL");
    }
    return bad;
}
