// Cabinet drives G:/ and F:/ for every file call of the Live Monitor, not only CreateFileA.
//
// The game builds its data paths on the cabinet's partitions (path converter RVA 0x100910 of exe 1.13.30: kind 4 =
// "G:/", e.g. "./29/..." -> "G:/./29/..."). On a PC the loader (lmgrw.dll / bngrw.dll) hooks kernel32!CreateFileA
// and turns "G:..." / "F:..." into "<game folder>\..." (creating the folders), so files open fine. The other file
// calls are not redirected: the resource download of the LM (EXVS Fes posters, Information pictures) first makes its
// temp folder "G:/27/download/temp/<type>_<slot>/" with CreateDirectoryA, which fails on a PC without a G: drive,
// so the download ends before any HTTP request and EXVS Fes stays grey.
//
// Fix: the exe's imports CreateDirectoryA, GetFileAttributesA, PathFileExistsA, PathIsDirectoryA, DeleteFileA,
// RemoveDirectoryA, MoveFileA, MoveFileExA, CopyFileA and FindFirstFileA are patched in its IAT (only the exe: the
// loader, the overlay and the rest of the process are untouched) to map "G:" / "F:" the same way the loader does:
// "<drive>:<rest>" -> "<folder of the exe>\<rest>". Live Monitor only for now.
// CreateFileA too: the loader's hook creates the missing folders of the path, and for a name without an extension
// (the download's progress file "temp0") it makes the name itself a folder, so the file can't be created. The exe's
// CreateFileA maps the path itself, creates only the parent folders, and hands the loader a path that already starts
// with the game folder ("E:/EXVS 1.13.30/...", forward slashes like the loader's own base), which it passes through.
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "menu.h"

