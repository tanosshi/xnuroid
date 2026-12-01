#!/usr/bin/env python3
"""Static inventory of a classic (non-fixup-chained) 32-bit Mach-O iOS binary.

Usage: python tools/macho32_info.py <binary> [--methods CLASS_REGEX]

Prints the architecture, entry point, linked dylibs, the undefined-symbol census grouped by prefix,
the Objective-C classes in __objc_classlist with their methods, and the classic rebase/bind stream sizes.
Pure read-only; used to answer "what does this armv7 bundle need from us" without a device.
"""
from __future__ import annotations

import re
import struct
import sys
from collections import Counter, OrderedDict

MH_MAGIC = 0xFEEDFACE
LC_SEGMENT = 0x1
LC_SYMTAB = 0x2
LC_UNIXTHREAD = 0x5
LC_LOAD_DYLIB = 0xC
LC_DYLD_INFO = (0x22, 0x80000022)
LC_MAIN = 0x80000028


def cstr(buf: bytes, off: int) -> str:
    end = buf.find(b"\0", off)
    return buf[off:end].decode("utf-8", "replace")


class Image32:
    def __init__(self, path: str):
        self.d = open(path, "rb").read()
        d = self.d
        magic, cputype, cpusubtype, filetype, ncmds, _sizeofcmds, flags = struct.unpack_from("<7I", d, 0)
        if magic != MH_MAGIC:
            raise SystemExit(f"not a 32-bit Mach-O: magic 0x{magic:08x}")
        self.cputype, self.cpusubtype, self.filetype = cputype, cpusubtype, filetype
        self.sections: dict[str, tuple[int, int, int]] = {}
        self.segments: list[tuple[str, int, int, int, int]] = []
        self.dylibs: list[str] = []
        self.symtab = None
        self.dysymtab = None
        self.entry = None
        self.rebase = self.bind = self.weak = self.lazy = (0, 0)
        pos = 28
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", d, pos)
            if cmd == LC_SEGMENT:
                segname = cstr(d, pos + 8)[:16]
                vmaddr, vmsize, fileoff, filesize = struct.unpack_from("<4I", d, pos + 24)
                nsects = struct.unpack_from("<I", d, pos + 48)[0]
                self.segments.append((segname, vmaddr, vmsize, fileoff, filesize))
                for s in range(nsects):
                    o = pos + 56 + 68 * s
                    sect = cstr(d, o, )[:16]
                    addr, ssize, off = struct.unpack_from("<3I", d, o + 32)
                    self.sections[sect] = (addr, ssize, off)
            elif cmd == LC_SYMTAB:
                self.symtab = struct.unpack_from("<4I", d, pos + 8)
            elif cmd == 0xB:
                self.dysymtab = struct.unpack_from("<18I", d, pos + 8)
            elif cmd in LC_DYLD_INFO:
                r, rs, b, bs, w, ws, l, ls = struct.unpack_from("<8I", d, pos + 8)
                self.rebase, self.bind, self.weak, self.lazy = (r, rs), (b, bs), (w, ws), (l, ls)
            elif cmd == LC_LOAD_DYLIB:
                self.dylibs.append(cstr(d, pos + struct.unpack_from("<I", d, pos + 8)[0]))
            elif cmd == LC_MAIN:
                self.entry = ("main", struct.unpack_from("<Q", d, pos + 8)[0])
            elif cmd == LC_UNIXTHREAD:
                flavor, count = struct.unpack_from("<II", d, pos + 8)
                if flavor == 1:  # ARM_THREAD_STATE: r0-r12, sp, lr, pc, cpsr (17 words)
                    regs = struct.unpack_from("<17I", d, pos + 16)
                    self.entry = ("unixthread", regs[15])
            pos += size

    def off(self, va: int):
        for _n, vm, vmsz, fo, fsz in self.segments:
            if vm <= va < vm + vmsz and va - vm < fsz:
                return fo + va - vm
        return None

    def u32(self, va: int):
        o = self.off(va)
        return struct.unpack_from("<I", self.d, o)[0] if o is not None else None

    def read(self, va: int, n: int) -> bytes:
        o = self.off(va)
        return self.d[o:o + n] if o is not None else b""

    def sym(self, i: int) -> tuple[str, int, int, int]:
        symoff, nsyms, stroff, strsize = self.symtab
        n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from("<IBBhI", self.d, symoff + 12 * i)
        return cstr(self.d, stroff + n_strx), n_type, n_sect, n_value

    def imports(self) -> list[str]:
        _symoff, nsyms, _stroff, _strsize = self.symtab
        out = []
        if self.dysymtab:
            iundef, nundef = self.dysymtab[4], self.dysymtab[5]
        else:
            iundef, nundef = 0, 0
        for i in range(iundef, iundef + nundef):
            name, n_type, _sect, _v = self.sym(i)
            if name:
                out.append(name)
        if nundef == 0:
            for i in range(nsyms):
                name, n_type, _sect, _v = self.sym(i)
                if (n_type & 0x0E) == 0x0A and name:  # N_UNDF
                    out.append(name)
        return out

    def str_ptr(self, va: int):
        """A section-relative C string pointer field (may reference __cstring or a selref)."""
        o = self.off(va)
        if o is None:
            return None
        raw = struct.unpack_from("<I", self.d, o)[0]
        return cstr(self.d, self.off(raw)) if self.off(raw) is not None else None

    def classes(self) -> "OrderedDict[str, dict]":
        if "__objc_classlist" not in self.sections:
            return OrderedDict()
        addr, size, _off = self.sections["__objc_classlist"]
        out: OrderedDict[str, dict] = OrderedDict()
        for i in range(0, size, 4):
            cls = struct.unpack_from("<I", self.d, self.off(addr) + i)[0] if self.off(addr) is not None else 0
            if not cls:
                continue
            ro_ptr = self.u32(cls + 16) or 0
            ro = ro_ptr & ~3
            name = self.str_ptr(ro + 16)
            if not name:
                continue
            isize = self.u32(ro + 12) or 0
            methods = self.method_list(self.u32(cls + 96) or 0) if False else self.method_list(self.u32(ro + 20) or 0)
            sup = self.u32(cls + 4) or 0
            sup_name = None
            if sup:
                sup_ro = (self.u32(sup + 16) or 0) & ~3
                sup_name = self.str_ptr(sup_ro + 16)
            out[name] = {"isize": isize, "super": sup_name, "methods": methods, "addr": cls}
        return out

    def method_list(self, va: int) -> list[str]:
        if not va or self.off(va) is None:
            return []
        entsize_flags = self.u32(va) or 0
        count = self.u32(va + 4) or 0
        entsize = entsize_flags & 0xFFFC
        if not 8 <= entsize <= 64 or count > 4096:
            return []
        out = []
        base = self.off(va) + 8
        relative = (entsize_flags & 0x80000000) != 0
        for i in range(count):
            e = base + entsize * i
            sel_ptr = struct.unpack_from("<I", self.d, e)[0]
            name = cstr(self.d, self.off(sel_ptr)) if self.off(sel_ptr) is not None else None
            if not name:
                continue
            if relative:
                delta = struct.unpack_from("<i", self.d, e + 4)[0]
                imp = (va + 8 + entsize * i + 4) + delta
                out.append(f"{name} {imp:#x}")
            else:
                imp = struct.unpack_from("<I", self.d, e + 8)[0]
                out.append(f"{name} {imp:#x}")
        return out


