#!/usr/bin/env python3
"""Run the 3DS model converter on every model file from the N64 build and
compare it, symbol by symbol, with little-endian references compiled from the
decomp's Model.c sources (port/test/build_le_assets.sh). Prints counts only."""
import glob, os, re, struct, subprocess, sys, collections
sys.path.insert(0, os.path.dirname(__file__))
from compare_setups import syms, locate

def headers():
    for kind, pre in (('chr', 'C'), ('prop', 'P'), ('gun', 'G')):
        for d in glob.glob('assets/obseg/%s/*/' % kind):
            for f in glob.glob(d + '*.inc.c'):
                if 'eader' not in f: continue
                m = re.search(r'^\s*MODELFILEHEADER\(\s*(\w+)\s*,(.*)\)\s*$', open(f).read(), re.M)
                if not m: continue
                a = [x.strip() for x in re.sub(r'\([^()]*\)', '', m.group(2)).split(',')]
                yield kind, pre + m.group(1) + 'Z', int(a[3], 0), int(a[7], 0)

def main():
    stats = collections.Counter(); bad_models = []
    for kind, name, ns, nt in sorted(headers()):
        be_bin = 'build/u/assets/obseg/%s/%s.bin' % (kind, name)
        le_bin = 'port/test/le/%s/%s.bin' % (kind, name)
        if not (os.path.exists(be_bin) and os.path.exists(le_bin)):
            stats['skipped'] += 1; continue
        out = 'port/test/out/%s.conv' % name
        subprocess.check_call(['port/test/out/host_convert', 'model', be_bin, out, str(ns), str(nt)])
        conv = open(out, 'rb').read(); le = open(le_bin, 'rb').read()
        bes = syms(be_bin[:-4] + '.elf'); les = syms(le_bin[:-4] + '.elf')
        bad = {}
        for s, (ba, bsz) in bes.items():
            if s not in les: stats['symbol only in N64 build'] += 1; continue
            # Unreferenced leftovers or embedded textures (kept in N64 byte
            # order on purpose); the sources declare them as u32 words.
            if s.startswith('PADDING'): stats['padding blocks skipped'] += 1; continue
            la, lsz = les[s]
            if abs(lsz - bsz) > 1: bad[s] = 'size'; continue
            bsz = lsz = min(bsz, lsz)   # IDO reports ModelNode symbols one byte short
            ba -= 0x05000000 if ba >= 0x05000000 else 0
            nb = 0
            for i in range(0, bsz - 3, 4):
                c = conv[ba+i:ba+i+4]; g = le[la+i:la+i+4]
                if c == g: continue
                cv = struct.unpack('<I', c)[0]; gv = struct.unpack('<I', g)[0]
                lc, lg = locate(bes, cv), locate(les, gv)
                if lc and lc == lg: continue
                # Source writes a node pointer as two s16 halves; the game reads
                # one pointer (collision vertex LinkedTo / related node).
                if lc and g == c[2:4] + c[0:2]: continue
                nb += 1
            if bsz % 4:   # trailing bytes
                if conv[ba+bsz-bsz%4:ba+bsz] != le[la+lsz-lsz%4:la+lsz]: nb += 1
            if nb: bad[s] = nb
        stats['models'] += 1
        stats['symbols'] += len(set(bes) & set(les))
        if bad:
            bad_models.append((name, bad))
    print(dict(stats))
    print('models with differences:', len(bad_models))
    kinds = collections.Counter()
    for name, bad in bad_models:
        for s in bad: kinds[re.sub(r'_?0x[0-9a-f]+|\d+', '#', s)] += 1
    print('differing symbol kinds:', kinds.most_common(15))
    for name, bad in bad_models[:5]:
        print(' ', name, list(bad.items())[:4])
    return len(bad_models)

if __name__ == '__main__':
    sys.exit(1 if main() else 0)
