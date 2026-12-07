// Live broadcast of this PC's battles (spectating), EXVSOverlay.ini [Overlay] live_broadcast=1 (default 0).
//
// The game streams a battle to its Live Monitor (the native "LIVE MONITOR" relay: LG 27/29, then the awakening
// re-select data and every human's input mask once per frame) only when its "all 4 seats are human" flag is set.
// RESULT_HANDLER computes it at RVA 0x7A6AA9 as `cmp edx,4 / sete al` (seats with a human == 4); its only readers are
// the live start (0x7A6B18) and the re-select data sender (0x7A7DEB). Forcing it to 1 makes every battle streamable.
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
constexpr uintptr_t kRva = 0x7A6AA9;
const uint8_t kOrig[] = {0x83, 0xFA, 0x04, 0x0F, 0x94, 0xC0};   // cmp edx,4 ; sete al
const uint8_t kNew[] = {0xB0, 0x01, 0x90, 0x90, 0x90, 0x90};    // mov al,1 ; nop x4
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
    uint8_t *site = (uint8_t *)GetModuleHandleW(NULL) + kRva;
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(site + sizeof(kOrig), &mi, sizeof(mi)) || mi.State != MEM_COMMIT) {
        ov_log("live broadcast: not this game version, off");
        return;
    }
    if (memcmp(site, kNew, sizeof(kNew)) == 0) { g_on = true; ov_log("live broadcast: already on"); return; }
    if (memcmp(site, kOrig, sizeof(kOrig)) != 0) { ov_log("live broadcast: not this game version, off"); return; }
    DWORD old;
    if (!VirtualProtect(site, sizeof(kNew), PAGE_EXECUTE_READWRITE, &old)) { ov_log("live broadcast: VirtualProtect failed"); return; }
    memcpy(site, kNew, sizeof(kNew));
    VirtualProtect(site, sizeof(kNew), old, &old);
    FlushInstructionCache(GetCurrentProcess(), site, sizeof(kNew));
    g_on = true;
    ov_log("live broadcast: on (battles are streamed to the Live Monitor; LiteMonitor LiveUpload shares them)");
}
