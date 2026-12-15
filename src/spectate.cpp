// Spectate: watch a battle from the card server live on this PC's own Live Monitor, with the game's "LIVE" screen.
// No LiteMonitor and no "sub" Live Monitor: the Live Monitor runs as usual and takes the battle as if a cabinet of
// its own were streaming it (the native live relay: LG 27 battle header, LG 29 player info, then on RUDP link 3 the
// method 602 awakening re-select data and method 601 once per frame with every human's input mask).
//
// Two parts, both in this DLL:
//  * In the Live Monitor (vsac29_Release_LM.exe), thread spectate_thread:
//      Spectate\watch.txt (written by the EXVS Launcher: the live's URL) -> starts the helper below.
//      Spectate\inject.bin (written by the helper) -> puts the battle in the Live Monitor's live queue, as its LG 27
//      handler (0x1407140D0) does after its cabinet checks, and the player info where the LG 29 handler puts it:
//        LiveManager = [exe + 0x257DCA0]; +0x52C live accepted (only on while a cabinet plays: forced to 1),
//        +0x52D live running, +0x52E busy, +0x530 queue (list sentinel) / +0x538 count, +0x1260 LG 29 (0x428 B).
//      The attract loop takes the queued battle (0x140713350): LIVE screen, VS, battle.
//  * The helper (rundll32 "<this dll>",SpectateHelper <url> <lm ip> <lm port> <lm pid>; the loader hooks the game's
//    sockets, so the network part runs outside it): downloads the live (GET <url>?off=N, records
//    [u32 ms][u16 channel][u16 method][u32 len][message]), asks the Live Monitor to take it (inject.bin), then plays
//    the streaming cabinet on link 3 towards the Live Monitor's RUDP port: Join / Mirror / node tables, the 602
//    records at their recorded pace and, as soon as the Live Monitor confirmed every player, the 601 records paced
//    by frame number at 60 per second (a pause there makes it give up; the recorded pace starves it).
// Found and tested 2026-12-08 (_temp_claude/lmspect/FINDINGS.md). Status for the launcher: Spectate\status.ini.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <psapi.h>
#include <winhttp.h>
#include <iphlpapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <string>
#include <vector>
#include <map>
#include "menu.h"

namespace {

// ---------------------------------------------------------------------------------------------
// shared
// ---------------------------------------------------------------------------------------------
const uint32_t kStructSize = 0xD20, kInfoSize = 0x428;
const char kInjectMagic[8] = {'E', 'X', 'S', 'P', 'E', 'C', '0', '1'};

std::string spec_dir() { return std::string(ov_dir()) + "Spectate\\"; }
std::string spec_file(const char *name) { return spec_dir() + name; }

bool read_whole(const std::string &path, std::vector<uint8_t> &out) {
    HANDLE f = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz; bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart < (16 << 20);
    if (ok) {
        out.resize((size_t)sz.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(f, out.data(), (DWORD)out.size(), &got, NULL) && got == out.size());
    }
    CloseHandle(f);
    return ok;
}

// written to <path>.tmp, then renamed: the reader never sees half a file
bool write_whole(const std::string &path, const void *data, size_t n) {
    std::string tmp = path + ".tmp";
    HANDLE f = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0; bool ok = WriteFile(f, data, (DWORD)n, &put, NULL) && put == n;
    CloseHandle(f);
    return ok && MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void status(const char *state, const char *fmt = "", ...) {
    char msg[300]; va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof(msg), fmt, ap); va_end(ap);
    std::string ini = spec_file("status.ini");
    WritePrivateProfileStringA("spectate", "state", state, ini.c_str());
    WritePrivateProfileStringA("spectate", "message", msg, ini.c_str());
    char t[32]; snprintf(t, sizeof(t), "%llu", (unsigned long long)GetTickCount64());
    WritePrivateProfileStringA("spectate", "tick", t, ini.c_str());
}

uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t rd16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
void put32(std::vector<uint8_t> &b, uint32_t v) { b.insert(b.end(), (uint8_t *)&v, (uint8_t *)&v + 4); }

// ---------------------------------------------------------------------------------------------
// Live Monitor side
// ---------------------------------------------------------------------------------------------
const uintptr_t RVA_LIVEMGR_PTR = 0x257DCA0, RVA_LIVEMGR_VT = 0x148B100, RVA_NEW = 0x450670, RVA_TAKE = 0x713350;
const uint8_t kSigNew[] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x40, 0xBA, 0x10, 0x00, 0x00, 0x00};
const uint8_t kSigTake[] = {0x48, 0x8B, 0xC4, 0x56, 0x48, 0x81, 0xEC, 0x50, 0x0D, 0x00, 0x00, 0x80, 0xB9, 0x2C, 0x05, 0x00, 0x00, 0x00};
const uint8_t kSigPtr[] = {0x48, 0x8B, 0x0D, 0x36, 0x57, 0xE2, 0x01};   // mov rcx,[LiveManager] at 0x140758563

HANDLE g_helper;

