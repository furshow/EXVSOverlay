// Live broadcast of this PC's battles (spectating), EXVSOverlay.ini [Overlay] live_broadcast=1 (default 0).
//
// The game streams a battle to its Live Monitor (the native "LIVE MONITOR" relay: LG 27/29, then the awakening
// re-select data and every human's input mask once per frame) only when its "all 4 seats are human" flag is set.
// RESULT_HANDLER computes it at RVA 0x7A6AA9 as `cmp edx,4 / sete al` (seats with a human == 4); its only readers are
// the live start (0x7A6B18) and the re-select data sender (0x7A7DEB). Forcing it to 1 makes every battle streamable,
// except that right after it (0x7A6AE7) the game clears it again for battle type 4/9 ([+0x4D8], 1 on 1) and for Custom
// Match (play mode 5 without a cfg byte): that store is NOPed too (seen 2026-12-07: a 1 on 1 online sent no LG 27),
// and so is the 1 on 1 skip of the battle recording setup, which the per-frame live inputs come from.
// A LiteMonitor with live support (2.1 "spectate" build) answers the stream and, with LiveUpload set, sends it to the
// card server, where others can watch it from the EXVS Launcher. Found 2026-12-03 (liverep/FINDINGS.md), tested in
// store mode and Class Match G with the memory patch liverep/udplog/parche_live.ps1 (the same 6 bytes).
//
// Only in the game client: the Live Monitor program (vsac29_Release_LM.exe) is the one that receives lives.
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "menu.h"

namespace {
struct Patch { uintptr_t rva; uint8_t orig[8]; uint8_t now[8]; size_t n; const char *what; };
const Patch kPatches[] = {
    // cmp edx,4 ; sete al  ->  mov al,1 ; nop x4
    {0x7A6AA9, {0x83, 0xFA, 0x04, 0x0F, 0x94, 0xC0}, {0xB0, 0x01, 0x90, 0x90, 0x90, 0x90}, 6, "4 human seats"},
    // mov byte [rbp+0x1C68],r14b (0): clears the flag again for battle type 4/9 (1 on 1) and Custom Match -> nop x7
    {0x7A6AE7, {0x44, 0x88, 0xB5, 0x68, 0x1C, 0x00, 0x00}, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90}, 7, "1 on 1 / Custom"},
    // For battle type 4/9 the game also skips the battle recording setup (call 0x712100 at 0x7A6B13). The per-frame
    // inputs a live sends come from that recording, so without it a 1 on 1 live has the awakening data and no frames
    // (seen 2026-12-08: 919 bursts, 0 frames). je 0x7A6B18 x2 -> nop
    {0x7A6AFE, {0x74, 0x18}, {0x90, 0x90}, 2, "1 on 1 recording (a)"},
    {0x7A6B03, {0x74, 0x13}, {0x90, 0x90}, 2, "1 on 1 recording (b)"},
};
bool g_on = false;
}  // namespace

bool live_patch_on(void) { return g_on; }

void live_patch_init(bool enabled) {
    if (!enabled) return;
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char *name = strrchr(exe, '\\'); name = name ? name + 1 : exe;
    char lower[MAX_PATH]; strncpy_s(lower, name, _TRUNCATE); _strlwr_s(lower);
    if (strstr(lower, "_lm") != NULL) {   // vsac29_Release_LM.exe (splitscreen copies keep "vsac29_Release" names)
        ov_log("live broadcast: not the game client (%s), off", name);
        return;
    }
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(base + 0x7A6AF0, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) {
        ov_log("live broadcast: not this game version, off");
        return;
    }
    for (const Patch &p : kPatches) {   // all sites must match before anything is written
        const uint8_t *site = base + p.rva;
        if (memcmp(site, p.orig, p.n) != 0 && memcmp(site, p.now, p.n) != 0) {
            ov_log("live broadcast: not this game version (%s), off", p.what);
            return;
        }
    }
    for (const Patch &p : kPatches) {
        uint8_t *site = base + p.rva;
        if (memcmp(site, p.now, p.n) == 0) continue;
        DWORD old;
        if (!VirtualProtect(site, p.n, PAGE_EXECUTE_READWRITE, &old)) { ov_log("live broadcast: VirtualProtect failed"); return; }
        memcpy(site, p.now, p.n);
        VirtualProtect(site, p.n, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, p.n);
    }
    g_on = true;
    ov_log("live broadcast: on, 1 on 1 (with its recording) + Custom too (battles are streamed to the Live Monitor; LiteMonitor LiveUpload shares them)");
}
