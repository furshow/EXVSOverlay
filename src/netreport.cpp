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

// resp (optional): the response body, cut to rcap - 1 bytes and ended with a 0
static DWORD post_json(const wchar_t *host, INTERNET_PORT port, bool https, const wchar_t *path, const char *data, DWORD size,
                       char *resp = NULL, size_t rcap = 0) {
    if (resp && rcap) resp[0] = 0;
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
            size_t got = 0; DWORD rd = 0;
            while (resp && got + 1 < rcap && WinHttpReadData(r, resp + got, (DWORD)(rcap - 1 - got), &rd) && rd) got += rd;
            if (resp && rcap) resp[got] = 0;
        }
        WinHttpCloseHandle(r);
    }
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return code;
}

// POST {serial, rivals} to <Server of config.ini><suffix>; (DWORD)-1 = no Server / serial in config.ini
static DWORD post_to_server(const char *dir, const wchar_t *suffix, char *body, size_t bcap, const NrItem *items, int n,
                            char *resp, size_t rcap) {
    static char all[65536]; char cfg[MAX_PATH]; snprintf(cfg, sizeof(cfg), "%s\\config.ini", dir);
    FILE *fp = fopen(cfg, "rb"); if (!fp) return (DWORD)-1;
    size_t got = fread(all, 1, sizeof(all) - 1, fp); all[got] = 0; fclose(fp);
    char server[300] = "", serial[64] = "";
    if (!cfg_value(all, "Server", server, sizeof(server)) || !cfg_value(all, "serial", serial, sizeof(serial))) return (DWORD)-1;
    wchar_t url[400]; _snwprintf(url, 400, L"%hs%hs", strstr(server, "://") ? "" : "http://", server); url[399] = 0;
    wchar_t host[256] = L"", upath[512] = L"";
    URL_COMPONENTS uc = { sizeof(uc) }; uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = upath; uc.dwUrlPathLength = 400;
    if (!WinHttpCrackUrl(url, 0, 0, &uc)) return (DWORD)-1;
    size_t pl = wcslen(upath); while (pl && upath[pl - 1] == L'/') upath[--pl] = 0;
    wcscat(upath, suffix);
    int len = nr_json(body, bcap, serial, items, n);
    return post_json(host, uc.nPort, uc.nScheme == INTERNET_SCHEME_HTTPS, upath, body, (DWORD)len, resp, rcap);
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
    static char body[4096];
    DWORD code = post_to_server(dir, L"/ui/net/rtt", body, sizeof(body), items, n, NULL, 0);
    if (code == (DWORD)-1) return;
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

// ---------- rival names for the connection bar (POST /ui/net/names) ----------
int nn_parse(const char *body, NnName *out, int cap) {
    int n = 0;
    for (const char *l = body; l && *l && n < cap; ) {
        const char *e = strchr(l, '\n'); size_t len = e ? (size_t)(e - l) : strlen(l);
        unsigned a, b, c, d, port; int used = 0;
        if (sscanf(l, "%u.%u.%u.%u %u%n", &a, &b, &c, &d, &port, &used) == 5 && used > 0 && (size_t)used <= len &&
            a < 256 && b < 256 && c < 256 && d < 256 && port && port < 65536) {
            const char *q = l + used; if (q < l + len && *q == ' ') q++;
            size_t m = (size_t)(l + len - q); while (m && (q[m - 1] == '\r' || q[m - 1] == ' ')) m--;
            NnName &o = out[n++];
            o.ip = a | (b << 8) | (c << 16) | (d << 24); o.port = htons((u_short)port);
            if (m > sizeof(o.name) - 1) {                                   // cut on a UTF-8 character start
                m = sizeof(o.name) - 1;
                while (m && ((unsigned char)q[m] & 0xC0) == 0x80) m--;
            }
            size_t k = 0;
            for (size_t i = 0; i < m; i++) if ((unsigned char)q[i] >= 0x20) o.name[k++] = q[i];
            o.name[k] = 0;
        }
        l = e ? e + 1 : NULL;
    }
    return n;
}

// one per rival address seen: asked up to 3 times (15 s apart) until the server knows its card; forgotten 60 s
// after it left the bar (the next battle may bring somebody else on the same relay port)
struct NnSlot { uint32_t ip; uint16_t port; char name[48]; DWORD seen, asked; int tries; bool known; };
static NnSlot g_nn[16]; static int g_nn_n;
static SRWLOCK g_nn_lock = SRWLOCK_INIT;
static volatile LONG g_nn_busy;

static void nn_file(char *out, const char *dir, const char *ext) { snprintf(out, MAX_PATH, "%s%sEXVSOverlay.netnames.%s", dir, *dir && dir[strlen(dir) - 1] != '\\' ? "\\" : "", ext); }

// args: the folder with config.ini and EXVSOverlay.netnames.txt ("ip port" per line, as numbers); writes the
// server's answer to EXVSOverlay.netnames.out
extern "C" __declspec(dllexport) void CALLBACK NetNamesHelperW(HWND, HINSTANCE, LPWSTR args, int) {
    char dir[MAX_PATH] = ""; if (args) WideCharToMultiByte(CP_ACP, 0, args, -1, dir, MAX_PATH, NULL, NULL);
    char path[MAX_PATH]; nn_file(path, dir, "txt");
    NrItem items[16]; int n = 0;
    if (FILE *f = fopen(path, "rb")) {
        unsigned ip, port;
        while (n < 16 && fscanf(f, "%u %u", &ip, &port) == 2) items[n++] = NrItem{ ip, (uint16_t)port, 0, 0, 0 };
        fclose(f);
    }
    DeleteFileA(path);
    if (!n) return;
    static char body[4096], resp[4096];
    DWORD code = post_to_server(dir, L"/ui/net/names", body, sizeof(body), items, n, resp, sizeof(resp));
    if (code != 200) return;
    char out[MAX_PATH]; nn_file(out, dir, "out");
    if (FILE *o = fopen(out, "wb")) { fputs(resp, o); fclose(o); }
}

static DWORD WINAPI nn_thread(LPVOID) {
    HMODULE m = NULL;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)&nn_thread, &m);
    wchar_t self[MAX_PATH], sys[MAX_PATH], cfg[MAX_PATH], line[MAX_PATH * 3 + 64];
    GetModuleFileNameW(m, self, MAX_PATH); GetSystemDirectoryW(sys, MAX_PATH);
    MultiByteToWideChar(CP_ACP, 0, ov_cfg_dir(), -1, cfg, MAX_PATH);
    size_t l = wcslen(cfg); if (l && cfg[l - 1] == L'\\') cfg[l - 1] = 0;
    _snwprintf(line, sizeof(line) / sizeof(line[0]), L"\"%ls\\rundll32.exe\" \"%ls\",NetNamesHelper %ls", sys, self, cfg);
    char out[MAX_PATH]; nn_file(out, ov_cfg_dir(), "out");
    DeleteFileA(out);
    STARTUPINFOW si = { sizeof(si) }; PROCESS_INFORMATION pi;
    if (CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread);
        if (WaitForSingleObject(pi.hProcess, 20000) == WAIT_TIMEOUT) TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        static char resp[4096]; size_t got = 0;
        if (FILE *f = fopen(out, "rb")) { got = fread(resp, 1, sizeof(resp) - 1, f); fclose(f); }
        resp[got] = 0;
        DeleteFileA(out);
        NnName names[16]; int n = nn_parse(resp, names, 16), named = 0;
        AcquireSRWLockExclusive(&g_nn_lock);
        for (int i = 0; i < n; i++)
            for (int j = 0; j < g_nn_n; j++)
                if (g_nn[j].ip == names[i].ip && g_nn[j].port == names[i].port && names[i].name[0]) {
                    memcpy(g_nn[j].name, names[i].name, sizeof(g_nn[j].name)); g_nn[j].known = true; named++;
                }
        ReleaseSRWLockExclusive(&g_nn_lock);
        ov_log("connection bar: %d of %d rival names from the card server", named, n);
    } else ov_log("connection bar: names helper failed to start (%lu)", GetLastError());
    InterlockedExchange(&g_nn_busy, 0);
    return 0;
}

