// Test of the early input send on a copy of the game exe mapped as an image: off leaves it alone; on rewrites the two
// call sites to our stubs (network update -> real send loop; after the local step -> rbx passed as the battle); the
// network stub runs the game's real send loop on a fake session with no rival (nothing to send); the after-local stub,
// pointed at a dummy instead of the game's next function, calls the send loop (replaced by a fake that moves a rival's
// counter on) only on the network update's thread, only in an online battle, only for the same battle.
//   es_test.exe <vsac29_Release.exe>
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -Isrc -o build/es_test.exe test/es_test.cpp src/earlysend.cpp
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "earlysend.h"
#include "netdelay.h"

void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  log: "); vprintf(fmt, ap); va_end(ap); printf("\n"); }

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); if (!ok) bad++; }

struct Node { Node *next; Node *prev; uint8_t pad[8]; uint32_t sent; uint32_t pad2; void *rival; };   // sent at +0x18
static uint8_t *target(uint8_t *site) { return site + 5 + *(int32_t *)(site + 1); }

// call a stub with rbx = val (and 0x28 bytes of shadow space, 16-byte aligned call)
static void call_with_rbx(void *fn, void *val) {
    __asm__ volatile("push %%rbx\n\tmov %%rdi, %%rbx\n\tsub $0x28, %%rsp\n\tcall *%%rsi\n\tadd $0x28, %%rsp\n\tpop %%rbx"
                     : : "S"(fn), "D"(val)
                     : "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "memory", "cc");
}
static int dummy_calls;
static void dummy_next(void) { dummy_calls++; }

static Node g_head, g_rival;
static int fake_sends;
static void fake_send(void *holder, void *session) { (void)holder; (void)session; fake_sends++; g_rival.sent++; }

struct Battle { uint8_t b[0x520]; };
static uint8_t g_pad[0x30];
static void *g_holder_val = g_pad;   // *holder = pad
static Battle g_battle;
alignas(8) static uint8_t g_session[0x10];
static void *g_net_stub;

static DWORD WINAPI other_thread(LPVOID) { ((void (*)(void *, void *))g_net_stub)(&g_holder_val, g_session); return 0; }

int main(int argc, char **argv) {
    if (argc < 2) { printf("need the exe\n"); return 1; }
    uint8_t *exe = (uint8_t *)((uintptr_t)LoadLibraryExA(argv[1], NULL, DONT_RESOLVE_DLL_REFERENCES) & ~(uintptr_t)3);
    if (!exe) { printf("can't map the exe (%lu)\n", GetLastError()); return 1; }
    uint8_t *net = exe + 0xDD651F, *after = exe + 0xDD5E0F;
    uint8_t net0[5], after0[5]; memcpy(net0, net, 5); memcpy(after0, after, 5);

    check(es_apply(exe, false) == ND_OFF && !memcmp(net0, net, 5) && !memcmp(after0, after, 5), "off: nothing hooked");
    uint8_t zeros[0x1000] = {};
    check(es_apply(zeros, true) == ND_MISMATCH, "not an image: off");
    check(es_apply(exe, true) == ND_ON, "applies on this exe");
    uint8_t *ns = target(net), *as = target(after);
    check(ns != exe + 0x32F7F0 && *(uint8_t **)(ns + 56) == exe + 0x32F7F0, "network update call -> our stub -> the game's send loop");
    check(as != exe + 0xDD5C40 && *(uint8_t **)(as + 56) == exe + 0xDD5C40 && !memcmp(as + 10, "\x48\x89\xD9", 3),
          "after-local call -> our stub (rcx = rbx) -> the game's next function");

    // the network stub with the real send loop: a pad with no records, a session with no rival -> returns, remembered
    g_head.next = g_head.prev = &g_head;
    *(Node **)(g_pad + 0x20) = &g_head;   // pad: own records list (empty)
    *(uint64_t *)(g_pad + 0x28) = 2;      // two PCs: online
    *(Node **)(g_session + 8) = &g_head;  // session: rival list (empty)
    {
        typedef void (*NetFn)(void *, void *);
        ((NetFn)ns)(&g_holder_val, g_session);
        check(true, "network stub ran the game's send loop on an empty session and returned");
    }

    // after-local: rival node in the session, send loop replaced by a fake, the game's next function by a dummy
    g_rival.next = g_rival.prev = &g_head; g_head.next = g_head.prev = &g_rival; g_rival.sent = 10;
    es_set_send_for_test(fake_send);
    *(void **)(as + 56) = (void *)dummy_next;
    *(void **)(g_battle.b + 0x510) = &g_holder_val;
    call_with_rbx(as, &g_battle);
    check(dummy_calls == 1 && fake_sends == 1 && g_rival.sent == 11, "same thread, same battle, online: sent early (rival counter 10 -> 11)");
    printf("  status: %s\n", es_status());

    *(uint64_t *)(g_pad + 0x28) = 1;
    call_with_rbx(as, &g_battle);
    check(dummy_calls == 2 && fake_sends == 1, "offline (one PC): not sent, the game's function still runs");
    *(uint64_t *)(g_pad + 0x28) = 2;

    static uint8_t other_pad[0x30]; memcpy(other_pad, g_pad, sizeof(other_pad));
    static void *other_holder = other_pad;
    *(void **)(g_battle.b + 0x510) = &other_holder;
    call_with_rbx(as, &g_battle);
    check(dummy_calls == 3 && fake_sends == 1, "another battle than the network update's: not sent");
    *(void **)(g_battle.b + 0x510) = &g_holder_val;

    // the network update now on another thread: the early send must not run here
    g_net_stub = ns;
    {
        // point the net stub's original at the dummy too (the real loop would need rcx/rdx; the dummy ignores them)
        *(void **)(ns + 56) = (void *)dummy_next;
        HANDLE t = CreateThread(NULL, 0, other_thread, NULL, 0, NULL);
        WaitForSingleObject(t, INFINITE); CloseHandle(t);
    }
    call_with_rbx(as, &g_battle);   // same battle and session, recent, but another thread
    check(fake_sends == 1, "network update seen on another thread: not sent");
    printf("  status: %s\n", es_status());

    // back on this thread (the net stub's original is the dummy now)
    typedef void (*NetFn)(void *, void *);
    ((NetFn)ns)(&g_holder_val, g_session);
    call_with_rbx(as, &g_battle);
    check(fake_sends == 2 && g_rival.sent == 12, "network update again on this thread: sent early");
    call_with_rbx(as, &g_battle);
    check(fake_sends == 2, "no network update since the last local step (an old session): not sent");

    // the session's list rebuilt under us: a node in freed memory, then one whose prev doesn't agree
    Node *gone = (Node *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    gone->next = &g_head; gone->prev = &g_head;
    g_head.next = g_head.prev = gone;
    VirtualFree(gone, 0, MEM_RELEASE);
    ((NetFn)ns)(&g_holder_val, g_session);
    call_with_rbx(as, &g_battle);
    check(fake_sends == 2 && dummy_calls >= 6, "rival list in freed memory: not sent, no crash, the game's function still runs");
    g_head.next = g_head.prev = &g_rival;
    ((NetFn)ns)(&g_holder_val, g_session);
    call_with_rbx(as, &g_battle);
    check(fake_sends == 2, "same battle after a bad list: stays off");

    static Node h2, r2;
    alignas(8) static uint8_t s2[0x10];
    h2.next = h2.prev = &r2; r2.next = r2.prev = &h2; r2.sent = 5;
    *(Node **)(s2 + 8) = &h2;
    static uint8_t pad3[0x30]; memcpy(pad3, g_pad, sizeof(pad3));
    static void *holder3 = pad3;
    ((NetFn)ns)(&holder3, s2);
    *(void **)(g_battle.b + 0x510) = &holder3;
    call_with_rbx(as, &g_battle);
    check(fake_sends == 3, "next battle: sent early again");

    r2.next = (Node *)((uint8_t *)&g_head + 4);   // misaligned next
    static uint8_t pad4[0x30]; memcpy(pad4, g_pad, sizeof(pad4));
    static void *holder4 = pad4;
    ((NetFn)ns)(&holder4, s2);
    *(void **)(g_battle.b + 0x510) = &holder4;
    call_with_rbx(as, &g_battle);
    check(fake_sends == 3, "a broken next pointer: not sent");
    printf("  status: %s\n", es_status());
    printf("%s\n", bad ? "FAILED" : "ALL PASS");
    return bad;
}
