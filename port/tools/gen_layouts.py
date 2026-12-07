#!/usr/bin/env python3
"""Read struct layouts from the debug info of port/obj_tools/layout_types.o
and print, per struct, a map of how each halfword must be byte-swapped:
  '4' part of a 32-bit field, '2' a 16-bit field, '1' bytes, '?' conflict,
  'b' bit-field (needs hand handling), '.' padding.
Usage: gen_layouts.py <obj> [--c]   (--c writes C tables to port/gen/)."""
import sys
from elftools.elf.elffile import ELFFile

def strip(die):
    while die.tag in ('DW_TAG_typedef', 'DW_TAG_const_type', 'DW_TAG_volatile_type'):
        die = die.get_DIE_from_attribute('DW_AT_type')
    return die

def size_of(die):
    die = strip(die)
    if 'DW_AT_byte_size' in die.attributes:
        return die.attributes['DW_AT_byte_size'].value
    if die.tag == 'DW_TAG_array_type':
        n = 1
        for c in die.iter_children():
            if c.tag == 'DW_TAG_subrange_type':
                if 'DW_AT_upper_bound' in c.attributes:
                    n *= c.attributes['DW_AT_upper_bound'].value + 1
                elif 'DW_AT_count' in c.attributes:
                    n *= c.attributes['DW_AT_count'].value
                else:
                    n = 0
        return n * size_of(die.get_DIE_from_attribute('DW_AT_type'))
    raise Exception('no size for ' + die.tag)