void nn_lookup(const uint32_t *ips, const uint16_t *ports, int n) {
    const DWORD now = GetTickCount();
    uint32_t ask_ip[16]; uint16_t ask_port[16]; int ask = 0;
    AcquireSRWLockExclusive(&g_nn_lock);
    for (int j = 0; j < g_nn_n; )                                           // forget who left 60 s ago
        if (now - g_nn[j].seen > 60000) g_nn[j] = g_nn[--g_nn_n]; else j++;
    for (int i = 0; i < n; i++) {
        int j = 0; while (j < g_nn_n && !(g_nn[j].ip == ips[i] && g_nn[j].port == ports[i])) j++;
        if (j == g_nn_n) {
            if (g_nn_n == 16) continue;
            g_nn[g_nn_n++] = NnSlot{ ips[i], ports[i], "", now, 0, 0, false };
        }
        g_nn[j].seen = now;
    }
    const bool can = g_on && !g_nn_busy;
    for (int j = 0; j < g_nn_n && can; j++) {
        NnSlot &s = g_nn[j];
        if (s.known || s.tries >= 3 || now - s.seen > 1000 || (s.tries && now - s.asked < 15000)) continue;
        s.asked = now; s.tries++;
        ask_ip[ask] = s.ip; ask_port[ask] = s.port; ask++;
    }
    ReleaseSRWLockExclusive(&g_nn_lock);
    if (!ask || InterlockedCompareExchange(&g_nn_busy, 1, 0)) return;
    char path[MAX_PATH]; nn_file(path, ov_cfg_dir(), "txt");
    FILE *f = fopen(path, "wb");
    if (!f) { InterlockedExchange(&g_nn_busy, 0); return; }
    for (int i = 0; i < ask; i++) fprintf(f, "%u %u\n", ask_ip[i], (unsigned)ask_port[i]);
    fclose(f);
    if (HANDLE t = CreateThread(NULL, 0, nn_thread, NULL, 0, NULL)) CloseHandle(t); else InterlockedExchange(&g_nn_busy, 0);
}

bool nn_name(uint32_t ip, uint16_t port, char *out, size_t cap) {
    bool ok = false;
    AcquireSRWLockShared(&g_nn_lock);
    for (int j = 0; j < g_nn_n && !ok; j++)
        if (g_nn[j].ip == ip && g_nn[j].port == port && g_nn[j].known) { snprintf(out, cap, "%s", g_nn[j].name); ok = true; }
    ReleaseSRWLockShared(&g_nn_lock);
    return ok;
}
