"""A32 decoder over dynarmic's ported tables (arm_table.py), with dynarmic's matching order:
- ARM (arm.h): stable sort by the number of fixed bits, most specific first.
- VFP (vfp.h): file order, split into the patterns fixed to cond 0b1111 (tried for unconditional words) and the rest.
- ASIMD (asimd.h): five names first and eight names last, the middle stable-sorted by fixed bits.
decode_any tries VFP, then ASIMD, then ARM, as dynarmic's translate_arm.cpp does. Standard library only: this runs in
the phone's Prepare."""
from typing import NamedTuple

from .arm_table import ARM, VFP, ASIMD


class Insn(NamedTuple):
    name: str          # dynarmic's handler name, e.g. 'arm_ADD_reg'
    fields: dict       # pattern letter -> value


def _mask_expect(pattern):
    mask = expect = 0
    for i, ch in enumerate(pattern):
        bit = 1 << (31 - i)
        if ch in '01':
            mask |= bit
            if ch == '1': expect |= bit
    return mask, expect


def _letters(pattern):
    """{letter: [bit positions, most significant first]}"""
    out = {}
    for i, ch in enumerate(pattern):
        if ch not in '01-': out.setdefault(ch, []).append(31 - i)
    return out


def extract(pattern, word, letter):
    """The value of one field letter of a word under a pattern (bits most significant first)"""
    v = 0
    for b in _letters(pattern)[letter]: v = v << 1 | (word >> b & 1)
    return v


def _runs(bits):
    """a letter's bit numbers, high to low, as runs of neighbours: (lowest bit, width, its mask)"""
    out = []
    for b in bits:
        if out and out[-1][0] == b + 1: low, width, _ = out.pop(); out.append((b, width + 1, (2 << width) - 1))
        else: out.append((b, 1, 1))
    return out


class _Matcher:
    __slots__ = ('fn', 'name', 'mask', 'expect', 'letters')

    def __init__(self, row):
        self.fn, self.name, pattern = row[0], row[1], row[2]
        self.mask, self.expect = _mask_expect(pattern)
        self.letters = {ch: _runs(bits) for ch, bits in _letters(pattern).items()}

    def fields(self, word):
        out = {}
        for ch, runs in self.letters.items():
            v = 0
            for low, width, ones in runs: v = v << width | word >> low & ones
            out[ch] = v
        return out


def _fixed(m): return bin(m.mask).count('1')


# dynarmic leaves SHA-1 undefined; the console's cores have it
_SHA1 = [(f'v8_SHA1{n}', f'SHA1{n}', p, 'v8') for n, p in (
    ('C', '111100100D00nnnndddd1100NQM0mmmm'), ('P', '111100100D01nnnndddd1100NQM0mmmm'), ('M', '111100100D10nnnndddd1100NQM0mmmm'),
    ('SU0', '111100100D11nnnndddd1100NQM0mmmm'), ('H', '111100111D11zz01dddd001011M0mmmm'), ('SU1', '111100111D11zz10dddd001110M0mmmm'))]
# dynarmic's lists leave these out as well; every ARMv7 core has them
_NEON = [(f'asimd_{fn}', name, p, 'ASIMD') for fn, name, p in (
    ('VADDHN', 'VADDHN/VRADDHN', '1111001U1Dzznnnndddd0100N0M0mmmm'), ('VSUBHN', 'VSUBHN/VRSUBHN', '1111001U1Dzznnnndddd0110N0M0mmmm'),
    ('VQDMULL', 'VQDMULL', '111100101Dzznnnndddd1101N0M0mmmm'), ('VQDMLAL', 'VQDMLAL/VQDMLSL', '111100101Dzznnnndddd10o1N0M0mmmm'),
    ('VQDMLAL_scalar', 'VQDMLAL/VQDMLSL (scalar)', '111100101Dzznnnndddd0o11N1M0mmmm'), ('VQRSHL', 'VQRSHL', '1111001U0Dzznnnndddd0101NQM1mmmm'))]
