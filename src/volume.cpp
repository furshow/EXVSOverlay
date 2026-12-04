// Game volume (0..100 + mute). The game plays its sound with CRI ADX2 over shared-mode WASAPI, so every
// sound it makes goes through this process's Windows audio session(s): the same per-app level as the Windows
// volume mixer. A thread sets it on every session of this process (all active output devices, so a new default
// device or a re-opened stream gets it too) when the menu changes it or a new session shows up.
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "menu.h"

DEFINE_GUID(VOL_CLSID_MMDeviceEnumerator, 0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID(VOL_IID_IMMDeviceEnumerator, 0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID(VOL_IID_IAudioSessionManager2, 0x77AA99A0, 0x1BD6, 0x484F, 0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F);
DEFINE_GUID(VOL_IID_IAudioSessionControl2, 0xBFB7FF88, 0x7239, 0x4FC9, 0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D);
DEFINE_GUID(VOL_IID_ISimpleAudioVolume, 0x87CE5498, 0x68D6, 0x44E5, 0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8);

static volatile LONG want_pct = 100, want_mute = 0, have_target = 0;   // have_target 0: leave Windows' level alone
static volatile LONG gen = 0;            // bumped by vol_set: re-apply to every session
static volatile LONG cur_pct = -1, cur_mute = 0, n_sessions = 0;   // last read from the game's session
static HANDLE wake;

enum { MAX_SEEN = 32 };
static wchar_t *seen[MAX_SEEN]; static int n_seen;   // session instance ids already given the level

static bool seen_add(const wchar_t *id) {   // true if it's new
    for (int i = 0; i < n_seen; i++) if (wcscmp(seen[i], id) == 0) return false;
    if (n_seen == MAX_SEEN) { free(seen[0]); memmove(seen, seen + 1, sizeof(seen[0]) * (MAX_SEEN - 1)); n_seen--; }
    seen[n_seen++] = _wcsdup(id);
    return true;
}

static void scan(IMMDeviceEnumerator *en, bool apply_all) {
    const DWORD pid = GetCurrentProcessId();
    const float level = (float)want_pct / 100.0f;
    const BOOL mute = want_mute != 0;
    const bool target = have_target != 0;
    int found = 0;
    IMMDeviceCollection *devs = NULL;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) return;
    UINT nd = 0; devs->GetCount(&nd);
    for (UINT d = 0; d < nd; d++) {
        IMMDevice *dev = NULL; IAudioSessionManager2 *mgr = NULL; IAudioSessionEnumerator *se = NULL;
        if (FAILED(devs->Item(d, &dev))) continue;
        if (SUCCEEDED(dev->Activate(VOL_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) &&
            SUCCEEDED(mgr->GetSessionEnumerator(&se))) {
            int ns = 0; se->GetCount(&ns);
            for (int s = 0; s < ns; s++) {
                IAudioSessionControl *c = NULL; IAudioSessionControl2 *c2 = NULL; ISimpleAudioVolume *v = NULL;
                if (FAILED(se->GetSession(s, &c))) continue;
                DWORD spid = 0;
                if (SUCCEEDED(c->QueryInterface(VOL_IID_IAudioSessionControl2, (void **)&c2)) &&
                    SUCCEEDED(c2->GetProcessId(&spid)) && spid == pid &&
                    SUCCEEDED(c->QueryInterface(VOL_IID_ISimpleAudioVolume, (void **)&v))) {
                    found++;
                    LPWSTR id = NULL;
                    bool fresh = SUCCEEDED(c2->GetSessionInstanceIdentifier(&id)) && id && seen_add(id);
                    if (id) CoTaskMemFree(id);
                    if (target && (apply_all || fresh)) {
                        v->SetMasterVolume(level, NULL);
                        v->SetMute(mute, NULL);
                    }
                    float lv = 0; BOOL m = FALSE;
                    if (SUCCEEDED(v->GetMasterVolume(&lv)) && SUCCEEDED(v->GetMute(&m))) {
                        cur_pct = (LONG)(lv * 100.0f + 0.5f); cur_mute = m ? 1 : 0;
                    }
                }
                if (v) v->Release();
                if (c2) c2->Release();
                c->Release();
            }
        }
        if (se) se->Release();
        if (mgr) mgr->Release();
        dev->Release();
    }
    devs->Release();
    n_sessions = found;
}

static DWORD WINAPI vol_thread(LPVOID) {
    if (FAILED(CoInitializeEx(NULL, COINIT_MULTITHREADED))) { ov_log("volume: COM init failed"); return 0; }
    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(VOL_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, VOL_IID_IMMDeviceEnumerator, (void **)&en))) {
        ov_log("volume: no Windows audio (MMDeviceEnumerator)"); CoUninitialize(); return 0;
    }
    LONG done = -1; int logged = 0;
    for (;;) {
        LONG g = gen;
        scan(en, g != done);
        done = g;
        if (!logged && n_sessions > 0) {
            logged = 1;
            ov_log("volume: %ld game audio session(s), %s", (long)n_sessions,
                   have_target ? "level from EXVSOverlay.ini applied" : "Windows level kept (volume not set in the menu)");
        }
        WaitForSingleObject(wake, 2000);   // slider moves wake it at once
    }
}

void vol_init(int pct, bool mute) {
    if (pct >= 0) { want_pct = pct > 100 ? 100 : pct; want_mute = mute; have_target = 1; }
    wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    HANDLE t = CreateThread(NULL, 0, vol_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

void vol_set(int pct, bool mute) {
    want_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    want_mute = mute;
    have_target = 1;
    InterlockedIncrement(&gen);
    if (wake) SetEvent(wake);
}

bool vol_current(int *pct, bool *mute) {
    if (cur_pct < 0) return false;
    *pct = cur_pct; *mute = cur_mute != 0;
    return true;
}

int vol_sessions(void) { return n_sessions; }
