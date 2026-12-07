#!/usr/bin/env python3
"""Check the stand-tile converter: decode every tile of every stan file from
the N64 build (big-endian) and from the converter's output (little-endian
rules) and compare the values. Prints counts only."""
import glob, struct, subprocess, sys
SIZES = [0x20,0x20,0x20,0x20,0x28,0x30,0x38,0x40,0x48,0x50,0x58,0,0,0,0,0]

def tiles(d, le):
    E = '<' if le else '>'
    off = 4; rooms = []
    while off + 4 <= len(d):
        v = struct.unpack_from(E + 'I', d, off)[0]; off += 4
        rooms.append(v)
        if v == 0: break
    out = []
    while off + 8 <= len(d):
        if struct.unpack_from('<I', d, off)[0] == 0: break
        if le:
            tid = d[off] | d[off+1] << 8 | d[off+2] << 16
        else:
            tid = d[off] << 16 | d[off+1] << 8 | d[off+2]
        room = d[off+3]
        mid, tail = struct.unpack_from(E + 'HH', d, off + 4)
        sz = SIZES[(tail >> 12) & 0xf]
        if sz == 0: return rooms, out, 'bad size'
        pts = struct.unpack_from(E + '%dH' % ((sz - 8) // 2), d, off + 8)
        out.append((tid, room, mid, tail, pts)); off += sz
    return rooms, out, None

bad = 0; n = 0; total = 0
for be in sorted(glob.glob('build/u/assets/obseg/stan/*.bin')):
    name = be.split('/')[-1][:-4]
    out = 'port/test/out/%s.conv' % name
    subprocess.check_call(['port/test/out/host_convert', name, be, out])
    a = tiles(open(be, 'rb').read(), False); b = tiles(open(out, 'rb').read(), True)
    n += 1; total += len(a[1])
    if a != b or a[2]:
        bad += 1; print('MISMATCH', name, len(a[1]), len(b[1]), a[2], b[2])
print('%d stan files, %d tiles, %d mismatching files' % (n, total, bad))
sys.exit(1 if bad else 0)
