#!/usr/bin/env python3
"""Compare the 3DS setup converter's output with little-endian reference
images compiled from the decomp's setup sources, symbol by symbol.
Prints only counts and offsets."""
import struct, subprocess, sys, re, os
from elftools.elf.elffile import ELFFile

maps = {}
inc = open('port/gen/setup_layouts.inc').read()
for m in re.finditer(r'\[(PROPDEF_\w+)\] = "([^"]+)"', inc):
    maps[m.group(1)] = m.group(2)
NAMES = ['PROPDEF_NOTHING','PROPDEF_DOOR','PROPDEF_DOOR_SCALE','PROPDEF_PROP','PROPDEF_KEY','PROPDEF_ALARM','PROPDEF_CCTV','PROPDEF_MAGAZINE','PROPDEF_COLLECTABLE','PROPDEF_GUARD','PROPDEF_MONITOR','PROPDEF_MULTI_MONITOR','PROPDEF_RACK','PROPDEF_AUTOGUN','PROPDEF_LINK','PROPDEF_DEBRIS','PROPDEF_UNK16','PROPDEF_HAT','PROPDEF_GUARD_ATTRIBUTE','PROPDEF_SWITCH','PROPDEF_AMMO','PROPDEF_ARMOUR','PROPDEF_TAG','PROPDEF_OBJECTIVE_START','PROPDEF_OBJECTIVE_END','PROPDEF_OBJECTIVE_DESTROY_OBJECT','PROPDEF_OBJECTIVE_COMPLETE_CONDITION','PROPDEF_OBJECTIVE_FAIL_CONDITION','PROPDEF_OBJECTIVE_COLLECT_OBJECT','PROPDEF_OBJECTIVE_DEPOSIT_OBJECT','PROPDEF_OBJECTIVE_PHOTOGRAPH','PROPDEF_OBJECTIVE_NULL','PROPDEF_OBJECTIVE_ENTER_ROOM','PROPDEF_OBJECTIVE_DEPOSIT_OBJECT_IN_ROOM','PROPDEF_OBJECTIVE_COPY_ITEM','PROPDEF_WATCH_MENU_OBJECTIVE_TEXT','PROPDEF_GAS_RELEASING','PROPDEF_RENAME','PROPDEF_LOCK_DOOR','PROPDEF_VEHICHLE','PROPDEF_AIRCRAFT','PROPDEF_UNK41','PROPDEF_GLASS','PROPDEF_SAFE','PROPDEF_SAFE_ITEM','PROPDEF_TANK','PROPDEF_CAMERAPOS','PROPDEF_TINTED_GLASS','PROPDEF_END']
SIZES = {1:64,2:2,3:32,4:33,5:32,6:0x3b,7:0x21,8:0x22,9:7,10:0x40,11:0x95,12:32,13:0x36,14:3,17:32,18:3,19:4,20:0x2d,21:0x22,22:4,23:4,24:1,25:2,26:2,27:2,28:2,29:2,30:4,31:1,32:4,33:5,34:1,35:4,36:32,37:10,38:4,39:0x2c,40:0x2d,42:32,43:32,44:5,45:0x38,46:7,47:37}

def syms(path):
    e = ELFFile(open(path, 'rb'))
    out = {}
    st = e.get_section_by_name('.symtab')
    for s in st.iter_symbols():
        if s['st_info']['type'] == 'STT_OBJECT' and s['st_size'] > 0:
            out[s.name] = (s['st_value'], s['st_size'])
    return out

def locate(tab, v):
    for n, (a, sz) in tab.items():
        if a <= v < a + sz:
            return (n, v - a)
    return None

def cstr(img, off):
    if off >= len(img): return None
    e = img.find(b'\0', off)
    return img[off:e] if e >= 0 else None

def expected_propdefs(le, base, size):
    """Turn the reference's native int words into the converter's layout."""
    out = bytearray(le[base:base + size])
    p = 0
    while p + 4 <= size:
        t = le[base + p]           # LE int: type is the low byte
        if NAMES[t] == 'PROPDEF_END' if t < len(NAMES) else False:
            w = struct.unpack_from('<I', le, base + p)[0]
            out[p:p+4] = struct.pack('>H', w >> 16)[::-1] + struct.pack('>H', w & 0xffff)
            break
        n = SIZES.get(t, 1)
        m = maps.get(NAMES[t] if t < len(NAMES) else '', '')
        for wi in range(n):
            if p + wi * 4 + 4 > size: break
            w = struct.unpack_from('<I', le, base + p + wi * 4)[0]
            h0 = m[wi*2] if wi*2 < len(m) else '4'
            h1 = m[wi*2+1] if wi*2+1 < len(m) else '4'
            if n == 1 or (h0, h1) == ('2', '1') and wi == 0 or (wi == 0):
                h0, h1 = '2', '1'
            if h0 == '4':
                b = struct.pack('<I', w)
            else:
                hi, lo = w >> 16, w & 0xffff
                b = (struct.pack('<H', hi) if h0 == '2' else struct.pack('>H', hi)) + \
                    (struct.pack('<H', lo) if h1 == '2' else struct.pack('>H', lo))
            out[p + wi*4:p + wi*4 + 4] = b
        p += n * 4
    return out

def main():
    total_bad = 0
    for le_bin in sorted(os.listdir('port/test/le/setup')):
        if not le_bin.endswith('.bin'): continue
        name = le_bin[:-4]
        be_bin = 'build/u/assets/obseg/setup/%s.bin' % name
        out = 'port/test/out/%s.conv' % name
        subprocess.check_call(['port/test/out/host_convert', name, be_bin, out])
        conv = open(out, 'rb').read()
        le = open('port/test/le/setup/%s.bin' % name, 'rb').read()
        bes = syms('build/u/assets/obseg/setup/%s.elf' % name)
        les = syms('port/test/le/setup/%s.elf' % name)
        bad = {}
        hdr = struct.unpack_from('>10I', open(be_bin, 'rb').read(), 0)
        unused = set()
        if hdr[8] == 0: unused.add('padnames')
        if hdr[9] == 0: unused.add('pad3dnames')
        for s, (ba, bsz) in bes.items():
            if s not in les or s in unused: continue
            la, lsz = les[s]
            if lsz != bsz:
                bad[s] = 'size %d vs %d' % (bsz, lsz); continue
            ref = expected_propdefs(le, la, lsz) if s == 'propDefs' else le[la:la+lsz]
            nb = 0; first = None
            for i in range(0, bsz - 3, 4):
                c = conv[ba+i:ba+i+4]; g = bytes(ref[i:i+4])
                if c == g: continue
                cv = struct.unpack('<I', c)[0]; gv = struct.unpack('<I', g)[0]
                lc, lg = locate(bes, cv), locate(les, gv)
                if lc and lc == lg: continue
                sc, sg = cstr(conv, cv), cstr(le, gv)
                if sc is not None and sc == sg and (len(sc) > 0 or (cv and gv)): continue
                nb += 1
                if first is None: first = i
            if nb:
                bad[s] = '%d words differ (first at +0x%x)' % (nb, first)
        total_bad += len(bad)
        print('%-22s symbols compared: %3d  mismatching: %s' % (name, len(set(bes) & set(les)), bad if bad else 'none'))
    return total_bad

if __name__ == '__main__':
    sys.exit(1 if main() else 0)