bool readable(const void *p, size_t n) {
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(p, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) return false;
    if (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    return (const uint8_t *)p + n <= (const uint8_t *)mi.BaseAddress + mi.RegionSize;
}

uint8_t *live_manager(const char **why) {
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    if (!readable(base + RVA_NEW, sizeof(kSigNew)) || memcmp(base + RVA_NEW, kSigNew, sizeof(kSigNew))
        || !readable(base + RVA_TAKE, sizeof(kSigTake)) || memcmp(base + RVA_TAKE, kSigTake, sizeof(kSigTake))
        || !readable(base + 0x758563, sizeof(kSigPtr)) || memcmp(base + 0x758563, kSigPtr, sizeof(kSigPtr))) {
        *why = "not this game version"; return NULL;
    }
    uint8_t *lm = *(uint8_t **)(base + RVA_LIVEMGR_PTR);
    if (!lm || !readable(lm, 0x1700) || *(uintptr_t *)lm != (uintptr_t)(base + RVA_LIVEMGR_VT)) {
        *why = "the Live Monitor isn't ready yet"; return NULL;
    }
    return lm;
}

// inject.bin: magic, u32 helper IPv4 (network order), u32 helper port, LG 27 struct (0xD20), LG 29 info (0x428)
const char *inject(const std::vector<uint8_t> &in) {
    if (in.size() != 16 + kStructSize + kInfoSize || memcmp(in.data(), kInjectMagic, 8)) return "bad request";
    const char *why = "";
    uint8_t *lm = NULL;
    for (int i = 0; i < 100 && !(lm = live_manager(&why)); i++) Sleep(300);
    if (!lm) return why;
    // wait until no live runs and nothing is queued (a battle that is ending first finishes its results)
    for (int i = 0; lm[0x52D] || lm[0x52E] || *(uint64_t *)(lm + 0x538); i++) {
        if (i >= 150) return "the Live Monitor is busy with another live";
        Sleep(200);
    }
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    typedef void *(*NewFn)(size_t);
    // A Live Monitor still starting up (viewer boot reaches this before its menu is set up) can drop the queued
    // battle while it prepares the menu: then the queue is empty again and it is put in once more.
    for (int attempt = 0;; attempt++) {
        uint8_t *node = (uint8_t *)((NewFn)(base + RVA_NEW))(0xD38);
        if (!node) return "out of memory";
        memset(node, 0, 0xD38);
        memcpy(node + 0x10, in.data() + 16, kStructSize);
        uint8_t *st = node + 0x10;
        memcpy(st + 0x08, in.data() + 8, 4);           // where the stream comes from: the helper
        memset(st + 0x0C, 0, 12);
        memcpy(st + 0x18, in.data() + 12, 4);
        const uint32_t role = 2, ordinal = 0;          // sent on by a main Live Monitor (no cabinet of ours to check)
        memcpy(st + 0xD14, &role, 4); memcpy(st + 0xD18, &ordinal, 4);
        memcpy(lm + 0x1260, in.data() + 16 + kStructSize, kInfoSize);
        lm[0x52C] = 1;                                 // live accepted (the game only sets it while a cabinet plays)
        uint8_t *head = *(uint8_t **)(lm + 0x530), *tail = *(uint8_t **)(head + 8);
        *(uint8_t **)(node + 0) = head;
        *(uint8_t **)(node + 8) = tail;
        MemoryBarrier();
        *(uint8_t **)(head + 8) = node;                // linked like the LG 27 handler: at the tail
        *(uint8_t **)tail = node;
        *(uint64_t *)(lm + 0x538) += 1;
        for (int i = 0; i < 75; i++) {                 // the attract loop picks it up within a frame or two
            if (lm[0x52D]) return NULL;
            if (!lm[0x52C] && *(uint64_t *)(lm + 0x538)) lm[0x52C] = 1;   // set again while it is still queued
            if (!*(uint64_t *)(lm + 0x538) && i >= 2) break;            // gone from the queue without a live: dropped
            Sleep(200);
        }
        if (lm[0x52D]) return NULL;
        if (*(uint64_t *)(lm + 0x538) || attempt >= 40) return "the Live Monitor didn't take the battle";
        if (!attempt) ov_log("spectate: the Live Monitor dropped the battle while starting up: again until its menu is up");
        Sleep(300);
    }
}

// RUDP address of this Live Monitor: its UDP socket on port 48000 (LiteMonitor-style configs may change it)
bool lm_address(char *ip, size_t ipn, int *port) {
    ULONG size = 0;
    GetExtendedUdpTable(NULL, &size, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0);
    std::vector<uint8_t> buf(size + 4096);
    size = (ULONG)buf.size();
    if (GetExtendedUdpTable(buf.data(), &size, FALSE, AF_INET, UDP_TABLE_OWNER_PID, 0) != NO_ERROR) return false;
    const MIB_UDPTABLE_OWNER_PID *t = (const MIB_UDPTABLE_OWNER_PID *)buf.data();
    const DWORD pid = GetCurrentProcessId();
    int best = -1;
    for (DWORD i = 0; i < t->dwNumEntries; i++) {
        if (t->table[i].dwOwningPid != pid) continue;
        int p = ntohs((u_short)t->table[i].dwLocalPort);
        if (p == 48000 || (best < 0 && p >= 48000 && p < 48100)) best = (int)i;
        if (p == 48000) break;
    }
    if (best < 0) return false;
    in_addr a; a.s_addr = t->table[best].dwLocalAddr;
    if (a.s_addr == 0) a.s_addr = htonl(INADDR_LOOPBACK);
    inet_ntop(AF_INET, &a, ip, ipn);
    *port = ntohs((u_short)t->table[best].dwLocalPort);
    return true;
}

void start_helper(const std::string &url) {
    if (g_helper) { TerminateProcess(g_helper, 0); CloseHandle(g_helper); g_helper = NULL; }
    char ip[64]; int port = 0;
    for (int i = 0; i < 100 && !lm_address(ip, sizeof(ip), &port); i++) Sleep(300);
    if (!port) { status("error", "the Live Monitor has no network port open"); ov_log("spectate: no RUDP port of the Live Monitor"); return; }
    wchar_t self[MAX_PATH], sys[MAX_PATH], line[2048];
    GetModuleFileNameW(ov_self_module(), self, MAX_PATH); GetSystemDirectoryW(sys, MAX_PATH);
    _snwprintf(line, sizeof(line) / sizeof(line[0]), L"\"%ls\\rundll32.exe\" \"%ls\",SpectateHelper %hs %hs %d %lu",
               sys, self, url.c_str(), ip, port, GetCurrentProcessId());
    STARTUPINFOW si = {sizeof(si)}; PROCESS_INFORMATION pi;
    if (!CreateProcessW(NULL, line, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        status("error", "could not start the helper (%lu)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    g_helper = pi.hProcess;
    ov_log("spectate: watching %s (Live Monitor %s:%d)", url.c_str(), ip, port);
}

DWORD WINAPI spectate_thread(LPVOID) {
    CreateDirectoryA(spec_dir().c_str(), NULL);
    DeleteFileA(spec_file("inject.bin").c_str());
    for (;;) {
        std::vector<uint8_t> d;
        if (read_whole(spec_file("watch.txt"), d)) {
            DeleteFileA(spec_file("watch.txt").c_str());
            std::string url(d.begin(), d.end());
            while (!url.empty() && (unsigned char)url.back() <= ' ') url.pop_back();
            bool ok = url.size() > 8 && url.size() < 400 && (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0);
            for (char c : url) if ((unsigned char)c <= ' ' || c == '"') ok = false;
            if (ok) { status("starting", "%s", url.c_str()); start_helper(url); }
            else ov_log("spectate: ignored a bad watch request");
        }
        if (read_whole(spec_file("inject.bin"), d)) {
            DeleteFileA(spec_file("inject.bin").c_str());
            const char *err = inject(d);
            if (err) { ov_log("spectate: %s", err); write_whole(spec_file("inject.err"), err, strlen(err)); }
            else { ov_log("spectate: the Live Monitor took the battle"); write_whole(spec_file("inject.ok"), "ok", 2); }
        }
        if (GetFileAttributesA(spec_file("stop").c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA(spec_file("stop").c_str());
            if (g_helper) { TerminateProcess(g_helper, 0); CloseHandle(g_helper); g_helper = NULL; status("stopped"); }
        }
        Sleep(300);
    }
}

// ---------------------------------------------------------------------------------------------
// helper: download + RUDP link 3
// ---------------------------------------------------------------------------------------------
struct Rec { uint32_t ms; uint16_t channel, method; std::vector<uint8_t> msg; };

struct Download {
    CRITICAL_SECTION cs;
    std::vector<uint8_t> raw;   // bytes not parsed yet
    std::vector<Rec> recs;
    bool ended = false, failed = false;
    std::string error;
    uint64_t total = 0;
    std::wstring host, path; INTERNET_PORT port = 0; bool https = false;
};

void parse_more(Download &d) {   // under d.cs
    size_t o = 0;
    while (d.raw.size() - o >= 12) {
        uint32_t len = rd32(&d.raw[o + 8]);
        if (len > (1u << 20)) { d.failed = true; d.error = "the live data is damaged"; return; }
        if (d.raw.size() - o < 12 + (size_t)len) break;
        Rec r; r.ms = rd32(&d.raw[o]); r.channel = rd16(&d.raw[o + 4]); r.method = rd16(&d.raw[o + 6]);
        r.msg.assign(d.raw.begin() + o + 12, d.raw.begin() + o + 12 + len);
        d.recs.push_back(std::move(r));
        o += 12 + len;
    }
    d.raw.erase(d.raw.begin(), d.raw.begin() + o);
}

DWORD WINAPI download_thread(LPVOID p) {
    Download &d = *(Download *)p;
    HINTERNET s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, NULL, NULL, 0);
    if (!s) s = WinHttpOpen(L"EXVS-Overlay/" OVERLAY_VERSION_W, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, NULL, NULL, 0);
    HINTERNET c = s ? WinHttpConnect(s, d.host.c_str(), d.port, 0) : NULL;
    if (s) WinHttpSetTimeouts(s, 8000, 8000, 8000, 15000);
    uint64_t off = 0; int fails = 0;
    while (c) {
        wchar_t path[1200]; _snwprintf(path, 1200, L"%ls?off=%llu", d.path.c_str(), (unsigned long long)off); path[1199] = 0;
        HINTERNET r = WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, d.https ? WINHTTP_FLAG_SECURE : 0);
        DWORD code = 0; bool ended = false; std::vector<uint8_t> body;
        if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, NULL)) {
            DWORD sz = sizeof(code);
            WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX);
            wchar_t e[8] = L""; sz = sizeof(e);
            if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CUSTOM, L"X-Live-Ended", e, &sz, WINHTTP_NO_HEADER_INDEX)) ended = e[0] == L'1';
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(r, &avail) || !avail) break;
                size_t at = body.size(); body.resize(at + avail); DWORD got = 0;
                if (!WinHttpReadData(r, body.data() + at, avail, &got)) { code = 0; break; }
                body.resize(at + got);
            }
        }
        if (r) WinHttpCloseHandle(r);
        if (code == 404) { EnterCriticalSection(&d.cs); d.failed = true; d.error = "this battle is no longer on the card server"; LeaveCriticalSection(&d.cs); break; }
        if (code != 200) {
            if (++fails >= 20) { EnterCriticalSection(&d.cs); d.failed = true; d.error = "the card server doesn't answer"; LeaveCriticalSection(&d.cs); break; }
            Sleep(1000);
            continue;
        }
        fails = 0;
        off += body.size();
        EnterCriticalSection(&d.cs);
        d.raw.insert(d.raw.end(), body.begin(), body.end());
        d.total = off;
        parse_more(d);
        if (ended) d.ended = true;
        bool stop = d.ended || d.failed;
        LeaveCriticalSection(&d.cs);
        if (stop) break;
    }
    if (!c) { EnterCriticalSection(&d.cs); d.failed = true; d.error = "no connection to the card server"; LeaveCriticalSection(&d.cs); }
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return 0;
}

