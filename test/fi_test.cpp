// Test of fresh input (freshin.cpp) against a fake wajvio.dll and a fake controller, no game:
//   off   : the game's own rhythm reads the sample from the end of the last frame (stale)
//   fresh : jvs_fresh_input -> the sample of this frame start
//   pump  : + raw_input_pump -> WM_INPUT queued on "POCRawInput" reach the sample
//   slow  : exchanges of 5 ms -> fresh sample turns itself off
//   tap   : tap_latch -> a 4 ms tap between two game reads is seen once
//   fi_test.exe (runs every case as a child process)
//   build: see test/fi_test.sh
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include "menu.h"
#include "freshin.h"
void ov_log(const char *fmt, ...) { va_list ap; va_start(ap, fmt); printf("  log: "); vprintf(fmt, ap); va_end(ap); printf("\n"); fflush(stdout); }
static XINPUT_GAMEPAD_ g_pad;   // fake controller
DWORD ov_real_xinput_get_state(DWORD i, XINPUT_STATE_ *s) { if (i != 0) return ERROR_DEVICE_NOT_CONNECTED; s->dwPacketNumber = 0; s->Gamepad = g_pad; return ERROR_SUCCESS; }

extern "C" __declspec(dllimport) volatile LONG fjv_phys, fjv_delay_us, fjv_exchanges;
extern "C" __declspec(dllimport) char WAJVBeginUpdate(void);
extern "C" __declspec(dllimport) void WAJVEndUpdateWait(void);
extern "C" __declspec(dllimport) void *WAJVGetInput(int);

static int bad;
static void check(bool ok, const char *what) { printf("%s %s\n", ok ? "PASS" : "FAIL", what); fflush(stdout); if (!ok) bad++; }

// The game's input step (exe 0x22ad70), through the import table like the game (the calls go through the IAT).
static char (*volatile pBegin)(void) = WAJVBeginUpdate;
static void (*volatile pEnd)(void) = WAJVEndUpdateWait;
static LONG game_frame_read(void) { pEnd(); LONG v = *(LONG *)WAJVGetInput(1); return v; }
static void game_frame_end(void) { pBegin(); Sleep(3); }   // the rest of the frame: the I/O thread takes its sample