namespace {
char g_base[MAX_PATH];   // folder of the exe, no trailing slash (the loader's base)
size_t g_base_len;
volatile LONG g_mapped;

typedef BOOL (WINAPI *PCreateDirectoryA)(LPCSTR, LPSECURITY_ATTRIBUTES);
typedef DWORD (WINAPI *PGetFileAttributesA)(LPCSTR);
typedef BOOL (WINAPI *PPathA)(LPCSTR);
typedef BOOL (WINAPI *PDeleteFileA)(LPCSTR);
typedef BOOL (WINAPI *PMoveFileA)(LPCSTR, LPCSTR);
typedef BOOL (WINAPI *PMoveFileExA)(LPCSTR, LPCSTR, DWORD);
typedef BOOL (WINAPI *PCopyFileA)(LPCSTR, LPCSTR, BOOL);
typedef HANDLE (WINAPI *PFindFirstFileA)(LPCSTR, LPWIN32_FIND_DATAA);
typedef HANDLE (WINAPI *PCreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

PCreateDirectoryA rCreateDirectoryA;
PGetFileAttributesA rGetFileAttributesA;
PPathA rPathFileExistsA, rPathIsDirectoryA;
PDeleteFileA rDeleteFileA, rRemoveDirectoryA;
PMoveFileA rMoveFileA;
PMoveFileExA rMoveFileExA;
PCopyFileA rCopyFileA;
PFindFirstFileA rFindFirstFileA;
PCreateFileA rCreateFileA;

// "G:..." / "F:..." -> "<base>\..." in buf; returns the path to use (p itself when it is not a cabinet drive)
const char *map(const char *p, char *buf, size_t cap) {
    if (!p || !g_base_len || !p[0] || p[1] != ':') return p;
    char d = p[0] & ~0x20;
    if (d != 'G' && d != 'F') return p;
    const char *rest = p + 2;
    while (*rest == '/' || *rest == '\\') rest++;
    while (rest[0] == '.' && (rest[1] == '/' || rest[1] == '\\')) { rest += 2; while (*rest == '/' || *rest == '\\') rest++; }
    int n = *rest ? snprintf(buf, cap, "%s\\%s", g_base, rest) : snprintf(buf, cap, "%s", g_base);
    if (n <= 0 || (size_t)n >= cap) return p;
    for (char *c = buf; *c; c++) if (*c == '/') *c = '\\';
    if (InterlockedIncrement(&g_mapped) <= 20) ov_log("drives: %s -> %s", p, buf);
    return buf;
}

// LM downloads / information screens: every call on a "download" path is logged with its result (diagnostics)
void trace(const char *fn, const char *p, unsigned long long r) {
    if (p && strstr(p, "download")) ov_log("drives: %s(%s) = %llx (err %lu)", fn, p, r, GetLastError());
}
void tracew(const char *fn, const wchar_t *p, unsigned long long r) {
    if (p && wcsstr(p, L"download")) ov_log("drives: %s(%S) = %llx (err %lu)", fn, p, r, GetLastError());
}

BOOL WINAPI h_CreateDirectoryA(LPCSTR p, LPSECURITY_ATTRIBUTES sa) { char b[MAX_PATH * 2]; return rCreateDirectoryA(map(p, b, sizeof b), sa); }
DWORD WINAPI h_GetFileAttributesA(LPCSTR p) { char b[MAX_PATH * 2]; DWORD r = rGetFileAttributesA(map(p, b, sizeof b)); trace("GetFileAttributesA", p, r); return r; }
BOOL WINAPI h_PathFileExistsA(LPCSTR p) { char b[MAX_PATH * 2]; BOOL r = rPathFileExistsA(map(p, b, sizeof b)); trace("PathFileExistsA", p, r); return r; }
BOOL WINAPI h_PathIsDirectoryA(LPCSTR p) { char b[MAX_PATH * 2]; return rPathIsDirectoryA(map(p, b, sizeof b)); }
BOOL WINAPI h_DeleteFileA(LPCSTR p) { char b[MAX_PATH * 2]; return rDeleteFileA(map(p, b, sizeof b)); }
BOOL WINAPI h_RemoveDirectoryA(LPCSTR p) { char b[MAX_PATH * 2]; return rRemoveDirectoryA(map(p, b, sizeof b)); }
BOOL WINAPI h_MoveFileA(LPCSTR a, LPCSTR z) { char b1[MAX_PATH * 2], b2[MAX_PATH * 2]; return rMoveFileA(map(a, b1, sizeof b1), map(z, b2, sizeof b2)); }
BOOL WINAPI h_MoveFileExA(LPCSTR a, LPCSTR z, DWORD f) { char b1[MAX_PATH * 2], b2[MAX_PATH * 2]; return rMoveFileExA(map(a, b1, sizeof b1), map(z, b2, sizeof b2), f); }
BOOL WINAPI h_CopyFileA(LPCSTR a, LPCSTR z, BOOL f) { char b1[MAX_PATH * 2], b2[MAX_PATH * 2]; return rCopyFileA(map(a, b1, sizeof b1), map(z, b2, sizeof b2), f); }
HANDLE WINAPI h_FindFirstFileA(LPCSTR p, LPWIN32_FIND_DATAA fd) { char b[MAX_PATH * 2]; return rFindFirstFileA(map(p, b, sizeof b), fd); }

// CreateFileA: mapped here (see the top), parent folders made only when the call may create the file
HANDLE WINAPI h_CreateFileA(LPCSTR p, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    char b[MAX_PATH * 2];
    const char *m = map(p, b, sizeof b);
    if (m == b) {
        for (char *c = b; *c; c++) if (*c == '\\') *c = '/';
        if (disp == CREATE_NEW || disp == CREATE_ALWAYS || disp == OPEN_ALWAYS) {
            for (char *c = b + g_base_len + 1; *c; c++) {
                if (*c != '/') continue;
                *c = 0;
                if (GetFileAttributesA(b) == INVALID_FILE_ATTRIBUTES) CreateDirectoryA(b, NULL);
                *c = '/';
            }
            // an empty folder left with the file's name by the loader's hook (older runs) is removed first
            DWORD at = GetFileAttributesA(b);
            if (at != INVALID_FILE_ATTRIBUTES && (at & FILE_ATTRIBUTE_DIRECTORY) && RemoveDirectoryA(b))
                ov_log("drives: removed the folder %s that stood in for a file", b);
        }
    }
    HANDLE h = rCreateFileA(m, acc, share, sa, disp, flags, tmpl);
    trace("CreateFileA", p, (unsigned long long)(uintptr_t)h);
    return h;
}

// CreateFileW: not mapped here (the loader maps it), only traced
typedef HANDLE (WINAPI *PCreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
PCreateFileW rCreateFileW;
HANDLE WINAPI h_CreateFileW(LPCWSTR p, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = rCreateFileW(p, acc, share, sa, disp, flags, tmpl);
    tracew("CreateFileW", p, (unsigned long long)(uintptr_t)h);
    return h;
}

struct Patch { const char *dll, *name; void *hook; void **real; };
const Patch PATCHES[] = {
    { "kernel32.dll", "CreateDirectoryA", (void *)h_CreateDirectoryA, (void **)&rCreateDirectoryA },
    { "kernel32.dll", "GetFileAttributesA", (void *)h_GetFileAttributesA, (void **)&rGetFileAttributesA },
    { "shlwapi.dll", "PathFileExistsA", (void *)h_PathFileExistsA, (void **)&rPathFileExistsA },
    { "shlwapi.dll", "PathIsDirectoryA", (void *)h_PathIsDirectoryA, (void **)&rPathIsDirectoryA },
    { "kernel32.dll", "DeleteFileA", (void *)h_DeleteFileA, (void **)&rDeleteFileA },
    { "kernel32.dll", "RemoveDirectoryA", (void *)h_RemoveDirectoryA, (void **)&rRemoveDirectoryA },
    { "kernel32.dll", "MoveFileA", (void *)h_MoveFileA, (void **)&rMoveFileA },
    { "kernel32.dll", "MoveFileExA", (void *)h_MoveFileExA, (void **)&rMoveFileExA },
    { "kernel32.dll", "CopyFileA", (void *)h_CopyFileA, (void **)&rCopyFileA },
    { "kernel32.dll", "FindFirstFileA", (void *)h_FindFirstFileA, (void **)&rFindFirstFileA },
    { "kernel32.dll", "CreateFileA", (void *)h_CreateFileA, (void **)&rCreateFileA },
    { "kernel32.dll", "CreateFileW", (void *)h_CreateFileW, (void **)&rCreateFileW },
};

int patch_exe(void) {
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    int done = 0;
    for (IMAGE_IMPORT_DESCRIPTOR *d = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        const char *dll = (const char *)(base + d->Name);
        if (!d->OriginalFirstThunk) continue;
        IMAGE_THUNK_DATA64 *names = (IMAGE_THUNK_DATA64 *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA64 *iat = (IMAGE_THUNK_DATA64 *)(base + d->FirstThunk);
        for (size_t i = 0; iat[i].u1.Function; i++) {
            if (names[i].u1.Ordinal & IMAGE_ORDINAL_FLAG64) continue;
            const char *fn = (const char *)((IMAGE_IMPORT_BY_NAME *)(base + names[i].u1.AddressOfData))->Name;
            for (const Patch &p : PATCHES) {
                if (_stricmp(dll, p.dll) != 0 || strcmp(fn, p.name) != 0) continue;
                if ((void *)iat[i].u1.Function == p.hook) continue;
                *p.real = (void *)iat[i].u1.Function;
                DWORD old;
                if (VirtualProtect(&iat[i].u1.Function, sizeof(void *), PAGE_READWRITE, &old)) {
                    InterlockedExchangePointer((void **)&iat[i].u1.Function, p.hook);
                    VirtualProtect(&iat[i].u1.Function, sizeof(void *), old, &old);
                    done++;
                }
            }
        }
    }
    return done;
}
// The download manager of the LM (idle state RVA 0x8C79E0) only starts a round of resource downloads when
// RVA 0x6C17A0 says yes: a test-mode flag is off and "now + 9 h" (its guess of how long the downloads take) is still
// 15 min before the shop's closing time. With "no closing time" (hours = 24) the default makes that false for most of
// the day (seen live: allowed at 01:54, refused at 09:55), so the posters were only fetched at night. A PC has no closing time: that one call (and
// only in the download manager; rankings and the rest keep it) is replaced by "yes" (mov al,1).
void allow_downloads_any_time(void) {
    static const uint32_t kCallRva = 0x8C79FE;   // call 0x1406C17A0 in vsac29_Release_LM.exe 1.13.30
    static const uint8_t kCall[] = {0xE8, 0x9D, 0x9D, 0xDF, 0xFF};
    static const uint8_t kYes[] = {0xB0, 0x01, 0x90, 0x90, 0x90};
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    IMAGE_NT_HEADERS64 *nt = (IMAGE_NT_HEADERS64 *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    if (nt->OptionalHeader.SizeOfImage < kCallRva + sizeof kCall) { ov_log("drives: download time check not found (other exe), left as is"); return; }
    uint8_t *p = base + kCallRva;
    if (memcmp(p, kCall, sizeof kCall) != 0) { ov_log("drives: download time check not found (other exe version), left as is"); return; }
    DWORD old;
    if (!VirtualProtect(p, sizeof kYes, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(p, kYes, sizeof kYes);
    VirtualProtect(p, sizeof kYes, old, &old);
    FlushInstructionCache(GetCurrentProcess(), p, sizeof kYes);
    ov_log("drives: LM resource downloads allowed at any hour (closing-time check skipped)");
}
}  // namespace

void drive_map_init(void) {
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    const char *name = strrchr(exe, '\\');
    name = name ? name + 1 : exe;
    if (!strstr(name, "_LM")) return;   // Live Monitor only (its resource downloads are what need it)
    memcpy(g_base, exe, (size_t)(name - exe));
    g_base[name - exe] = 0;
    g_base_len = strlen(g_base);
    while (g_base_len && (g_base[g_base_len - 1] == '\\' || g_base[g_base_len - 1] == '/')) g_base[--g_base_len] = 0;
    ov_log("drives: %d file import(s) of the exe map G:/ F:/ to %s (LM downloads)", patch_exe(), g_base);
    allow_downloads_any_time();
}