def main() -> int:
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    img = Image32(sys.argv[1])
    argc = img.cputype & 0xFFFF
    print(f"cpu {argc} subtype {img.cpusubtype & 0xFF} filetype {img.filetype} entry {img.entry}")
    print(f"rebase {img.rebase} bind {img.bind} weak {img.weak} lazy {img.lazy}")
    print(f"dylibs ({len(img.dylibs)}):")
    for d in img.dylibs:
        print(f"  {d}")
    imports = img.imports()
    print(f"undefined symbols: {len(imports)}")
    groups: Counter[str] = Counter()
    for s in imports:
        if s.startswith("_OBJC_CLASS_$_"):
            groups["objc-class"] += 1
        elif s.startswith("_OBJC_METACLASS_$_"):
            groups["objc-metaclass"] += 1
        elif s.startswith("_OBJC_"):
            groups["objc-other"] += 1
        elif s.startswith("_swift_") or s.startswith("_$s"):
            groups["swift"] += 1
        elif s.startswith("_CF") or s.startswith("__CF"):
            groups["corefoundation"] += 1
        elif s.startswith("_CG"):
            groups["coregraphics"] += 1
        elif s.startswith("_UI"):
            groups["uikit"] += 1
        elif s.startswith("_NS") or s.startswith("_kC") :
            groups["foundation"] += 1
        elif s.startswith("_dispatch"):
            groups["dispatch"] += 1
        elif re.match(r"^_[a-z]", s):
            groups["libc-posix"] += 1
        else:
            groups["other"] += 1
    for k, v in groups.most_common():
        print(f"  {k}: {v}")
    if "--symbols" in sys.argv:
        for s in imports:
            print(s)
    if "--swift" in sys.argv:
        for s in imports:
            if s.startswith("_swift_") or s.startswith("_$s"):
                print(s)
    classes = img.classes()
    print(f"objc classes ({len(classes)}):")
    want = None
    if "--methods" in sys.argv:
        want = re.compile(sys.argv[sys.argv.index("--methods") + 1])
    for name, info in classes.items():
        sup = info["super"] or "?"
        print(f"  {name} : {sup} (size {info['isize']}, {len(info['methods'])} methods)")
        if want and want.search(name):
            for m in info["methods"]:
                print(f"      -{m}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