static LRESULT CALLBACK poc_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_INPUT) { fjv_phys = (LONG)lp; return 0; }
    return DefWindowProcA(w, m, wp, lp);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        const char *cases[] = { "off", "fresh", "pump", "slow", "tap" };
        int fails = 0;
        for (const char *c : cases) {
            char cmd[MAX_PATH + 16]; snprintf(cmd, sizeof(cmd), "\"%s\" %s", argv[0], c);
            printf("== %s\n", c); fflush(stdout);
            STARTUPINFOA si = { sizeof(si) }; PROCESS_INFORMATION pi;
            if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) { printf("FAIL start %s\n", c); fails++; continue; }
            WaitForSingleObject(pi.hProcess, 20000);
            DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code); if (code) fails++;
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
        printf("%s\n", fails ? "FAILED" : "ALL PASS");
        return fails ? 1 : 0;
    }
    const char *mode = argv[1];
    FreshInputConfig c;
    c.jvs_fresh = strcmp(mode, "fresh") == 0 || strcmp(mode, "pump") == 0 || strcmp(mode, "slow") == 0;
    c.raw_input_pump = strcmp(mode, "pump") == 0;
    c.tap_latch = strcmp(mode, "tap") == 0;
    HWND poc = NULL;
    if (c.raw_input_pump || strcmp(mode, "off") == 0) {
        WNDCLASSA wc = {}; wc.lpfnWndProc = poc_proc; wc.hInstance = GetModuleHandleA(NULL); wc.lpszClassName = "POCRawInput";
        RegisterClassA(&wc);
        poc = CreateWindowExA(0, "POCRawInput", "", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
    }
    HMODULE self = GetModuleHandleA(NULL);
    fi_init(c);
    if (c.jvs_fresh || c.raw_input_pump) {
        Sleep(300);   // freshin's thread patches the IAT; re-read the slots
        uint8_t *base = (uint8_t *)self; IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
        IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        int found = 0;
        for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
            if (_stricmp((char *)(base + d->Name), "wajvio.dll")) continue;
            IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
            IMAGE_THUNK_DATA64 *nm = (IMAGE_THUNK_DATA64 *)(base + d->OriginalFirstThunk);
            for (size_t i = 0; iat[i].u1.Function; i++) {
                const char *n = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + nm[i].u1.AddressOfData))->Name;
                if (!strcmp(n, "WAJVBeginUpdate")) { pBegin = (char (*)(void))iat[i].u1.Function; found++; }
                if (!strcmp(n, "WAJVEndUpdateWait")) { pEnd = (void (*)(void))iat[i].u1.Function; found++; }
            }
        }
        check(found == 2 && (void *)pEnd != (void *)GetProcAddress(GetModuleHandleA("wajvio.dll"), "WAJVEndUpdateWait"), "exe imports of wajvio.dll patched");
    }

    if (!strcmp(mode, "off") || !strcmp(mode, "fresh") || !strcmp(mode, "slow")) {
        if (!strcmp(mode, "slow")) fjv_delay_us = 5000; else fjv_delay_us = 200;
        fjv_phys = 0;
        game_frame_read(); game_frame_end();   // frame 0: an exchange runs with phys 0
        int stale = 0, fresh = 0;
        for (int f = 1; f <= 8; f++) {
            fjv_phys = f;   // the player presses after the end of the last frame
            LONG v = game_frame_read();
            if (v == f) fresh++; else if (v == f - 1) stale++;
            game_frame_end();
        }
        if (!strcmp(mode, "off")) check(stale == 8 && fresh == 0, "off: the game reads the sample from the end of the last frame");
        if (!strcmp(mode, "fresh")) check(fresh == 8, "fresh: every frame reads a sample taken at its start");
        if (!strcmp(mode, "slow")) {
            printf("  fresh %d stale %d\n", fresh, stale);
            check(fresh == 2 && stale == 6, "slow: 3 slow extra reads (frame 0 included), then it turns itself off");
            printf("  status: %s\n", fi_status());
            check(strstr(fi_status(), "off:") != NULL, "slow: status says off");
        }
        if (!strcmp(mode, "fresh")) printf("  status: %s\n", fi_status());
    }
    if (!strcmp(mode, "pump")) {
        fjv_delay_us = 200;
        game_frame_read(); game_frame_end();
        int ok = 0;
        for (int f = 1; f <= 5; f++) {
            PostMessageA(poc, WM_INPUT, 0, (LPARAM)(100 + f));   // the stick's report, queued, not yet handled
            LONG v = game_frame_read();
            if (v == 100 + f) ok++;
            game_frame_end();
        }
        check(ok == 5, "pump: the queued stick report is in the frame's sample");
        printf("  status: %s\n", fi_status());
    }
    if (!strcmp(mode, "tap")) {
        XINPUT_GAMEPAD_ g = {}; fi_tap_apply(0, &g);   // first game read starts the poll thread
        Sleep(30);
        memset(&g, 0, sizeof(g)); fi_tap_apply(0, &g);
        check(g.wButtons == 0, "tap: idle pad stays idle");
        g_pad.wButtons = 0x1000; Sleep(4); g_pad.wButtons = 0;   // A tapped for 4 ms between two reads
        g_pad.bRightTrigger = 200; Sleep(4); g_pad.bRightTrigger = 0;
        Sleep(5);
        memset(&g, 0, sizeof(g)); fi_tap_apply(0, &g);
        check(g.wButtons == 0x1000, "tap: the 4 ms A tap reaches the next read");
        check(g.bRightTrigger == 200, "tap: the trigger tap too");
        memset(&g, 0, sizeof(g)); fi_tap_apply(0, &g);
        check(g.wButtons == 0 && g.bRightTrigger == 0, "tap: only once");
        int late = 0, lost = 0;
        for (int n = 0; n < 20; n++) {   // held over 3 game reads, polled while held, let go: the next read sees it up
            g_pad.wButtons = 0x2000; g_pad.bRightTrigger = 255;
            for (int f = 0; f < 3; f++) { Sleep(5); g = g_pad; fi_tap_apply(0, &g); if (g.wButtons != 0x2000 || g.bRightTrigger != 255) lost++; }
            Sleep(5);
            g_pad.wButtons = 0; g_pad.bRightTrigger = 0; Sleep(n % 3);
            g = g_pad; fi_tap_apply(0, &g);
            if (g.wButtons || g.bRightTrigger) late++;
            Sleep(5);
        }
        check(lost == 0, "tap: a held button / trigger stays as is");
        check(late == 0, "tap: a release after the game saw it held reaches the very next read");
        int kept = 0;
        for (int n = 0; n < 20; n++) {   // a tap while another button is held: only the new one is added
            g_pad.wButtons = 0x2000; Sleep(5); g = g_pad; fi_tap_apply(0, &g);
            g_pad.wButtons = 0x3000; Sleep(5); g_pad.wButtons = 0; Sleep(5);
            g = g_pad; fi_tap_apply(0, &g);
            if (g.wButtons == 0x1000) kept++;
        }
        check(kept == 20, "tap: a tap during a held button is kept, the held one's release isn't delayed");
        printf("  status: %s\n", fi_status());
    }
    return bad ? 1 : 0;
}
