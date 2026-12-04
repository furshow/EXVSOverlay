// Replay upload: sends the match replays saved on this PC to the card server, so its Battle History can offer them.
//
// The card server only sees the replays of the Live Monitor on its own machine. In Class Match G, or with any
// other LM, the replay stays in <game>\replay_store (LiteMonitor) or <game>\29\replay_store (the game).
// A thread looks there for .bin files of the last 7 days that weren't sent yet and starts a helper process
// (rundll32 running ReplayHelperW from this same DLL, like update.cpp: the loader hooks the sockets of the game
// process). The helper does POST <card server>/ui/rank/replay for each one:
//     200 saved / duplicate -> done      409 no such match (yet) -> again later (the result may arrive after the replay)
//     400 / 413 not accepted -> done     anything else -> the server doesn't take replays, or didn't answer: wait
// State in EXVSOverlay.replays.ini: [files] <name>=done:<what> or <name>=<tries>,<next try>. Nothing is deleted.
// Only the server of config.ini gets the files. "Send replays" in About turns it off (upload_replays=0).
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "menu.h"

#define RU_MAX_FILE (128 * 1024)
#define RU_DAYS 7
#define RU_BATCH 8
#define RU_MAX_TRIES 12

static const char *RU_DIRS[] = { "replay_store\\", "29\\replay_store\\" };

