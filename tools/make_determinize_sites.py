"""Makes src/determinize_sites.h: where the game uses rcpps / rsqrtps (see src/determinize.cpp).

Usage: py tools/make_determinize_sites.py <original vsac29_Release.exe 1.13.30>
Needs pefile and capstone. No game code is stored: only addresses, instruction lengths and a hash.
"""
import bisect
import os
import re
import struct
import sys

import capstone
import pefile

STAMP, IMAGE = 0x69E2081B, 0x310F000
APPROX, RIP_END, RIP_IMM8, JCC8 = 0x10, 0x20, 0x40, 0x80

pe = pefile.PE(sys.argv[1], fast_load=True)
assert pe.FILE_HEADER.TimeDateStamp == STAMP and pe.OPTIONAL_HEADER.SizeOfImage == IMAGE, "not the original exe"
m = pe.get_memory_mapped_image()
text = next(s for s in pe.sections if s.Name.startswith(b".text"))
pdata = next(s for s in pe.sections if s.Name.startswith(b".pdata"))
md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)

funcs = sorted((a, b) for a, b, _ in (struct.unpack_from("<III", m, pdata.VirtualAddress + k)
               for k in range(0, pdata.Misc_VirtualSize - 11, 12)) if a)
starts = [a for a, _ in funcs]
sites = set()
t0, t1 = text.VirtualAddress, text.VirtualAddress + text.Misc_VirtualSize
for hit in re.finditer(rb"\x0f[\x52\x53]", m[t0:t1]):
    r = hit.start() + t0
    k = bisect.bisect(starts, r) - 1
    a, b = funcs[k]
    if a <= r < b:
        for addr, size, mn, _ in md.disasm_lite(m[a:b], a):
            if addr + size > r:
                if mn in ("rcpps", "rsqrtps"):
                    sites.add(addr)
                else:
                    assert mn not in ("rcpss", "rsqrtss", "vrcpps", "vrsqrtps"), (hex(addr), mn)
                break
    else:   # leaf function (no unwind data): decode from the end of the function before it, past the padding
        x = b
        while x < r:
            i = next(md.disasm(m[x:x + 15], x), None)
            if i is None or x + i.size > r:
                break
            x += i.size
        i = next(md.disasm(m[x:x + 15], x), None)
        assert i and i.mnemonic in ("rcpps", "rsqrtps") and x <= r < x + i.size, hex(r)
        sites.add(x)
assert len(sites) == 1280, len(sites)

out, fnv, done = [], 0xCBF29CE484222325, 0
for s in sorted(sites):
    if s < done:
        continue
    items, a = [], s
    while a - s < 5 or a in sites:
        i = next(md.disasm(m[a:a + 15], a))
        v = i.size
        if a in sites:
            v |= APPROX
            assert "rip" not in i.op_str
        elif re.match(r"j(?!mp)", i.mnemonic) and i.size == 2:
            v |= JCC8
        else:
            assert i.mnemonic[0] != "j" and i.mnemonic not in ("call", "ret"), (hex(a), i.mnemonic)
            if "rip" in i.op_str:
                for p, flag in ((i.size - 4, RIP_END), (i.size - 5, RIP_IMM8)):
                    disp = struct.unpack_from("<i", i.bytes, p)[0]
                    if "rip %s 0x%x]" % ("+-"[disp < 0], abs(disp)) in i.op_str:
                        v |= flag
                        break
                else:
                    raise AssertionError((hex(a), i.op_str))
        items.append(v)
        a += i.size
    assert len(items) <= 3
    for c in m[s:a]:
        fnv = (fnv ^ c) * 0x100000001B3 & 0xFFFFFFFFFFFFFFFF
    out.append((s, items))
    done = a

dst = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "src", "determinize_sites.h")
with open(dst, "w", newline="\n") as f:
    f.write("// Made by tools/make_determinize_sites.py from vsac29_Release.exe 1.13.30. Don't edit.\n"
            "#pragma once\n#include <stdint.h>\n\n"
            "// rva = first instruction; op[] = the instructions moved to the thunk: length | flags (0 = none)\n"
            "enum { DET_APPROX = 0x10, DET_RIP_END = 0x20, DET_RIP_IMM8 = 0x40, DET_JCC8 = 0x80 };\n"
            "struct DetSite { uint32_t rva; uint8_t op[4]; };\n")
    f.write("static const int DET_APPROX_COUNT = %d;\n" % len(sites))
    f.write("static const uint64_t DET_HASH = 0x%016Xull;   // FNV-1a of every replaced byte, in order\n" % fnv)
    f.write("static const DetSite DET_SITES[] = {\n")
    for s, it in out:
        f.write("    { 0x%X, { %s } },\n" % (s, ", ".join("0x%02X" % x for x in it + [0] * (4 - len(it)))))
    f.write("};\n")
print(len(out), "patches,", len(sites), "instructions")
