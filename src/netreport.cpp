// Path ping report (see netreport.h). Like replay_upload.cpp the HTTP request runs in a helper process
// (rundll32 <this dll>,NetRttHelper <config folder>): the loader hooks the sockets of the game process.
#include <winsock2.h>
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <string.h>
#include "netreport.h"
#include "menu.h"

static volatile LONG g_on = 1, g_busy;

void nr_set_enabled(bool on) { InterlockedExchange(&g_on, on ? 1 : 0); }

int nr_json(char *out, size_t cap, const char *serial, const NrItem *items, int n) {
    int w = snprintf(out, cap, "{\"serial\":\"");
    for (const char *s = serial; *s && w < (int)cap - 8; s++)
        if ((*s >= '0' && *s <= '9') || (*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z') || *s == '-' || *s == '_') out[w++] = *s;
    w += snprintf(out + w, cap - w, "\",\"rivals\":[");
    for (int i = 0; i < n && w < (int)cap - 120; i++) {
        const uint8_t *a = (const uint8_t *)&items[i].ip;
        w += snprintf(out + w, cap - w, "%s{\"ip\":\"%u.%u.%u.%u\",\"port\":%u,\"p50\":%.1f,\"p90\":%.1f,\"n\":%d}", i ? "," : "",
                      a[0], a[1], a[2], a[3], (unsigned)ntohs(items[i].port), items[i].p50, items[i].p90, items[i].n);
    }
    w += snprintf(out + w, cap - w, "]}");
    return w;
}

static void file_of(char *out) { snprintf(out, MAX_PATH, "%sEXVSOverlay.netrtt.txt", ov_cfg_dir()); }

// "key = value" of config.ini (no fixed section, spaces around the "=")
static bool cfg_value(const char *all, const char *key, char *out, size_t cap) {
    const size_t kl = strlen(key);
    for (const char *l = all; l && *l; ) {
        const char *e = strpbrk(l, "\r\n"), *k = l; size_t len = e ? (size_t)(e - l) : strlen(l);
        while (*k == ' ' || *k == '\t') k++;
        if (!_strnicmp(k, key, kl)) {
            const char *q = k + kl; while (*q == ' ' || *q == '\t') q++;
            if (*q == '=') {
                q++; while (*q == ' ' || *q == '\t') q++;
                size_t m = (size_t)(l + len - q); while (m && (q[m - 1] == ' ' || q[m - 1] == '\t')) m--;
                if (m && m < cap) { memcpy(out, q, m); out[m] = 0; return true; }
            }
        }
        l = e; while (l && (*l == '\r' || *l == '\n')) l++;
    }
    return false;
}

static DWORD post_json(const wchar_t *host, INTERNET_PORT port, bool https, const wchar_t *path, const char *data, DWORD size) {
    DWORD code = 0;
    HINTERNET s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!s) s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, NULL, 0);
    if (!s) return 0;
    WinHttpSetTimeouts(s, 8000, 8000, 8000, 8000);
    HINTERNET c = WinHttpConnect(s, host, port, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"POST", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0) : NULL;
    if (r) {
        if (WinHttpSendRequest(r, L"Content-Type: application/json\r\n", (DWORD)-1, (LPVOID)data, size, size, 0) && WinHttpReceiveResponse(r, NULL)) {
            DWORD sz = sizeof(code);
            if (!WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX)) code = 0;
        }
        WinHttpCloseHandle(r);
    }
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return code;
}