static void ru_ini(char *out) { snprintf(out, MAX_PATH, "%sEXVSOverlay.replays.ini", ov_dir()); }
static unsigned long long now_s(void) {   // unix time
    FILETIME f; GetSystemTimeAsFileTime(&f);
    return ((((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10000000ULL) - 11644473600ULL;
}

static bool is_replay_name(const char *n) {   // 20261201_200946_00000000.bin
    if (strlen(n) != 28 || _stricmp(n + 24, ".bin")) return false;
    for (int i = 0; i < 24; i++) if (i == 8 || i == 15 ? n[i] != '_' : (n[i] < '0' || n[i] > '9')) return false;
    return true;
}

struct RuFile { char path[MAX_PATH], key[48]; int tries; };

// files to send now (oldest first isn't needed: each one is matched by itself)
static int pending(RuFile *out, int cap) {
    char ini[MAX_PATH]; ru_ini(ini);
    unsigned long long now = now_s(); int n = 0;
    for (int d = 0; d < 2; d++) {
        char pat[MAX_PATH]; snprintf(pat, sizeof(pat), "%s%s*.bin", ov_dir(), RU_DIRS[d]);
        WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (n >= cap) break;
            if (!is_replay_name(fd.cFileName) || fd.nFileSizeHigh || fd.nFileSizeLow < 0x36 || fd.nFileSizeLow > RU_MAX_FILE) continue;
            unsigned long long t = ((((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime) / 10000000ULL) - 11644473600ULL;
            if (t + RU_DAYS * 86400ULL < now || t + 10 > now) continue;   // too old, or maybe still being written
            RuFile f = {};
            snprintf(f.key, sizeof(f.key), "%d_%s", d, fd.cFileName);
            char v[64]; GetPrivateProfileStringA("files", f.key, "", v, sizeof(v), ini);
            if (!strncmp(v, "done", 4)) continue;
            if (v[0]) {
                f.tries = atoi(v);
                const char *c = strchr(v, ',');
                if (c && _strtoui64(c + 1, NULL, 10) > now) continue;
            }
            snprintf(f.path, sizeof(f.path), "%s%s%s", ov_dir(), RU_DIRS[d], fd.cFileName);
            out[n++] = f;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    return n;
}

// ---- helper process ---------------------------------------------------------------------------
// HTTP status of the POST, 0 = no answer
static DWORD post(const wchar_t *host, INTERNET_PORT port, bool https, const wchar_t *path, const char *data, DWORD size, bool *redirect) {
    DWORD code = 0; *redirect = false;
    HINTERNET s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!s) s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, NULL, 0);
    if (!s) return 0;
    WinHttpSetTimeouts(s, 8000, 8000, 8000, 8000);
    HINTERNET c = WinHttpConnect(s, host, port, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0) : NULL;
    if (r) {
        DWORD never = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(r, WINHTTP_OPTION_REDIRECT_POLICY, &never, sizeof(never));
        if (WinHttpSendRequest(r, L"Content-Type: application/octet-stream\r\n", (DWORD)-1, (LPVOID)data, size, size, 0) && WinHttpReceiveResponse(r, NULL)) {
            DWORD sz = sizeof(code);
            if (!WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX)) code = 0;
            *redirect = code >= 301 && code <= 308;
            if (code == 200) {   // a web page instead of our answer = not a server that takes replays
                wchar_t type[96] = L""; sz = sizeof(type);
                WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX, type, &sz, WINHTTP_NO_HEADER_INDEX);
                if (!wcsstr(type, L"json")) code = 405;
            }
        }
        WinHttpCloseHandle(r);
    }
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return code;
}

static bool read_file(const char *path, char *buf, DWORD *size) {
    HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool ok = ReadFile(f, buf, RU_MAX_FILE, size, NULL) && *size > 0x36 && !memcmp(buf, "svd1", 4);
    CloseHandle(f);
    return ok;
}

// args: the folder with config.ini
extern "C" __declspec(dllexport) void CALLBACK ReplayHelperW(HWND, HINSTANCE, LPWSTR args, int) {
    char ini[MAX_PATH]; ru_ini(ini);
    char dir[MAX_PATH] = ""; if (args) WideCharToMultiByte(CP_ACP, 0, args, -1, dir, MAX_PATH, NULL, NULL);
    char cfg[MAX_PATH]; snprintf(cfg, sizeof(cfg), "%s\\config.ini", dir[0] ? dir : ov_dir());
    static char all[65536];
    char server[300] = "";
    // config.ini has no fixed section for it, and spaces around the "="
    FILE *fp = fopen(cfg, "rb");
    if (fp) {
        size_t n = fread(all, 1, sizeof(all) - 1, fp); all[n] = 0; fclose(fp);
        for (char *l = all; l && *l; ) {
            char *e = strpbrk(l, "\r\n"), *k = l; size_t len = e ? (size_t)(e - l) : strlen(l);
            while (*k == ' ' || *k == '\t') k++;
            if (!_strnicmp(k, "Server", 6)) {
                char *q = k + 6; while (*q == ' ' || *q == '\t') q++;
                if (*q == '=') {
                    q++; while (*q == ' ' || *q == '\t') q++;
                    size_t m = (size_t)(l + len - q); while (m && (q[m - 1] == ' ' || q[m - 1] == '\t')) m--;
                    if (m && m < sizeof(server)) { memcpy(server, q, m); server[m] = 0; }
                    break;
                }
            }
            l = e; while (l && (*l == '\r' || *l == '\n')) l++;
        }
    }
    if (!server[0]) { WritePrivateProfileStringA("state", "server", "no server in config.ini", ini); return; }

    wchar_t url[400]; _snwprintf(url, 400, L"%hs%hs", strstr(server, "://") ? "" : "http://", server); url[399] = 0;
    wchar_t host[256] = L"", path[512] = L"";
    URL_COMPONENTS uc = { sizeof(uc) }; uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = path; uc.dwUrlPathLength = 400;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) { WritePrivateProfileStringA("state", "server", "bad address", ini); return; }
    bool https = uc.nScheme == INTERNET_SCHEME_HTTPS; INTERNET_PORT port = uc.nPort;
    size_t pl = wcslen(path); while (pl && path[pl - 1] == L'/') path[--pl] = 0;
    wcscat(path, L"/ui/rank/replay");

    static RuFile files[RU_BATCH]; static char data[RU_MAX_FILE];
    int n = pending(files, RU_BATCH), sent = 0; char last[96] = "ok"; bool down = false;
    for (int i = 0; i < n && !down; i++) {
        DWORD size = 0; char v[64];
        if (!read_file(files[i].path, data, &size)) { WritePrivateProfileStringA("files", files[i].key, "done:unreadable", ini); continue; }
        bool redir; DWORD code = post(host, port, https, path, data, size, &redir);
        if (redir && !https) { https = true; port = INTERNET_DEFAULT_HTTPS_PORT; code = post(host, port, https, path, data, size, &redir); }
        if (code == 200) { WritePrivateProfileStringA("files", files[i].key, "done:sent", ini); sent++; }
        else if (code == 400 || code == 413) { snprintf(v, sizeof(v), "done:refused %lu", code); WritePrivateProfileStringA("files", files[i].key, v, ini); }
        else if (code == 409) {   // the result of the match isn't on the server (yet, or it was played with another one)
            int t = files[i].tries + 1;
            if (t >= RU_MAX_TRIES) strcpy(v, "done:no such match");
            else snprintf(v, sizeof(v), "%d,%llu", t, now_s() + (t <= 5 ? 60ULL : 600ULL));
            WritePrivateProfileStringA("files", files[i].key, v, ini);
        } else { down = true; snprintf(last, sizeof(last), !code ? "no answer" : code == 429 || code >= 500 ? "the server is busy (%lu)" : "the server doesn't take replays (HTTP %lu)", code); }
    }
    WritePrivateProfileStringA("state", "server", last, ini);
    char b[32]; snprintf(b, sizeof(b), "%d", sent); WritePrivateProfileStringA("state", "sent", b, ini);
    snprintf(b, sizeof(b), "%llu", now_s() + (down ? (strstr(last, "HTTP") ? 3600ULL : 300ULL) : 0ULL)); WritePrivateProfileStringA("state", "wait", b, ini);
}

// ---- game process -----------------------------------------------------------------------------
static volatile LONG g_sent;
int replay_upload_count(void) { return (int)g_sent; }

static void run_helper(void) {
    HMODULE m = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&run_helper, &m);
    wchar_t self[MAX_PATH], sys[MAX_PATH], cfg[MAX_PATH], line[MAX_PATH * 3 + 64];
    GetModuleFileNameW(m, self, MAX_PATH); GetSystemDirectoryW(sys, MAX_PATH);
    MultiByteToWideChar(CP_ACP, 0, ov_cfg_dir(), -1, cfg, MAX_PATH);
    size_t l = wcslen(cfg); if (l && cfg[l - 1] == L'\\') cfg[l - 1] = 0;
    _snwprintf(line, sizeof(line) / sizeof(line[0]), L"\"%ls\\rundll32.exe\" \"%ls\",ReplayHelper %ls", sys, self, cfg);
    char ini[MAX_PATH]; ru_ini(ini);
    WritePrivateProfileStringA("state", "sent", "0", ini);
    STARTUPINFOW si = { sizeof(si) }; PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
        ov_log("replay upload: helper failed to start (%lu)", GetLastError());
        Sleep(300000);
        return;
    }
    CloseHandle(pi.hThread);
    if (WaitForSingleObject(pi.hProcess, 180000) == WAIT_TIMEOUT) { TerminateProcess(pi.hProcess, 1); ov_log("replay upload: helper timed out"); }
    CloseHandle(pi.hProcess);
    static char last[96];
    char s[96] = ""; GetPrivateProfileStringA("state", "server", "", s, sizeof(s), ini);
    int sent = (int)GetPrivateProfileIntA("state", "sent", 0, ini);
    if (sent) { InterlockedExchangeAdd(&g_sent, sent); ov_log("replay upload: %d sent to the card server", sent); }
    if (strcmp(s, last)) { if (strcmp(s, "ok")) ov_log("replay upload: %s", s); strcpy(last, s); }
}