// --- RUDP: one link (3) towards the Live Monitor, the game's own reliable-UDP framing ---
const uint32_t LINK = 3, SESS = 300, NODE = 2, LMNODE = 1;
const uint32_t CH_SESS = 0x003, CH_GAME = 0x203, CH_RAW = 0x403;

struct Rudp {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in lm{};
    uint32_t next = 1, recv_next = 1;
    bool accepted = false, closed = false;
    struct Out { std::vector<uint8_t> pk; ULONGLONG at; };
    std::map<uint32_t, Out> unacked;
    std::map<uint32_t, std::pair<uint32_t, std::vector<uint8_t>>> held;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> inbox;   // (channel, message)
    uint64_t cb = 0x535045435400000ull;

    void tx(const uint8_t *b, size_t n) { sendto(s, (const char *)b, (int)n, 0, (const sockaddr *)&lm, sizeof(lm)); }
    void c1(uint8_t sub, const uint8_t *extra = NULL, size_t n = 0) {
        uint8_t b[16] = {0xC1, sub, 0, 0}; memcpy(b + 4, &LINK, 4);
        if (n) memcpy(b + 8, extra, n);
        tx(b, 8 + n);
    }
    void send(uint32_t ch, const std::vector<uint8_t> &payload) {
        std::vector<uint8_t> pk = {0xC4, 0, 0, 0};
        uint32_t seq = next++;
        put32(pk, seq); put32(pk, ch);
        uint16_t len = (uint16_t)payload.size(), z = 0;
        pk.insert(pk.end(), (uint8_t *)&len, (uint8_t *)&len + 2); pk.insert(pk.end(), (uint8_t *)&z, (uint8_t *)&z + 2);
        put32(pk, LINK);
        pk.insert(pk.end(), payload.begin(), payload.end());
        tx(pk.data(), pk.size());
        unacked[seq] = {std::move(pk), GetTickCount64()};
    }
    // RPC message: u32 length, u16 method, u16 response flag, u32 words, then the callback (request) or the
    // request's callback (response)
    void rpc(uint32_t ch, uint16_t method, std::initializer_list<uint32_t> words, const std::vector<uint8_t> *req = NULL) {
        std::vector<uint8_t> m(8);
        for (uint32_t w : words) put32(m, w);
        if (req) {
            if (req->size() >= 8) m.insert(m.end(), req->end() - 8, req->end()); else m.resize(m.size() + 8, 0);
        } else {
            m.insert(m.end(), (uint8_t *)&cb, (uint8_t *)&cb + 8); cb++;
        }
        uint32_t len = (uint32_t)m.size(); uint16_t flag = req ? 1 : 0;
        memcpy(&m[0], &len, 4); memcpy(&m[4], &method, 2); memcpy(&m[6], &flag, 2);
        send(ch, m);
    }
    void handle(const uint8_t *d, size_t n) {
        size_t o = 0; bool ack = false;
        while (o + 2 <= n) {
            uint8_t t = d[o], sub = d[o + 1];
            if (t == 0xC1) {
                size_t sz = sub == 1 ? 12 : sub == 2 ? 8 : sub == 3 ? 36 : sub == 4 ? 8 : sub == 5 ? 24 : 0;
                if (!sz || o + sz > n) return;
                const uint8_t *c = d + o;
                if (rd32(c + 4) == LINK) {
                    if (sub == 1) { uint32_t cum = rd32(c + 8); for (auto it = unacked.begin(); it != unacked.end() && it->first <= cum;) it = unacked.erase(it); }
                    else if (sub == 3) accepted = true;
                    else if (sub == 2) { accepted = true; uint8_t z[28] = {}; c1(3, z, 28); }
                    else if (sub == 4) closed = true;
                }
                if (sub == 5 && c[16] == 1) { uint8_t b[24]; memcpy(b, c, 24); b[16] = 0; tx(b, 24); }
                o += sz;
            } else if (t == 0xC4) {
                if (o + 20 > n) return;
                size_t sz = 20 + rd16(d + o + 12);
                if (o + sz > n) return;
                uint32_t seq = rd32(d + o + 4), ch = rd32(d + o + 8);
                if ((ch & 0xFF) == LINK) {
                    std::vector<uint8_t> m(d + o + 20, d + o + sz);
                    if (seq == recv_next) {
                        inbox.push_back({ch, std::move(m)}); recv_next++;
                        for (auto it = held.find(recv_next); it != held.end(); it = held.find(recv_next)) {
                            inbox.push_back(std::move(it->second)); held.erase(it); recv_next++;
                        }
                    } else if (seq > recv_next) held[seq] = {ch, std::move(m)};
                    ack = true;
                }
                o += sz;
            } else if (t == 0xC0) {
                if (o + 36 > n) return;
                o += 36 + rd16(d + o + 24);   // the Live Monitor never fragments towards a cabinet here
            } else return;
        }
        if (ack) { uint32_t cum = recv_next - 1; c1(1, (const uint8_t *)&cum, 4); }
    }
    void pump(int wait_ms) {
        fd_set fs; FD_ZERO(&fs); FD_SET(s, &fs);
        timeval tv = {0, wait_ms * 1000};
        if (select(0, &fs, NULL, NULL, &tv) > 0) {
            uint8_t b[2048];
            for (;;) {
                sockaddr_in from{}; int fl = sizeof(from);
                int got = recvfrom(s, (char *)b, sizeof(b), 0, (sockaddr *)&from, &fl);
                if (got <= 0) break;
                if (from.sin_addr.s_addr == lm.sin_addr.s_addr && from.sin_port == lm.sin_port) handle(b, (size_t)got);
            }
        }
        ULONGLONG now = GetTickCount64();
        for (auto &u : unacked) if (now - u.second.at > 100) { tx(u.second.pk.data(), u.second.pk.size()); u.second.at = now; }
    }
};

