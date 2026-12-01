// Results screen that never ends after an online (Class Match G) 1v1.
//
// After the battle, CAcSeqBattleFlow_Player waits in its results gate (Proc RVA 0x8864F0) for its sub-flow
// CSeqAcBattleSubFlow_Finish. Finish (Proc RVA 0x8E15B0), after its first 60 frames, polls every frame a
// std::function<bool()> (lambda RVA 0x7CB110) that is true once the HUD container of the flow's slot 7 says all
// its HUDs are done. After a WAN 1v1 that HUD (id 72) never reports done and there is no timeout: the game keeps
// polling forever and the results screen stays up (no rematch, no menu).
//
// Fix: the lambda's _Do_call vtable slot (RVA 0x1604528, its type is unique to this lambda) points to a wrapper:
// when the original says "not yet" for kGiveUpFrames polls in a row (~10 s at 60 fps), it answers "done" once.
// Normal matches finish long before that, so nothing changes for them. Tested live 2026-11-24: the stuck
// screen moved on to the rematch / menu.
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "menu.h"

namespace {
constexpr uintptr_t kSlotRva = 0x1604528;    // vtable of _Func_impl_no_alloc<lambda_f05edf98...> + 0x10
constexpr uintptr_t kLambdaRva = 0x7CB110;   // the lambda's _Do_call in vsac29_Release.exe 1.13.30
constexpr int kGiveUpFrames = 600;
const uint8_t kLambdaStart[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x59, 0x08};

typedef bool (*DoCall)(void *self);
DoCall g_orig;
int g_waited;
volatile LONG g_gave_up;

bool finish_ready_hook(void *self) {
    if (g_orig(self)) { g_waited = 0; return true; }
    if (++g_waited < kGiveUpFrames) return false;
    g_waited = 0;
    InterlockedIncrement(&g_gave_up);
    return true;
}
}  // namespace

void result_fix_init(void) {
    uintptr_t base = (uintptr_t)GetModuleHandleW(NULL);
    void **slot = (void **)(base + kSlotRva);
    void *lambda = (void *)(base + kLambdaRva);
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(slot, &mi, sizeof(mi)) || mi.State != MEM_COMMIT || *slot != lambda ||
        memcmp(lambda, kLambdaStart, sizeof(kLambdaStart)) != 0) {
        ov_log("results fix: not this game version, off");
        return;
    }
    g_orig = (DoCall)lambda;
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) { ov_log("results fix: VirtualProtect failed"); return; }
    *slot = (void *)&finish_ready_hook;
    VirtualProtect(slot, sizeof(void *), old, &old);
    ov_log("results fix: on (a results screen that waits more than %d frames on its finish HUD moves on)", kGiveUpFrames);
}

int result_fix_count(void) { return (int)g_gave_up; }
