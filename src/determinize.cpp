// Cross-CPU determinism (online desyncs between Intel and AMD, or between CPU generations).
//
// The game is lockstep: every machine simulates the battle from the same inputs, so every float has to come out the
// same. Its code uses rcpps and rsqrtps in 1280 places; a CPU only has to get those approximately right (about 12
// bits), and Intel and AMD return different bits. The community's answer is an xinput9_1_0.dll proxy ("determinize")
// that turns them into exact 1/x and 1/sqrt(x). The overlay uses the same DLL name, so a player who installs the
// overlay loses that fix and desyncs from everyone who has it. This does the same replacement from here, with the
// same results: rcpps -> 1.0f / x, rsqrtps -> 1.0f / sqrtps(x); divps and sqrtps are exact (IEEE) on every CPU.
//
// Each place becomes a jmp to a thunk that runs the exact version plus the instructions the jmp covers. It runs in
// DllMain, before the game's own code starts, and is all or nothing: every replaced byte has to be the original one.
//
// Exes with a ".fpfix" section already have the same replacement on disk. Those also call _set_FMA3_enable(0) at
// their entry point, which changes the last bits of asinf / acosf / sin / cos / tan compared with the determinize
// DLL (it leaves FMA3 on). That call is skipped, so every overlay player gets the same results with either exe, and the
// same as players on the DLL. EXVSOverlay.ini fpfix_fma3=0 keeps the call (to match a .fpfix exe without the overlay).
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "menu.h"
#include "determinize_sites.h"

static const DWORD EXE_STAMP = 0x69e2081b, EXE_IMAGE = 0x310f000, FPFIX_IMAGE = 0x311f000;   // 1.13.30
static const int THUNK_MAX = 160;   // one thunk: up to 3 moved instructions (2 approximations at most), jmp, alignment
static const char *g_status = "not checked";

const char *det_status(void) { return g_status; }

static uint8_t *emit_approx(uint8_t *w, const uint8_t *in, int len, const uint8_t *one) {
    // same instruction and operands with another opcode: rcpps (0F 53) -> movaps (0F 28), rsqrtps (0F 52) -> sqrtps (0F 51)
    int o = in[0] == 0x0F ? 0 : 1;   // REX prefix
    int dst = ((in[o + 2] >> 3) & 7) | (o && (in[0] & 4) ? 8 : 0);
    memcpy(w, in, len);
    w[o + 1] = in[o + 1] == 0x53 ? 0x28 : 0x51;
    w += len;
    int t = dst == 15 ? 6 : 7;   // scratch register T: xmm15, or xmm14 when the result goes to xmm15 (low 3 bits)
    uint8_t hi = dst & 8 ? 1 : 0;
    const uint8_t code[] = { 0x48, 0x8D, 0x64, 0x24, 0xE8,                               // lea rsp, [rsp-18h]  (keeps the flags)
                             0x44, 0x0F, 0x11, (uint8_t)(0x04 | t << 3), 0x24,           // movups [rsp], T
                             0x44, 0x0F, 0x28, (uint8_t)(0x05 | t << 3), 0, 0, 0, 0,     // movaps T, [one]
                             (uint8_t)(0x44 | hi), 0x0F, 0x5E, (uint8_t)(0xC0 | t << 3 | (dst & 7)),         // divps T, dst
                             (uint8_t)(0x41 | hi << 2), 0x0F, 0x28, (uint8_t)(0xC0 | (dst & 7) << 3 | t),    // movaps dst, T
                             0x44, 0x0F, 0x10, (uint8_t)(0x04 | t << 3), 0x24,           // movups T, [rsp]
                             0x48, 0x8D, 0x64, 0x24, 0x18 };                             // lea rsp, [rsp+18h]
    memcpy(w, code, sizeof(code));
    int32_t d = (int32_t)(one - (w + 18));
    memcpy(w + 14, &d, 4);
    return w + sizeof(code);
}

// Builds one place's thunk at w (in = its bytes in the game). Returns the end, or NULL if a relative address doesn't fit.
static uint8_t *emit_thunk(uint8_t *w, const uint8_t *in, const DetSite &s, const uint8_t *one) {
    for (int k = 0; k < 4 && s.op[k]; k++) {
        int len = s.op[k] & 15;
        if (s.op[k] & DET_APPROX) {
            w = emit_approx(w, in, len, one);
        } else if (s.op[k] & DET_JCC8) {   // jcc rel8 -> jcc rel32
            int64_t d = (in + 2 + (int8_t)in[1]) - (w + 6);
            int32_t d32 = (int32_t)d;
            if (d != d32) return NULL;
            w[0] = 0x0F; w[1] = (uint8_t)(in[0] + 0x10); memcpy(w + 2, &d32, 4);
            w += 6;
        } else {
            memcpy(w, in, len);
            if (s.op[k] & (DET_RIP_END | DET_RIP_IMM8)) {
                int p = len - (s.op[k] & DET_RIP_IMM8 ? 5 : 4);
                int32_t old; memcpy(&old, in + p, 4);
                int64_t d = (in + old) - w;
                int32_t d32 = (int32_t)d;
                if (d != d32) return NULL;
                memcpy(w + p, &d32, 4);
            }
            w += len;
        }
        in += len;
    }
    int64_t d = in - (w + 5);
    int32_t d32 = (int32_t)d;
    if (d != d32) return NULL;
    w[0] = 0xE9; memcpy(w + 1, &d32, 4);
    return w + 5;
}