static DWORD WINAPI ru_thread(LPVOID) {
    Sleep(45000);
    // one process at a time: the LM, a second client and the splitscreen copies share the folder
    HANDLE mx = CreateMutexA(NULL, FALSE, "Local\\EXVSOverlayReplayUpload");
    DWORD w = mx ? WaitForSingleObject(mx, INFINITE) : WAIT_FAILED;   // the next one takes over when that one closes
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) return 0;
    char ini[MAX_PATH]; ru_ini(ini);
    WritePrivateProfileStringA("state", "wait", "0", ini);
    for (;; Sleep(30000)) {
        if (!menu_upload_replays()) continue;
        char b[32]; GetPrivateProfileStringA("state", "wait", "0", b, sizeof(b), ini);
        if (_strtoui64(b, NULL, 10) > now_s()) continue;
        RuFile f;
        if (pending(&f, 1)) run_helper();
    }
}

void replay_upload_init(void) {
    if (GetEnvironmentVariableA("EXVSOVERLAY_NO_UPDATE", NULL, 0) || GetEnvironmentVariableA("EXVSOVERLAY_TEST", NULL, 0)) return;   // tests
    HANDLE t = CreateThread(NULL, 0, ru_thread, NULL, 0, NULL);
    if (t) { SetThreadPriority(t, THREAD_PRIORITY_LOWEST); CloseHandle(t); }
}