std::vector<uint8_t> raw_table(uint32_t node, const uint32_t *query, const in_addr &ip, uint16_t port) {
    std::vector<uint8_t> b(128, 0);
    auto w = [&](size_t at, uint32_t v) { memcpy(&b[at], &v, 4); };
    auto tag = [&](size_t at, uint32_t t, uint32_t v) { w(at, t); w(at + 4, v); };
    b[0] = 2; w(4, 0x173);
    if (!query) w(8, node);
    w(16, SESS); w(20, node); w(24, query ? query[0] : 0xFFFFFFFF); w(28, query ? query[1] : 0xFFFFFFFF);
    w(32, 11); w(36, 0x173);
    tag(40, 0, query ? 0x101 : 0x100);
    for (uint32_t i = 0; i < 4; i++) tag(48 + 8 * i, 4 + i, 0x100 | ((node >> (8 * i)) & 0xFF));
    tag(80, 8, 0x100 | (port & 0xFF)); tag(88, 9, 0x100 | (port >> 8));
    const uint8_t *ipb = (const uint8_t *)&ip.s_addr;
    for (uint32_t i = 0; i < 4; i++) tag(96 + 8 * i, 0x10 + i, 0x100 | ipb[i]);
    return b;
}

bool lm_alive(HANDLE lmproc) { return !lmproc || WaitForSingleObject(lmproc, 0) == WAIT_TIMEOUT; }
bool stop_asked() { return GetFileAttributesA(spec_file("stop").c_str()) != INVALID_FILE_ATTRIBUTES; }