def leaves(die, base, out, path):
    """Append (offset, size, kind, path) for each scalar in the type."""
    die = strip(die)
    t = die.tag
    if t in ('DW_TAG_base_type', 'DW_TAG_pointer_type', 'DW_TAG_enumeration_type'):
        out.append((base, size_of(die), 'n', path))
    elif t == 'DW_TAG_array_type':
        et = die.get_DIE_from_attribute('DW_AT_type')
        es = size_of(et); n = size_of(die) // es if es else 0
        for i in range(n):
            leaves(et, base + i * es, out, path + '[%d]' % i)
    elif t in ('DW_TAG_structure_type', 'DW_TAG_union_type'):
        for m in die.iter_children():
            if m.tag != 'DW_TAG_member':
                continue
            off = m.attributes['DW_AT_data_member_location'].value if 'DW_AT_data_member_location' in m.attributes else 0
            name = m.attributes['DW_AT_name'].value.decode() if 'DW_AT_name' in m.attributes else '?'
            if 'DW_AT_bit_size' in m.attributes or 'DW_AT_data_bit_offset' in m.attributes:
                bs = m.attributes['DW_AT_bit_size'].value
                bo = m.attributes['DW_AT_data_bit_offset'].value if 'DW_AT_data_bit_offset' in m.attributes else off * 8
                out.append((base + bo // 8, max(1, (bs + 7) // 8), 'b', path + '.' + name))
                continue
            leaves(m.get_DIE_from_attribute('DW_AT_type'), base + off, out, path + '.' + name)
    else:
        raise Exception('unhandled ' + t)

def halfmap(die):
    size = size_of(die)
    lv = []
    leaves(die, 0, lv, '')
    m = ['.'] * ((size + 1) // 2)
    notes = []
    for off, sz, kind, path in lv:
        if kind == 'b':
            c = 'b'
        elif sz == 4 or sz == 8:
            c = '4'
        elif sz == 2:
            c = '2'
        else:
            c = '1'
        for h in range(off // 2, (off + sz + 1) // 2):
            if m[h] in ('.', c) or (m[h] == '1' and c == '1'):
                m[h] = c
            else:
                if m[h] != '?':
                    notes.append('conflict at 0x%x: %s (%s vs %s)' % (h * 2, path, m[h], c))
                m[h] = '?'
        if kind == 'b':
            notes.append('bit-field %s at 0x%x' % (path, off))
    return size, ''.join(m), notes

def main():
    f = ELFFile(open(sys.argv[1], 'rb'))
    res = {}
    enums = {}
    for cu in f.get_dwarf_info().iter_CUs():
        for die in cu.iter_DIEs():
            if die.tag == 'DW_TAG_variable' and 'DW_AT_name' in die.attributes:
                name = die.attributes['DW_AT_name'].value.decode()
                if not name.startswith(('v_', 'vs_')):
                    continue
                ty = die.get_DIE_from_attribute('DW_AT_type')
                if name == 'v_propdef_type':
                    for e in strip(ty).iter_children():
                        enums[e.attributes['DW_AT_name'].value.decode()] = e.attributes['DW_AT_const_value'].value
                    continue
                res[name.split('_', 1)[1]] = halfmap(ty)
    return res, enums

if __name__ == '__main__':
    res, enums = main()
    for k, (size, m, notes) in res.items():
        print('%-24s %4d  %s' % (k, size, m))
        for n in notes:
            print('      ', n)
    print(enums)

# ---------------------------------------------------------------------------
# C table output for the stage-setup converter (port/gen/setup_layouts.inc).

PROPDEF_STRUCT = {
    'PROPDEF_DOOR': 'DoorRecord', 'PROPDEF_DOOR_SCALE': 'GlobalDoorScaleRecord',
    'PROPDEF_PROP': 'ObjectRecord', 'PROPDEF_KEY': 'KeyRecord', 'PROPDEF_ALARM': 'ObjectRecord',
    'PROPDEF_CCTV': 'CCTVRecord', 'PROPDEF_MAGAZINE': 'ObjectRecord', 'PROPDEF_COLLECTABLE': 'WeaponObjRecord',
    'PROPDEF_GUARD': 'GuardRecord', 'PROPDEF_MONITOR': 'MonitorObjRecord',
    'PROPDEF_MULTI_MONITOR': 'MultiMonitorObjRecord', 'PROPDEF_RACK': 'ObjectRecord',
    'PROPDEF_AUTOGUN': 'AutogunRecord', 'PROPDEF_LINK': 'LinkRecord', 'PROPDEF_HAT': 'ObjectRecord',
    'PROPDEF_GUARD_ATTRIBUTE': 'GuardAttributeRecord', 'PROPDEF_SWITCH': 'LinkRecord',
    'PROPDEF_AMMO': 'MultiAmmoCrateRecord', 'PROPDEF_ARMOUR': 'BodyArmourRecord',
    'PROPDEF_TAG': 'TagObjectRecord', 'PROPDEF_OBJECTIVE_START': 'objective_entry',
    'PROPDEF_OBJECTIVE_PHOTOGRAPH': 'criteria_picture', 'PROPDEF_OBJECTIVE_ENTER_ROOM': 'criteria_roomentered',
    'PROPDEF_OBJECTIVE_DEPOSIT_OBJECT_IN_ROOM': 'criteria_deposit',
    'PROPDEF_WATCH_MENU_OBJECTIVE_TEXT': 'setup_objective_text', 'PROPDEF_GAS_RELEASING': 'ObjectRecord',
    'PROPDEF_RENAME': 'RenameObjectRecord', 'PROPDEF_LOCK_DOOR': 'LockDoorRecord',
    'PROPDEF_VEHICHLE': 'VehichleRecord', 'PROPDEF_AIRCRAFT': 'AircraftRecord', 'PROPDEF_GLASS': 'ObjectRecord',
    'PROPDEF_SAFE': 'ObjectRecord', 'PROPDEF_SAFE_ITEM': 'SafeObjectRecord', 'PROPDEF_TANK': 'TankRecord',
    'PROPDEF_CAMERAPOS': 'CutsceneRecord', 'PROPDEF_TINTED_GLASS': 'TintedGlassRecord',
}
INTRO_STRUCT = ['SetupIntroSpawn', 'SetupIntroItem', 'SetupIntroAmmo', 'SetupIntroSwirl',
                'SetupIntroAnim', 'SetupIntroCuff', 'SetupIntroCamera', 'SetupIntroWatch',
                'SetupIntroCredits', 'SetupIntroEmpty']

def resolve(m):
    """Conflicts left: colour unions (bytes in files) and fixed-point unions
    (32-bit words; their bit-fields are reordered for little-endian)."""
    out = list(m)
    for i, c in enumerate(out):
        if c == 'b':
            out[i] = '4'
    # A '?' halfword: colour (rgba bytes vs word) -> bytes; anything else -> word.
    return ''.join(out)

def write_c(res, enums, colour_bytes):
    lines = ['/* generated by port/tools/gen_layouts.py: halfword swap maps.',
             "   '4' = part of a 32-bit field, '2' = 16-bit field, '1' = bytes. */"]
    lines.append('static const char *const s_propdefMaps[PROPDEF_MAX] = {')
    for name, val in sorted(enums.items(), key=lambda kv: kv[1]):
        if name in ('PROPDEF_MAX',):
            continue
        st = PROPDEF_STRUCT.get(name)
        if st is None:
            continue
        size, m, notes = res[st]
        m = list(resolve(m))
        for h in colour_bytes.get(st, []):
            m[h] = '1'
        m = ['?' if c == '?' else c for c in m]
        m[0], m[1] = '2', '1'      # word 0 is always the prop header
        if '?' in m:
            raise SystemExit('unresolved conflict in %s: %s' % (st, ''.join(m)))
        lines.append('    [%s] = "%s",' % (name, ''.join(m)))
    lines.append('};')
    lines.append('static const char *const s_introMaps[] = {')
    for st in INTRO_STRUCT:
        size, m, notes = res[st]
        m = resolve(m).replace('?', '4')
        lines.append('    "%s", /* %s */' % (m, st))
    lines.append('};')
    open('port/gen/setup_layouts.inc', 'w').write('\n'.join(lines) + '\n')

if __name__ == '__main__' and '--c' in sys.argv:
    res, enums = main()
    colour = {}
    for st, (size, m, notes) in res.items():
        hs = []
        for n in notes:
            if ('shadecol' in n or 'nextcol' in n) and n.startswith('conflict at 0x'):
                hs.append(int(n.split()[2].rstrip(':'), 16) // 2)
        colour[st] = hs
    # KeyRecord's keyflags union is a 32-bit word (keyID is read as its top byte).
    for h in range(0x80 // 2, 0x84 // 2):
        pass
    k = res['KeyRecord']
    km = list(k[1]); km[0x80 // 2] = km[0x82 // 2] = '4'; res['KeyRecord'] = (k[0], ''.join(km), k[2])
    write_c(res, enums, colour)
    print('wrote port/gen/setup_layouts.inc')
