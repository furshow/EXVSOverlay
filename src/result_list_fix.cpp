// Game closing a couple of minutes after an online match on some PCs.
//
// After the battle, the results flow calls RVA 0x7C4B20 once (from 0x7C8A66). It copies a std::list held by the
// flow object (+0x1400) into a vector of 60-byte records, then, depending on a mode the game sets during the match
// ([global 0x14257A530] + 0x446D8):
//   mode 1: reads the FIRST record (is it me? sum of +0x2C and +0x08 >= 15000?)
//   mode 2: reads the LAST record (is it me? +0x08 <= 3000?)
// without checking that the vector has any record. Some players get that list empty, and the game reads a null
// pointer (access violation at RVA 0x7C4F10, seen on a player's PC 2026-12-04, always the same address). A few lines
// later a loop over the records also runs with count - 1 = -1 when the list is empty (it would fault next, at
// 0x7C5017).
//
// Fix (code bytes, before the game reaches that code; both exes, stock and .fpfix, have these bytes):
//  1. 0x7C4F04..0x7C4F74 is rewritten with the same logic plus "list empty -> the result for 'the record isn't me'"
//     (2 in mode 1, 3 in mode 2, as when the first / last record is somebody else). The mode 2 "last record" is
//     read as end - 60 instead of begin + count*60 - 60 (the same address, the vector holds whole records).
//  2. 0x7C4FFF: the loop's "je" (count - 1 == 0) becomes "jle", so count 0 (count - 1 = -1) skips it too.
// With records in the list the game does exactly what it did before.
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include "menu.h"

