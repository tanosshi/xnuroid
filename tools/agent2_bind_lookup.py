import struct, sys

data = open('calc324-bin', 'rb').read()
cm, n = struct.unpack_from('<II', data, 16)
pos = 32
cmds = []
for _ in range(n):
    cmd, sz = struct.unpack_from('<II', data, pos)
    cmds.append((cmd, sz, pos))
    pos += sz

# sections
sects = {}
for cmd, sz, p in cmds:
    if cmd == 0x19:
        nn = struct.unpack_from('<I', data, p + 64)[0]
        so = p + 72
        for s in range(nn):
            sn = data[so:so + 16].rstrip(b'\0').decode()
            sg = data[so + 16:so + 32].rstrip(b'\0').decode()
            addr, size = struct.unpack_from('<QQ', data, so + 32)
            sects[(sg, sn)] = (addr, size)
            so += 80

print('sections of interest:')
for k, v in sects.items():
    if 'got' in k[1] or 'data' in k[0] or 'la_' in k[1]:
        print('  ', k, hex(v[0]), hex(v[1]))

# LC_DYLD_INFO_ONLY bind
di = [p for cmd, sz, p in cmds if cmd == 0x32][0]
bind_off, bind_sz, weak_off, weak_sz, lazy_off, lazy_sz, exp_off, exp_sz = struct.unpack_from('<IIIIIIII', data, di + 8)
print('bind', hex(bind_off), bind_sz, 'lazy', hex(lazy_off), lazy_sz)

# string pool of imported symbols: from symtab/indirect or exports? Use LC_SYMTAB undefined symbols by index.
symtab = [p for cmd, sz, p in cmds if cmd == 0x2][0]
symoff, nsyms, stroff, strsize = struct.unpack_from('<IIII', data, symtab + 8)
syms = []
for i in range(nsyms):
    off = symoff + 16 * i
    n_strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, off)
    end = data.index(b'\0', stroff + n_strx)
    name = data[stroff + n_strx:end].decode(errors='replace')
    syms.append((n_strx, n_type, n_sect, n_desc, n_value, name))

# parse bind opcodes
def parse_bind(buf, lazy):
    out = []
    p = 0
    seg_i = 0
    seg_end_addr = 0
    seg_start_addr = 0
    off = 0
    sym = None
    lib = 0
    typ = 0
    # build segment list
    segs = []
    for cmd, sz, p2 in cmds:
        if cmd == 0x19:
            name = data[p2 + 8:p2 + 24].rstrip(b'\0').decode()
            vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, p2 + 24)
            segs.append((name, vmaddr, vmsize))
    while p < len(buf):
        b = buf[p]; p += 1
        op, arg = b >> 4, b & 0xf
        if op == 0:
            p += arg
        elif op == 1:  # BIND_OPCODE_SET_DYLIB_ORDINAL
            lib = arg
        elif op == 2:  # SET_DYLIB_ORDINAL_ULEB
            v = 0; s = 0
            while True:
                bb = buf[p]; p += 1
                v |= (bb & 0x7f) << s
                if not bb & 0x80: break
                s += 7
            lib = v
        elif op == 3:  # SET_SYMBOL_TRAILING_FLAGS
            e = buf.index(b'\0', p)
            sym = buf[p:e].decode(errors='replace')
            p = e + 1
        elif op == 4:  # SET_TYPE
            typ = arg
        elif op == 5:  # SET_ADDEND
            p += arg  # wrong, uleb
            p -= arg
            v = 0; s = 0
            while True:
                bb = buf[p]; p += 1
                v |= (bb & 0x7f) << s
                if not bb & 0x80: break
                s += 7
        elif op == 6:  # SET_SEGMENT
            seg_i = arg
            seg_start_addr, seg_vmsize = segs[arg][1], segs[arg][2]
            seg_end_addr = seg_start_addr + seg_vmsize
        elif op == 7:  # ADD_OFFSET
            v = 0; s = 0
            while True:
                bb = buf[p]; p += 1
                v |= (bb & 0x7f) << s
                if not bb & 0x80: break
                s += 7
            off += v
        elif op == 8:  # DO_BIND
            addr = seg_start_addr + off
            out.append((addr, sym, typ, lib, lazy))
            off += 8
        elif op == 9:  # DO_BIND_ULEB_TIMES_SKIPPING
            v = 0; s = 0
            while True:
                bb = buf[p]; p += 1
                v |= (bb & 0x7f) << s
                if not bb & 0x80: break
                s += 7
            for _ in range(v):
                addr = seg_start_addr + off
                out.append((addr, sym, typ, lib, lazy))
                off += 8
        elif op == 0xd:  # THREADED / REBASE etc (arm64 fixups chained)
            # sub-opcode
            sub = arg
            v = 0; s = 0
            while True:
                bb = buf[p]; p += 1
                v |= (bb & 0x7f) << s
                if not bb & 0x80: break
                s += 7
            if sub == 1:  # DO_BIND_THREADED_VARIANTS
                addr = seg_start_addr + off
                out.append((addr, sym, typ, lib, lazy))
                off += 8
            elif sub == 2:
                pass
            elif sub == 0:  # THREADED_APPLY
                pass
        else:
            out.append((None, f'OPCODE {hex(op)}/{arg}', typ, lib, lazy))
            break
    return out

buf = data[bind_off:bind_off + bind_sz]
res = parse_bind(buf, False)
print('bind entries:', len(res))
import re
want = [n for _, _, _, _, _, n in syms if 'Locale' in n or 'Purchases' in n or 'configure' in n.lower()]
addr_by_sym = {}
for addr, sym, typ, lib, lazy in res:
    if sym:
        addr_by_sym.setdefault(sym, []).append(addr)
for w in want:
    if w in addr_by_sym:
        print('GOT', hex(addr_by_sym[w][0]), w)
