#!/usr/bin/env python3
"""Disassemble a range of the UnityFramework Mach-O and name every branch/call target.

Uses llvm-objdump for the instructions and build/jelly_syms43.txt (image offset -> managed
method name) for names, falling back to the binary's own symbol table via llvm-nm.
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "games", "JellyCar-Worlds-v2-2-0", "Payload", "JellyCarWorlds.app",
                   "Frameworks", "UnityFramework.framework", "UnityFramework")
SYMS = os.path.join(ROOT, "build", "jelly_syms43.txt")
NDK = os.path.join(os.environ.get("LOCALAPPDATA", ""), "Android", "Sdk", "ndk",
                   "28.2.13676358", "toolchains", "llvm", "prebuilt", "windows-x86_64", "bin")
OBJDUMP = os.path.join(NDK, "llvm-objdump.exe")
NM = os.path.join(NDK, "llvm-nm.exe")


def load_managed():
    names = {}
    with open(SYMS, "r", errors="replace") as f:
        for line in f:
            parts = line.strip().split(" ", 1)
            if len(parts) != 2:
                continue
            try:
                addr = int(parts[0], 16)
            except ValueError:
                continue
            names[addr] = parts[1]
    return names


def load_native():
    names = {}
    try:
        out = subprocess.run([NM, "-n", "--defined-only", BIN], capture_output=True, text=True).stdout
    except OSError:
        return names
    for line in out.splitlines():
        parts = line.split(" ", 2)
        if len(parts) < 3:
            continue
        try:
            addr = int(parts[0], 16)
        except ValueError:
            continue
        names.setdefault(addr, parts[2])
    return names


def name_at(addr, managed, native):
    if addr in managed:
        return managed[addr]
    if addr in native:
        return native[addr]
    # nearest managed method at or before the address, inside the same function
    for a in range(addr, max(addr - 0x80, 0), -4):
        if a in managed:
            return "%s+%#x" % (managed[a], addr - a)
    return None


def main():
    if len(sys.argv) < 2:
        print("usage: annotate_range.py <start hex> <stop hex>")
        return 1
    start, stop = int(sys.argv[1], 16), int(sys.argv[2], 16)
    managed, native = load_managed(), load_native()
    out = subprocess.run([OBJDUMP, "-d", "--no-show-raw-insn", "--start-address=%#x" % start,
                          "--stop-address=%#x" % stop, BIN], capture_output=True, text=True).stdout
    for line in out.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(.*)$", line)
        if not m:
            continue
        addr, insn = int(m.group(1), 16), m.group(2).strip()
        mark = ""
        if addr in managed:
            mark = "  <<< %s" % managed[addr]
        target = None
        tm = re.search(r"\b(?:bl|b|b\.\w+|cbz|cbnz|tbz|tbnz|adrp)\b.*?\b(0x[0-9a-f]+)\b", insn)
        if tm:
            target = int(tm.group(1), 16)
        if target:
            nm = name_at(target, managed, native)
            if nm:
                mark += "    ; -> %s" % nm
        print("  %08x  %-46s%s" % (addr, insn, mark))
    return 0


if __name__ == "__main__":
    sys.exit(main())
