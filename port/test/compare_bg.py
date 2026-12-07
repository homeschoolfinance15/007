#!/usr/bin/env python3
"""Run the bg header-section converter on every level file and compare with
little-endian references compiled from the decomp's bg sources, symbol by
symbol. Compressed room blobs are skipped (they stay bytes; rooms are
converted after decompression). Prints counts only."""
import glob, os, re, struct, subprocess, sys, collections
sys.path.insert(0, os.path.dirname(__file__))
from compare_setups import syms, locate

SKIP = re.compile(r'^(point_table_binary|pri_mapping_binary|sec_mapping_binary)')
bad_total = 0; stats = collections.Counter()
for be_bin in sorted(glob.glob('build/u/assets/obseg/bg/*.bin')):
    name = os.path.basename(be_bin)[:-4]
    le_bin = 'port/test/le/bg/%s.bin' % name
    if not os.path.exists(le_bin): stats['no reference'] += 1; continue
    out = 'port/test/out/%s.conv' % name
    subprocess.check_call(['port/test/out/host_convert', 'bg', be_bin, out])
    conv = open(out, 'rb').read(); le = open(le_bin, 'rb').read()
    bes = syms(be_bin[:-4] + '.elf'); les = syms(le_bin[:-4] + '.elf')
    bad = {}
    # Portals the portal table points at (others are never read by the game).
    h2 = (struct.unpack_from('<I', conv, 8)[0] + 0xF1000000) & 0xffffffff
    used = set(); o = h2
    while o + 8 <= len(conv) and struct.unpack_from('<I', conv, o)[0]:
        used.add((struct.unpack_from('<I', conv, o)[0] + 0xF1000000) & 0xffffffff); o += 8
    for s, (ba, bsz) in bes.items():
        if s.startswith('portal_') and (ba & 0xffffff) not in used:
            stats['unreferenced portals skipped'] += 1; continue
        if SKIP.match(s): continue
        if s.startswith('portal_unused'): stats['unused portals skipped'] += 1; continue
        if s not in les: stats['only in N64 build'] += 1; continue
        la, lsz = les[s]
        n = min(bsz, lsz); ba &= 0xffffff
        nb = 0
        for i in range(0, n - 3, 4):
            c = conv[ba+i:ba+i+4]; g = le[la+i:la+i+4]
            if c == g: continue
            cv = struct.unpack('<I', c)[0]; gv = struct.unpack('<I', g)[0]
            lc, lg = locate(bes, cv), locate(les, gv)
            if lc and lc == lg: continue
            # Visibility commands start with a type byte the game reads as
            # bytes; the source declares the entries as u32 words.
            if s == 'global_visibility_commands' and i % 8 == 0 and c[0] == g[3]: continue
            nb += 1
        stats['symbols'] += 1
        if nb: bad[s] = nb
    stats['files'] += 1
    if bad:
        bad_total += 1
        print(name, dict(list(bad.items())[:6]))
print(dict(stats), 'files with differences:', bad_total)
sys.exit(1 if bad_total else 0)
