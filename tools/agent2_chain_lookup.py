import struct, sys

data = open('calc324-bin', 'rb').read()
cm, n = struct.unpack_from('<II', data, 16)
pos = 32
cmds = []
for _ in range(n):
    cmd, sz = struct.unpack_from('<II', data, pos)
    cmds.append((cmd, sz, pos))
    pos += sz

segs = []
for cmd, sz, p in cmds:
    if cmd == 0x19:
        name = data[p + 8:p + 24].rstrip(b'\0').decode()
        vmaddr, vmsize, fileoff, filesize = struct.unpack_from('<QQQQ', data, p + 24)
        segs.append((name, vmaddr, vmsize, fileoff, filesize))

cf = [p for cmd, sz, p in cmds if cmd == 0x80000034][0]
dataoff, datasize = struct.unpack_from('<II', data, cf + 8)
h = dataoff
hdr = struct.unpack_from('<IIIIIII', data, h)
IMPORTS_OFFSET = hdr[2]
SYMBOLS_OFFSET = hdr[3]
IMPORTS_COUNT = hdr[4]
IMPORTS_FORMAT = hdr[5]
STARTS_OFFSET = hdr[1]
print('v', hdr[0], 'starts@', STARTS_OFFSET, 'sym@', SYMBOLS_OFFSET, 'imports@', IMPORTS_OFFSET, 'n', IMPORTS_COUNT, 'fmt', IMPORTS_FORMAT)

import_size = {1: 4, 2: 8, 3: 16}[IMPORTS_FORMAT]
names = []
for i in range(IMPORTS_COUNT):
    imp = h + IMPORTS_OFFSET + i * import_size
    name_off = struct.unpack_from('<I', data, imp)[0] >> 9
    start = h + SYMBOLS_OFFSET + name_off
    end = data.index(b'\0', start)
    names.append(data[start:end].decode(errors='replace'))

starts = h + STARTS_OFFSET
seg_count = struct.unpack_from('<I', data, starts)[0]
addr_by_import = {}
for i in range(seg_count):
    info_off = struct.unpack_from('<I', data, starts + 4 + 4 * i)[0]
    if not info_off:
        continue
    sis = starts + info_off
    page_size, pointer_format = struct.unpack_from('<HH', data, sis + 4)
    segment_offset = struct.unpack_from('<Q', data, sis + 8)[0]
    page_count = struct.unpack_from('<H', data, sis + 20)[0]
    seg = segs[i]
    print('seg', seg[0], 'fmt', pointer_format, 'pages', page_count)
    stride = 8 if pointer_format in (1, 9, 12) else 4
    for pg in range(page_count):
        poff = struct.unpack_from('<H', data, sis + 22 + 2 * pg)[0]
        if poff == 0 or poff == 0xFFFF:
            continue
        off = pg * page_size + poff
        while True:
            if off + 8 > seg[2]:
                break
            fo = seg[3] + off
            if fo + 8 > len(data):
                break
            v = struct.unpack_from('<Q', data, fo)[0]
            if pointer_format in (2, 6):
                is_bind = (v >> 63) & 1
                nxt = (v >> 51) & 0x7ff
                if is_bind:
                    ordinal = v & 0xffffff
                    addr_by_import.setdefault(ordinal, []).append(off)
            elif pointer_format == 12:
                is_bind = (v >> 54) & 1
                nxt = (v >> 43) & 0x7ff
                if is_bind:
                    ordinal = v & 0xffffff
                    addr_by_import.setdefault(ordinal, []).append(off)
            else:
                is_bind = (v >> 62) & 1
                nxt = (v >> 51) & 0x7ff
                if is_bind:
                    ordinal = v & 0xffff
                    addr_by_import.setdefault(ordinal, []).append(off)
            if nxt == 0:
                break
            off += nxt * stride

print('bound slots:', sum(len(v) for v in addr_by_import.values()))
want = [i for i, nm in enumerate(names) if '6LocaleV' in nm]
for i in want:
    got = addr_by_import.get(i, [])
    if got:
        print('SLOT(off=%#x)' % got[0], names[i])
