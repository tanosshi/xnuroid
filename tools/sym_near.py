"""Print the nearest Mach-O symbols at or below an image offset.

Usage: python tools/sym_near.py <macho> <hex offset> [count]
"""
import struct
import sys


def main():
    path, target = sys.argv[1], int(sys.argv[2], 16)
    count = int(sys.argv[3], 0) if len(sys.argv) > 3 else 4
    data = open(path, "rb").read()
    base = 0
    magic = struct.unpack(">I", data[:4])[0]
    if magic in (0xCAFEBABE, 0xCAFEBABF):
        n = struct.unpack(">I", data[4:8])[0]
        for i in range(n):
            cpu, _s, off, _sz, _a = struct.unpack(">IIIII", data[8 + i * 20:28 + i * 20])
            if cpu == 0x0100000C:
                base = off
                break
    ncmds = struct.unpack("<I", data[base + 16:base + 20])[0]
    p = base + 32
    symtab = None
    sections = []
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack("<II", data[p:p + 8])
        if cmd == 0x02:  # LC_SYMTAB
            symtab = struct.unpack("<IIII", data[p + 8:p + 24])
        elif cmd == 0x19:  # LC_SEGMENT_64
            name = data[p + 8:p + 24].rstrip(b"\0").decode("latin1")
            vmaddr, _vmsize, fileoff = struct.unpack("<QQQ", data[p + 24:p + 48])
            sections.append((name, vmaddr, fileoff))
        p += cmdsize
    if not symtab:
        raise SystemExit("no LC_SYMTAB (stripped)")
    symoff, nsyms, stroff, strsize = symtab
    hits = []
    for i in range(nsyms):
        e = base + symoff + i * 16
        strx, ntype, _sect, _desc, value = struct.unpack("<IBBHQ", data[e:e + 16])
        if ntype & 0xE0 and (ntype & 0x0E) != 0x0E:  # skip stabs
            continue
        end = data.index(b"\0", base + stroff + strx)
        name = data[base + stroff + strx:end].decode("latin1")
        if value <= target:
            hits.append((value, name))
    hits.sort()
    for value, name in hits[-count:]:
        print("%#x (+%#x) %s" % (value, target - value, name))


main()