// The frame the Live Monitor is showing: its battle input buffer [exe+0x257A388] keeps the next frame it plays at +0x1C
// and the frames it has at +0xB8 (read 0x1405B90F0: plays while +0x1C < +0xB8; 601 stores via 0x1405B9CF0). The LM
// plays behind what it was sent (its own screens before the battle, hitches), ~10 s by the end of a 3.5 min battle.
struct LmFrame {
    HANDLE h = NULL; uint64_t base = 0;
    void open(DWORD pid) {
        h = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
        HMODULE m[1]; DWORD need = 0;
        if (h && K32EnumProcessModules(h, m, sizeof(m), &need) && need >= sizeof(HMODULE)) base = (uint64_t)m[0];
    }
    bool played(uint32_t *now, uint32_t *have) {
        uint64_t buf = 0; SIZE_T got = 0; int32_t v[2] = {0, 0};
        if (!h || !base || !ReadProcessMemory(h, (void *)(base + 0x257A388), &buf, 8, &got) || got != 8 || !buf) return false;
        if (!ReadProcessMemory(h, (void *)(buf + 0x1C), &v[0], 4, &got) || got != 4) return false;
        if (!ReadProcessMemory(h, (void *)(buf + 0xB8), &v[1], 4, &got) || got != 4) return false;
        *now = (uint32_t)v[0]; *have = (uint32_t)v[1];
        return true;
    }
};