_PLI = [('arm_PLI_imm', 'PLI (imm)', '11110100u101nnnn1111iiiiiiiiiiii', 'v7'), ('arm_PLI_reg', 'PLI (reg)', '11110110u101nnnn1111iiiiitt0mmmm', 'v7')]
_ARM = sorted((_Matcher(r) for r in _PLI + ARM), key=lambda m: -_fixed(m))   # sorted() is stable
_vfp = [_Matcher(r) for r in VFP]
_VFP_UNCOND = [m for m in _vfp if m.mask & 0xF0000000 == 0xF0000000]
_VFP_COND = [m for m in _vfp if m.mask & 0xF0000000 != 0xF0000000]
_FIRST = {'VBIC, VMOV, VMVN, VORR (immediate)', 'VEXT', 'VTBL', 'VTBX', 'VDUP (scalar)'}
_LAST = {'VMLA (scalar)', 'VMLAL (scalar)', 'VQDMLAL/VQDMLSL (scalar)', 'VMUL (scalar)', 'VMULL (scalar)', 'VQDMULL (scalar)',
         'VQDMULH (scalar)', 'VQRDMULH (scalar)'}
_asimd = [_Matcher(r) for r in _SHA1 + _NEON + ASIMD]
_ASIMD = ([m for m in _asimd if m.name in _FIRST]
          + sorted((m for m in _asimd if m.name not in _FIRST and m.name not in _LAST), key=lambda m: -_fixed(m))
          + [m for m in _asimd if m.name in _LAST])

# ARM: dynarmic indexes candidates by bits 27:20 and 7:4 (ToFastLookupIndexArm); the same buckets here keep the per-word scan short
def _arm_index(w): return (w >> 4) & 0x00F | (w >> 16) & 0xFF0


_ARM_BUCKETS = [[m for m in _ARM if i & _arm_index(m.mask) == _arm_index(m.expect)] for i in range(0x1000)]


def _first(matchers, word):
    for m in matchers:
        if word & m.mask == m.expect: return Insn(m.fn, m.fields(word))
    return None


def decode(word, table=ARM):
    """Decode one word against one of the tables ARM, VFP, ASIMD (the lists of arm_table.py); None when nothing matches"""
    if table is ARM:
        i = _first(_ARM_BUCKETS[_arm_index(word)], word)
        return None if i and word >> 28 == 0xF and 'c' in i.fields else i   # cond 0b1111 is not a condition: an unconditional word
    if table is VFP: return _first(_VFP_UNCOND if word & 0xF0000000 == 0xF0000000 else _VFP_COND, word)
    if table is ASIMD: return _first(_ASIMD, word)
    raise ValueError('table must be arm_table.ARM, VFP or ASIMD')


def _candidates(key):
    """the matchers of decode_any's three tables, in its order, that a word can match by the bits of _arm_index (key's low 12) and by whether its top four are all set (bit 12)"""
    i, uncond = key & 0xFFF, key >> 12; arm = set(_ARM_BUCKETS[i])
    fits = lambda m: i & _arm_index(m.mask) == _arm_index(m.expect) and (m.mask & ~m.expect & 0xF0000000 == 0 if uncond else m.mask & m.expect & 0xF0000000 != 0xF0000000)
    return [(m, m in arm) for m in (_VFP_UNCOND if uncond else _VFP_COND) + _ASIMD + _ARM_BUCKETS[i] if fits(m)]


_ANY = {}   # _candidates of the keys met so far: a module meets a few thousand of the 8,192


def decode_any(word):
    """dynarmic's order for an ARM-mode word: VFP, then ASIMD, then ARM; the same answer as decode() on each in turn"""
    key = (word >> 4) & 0x00F | (word >> 16) & 0xFF0 | (0x1000 if word >= 0xF0000000 else 0)
    ms = _ANY.get(key)
    if ms is None: ms = _ANY[key] = _candidates(key)
    for m, arm in ms:
        if word & m.mask == m.expect:
            if arm and key >> 12 and 'c' in m.letters: return None   # as in decode(): cond 0b1111 is not a condition (in the other tables c is a data bit)
            return Insn(m.fn, m.fields(word))
    return None