static int site_len(const DetSite &s) { int n = 0; for (int k = 0; k < 4; k++) n += s.op[k] & 15; return n; }

static uint8_t *alloc_near(uint8_t *base, size_t image, size_t size) {
    SYSTEM_INFO si; GetSystemInfo(&si);
    uintptr_t gran = si.dwAllocationGranularity;
    uintptr_t after = ((uintptr_t)base + image + gran - 1) & ~(gran - 1);
    for (uintptr_t off = 0; off < 0x40000000; off += gran) {
        void *p = VirtualAlloc((void *)(after + off), size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!p && (uintptr_t)base > off + size + gran)
            p = VirtualAlloc((void *)(((uintptr_t)base - size - off) & ~(gran - 1)), size, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (p) return (uint8_t *)p;
    }
    return NULL;
}

// The exe's .fpfix entry stub: "xor ecx, ecx / call rax" (rax = _set_FMA3_enable) -> nops
static bool keep_fma3(uint8_t *base) {
    uint8_t *p = base + 0x310f03b;
    static const uint8_t call[] = { 0x31, 0xC9, 0xFF, 0xD0 };
    if (memcmp(p, call, sizeof(call))) return false;
    DWORD old;
    if (!VirtualProtect(p, 4, PAGE_EXECUTE_READWRITE, &old)) return false;
    memset(p, 0x90, 4);
    VirtualProtect(p, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, 4);
    return true;
}

void det_apply(uint8_t *base, bool fpfix_fma3) {
    const IMAGE_DOS_HEADER *dos = (const IMAGE_DOS_HEADER *)base;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    DWORD image = nt->OptionalHeader.SizeOfImage;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.TimeDateStamp != EXE_STAMP || (image != EXE_IMAGE && image != FPFIX_IMAGE)) {
        g_status = "off (not exe 1.13.30)";
        ov_log("determinism: not vsac29_Release.exe 1.13.30, off");
        return;
    }
    const int count = (int)(sizeof(DET_SITES) / sizeof(DET_SITES[0]));

    uint64_t h = 0xCBF29CE484222325ull;
    int jumps = 0;
    for (const DetSite &s : DET_SITES) {
        const uint8_t *p = base + s.rva;
        if (*p == 0xE9) jumps++;
        for (int i = 0, n = site_len(s); i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    }
    if (image == FPFIX_IMAGE && jumps >= count - 5) {   // .fpfix exes pair up adjacent places their own way
        bool fma = fpfix_fma3 && keep_fma3(base);
        g_status = fma ? "on (.fpfix exe, FMA3 kept on)" : "on (.fpfix exe, FMA3 as the exe sets it)";
        ov_log("determinism: the exe already has the exact 1/x and 1/sqrt(x) (.fpfix, %d of %d places), %s", jumps, count,
               fma ? "FMA3 kept on" : fpfix_fma3 ? "but its FMA3 call wasn't found" : "FMA3 off as that exe does (fpfix_fma3=0)");
        return;
    }
    if (h != DET_HASH) {
        g_status = "OFF: this exe's code is different";
        ov_log("determinism: OFF, the code at the %d places isn't the original (%d are jumps); online matches can desync", count, jumps);
        return;
    }

    size_t size = 16 + (size_t)count * THUNK_MAX;
    uint8_t *mem = alloc_near(base, image, size);
    uint8_t **thunk = (uint8_t **)HeapAlloc(GetProcessHeap(), 0, count * sizeof(*thunk));
    if (!mem || !thunk) { g_status = "OFF: no memory"; ov_log("determinism: OFF, no memory near the exe"); return; }
    for (int i = 0; i < 4; i++) ((float *)mem)[i] = 1.0f;
    uint8_t *w = mem + 16;
    bool ok = true;
    for (int i = 0; i < count && ok; i++) {
        uint8_t *site = base + DET_SITES[i].rva;
        thunk[i] = (uint8_t *)(((uintptr_t)w + 15) & ~(uintptr_t)15);
        w = emit_thunk(thunk[i], site, DET_SITES[i], mem);
        int64_t d = thunk[i] - (site + 5);
        ok = w && d == (int32_t)d;
    }
    const uint32_t lo = DET_SITES[0].rva, hi = DET_SITES[count - 1].rva + 16;
    DWORD old;
    if (!ok || !VirtualProtect(mem, size, PAGE_EXECUTE_READ, &old) || !VirtualProtect(base + lo, hi - lo, PAGE_EXECUTE_READWRITE, &old)) {
        DWORD err = GetLastError();
        VirtualFree(mem, 0, MEM_RELEASE);
        HeapFree(GetProcessHeap(), 0, thunk);
        g_status = "OFF: couldn't patch";
        ov_log("determinism: OFF, couldn't patch (%lu)", err);
        return;
    }
    for (int i = 0; i < count; i++) {
        uint8_t *p = base + DET_SITES[i].rva;
        int32_t d = (int32_t)(thunk[i] - (p + 5));
        p[0] = 0xE9; memcpy(p + 1, &d, 4);
        memset(p + 5, 0xCC, site_len(DET_SITES[i]) - 5);
    }
    VirtualProtect(base + lo, hi - lo, old, &old);
    FlushInstructionCache(GetCurrentProcess(), base + lo, hi - lo);
    HeapFree(GetProcessHeap(), 0, thunk);
    g_status = "on";
    ov_log("determinism: on (%d approximations replaced with exact 1/x and 1/sqrt(x))", DET_APPROX_COUNT);
}