void helper_main(const std::string &url, const std::string &lmip, int lmport, DWORD lmpid) {
    CreateDirectoryA(spec_dir().c_str(), NULL);
    DeleteFileA(spec_file("inject.ok").c_str()); DeleteFileA(spec_file("inject.err").c_str());
    HANDLE lmproc = OpenProcess(SYNCHRONIZE, FALSE, lmpid);
    ov_log("spectate helper: %s -> Live Monitor %s:%d", url.c_str(), lmip.c_str(), lmport);

    static Download d;
    InitializeCriticalSection(&d.cs);
    {
        std::wstring wurl(url.begin(), url.end());
        URL_COMPONENTS uc = {sizeof(uc)}; wchar_t host[256], path[1024];
        uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = path; uc.dwUrlPathLength = 1024;
        if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) { status("error", "bad live address"); return; }
        d.host = host; d.path = path; d.port = uc.nPort; d.https = uc.nScheme == INTERNET_SCHEME_HTTPS;
        std::wstring::size_type q = d.path.find(L'?'); if (q != std::wstring::npos) d.path.resize(q);
    }
    status("downloading", "waiting for the battle");
    HANDLE dt = CreateThread(NULL, 0, download_thread, &d, 0, NULL);
    if (dt) CloseHandle(dt);

    WSADATA wsa; WSAStartup(MAKEWORD(2, 2), &wsa);
    Rudp r;
    r.s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in me{}; me.sin_family = AF_INET; inet_pton(AF_INET, lmip.c_str(), &me.sin_addr);
    if (r.s == INVALID_SOCKET || bind(r.s, (sockaddr *)&me, sizeof(me)) != 0) { status("error", "no UDP socket (%d)", WSAGetLastError()); return; }
    int ml = sizeof(me); getsockname(r.s, (sockaddr *)&me, &ml);
    u_long nb = 1; ioctlsocket(r.s, FIONBIO, &nb);
    BOOL off = FALSE; DWORD br = 0; WSAIoctl(r.s, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof(off), NULL, 0, &br, NULL, NULL);
    r.lm.sin_family = AF_INET; r.lm.sin_port = htons((u_short)lmport); inet_pton(AF_INET, lmip.c_str(), &r.lm.sin_addr);
    const uint16_t myport = ntohs(me.sin_port);

    // 1. header, player info and the first awakening record: the Live Monitor can take it right away
    std::vector<uint8_t> lg27, lg29;
    bool has602 = false;
    for (;;) {
        if (!lm_alive(lmproc) || stop_asked()) { status("stopped"); return; }
        EnterCriticalSection(&d.cs);
        bool failed = d.failed, ended = d.ended; std::string err = d.error;
        for (const Rec &x : d.recs) {
            if (x.method == 27 && lg27.empty()) lg27 = x.msg;
            else if (x.method == 29 && lg29.empty()) lg29 = x.msg;
            else if (x.method == 602 || x.method == 601) has602 = true;
        }
        LeaveCriticalSection(&d.cs);
        if (failed) { status("error", "%s", err.c_str()); ov_log("spectate helper: %s", err.c_str()); return; }
        if (!lg27.empty() && !lg29.empty() && (ended || has602)) break;
        if (ended) { status("error", "the live ended without a battle"); return; }
        status("downloading", lg27.empty() ? "waiting for the battle" : "buffering");
        Sleep(250);
    }
    if (lg27.size() < 24 + kStructSize || lg29.size() < 24 + kInfoSize) { status("error", "unknown live format"); return; }

    // 2. the Live Monitor takes it
    std::vector<uint8_t> req(kInjectMagic, kInjectMagic + 8);
    req.insert(req.end(), (uint8_t *)&me.sin_addr.s_addr, (uint8_t *)&me.sin_addr.s_addr + 4);
    uint32_t p32 = myport; put32(req, p32);
    req.insert(req.end(), lg27.begin() + 24, lg27.begin() + 24 + kStructSize);
    req.insert(req.end(), lg29.begin() + 24, lg29.begin() + 24 + kInfoSize);
    status("starting", "the Live Monitor is taking the battle");
    if (!write_whole(spec_file("inject.bin"), req.data(), req.size())) { status("error", "can't write Spectate\\inject.bin"); return; }
    for (int i = 0;; i++) {
        std::vector<uint8_t> e;
        if (GetFileAttributesA(spec_file("inject.ok").c_str()) != INVALID_FILE_ATTRIBUTES) break;
        if (read_whole(spec_file("inject.err"), e)) { status("error", "%.*s", (int)e.size(), (const char *)e.data()); return; }
        if (i > 200 || !lm_alive(lmproc)) { status("error", "the Live Monitor didn't answer (is its overlay up to date?)"); return; }
        Sleep(200);
    }
    DeleteFileA(spec_file("inject.ok").c_str());

    // 3. link 3: connect, join the live session, node tables
    bool joined = false, streaming = false, confirmed = false;
    ULONGLONG rejoin_at = 0, t0 = GetTickCount64();
    auto join = [&] { r.rpc(CH_SESS, 2, {0, 0, 0x203790, 0, 0, NODE, SESS, 3}); };
    r.c1(2);
    for (int tries = 1; !r.accepted; ) {
        r.pump(5);
        if (GetTickCount64() - t0 > 500ull * tries) { if (++tries > 40) { status("error", "the Live Monitor didn't open the live link"); return; } r.c1(2); }
    }
    join();
    uint32_t lm_frame = 0;
    auto on_msg = [&](uint32_t ch, std::vector<uint8_t> &m) {
        if (ch == CH_RAW) {
            if (m.size() == 24) {
                uint32_t node = rd32(&m[12]), q[2] = {rd32(&m[16]), rd32(&m[20])};
                if (node == NODE) r.send(CH_RAW, raw_table(NODE, q, me.sin_addr, myport));
                else {
                    std::vector<uint8_t> b(40, 0); b[0] = 2;
                    uint32_t v[6] = {0x172, 0, 0, SESS, node, q[0]}; memcpy(&b[4], v, 24); memcpy(&b[28], &q[1], 4);
                    r.send(CH_RAW, b);
                }
            }
            return;
        }
        if (m.size() < 8 || rd32(&m[0]) != m.size()) return;
        const uint16_t method = rd16(&m[4]), resp = rd16(&m[6]);
        std::vector<uint8_t> body(m.begin() + 8, m.end());
        if (ch == CH_SESS) {
            if (!resp) {
                if (method == 0) r.rpc(CH_SESS, 0, {0, body.size() >= 20 ? rd32(&body[16]) : 0, SESS, 0}, &body);
                else r.rpc(CH_SESS, method, {0, SESS, 3, 0}, &body);
                if (method == 3) r.closed = true;
                return;
            }
            if (method == 2 && !joined) {
                if (body.size() >= 12 && rd32(&body[8]) == 0xFFFFFFFF) {   // first Join held while the LM's own node joins
                    r.rpc(CH_SESS, 1, {0, 0, 0x203620, 0, NODE, SESS, NODE, 3});
                    rejoin_at = GetTickCount64() + 200;
                } else {
                    joined = true;
                    r.rpc(CH_SESS, 13, {0, 0, 0x2041B0, 0, SESS, NODE, 3, 0});
                }
            } else if (method == 13 && !streaming) {
                for (uint32_t node : {NODE, LMNODE}) {
                    std::vector<uint8_t> q; for (uint32_t w : {0x42D3E300u, 0x161u, SESS, node, 0x42D3E300u, 0x161u}) put32(q, w);
                    r.send(CH_RAW, q);
                }
                r.send(CH_RAW, raw_table(NODE, NULL, me.sin_addr, myport));
                streaming = true;
            }
            return;
        }
        if (ch == CH_GAME && resp) {
            if (method == 602 && body.size() >= 8 && rd32(&body[4]) == 0x101) confirmed = true;
            if (method == 601 && body.size() >= 8) lm_frame = rd32(&body[4]);
        }
    };
    t0 = GetTickCount64();
    while (!streaming) {
        r.pump(5);
        while (!r.inbox.empty()) { auto x = std::move(r.inbox.front()); r.inbox.erase(r.inbox.begin()); on_msg(x.first, x.second); }
        if (rejoin_at && GetTickCount64() >= rejoin_at) { rejoin_at = 0; join(); }
        if (GetTickCount64() - t0 > 15000 || !lm_alive(lmproc)) { status("error", "the Live Monitor didn't let us into the live"); return; }
    }

    // 4. the battle. The awakening records (602) are all the same but the last one, where every player is confirmed;
    //    the Live Monitor gives up if frames (601) don't follow that one within ~5 s. So: 602 at 60 per second (at
    //    least 1 s, the Live Monitor's own screens), and as soon as 2 s of frames are here, the confirmed 602 and
    //    straight on with 601 by frame number at 60 per second (1 s ahead). No waiting through the recorded awakening.
    status("live", "getting the battle ready");
    ov_log("spectate helper: live session up, streaming");
    size_t next = 0;
    ULONGLONG start = GetTickCount64(), last_burst = 0, fclock = 0, last_status = 0, prev_now = 0;
    uint32_t f0 = 0; bool frames_on = false, ended_all = false;
    bool conf_known = false, conf_sent = false;
    size_t scan = 0, last602 = SIZE_MAX, conf_idx = 0, frames_have = 0;
    // The Live Monitor plays behind the clock (its screens before the battle, hitches: ~11 s by the end of 3.5 min)
    // and ends the battle by itself ~5 s after the frame that carries the end arrives, played or not (2026-12-09: cut
    // with 11 s left). So frames also wait for what it shows: never more than 2 s ahead of its played frame.
    // While frames wait, the Live Monitor must not stop hearing from the cabinet: it ends a live that goes quiet (its
    // screens before the battle already leave it ~2-10 s of frames, all of them waited for: cut ~10 s in, 2026-12-14).
    // A real cabinet without new frames keeps sending 601 at 60 per second with 0 frames in it (+0x24 = how many frames
    // the message has, +0x1C = the first one, always the one after the last sent: 0x14076AEB0). So does idle601().
    std::vector<uint8_t> last601; uint32_t expect = 0, idles = 0; ULONGLONG at601 = 0, quiet_max = 0, idle_from = 0;
    auto idle601 = [&] {
        std::vector<uint8_t> m = last601;
        const uint32_t none = 0, no_end = 0x7FFFFFFF;
        memcpy(&m[0x1C], &expect, 4); memcpy(&m[0x20], &no_end, 4); memcpy(&m[0x24], &none, 4);
        memset(&m[0x28], 0, 24);   // 3 frames x 4 input masks
        r.send(CH_GAME, m);
        idles++;
    };
    LmFrame lf; lf.open(lmpid);
    uint32_t lm_play = 0, lm_have = 0, sent_fno = 0; ULONGLONG lm_read = 0; bool lm_ok = false;
    for (;;) {
        r.pump(1);
        while (!r.inbox.empty()) { auto x = std::move(r.inbox.front()); r.inbox.erase(r.inbox.begin()); on_msg(x.first, x.second); }
        if (r.closed || !lm_alive(lmproc)) break;
        if (stop_asked()) { status("stopped"); break; }
        EnterCriticalSection(&d.cs);
        const size_t have = d.recs.size(); const bool ended = d.ended;
        ULONGLONG now = GetTickCount64();
        for (; scan < have; scan++) {   // where the confirmed 602 is, and how many frames are waiting
            const Rec &x = d.recs[scan];
            if (x.channel != CH_GAME) continue;
            if (x.method == 602 && !conf_known) last602 = scan;
            else if (x.method == 601) {
                if (!conf_known && last602 != SIZE_MAX) { conf_known = true; conf_idx = last602; }
                frames_have++;
            }
        }
        if (now - lm_read >= 5) { lm_read = now; lm_ok = lf.played(&lm_play, &lm_have); }
        int sent = 0;
        if (!conf_sent) {
            if (conf_known && (frames_have >= 120 || ended) && now - start >= 1000) {
                r.send(CH_GAME, d.recs[conf_idx].msg);
                conf_sent = true; last_burst = now; next = conf_idx + 1;
            } else if (now - last_burst >= 16) {   // keep the awakening screen fed, never past the confirmed one
                const size_t limit = conf_known ? conf_idx : have;
                while (next < limit && !(d.recs[next].channel == CH_GAME && d.recs[next].method == 602)) next++;
                if (next < limit) { r.send(CH_GAME, d.recs[next].msg); next++; last_burst = now; }
            }
        }
        while (conf_sent && next < have && sent < 64 && r.unacked.size() < 400) {
            const Rec &x = d.recs[next];
            if (x.channel != CH_GAME || x.method != 601) { next++; continue; }
            bool due;
            {
                // frames start once every player is confirmed (or 2 s after the last awakening record)
                if (!frames_on && (confirmed || (last_burst && now - last_burst > 2000))) frames_on = true;
                if (!frames_on) break;
                const uint32_t fno = x.msg.size() >= 0x20 ? rd32(&x.msg[0x1C]) : 0;
                if (!fclock) { fclock = now; f0 = fno; }
                due = (double)(now - fclock) / 1000.0 + 1.0 >= (double)(fno - f0) / 60.0;
                // its play position counts once it is inside what was sent (0 before the battle, or another battle's)
                if (due && lm_ok && lm_play > 0 && lm_play <= sent_fno + 1 && fno > lm_play + 120) due = false;
            }
            if (!due) break;
            r.send(CH_GAME, x.msg);
            if (x.msg.size() >= 0x20) sent_fno = rd32(&x.msg[0x1C]);
            if (x.msg.size() >= 0x40) { last601 = x.msg; expect = sent_fno + rd32(&x.msg[0x24]); }
            if (at601 && now - at601 > quiet_max) quiet_max = now - at601;
            at601 = now;
            next++; sent++;
        }
        if (!sent && !last601.empty() && now - at601 >= 16 && r.unacked.size() < 400 && !(ended && next >= have)) {
            if (now - at601 > quiet_max) quiet_max = now - at601;
            idle601(); at601 = now;
        }
        // starved (the download is behind): hold the frame clock so the game isn't sent a burst of late frames
        if (frames_on && next >= have && !ended && fclock && prev_now) fclock += now - prev_now;
        // held back by the Live Monitor: hold the clock too, so it doesn't run ahead and burst later
        else if (frames_on && fclock && prev_now && lm_ok && lm_play > 0 && lm_play <= sent_fno + 1 && sent_fno > lm_play + 120) fclock += now - prev_now;
        prev_now = now;
        ended_all = ended && conf_sent && next >= have;
        if (ended && !conf_known && next >= have) { LeaveCriticalSection(&d.cs); status("error", "the live ended without a battle"); break; }
        LeaveCriticalSection(&d.cs);
        if (now - last_status > 1000) {
            last_status = now;
            if (confirmed && lm_ok && lm_play) status("live", "battle, frame %u (sent %u)", lm_play, lm_frame);
            else if (confirmed) status("live", "battle, frame %u", lm_frame);
            else status("live", conf_sent ? "awakening selection" : conf_known ? "buffering the battle" : "players are choosing awakening");
        }
        if (ended_all && r.unacked.empty()) break;
    }
    if (ended_all) {
        // Leaving the session ends the live on the Live Monitor at once, and it plays behind what it was sent (~10 s by
        // the end of a 3.5 min battle; leaving 22 s after the last frame still cut the end off, 2026-12-08). So: wait
        // until it has played every frame it got, then the ~20 s the real game stays after the end (end 19:59:09,
        // leave 19:59:31), for the finish screens. Without a readable frame: 60 s. Never more than 5 minutes.
        status("live", "the battle's finish");
        ULONGLONG t = GetTickCount64(), caught = 0, last_log = 0; uint32_t pnow = 0, phave = 0, pmax = 0; bool readable = false;
        for (;;) {
            ULONGLONG n = GetTickCount64();
            if (r.closed || !lm_alive(lmproc) || n - t > 300000) break;
            if (stop_asked()) { status("stopped"); closesocket(r.s); if (lf.h) CloseHandle(lf.h); return; }
            if (lf.played(&pnow, &phave)) {
                readable = true;
                if (pnow > pmax) pmax = pnow;
                if (!caught && ((phave && pnow >= phave) || pnow + 60 < pmax)) {   // played it all, or the buffer was reset
                    phave = pmax > phave ? pmax : phave; caught = n; ov_log("spectate helper: Live Monitor played the last frame (%u) %.1f s after it was sent", phave, (n - t) / 1000.0); }
                if (n - last_log > 1000) { last_log = n; status("live", "the battle's finish, frame %u of %u", pnow, phave); }
            }
            if (caught && n - caught > 20000) break;
            if (!readable && n - t > 60000) break;
            r.pump(5);
            while (!r.inbox.empty()) { auto x = std::move(r.inbox.front()); r.inbox.erase(r.inbox.begin()); on_msg(x.first, x.second); }
        }
        if (!readable) ov_log("spectate helper: couldn't read the Live Monitor's frame, left after 60 s");
        if (lf.h) { CloseHandle(lf.h); lf.h = NULL; }
        r.rpc(CH_SESS, 3, {0, 0, 0x203850, 0, NODE, SESS, 3, 0x20});
        for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < 3000 && !r.closed;) {
            r.pump(5);
            while (!r.inbox.empty()) { auto x = std::move(r.inbox.front()); r.inbox.erase(r.inbox.begin()); on_msg(x.first, x.second); }
        }
        status("done", "the battle ended");
        ov_log("spectate helper: live done (Live Monitor at frame %u)", lm_frame);
    } else if (!lm_alive(lmproc)) {
        ov_log("spectate helper: the Live Monitor was closed at frame %u (sent up to %u, %u empty messages, longest silence %llu ms)",
               lm_play, sent_fno, idles, (unsigned long long)quiet_max);
        status("stopped", "the Live Monitor was closed");
    } else if (r.closed) {
        ov_log("spectate helper: the Live Monitor ended the live at frame %u (sent up to %u, %u empty messages, longest silence %llu ms)",
               lm_play, sent_fno, idles, (unsigned long long)quiet_max);
        status("error", "the Live Monitor ended the live at frame %u", lm_play);
    }
    if (lf.h) CloseHandle(lf.h);
    closesocket(r.s);
}

}  // namespace