// args: the folder with config.ini and EXVSOverlay.netrtt.txt ("ip port p50 p90 n" per line, ip/port as numbers)
extern "C" __declspec(dllexport) void CALLBACK NetRttHelperW(HWND, HINSTANCE, LPWSTR args, int) {
    char dir[MAX_PATH] = ""; if (args) WideCharToMultiByte(CP_ACP, 0, args, -1, dir, MAX_PATH, NULL, NULL);
    char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\EXVSOverlay.netrtt.txt", dir);
    NrItem items[16]; int n = 0;
    if (FILE *f = fopen(path, "rb")) {
        unsigned ip, port; float a, b; int cnt;
        while (n < 16 && fscanf(f, "%u %u %f %f %d", &ip, &port, &a, &b, &cnt) == 5) items[n++] = NrItem{ ip, (uint16_t)port, a, b, cnt };
        fclose(f);
    }
    DeleteFileA(path);
    if (!n) return;
    static char all[65536]; char cfg[MAX_PATH]; snprintf(cfg, sizeof(cfg), "%s\\config.ini", dir);
    FILE *fp = fopen(cfg, "rb"); if (!fp) return;
    size_t got = fread(all, 1, sizeof(all) - 1, fp); all[got] = 0; fclose(fp);
    char server[300] = "", serial[64] = "";
    if (!cfg_value(all, "Server", server, sizeof(server)) || !cfg_value(all, "serial", serial, sizeof(serial))) return;
    wchar_t url[400]; _snwprintf(url, 400, L"%hs%hs", strstr(server, "://") ? "" : "http://", server); url[399] = 0;
    wchar_t host[256] = L"", upath[512] = L"";
    URL_COMPONENTS uc = { sizeof(uc) }; uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = upath; uc.dwUrlPathLength = 400;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return;
    size_t pl = wcslen(upath); while (pl && upath[pl - 1] == L'/') upath[--pl] = 0;
    wcscat(upath, L"/ui/net/rtt");
    char body[4096]; int len = nr_json(body, sizeof(body), serial, items, n);
    DWORD code = post_json(host, uc.nPort, uc.nScheme == INTERNET_SCHEME_HTTPS, upath, body, (DWORD)len);
    char res[32]; snprintf(res, sizeof(res), "%lu", code);
    char st[MAX_PATH]; snprintf(st, sizeof(st), "%s\\EXVSOverlay.netrtt.last", dir);
    if (FILE *o = fopen(st, "wb")) { fputs(res, o); fclose(o); }
}

static DWORD WINAPI nr_thread(LPVOID) {
    HMODULE m = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&nr_thread, &m);
    wchar_t self[MAX_PATH], sys[MAX_PATH], cfg[MAX_PATH], line[MAX_PATH * 3 + 64];
    GetModuleFileNameW(m, self, MAX_PATH); GetSystemDirectoryW(sys, MAX_PATH);
    MultiByteToWideChar(CP_ACP, 0, ov_cfg_dir(), -1, cfg, MAX_PATH);
    size_t l = wcslen(cfg); if (l && cfg[l - 1] == L'\\') cfg[l - 1] = 0;
    _snwprintf(line, sizeof(line) / sizeof(line[0]), L"\"%ls\\rundll32.exe\" \"%ls\",NetRttHelper %ls", sys, self, cfg);
    STARTUPINFOW si = { sizeof(si) }; PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        if (WaitForSingleObject(pi.hProcess, 30000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        char st[MAX_PATH], res[16] = ""; snprintf(st, sizeof(st), "%sEXVSOverlay.netrtt.last", ov_cfg_dir());
        if (FILE *f = fopen(st, "rb")) { fgets(res, sizeof(res), f); fclose(f); }
        ov_log("net path report: sent to the card server (HTTP %s)", res[0] ? res : "?");
    } else ov_log("net path report: helper failed to start (%lu)", GetLastError());
    InterlockedExchange(&g_busy, 0);
    return 0;
}

void nr_send(const NrItem *items, int n) {
    if (!g_on || n <= 0 || InterlockedCompareExchange(&g_busy, 1, 0)) return;
    char path[MAX_PATH]; file_of(path);
    FILE *f = fopen(path, "wb");
    if (!f) { InterlockedExchange(&g_busy, 0); return; }
    for (int i = 0; i < n; i++) fprintf(f, "%u %u %.1f %.1f %d\n", items[i].ip, (unsigned)items[i].port, items[i].p50, items[i].p90, items[i].n);
    fclose(f);
    if (HANDLE t = CreateThread(NULL, 0, nr_thread, NULL, 0, NULL)) CloseHandle(t); else InterlockedExchange(&g_busy, 0);
}
