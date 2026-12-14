// Fake wajvio.dll for fi_test: the same Begin / EndWait / GetInput rhythm as the real one, with an I/O thread that
// samples "the board" (fjv_phys, written by the test or by its fake POCRawInput window) when an exchange starts.
//   build: py -m ziglang c++ -target x86_64-windows-gnu -O2 -std=c++17 -shared -o build/fakejv/wajvio.dll test/fake_wajvio.cpp
#include <windows.h>
extern "C" {
__declspec(dllexport) volatile LONG fjv_phys;      // current state of the buttons
__declspec(dllexport) volatile LONG fjv_delay_us;  // how long one exchange takes
__declspec(dllexport) volatile LONG fjv_exchanges;
}
static HANDLE g_go, g_done, g_thread;
static volatile LONG g_rx;      // sample of the running exchange
static LONG g_visible[4];       // what WAJVGetInput returns
static bool g_pending;
static void busy_us(LONG us) { LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a); do QueryPerformanceCounter(&b); while ((b.QuadPart - a.QuadPart) * 1000000 / f.QuadPart < us); }
static DWORD WINAPI io(LPVOID) {
    for (;;) {
        WaitForSingleObject(g_go, INFINITE);
        g_rx = fjv_phys;   // the loader samples the keys when the request is written
        busy_us(fjv_delay_us);
        InterlockedIncrement(&fjv_exchanges);
        SetEvent(g_done);
    }
}
extern "C" __declspec(dllexport) char WAJVBeginUpdate(void) {
    if (!g_thread) { g_go = CreateEventW(NULL, FALSE, FALSE, NULL); g_done = CreateEventW(NULL, TRUE, FALSE, NULL); g_thread = CreateThread(NULL, 0, io, NULL, 0, NULL); }
    ResetEvent(g_done); g_pending = true; SetEvent(g_go); return 1;
}
extern "C" __declspec(dllexport) void WAJVEndUpdateWait(void) {
    if (!g_pending) return;
    WaitForSingleObject(g_done, INFINITE);
    g_pending = false; g_visible[0] = g_rx;
}
extern "C" __declspec(dllexport) void *WAJVGetInput(int) { return g_visible; }
BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID) { return TRUE; }