// Viewer boot: a Live Monitor started to watch a battle (Spectate\watch.txt already there) doesn't wait for the emulated
// I/O board: CAcInitializeSystem state 0x140718190 waits ~1.8 s for the board's version ("I/O基板の確認..."); its
// "jne ready" (0x14071827C) becomes "jmp ready". Measured with _temp_claude/lmspect/boot_hook.py. (Skipping the card
// server registration too, CAcInitializeNetworkData, crashes the next CAcSeqLmRoot step: it needs that session.)
static bool patch_code(uint8_t *at, const uint8_t *expect, size_t n, const uint8_t *with, size_t m) {
    if (memcmp(at, expect, n)) return false;
    DWORD op;
    if (!VirtualProtect(at, m, PAGE_EXECUTE_READWRITE, &op)) return false;
    memcpy(at, with, m);
    VirtualProtect(at, m, op, &op);
    FlushInstructionCache(GetCurrentProcess(), at, m);
    return true;
}
static void viewer_boot(void) {
    uint8_t *base = (uint8_t *)GetModuleHandleA(NULL);
    static const uint8_t io_old[] = {0x84, 0xC0, 0x75, 0x49}, io_new[] = {0x84, 0xC0, 0xEB, 0x49};
    bool io = patch_code(base + 0x71827A, io_old, sizeof(io_old), io_new, sizeof(io_new));
    ov_log("spectate: viewer boot, I/O board wait %s", io ? "skipped" : "kept (unknown code)");
}

