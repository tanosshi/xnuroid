"""Disassemble around an image offset in a (fat) Mach-O arm64 binary.

Usage: python tools/disasm_hit.py <binary> <hex image offset> [context bytes]
"""
import struct
import sys

from capstone import CS_ARCH_ARM64, CS_MODE_ARM, Cs


def slice_offset(data, want_cpu=0x0100000C):
    magic = struct.unpack(">I", data[:4])[0]
    if magic not in (0xCAFEBABE, 0xCAFEBABF):
        return 0
    n = struct.unpack(">I", data[4:8])[0]
    for i in range(n):
        base = 8 + i * 20
        cpu, _sub, off, size, _align = struct.unpack(">IIIII", data[base:base + 20])
        if cpu == want_cpu:
            return off
    raise SystemExit("no arm64 slice")


def text_vmaddr(data, off):
    magic = struct.unpack("<I", data[off:off + 4])[0]
    if magic != 0xFEEDFACF:
        raise SystemExit("not a 64-bit little-endian Mach-O at %#x" % off)
    ncmds = struct.unpack("<I", data[off + 16:off + 20])[0]
    p = off + 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack("<II", data[p:p + 8])
        if cmd == 0x19:  # LC_SEGMENT_64
            name = data[p + 8:p + 24].rstrip(b"\0")
            vmaddr = struct.unpack("<Q", data[p + 24:p + 32])[0]
            if name == b"__TEXT":
                return vmaddr
        p += cmdsize
    return 0


def main():
    path, target = sys.argv[1], int(sys.argv[2], 16)
    ctx = int(sys.argv[3], 0) if len(sys.argv) > 3 else 0x60
    data = open(path, "rb").read()
    off = slice_offset(data)
    vm = text_vmaddr(data, off)
    foff = off + (target - vm)
    md = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    start = foff - ctx
    code = data[start:foff + 0x20]
    print("slice=%#x __TEXT vmaddr=%#x file offset=%#x" % (off, vm, foff))
    for ins in md.disasm(code, target - ctx):
        mark = "=>" if ins.address == target else "  "
        print("%s %#x: %-8s %s" % (mark, ins.address, ins.mnemonic, ins.op_str))


main()