namespace {
constexpr uintptr_t kSiteRva = 0x7C4F04;
constexpr uintptr_t kLoopJeRva = 0x7C4FFF;

// original bytes 0x7C4F04..0x7C4F74 (112 bytes)
const uint8_t kOrig[] = {
    0x4C, 0x8B, 0x45, 0xA0,                          // mov r8, [rbp-0x60]          ; vector begin
    0x3B, 0xC1,                                      // cmp eax, ecx                ; mode == 1 ?
    0x75, 0x20,                                      // jne mode2
    0x44, 0x8D, 0x49, 0x01,                          // lea r9d, [rcx+1]            ; 2
    0x41, 0x8B, 0x00,                                // mov eax, [r8]               ; <- crash, empty list
    0x48, 0x3B, 0x45, 0x88,                          // cmp rax, [rbp-0x78]
    0x75, 0x5B,                                      // jne out
    0x41, 0x8B, 0x40, 0x2C,                          // mov eax, [r8+0x2c]
    0x41, 0x03, 0x40, 0x08,                          // add eax, [r8+8]
    0x3D, 0x98, 0x3A, 0x00, 0x00,                    // cmp eax, 15000
    0x44, 0x0F, 0x43, 0xC9,                          // cmovae r9d, ecx
    0xEB, 0x48,                                      // jmp out
    0x83, 0xF8, 0x02,                                // mode2: cmp eax, 2
    0x75, 0x40,                                      // jne zero
    0x44, 0x8D, 0x48, 0x01,                          // lea r9d, [rax+1]            ; 3
    0x48, 0x8B, 0x4D, 0xA8,                          // mov rcx, [rbp-0x58]         ; vector end
    0x49, 0x2B, 0xC8,                                // sub rcx, r8
    0x49, 0x8B, 0xC2,                                // mov rax, r10                ; 1/60 magic
    0x48, 0xF7, 0xE9,                                // imul rcx
    0x48, 0x03, 0xD1,                                // add rdx, rcx
    0x48, 0xC1, 0xFA, 0x05,                          // sar rdx, 5
    0x48, 0x8B, 0xC2,                                // mov rax, rdx
    0x48, 0xC1, 0xE8, 0x3F,                          // shr rax, 63
    0x48, 0x03, 0xD0,                                // add rdx, rax                ; count
    0x48, 0x6B, 0xCA, 0x3C,                          // imul rcx, rdx, 60
    0x42, 0x8B, 0x44, 0x01, 0xC4,                    // mov eax, [rcx+r8-0x3c]      ; <- crash, empty list
    0x48, 0x3B, 0x45, 0x88,                          // cmp rax, [rbp-0x78]
    0x75, 0x12,                                      // jne out
    0x42, 0x81, 0x7C, 0x01, 0xCC, 0xB8, 0x0B, 0x00, 0x00,  // cmp dword [rcx+r8-0x34], 3000
    0x45, 0x0F, 0x46, 0xCB,                          // cmovbe r9d, r11d
    0xEB, 0x03,                                      // jmp out
    0x45, 0x33, 0xC9,                                // zero: xor r9d, r9d
};                                                   // out (0x7C4F74): mov [r12+0x14ec], r9d

// replacement, same length; the jumps land on the same "out" (0x7C4F74)
const uint8_t kNew[] = {
    0x4C, 0x8B, 0x45, 0xA0,                          // 7C4F04 mov r8, [rbp-0x60]
    0x3B, 0xC1,                                      // 7C4F08 cmp eax, ecx
    0x75, 0x26,                                      // 7C4F0A jne mode2 (7C4F32)
    0x44, 0x8D, 0x49, 0x01,                          // 7C4F0C lea r9d, [rcx+1]
    0x4C, 0x3B, 0x45, 0xA8,                          // 7C4F10 cmp r8, [rbp-0x58]   ; begin == end: empty
    0x74, 0x5E,                                      // 7C4F14 je out
    0x41, 0x8B, 0x00,                                // 7C4F16 mov eax, [r8]
    0x48, 0x3B, 0x45, 0x88,                          // 7C4F19 cmp rax, [rbp-0x78]
    0x75, 0x55,                                      // 7C4F1D jne out
    0x41, 0x8B, 0x40, 0x2C,                          // 7C4F1F mov eax, [r8+0x2c]
    0x41, 0x03, 0x40, 0x08,                          // 7C4F23 add eax, [r8+8]
    0x3D, 0x98, 0x3A, 0x00, 0x00,                    // 7C4F27 cmp eax, 15000
    0x44, 0x0F, 0x43, 0xC9,                          // 7C4F2C cmovae r9d, ecx
    0xEB, 0x42,                                      // 7C4F30 jmp out
    0x83, 0xF8, 0x02,                                // 7C4F32 cmp eax, 2
    0x75, 0x23,                                      // 7C4F35 jne zero (7C4F5A)
    0x44, 0x8D, 0x48, 0x01,                          // 7C4F37 lea r9d, [rax+1]
    0x48, 0x8B, 0x4D, 0xA8,                          // 7C4F3B mov rcx, [rbp-0x58]
    0x4C, 0x39, 0xC1,                                // 7C4F3F cmp rcx, r8          ; empty
    0x74, 0x30,                                      // 7C4F42 je out
    0x8B, 0x41, 0xC4,                                // 7C4F44 mov eax, [rcx-0x3c]  ; last record
    0x48, 0x3B, 0x45, 0x88,                          // 7C4F47 cmp rax, [rbp-0x78]
    0x75, 0x27,                                      // 7C4F4B jne out
    0x81, 0x79, 0xCC, 0xB8, 0x0B, 0x00, 0x00,        // 7C4F4D cmp dword [rcx-0x34], 3000
    0x45, 0x0F, 0x46, 0xCB,                          // 7C4F54 cmovbe r9d, r11d
    0xEB, 0x1A,                                      // 7C4F58 jmp out
    0x45, 0x33, 0xC9,                                // 7C4F5A xor r9d, r9d
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,  // 7C4F5D nop (23 bytes of nops up to out)
    0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00,
};
static_assert(sizeof(kOrig) == 0x70 && sizeof(kNew) == sizeof(kOrig), "patch length");

// 7C4FF8 lea r11, [rdx-1] / test r11, r11 / je 7C5045
const uint8_t kLoopOrig[] = {0x4C, 0x8D, 0x5A, 0xFF, 0x4D, 0x85, 0xDB, 0x74, 0x44};
constexpr size_t kLoopJeOffset = 7;   // the "74" -> "7E" (jle)

bool write_code(uint8_t *at, const void *bytes, size_t n) {
    DWORD old;
    if (!VirtualProtect(at, n, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(at, bytes, n);
    VirtualProtect(at, n, old, &old);
    FlushInstructionCache(GetCurrentProcess(), at, n);
    return true;
}
}  // namespace

void result_list_fix_init(void) {
    uint8_t *base = (uint8_t *)GetModuleHandleW(NULL);
    uint8_t *site = base + kSiteRva;
    uint8_t *loop = base + kLoopJeRva - kLoopJeOffset;
    MEMORY_BASIC_INFORMATION mi{};
    if (!VirtualQuery(loop + sizeof(kLoopOrig), &mi, sizeof(mi)) || mi.State != MEM_COMMIT) {
        ov_log("results list fix: not this game version, off");
        return;
    }
    if (memcmp(site, kNew, sizeof(kNew)) == 0) { ov_log("results list fix: already on"); return; }
    if (memcmp(site, kOrig, sizeof(kOrig)) != 0 || memcmp(loop, kLoopOrig, sizeof(kLoopOrig)) != 0) {
        ov_log("results list fix: not this game version, off");
        return;
    }
    const uint8_t jle = 0x7E;
    if (!write_code(loop + kLoopJeOffset, &jle, 1) || !write_code(site, kNew, sizeof(kNew))) {
        ov_log("results list fix: VirtualProtect failed");
        return;
    }
    ov_log("results list fix: on (an empty results list after an online match no longer closes the game)");
}