void spectate_init(void) {
    char exe[MAX_PATH]; GetModuleFileNameA(NULL, exe, MAX_PATH);
    const char *name = strrchr(exe, '\\'); name = name ? name + 1 : exe;
    char lower[MAX_PATH]; strncpy_s(lower, name, _TRUNCATE); _strlwr_s(lower);
    if (!strstr(lower, "_lm")) return;   // only the Live Monitor program receives lives
    if (GetFileAttributesA(spec_file("watch.txt").c_str()) != INVALID_FILE_ATTRIBUTES) viewer_boot();
    HANDLE t = CreateThread(NULL, 0, spectate_thread, NULL, 0, NULL);
    if (t) CloseHandle(t);
}

// helper process: rundll32 "<this dll>",SpectateHelper <url> <lm ip> <lm port> <lm pid>
extern "C" __declspec(dllexport) void CALLBACK SpectateHelperW(HWND, HINSTANCE, LPWSTR args, int) {
    char a[2048]; WideCharToMultiByte(CP_UTF8, 0, args ? args : L"", -1, a, sizeof(a), NULL, NULL);
    char url[1024] = "", ip[64] = ""; int port = 0; unsigned long pid = 0;
    if (sscanf(a, "%1023s %63s %d %lu", url, ip, &port, &pid) < 3) { status("error", "bad helper arguments"); return; }
    helper_main(url, ip, port, (DWORD)pid);
}
