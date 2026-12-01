#!/usr/bin/env python3
# Dump classic-dyld bind entries (symbol -> slot vmaddr) of a 32-bit Mach-O, plus segment map.
import struct, sys

def uleb(d, o):
    r = 0; s = 0
    while True:
        b = d[o]; o += 1
        r |= (b & 0x7f) << s
        if not b & 0x80: break
        s += 7
    return r, o

def parse(path):
    d = open(path, 'rb').read()
    magic, cputype, cpusub, ft, ncmds, sz, flags = struct.unpack('<7I', d[:28])
    off = 28
    segs = []
    symtab = None; dysym = None; dylibs = []
    binds = []
    for _ in range(ncmds):
        cmd, cs = struct.unpack('<2I', d[off:off+8])
        if cmd == 0x1:  # LC_SEGMENT (32-bit)
            name = d[off+8:off+24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack('<4I', d[off+24:off+40])
            segs.append((name, vmaddr, vmsize, fileoff, filesize))
        elif cmd == 0x2:
            symtab = struct.unpack('<4I', d[off+8:off+24])
        elif cmd in (0x22, 0x80000022):  # LC_DYLD_INFO(_ONLY)
            ro, rs, bo, bs, lo, ls, wo, ws = struct.unpack('<8I', d[off+8:off+40])
            binds.append(('lazy', lo, ls)); binds.append(('bind', bo, bs)); binds.append(('weak', wo, ws))
        off += cs
    def vm(off_f):
        for n, va, vs, fo, fs in segs:
            if fo <= off_f < fo + fs: return va + (off_f - fo)
        return None
    for kind, bo, bs in binds:
        if not bs: continue
        p = bo; end = bo + bs
        segidx = 0; segoff = 0; sym = None; ordinal = None
        entries = []
        while p < end:
            b = d[p]; p += 1
            op = b & 0xf0; imm = b & 0x0f
            if op == 0x00:
                if kind != 'lazy': break
                continue
            elif op == 0x10: ordinal = imm
            elif op == 0x20: ordinal, p = uleb(d, p)
            elif op == 0x30: ordinal = 0 if imm == 0 else -(16 - imm)
            elif op == 0x40:
                e = d.index(b'\0', p); sym = d[p:e].decode(); p = e + 1
            elif op == 0x70: segidx = imm; segoff, p = uleb(d, p)
            elif op == 0x80: adj, p = uleb(d, p); segoff += adj
            elif op == 0x90: entries.append((segidx, segoff, sym)); segoff += 4
            elif op == 0xa0:
                skip, p = uleb(d, p); entries.append((segidx, segoff, sym)); segoff += 4 + skip
            elif op == 0xb0: entries.append((segidx, segoff, sym)); segoff += 4 + imm * 4
            elif op == 0xc0:
                n, p = uleb(d, p); skip, p = uleb(d, p)
                for _ in range(n): entries.append((segidx, segoff, sym)); segoff += 4 + skip
        for si, so, s in entries:
            if si >= len(segs): continue
            n, va, vs, fo, fs = segs[si]
            slot = va + so
            print(f'{kind} slot=0x{slot:08x} {s or "?"}')

if __name__ == '__main__':
    parse(sys.argv[1])
