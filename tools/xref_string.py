#!/usr/bin/env python3
"""Locate code that references a C string in a Mach-O: parse segments/sections, map a file offset to a
virtual address, then scan __text for adrp+add pairs that materialise that address."""
import struct
import sys

BIN = sys.argv[1] if len(sys.argv) > 1 else (
    "games/JellyCar-Worlds-v2-2-0/Payload/JellyCarWorlds.app/Frameworks/UnityFramework.framework/UnityFramework")
WANT = int(sys.argv[2], 0) if len(sys.argv) > 2 else 58095283

data = open(BIN, "rb").read()
magic, cputype, cpusub, filetype, ncmds, sizeofcmds, flags, _ = struct.unpack_from("<IiiIIIII", data, 0)
assert magic == 0xFEEDFACF, hex(magic)
off = 32
sections = []
for _ in range(ncmds):
    cmd, cmdsize = struct.unpack_from("<II", data, off)
    if cmd == 0x19:  # LC_SEGMENT_64
        segname = data[off + 8:off + 24].rstrip(b"\0").decode(errors="replace")
        vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<QQQQ", data, off + 24)
        nsects = struct.unpack_from("<I", data, off + 64)[0]
        so = off + 72
        for _ in range(nsects):
            sect = data[so:so + 16].rstrip(b"\0").decode(errors="replace")
            addr, size, offset = struct.unpack_from("<QQI", data, so + 32)
            sections.append((segname, sect, addr, size, offset))
            so += 80
    off += cmdsize

str_va = None
for seg, sect, addr, size, soff in sections:
    if soff and soff <= WANT < soff + size:
        str_va = addr + (WANT - soff)
        print(f"# string in {seg},{sect} file=0x{WANT:x} va=0x{str_va:x}")
if str_va is None:
    sys.exit("string offset not in any section")

text = [s for s in sections if s[1] == "__text"]
if not text:
    sys.exit("no __text")
seg, sect, taddr, tsize, toff = text[0]
code = data[toff:toff + tsize]
target_page = str_va & ~0xFFF
hits = []
for i in range(0, len(code) - 16, 4):
    w = struct.unpack_from("<I", code, i)[0]
    if (w & 0x9F000000) != 0x90000000:
        continue
    rd = w & 0x1F
    immlo = (w >> 29) & 3
    immhi = (w >> 5) & 0x7FFFF
    imm = (immhi << 2) | immlo
    if imm & (1 << 20):
        imm -= 1 << 21
    page = (taddr + i) + (imm << 12)
    if page != target_page:
        continue
    for j in range(1, 4):
        w2 = struct.unpack_from("<I", code, i + 4 * j)[0]
        if (w2 & 0xFFC00000) == 0x91000000 and (w2 & 0x1F) == rd and ((w2 >> 5) & 0x1F) == rd:
            imm12 = (w2 >> 10) & 0xFFF
            sh = (w2 >> 22) & 1
            if (w2 >> 22) & 3:
                continue
            va = page + (imm12 << (12 if sh else 0))
            if va == str_va:
                hits.append(taddr + i)
            break
print(f"# {len(hits)} referencing site(s):")
for h in hits:
    print(f"0x{h - taddr:x}  (va 0x{h:x})")
