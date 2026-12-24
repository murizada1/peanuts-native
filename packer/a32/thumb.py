"""Thumb-2 code: a walk over a function (walk) and its translation (translate_thumb). Each Thumb instruction becomes the A32 word or words that do the
same, which the A32 emitters translate, or, for an operand no A32 word can hold (an immediate, a scaled halfword address), an emitter's name with its
fields; branches, table jumps and orn have none and are emitted here. A form this file does not know raises Unknown, and the function it was met in is
then left out (discover.py; Exit.THUMB at run time names it).
A translated Thumb address (a halfword address with bit 0 set) is found at run time through the module's dense table: the entry of its word, with
bit 31 set (THUMB_ENTRY). Only function starts and return addresses are ever looked up; when one word holds two, its entry is a stub that tells
them apart by bit 1 of the address (Block.pairs). Standard library only: this runs in the phone's Prepare."""
import struct
from typing import NamedTuple

from . import a64 as A
from .decode import Insn, decode_any
from .ctx import Exit
from .emit_dp import pc_write, set_nz
from .regmap import W15, W16, W17
from .translate import EMITTERS, LATER, T, _Out

AL = 14
THUMB_ENTRY = 1 << 31
WALK_MAX = 1 << 16   # instructions: a walk that long is not a library routine but data


class Unknown(Exception):
    pass


class Ins(NamedTuple):
    addr: int
    size: int
    cond: int          # the condition its IT block gives it, else AL
    kind: str          # arm, orn, ornimm, ex, svc, udf, bkpt, it, b, bl, blx, bxr, bxpc, blxr, cbz, tb
    arg: tuple         # arm: ((an A32 word or (emitter, fields), the pc A32 code would have there), ...)


def _sext(v, bits): return v - (1 << bits) if v >> (bits - 1) & 1 else v


def _imm(v):
    """an A32 data-processing immediate's 12 bits for the value v, or None"""
    for r in range(16):
        x = (v << 2 * r | v >> (32 - 2 * r)) & 0xFFFFFFFF if r else v
        if x < 256: return r << 8 | x
    return None


def _expand(i12):
    """ThumbExpandImm: (value, whether the logical forms with S take their carry from bit 31)"""
    b = i12 & 0xFF
    if i12 >> 10 == 0:
        return (b, b << 16 | b, b << 24 | b << 8, b * 0x01010101)[i12 >> 8 & 3], False
    v, r = 0x80 | i12 & 0x7F, i12 >> 7
    return (v >> r | v << (32 - r)) & 0xFFFFFFFF, True


E = 0xE0000000
DP = {'AND': 0, 'EOR': 1, 'SUB': 2, 'RSB': 3, 'ADD': 4, 'ADC': 5, 'SBC': 6, 'RSC': 7, 'TST': 8, 'TEQ': 9, 'CMP': 10, 'CMN': 11, 'ORR': 12, 'MOV': 13, 'BIC': 14, 'MVN': 15}


def _dp(op, s, d, n, operand):   # operand: the low 12 bits, with bit 25 for an immediate
    return E | DP[op] << 21 | s << 20 | n << 16 | d << 12 | operand


def _reg(m, kind=0, amount=0): return amount << 7 | kind << 5 | m


def _dpi(op, s, d, n, v, carry=False):
    """data processing with the immediate v: an A32 word, or the emitter with v as it is where A32 cannot encode it, or where the carry a logical form
    with S sets (bit 31 of v, with carry) or keeps would come out otherwise"""
    x = _imm(v)
    if x is not None and (not s or op in ('ADD', 'SUB', 'RSB', 'ADC', 'SBC', 'CMP', 'CMN') or carry == bool(x >> 8)): return _dp(op, s, d, n, 1 << 25 | x)
    return f'arm_{op}_imm', {'c': AL, 'S': s, 'd': d, 'n': n, 'v': v, 'r': 16 if carry else 0}   # r 16: turned all the way round, the carry is its bit 31


def _i(v):
    x = _imm(v)
    if x is None: raise Unknown(f'immediate {v:#x}')
    return 1 << 25 | x


def _mem(load, byte, t, n, off=None, m=None, shift=0, p=1, u=1, w=0):   # LDR / STR (B)
    low = 1 << 25 | shift << 7 | m if m is not None else off
    return E | 1 << 26 | p << 24 | u << 23 | byte << 22 | w << 21 | load << 20 | n << 16 | t << 12 | low


def _memx(op, load, t, n, off=None, m=None, p=1, u=1, w=0, shift=0):   # op: 1 H, 2 SB, 3 SH
    if shift or (off or 0) > 255:   # past A32's forms: the emitter takes any
        name = {(1, 1): 'LDRH', (1, 0): 'STRH', (2, 1): 'LDRSB', (3, 1): 'LDRSH'}[op, load]
        f = {'c': AL, 'p': p, 'u': u, 'w': w, 'n': n, 't': t}
        return (f'arm_{name}_reg', {**f, 'm': m, 'lsl': shift}) if m is not None else (f'arm_{name}_imm', {**f, 'v': off})
    low = m if m is not None else 1 << 22 | (off >> 4) << 8 | off & 15
    return E | p << 24 | u << 23 | w << 21 | load << 20 | n << 16 | t << 12 | 0x90 | op << 5 | low


def _wide_op(op, s, d, n):
    """the modified-immediate / shifted-register op field -> (A32 op, s, d, n); None for orn"""
    name = {0: 'AND', 1: 'BIC', 2: 'ORR', 3: 'ORN', 4: 'EOR', 8: 'ADD', 10: 'ADC', 11: 'SBC', 13: 'SUB', 14: 'RSB'}.get(op)
    if name is None: raise Unknown(f'data processing op {op}')
    if d == 15 and s and name in ('AND', 'EOR', 'ADD', 'SUB'): return {'AND': 'TST', 'EOR': 'TEQ', 'ADD': 'CMN', 'SUB': 'CMP'}[name], 1, 0, n
    if n == 15 and name == 'ORR': return 'MOV', s, d, 0
    if n == 15 and name == 'ORN': return 'MVN', s, d, 0
    if d == 15 or n == 15: raise Unknown('pc operand')
    return name, s, d, n


def decode16(h, a, cond):
    """one 16-bit instruction -> (kind, arg)"""
    s = int(cond is None)   # sets the flags outside an IT block
    lo, mid, hi3 = h & 7, h >> 3 & 7, h >> 6 & 7
    i5 = h >> 6 & 31
    top = h >> 11
    here = a + 4
    one = lambda w, pc=a: ('arm', ((w, pc),))
    if top < 3: return one(_dp('MOV', s, lo, 0, _reg(mid, top, i5)))
    if top == 3:
        op = 'SUB' if h >> 9 & 1 else 'ADD'
        return one(_dp(op, s, lo, mid, _i(hi3) if h >> 10 & 1 else _reg(hi3)))
    if top < 8:
        d, v = h >> 8 & 7, h & 255
        return one([_dp('MOV', s, d, 0, _i(v)), _dp('CMP', 1, 0, d, _i(v)), _dp('ADD', s, d, d, _i(v)), _dp('SUB', s, d, d, _i(v))][top - 4])
    if h >> 10 == 16:
        op = h >> 6 & 15
        if op in (2, 3, 4, 7): return one(_dp('MOV', s, lo, 0, mid << 8 | {2: 0, 3: 1, 4: 2, 7: 3}[op] << 5 | 1 << 4 | lo))
        if op == 13: return one(E | s << 20 | lo << 16 | lo << 8 | 0x90 | mid)
        if op == 9: return one(_dp('RSB', s, lo, mid, _i(0)))
        if op in (8, 10, 11): return one(_dp({8: 'TST', 10: 'CMP', 11: 'CMN'}[op], 1, 0, lo, _reg(mid)))
        if op == 15: return one(_dp('MVN', s, lo, 0, _reg(mid)))
        return one(_dp({0: 'AND', 1: 'EOR', 5: 'ADC', 6: 'SBC', 12: 'ORR', 14: 'BIC'}[op], s, lo, lo, _reg(mid)))
    if h >> 10 == 17:
        op, d, m = h >> 8 & 3, h >> 4 & 8 | lo, h >> 3 & 15
        if op == 3:
            if m == 15 and not lo and not h >> 7 & 1: return 'bxpc', ((here & ~3),)   # to the A32 code behind it: a linker's veneer
            if lo or m == 15: raise Unknown('bx pc')
            return ('blxr' if h >> 7 & 1 else 'bxr'), (m,)
        if d == 15 or (m == 15 and op == 1): raise Unknown('pc operand')
        if op == 0: return one(_dp('ADD', 0, d, d, _reg(m)), a - 4)   # pc reads as a + 4 here, + 8 in A32
        if op == 1: return one(_dp('CMP', 1, 0, d, _reg(m)))
        return one(_dp('MOV', 0, d, 0, _reg(m)), a - 4)
    if top == 9: return one(_mem(1, 0, h >> 8 & 7, 15, (h & 255) * 4), (here & ~3) - 8)
    if h >> 12 == 5:
        op, w = h >> 9 & 7, dict(t=lo, n=mid, m=hi3)
        return one({0: lambda: _mem(0, 0, **w), 1: lambda: _memx(1, 0, **w), 2: lambda: _mem(0, 1, **w), 3: lambda: _memx(2, 1, **w),
                    4: lambda: _mem(1, 0, **w), 5: lambda: _memx(1, 1, **w), 6: lambda: _mem(1, 1, **w), 7: lambda: _memx(3, 1, **w)}[op]())
    if h >> 13 == 3: return one(_mem(h >> 11 & 1, h >> 12 & 1, lo, mid, i5 if h >> 12 & 1 else i5 * 4))
    if h >> 12 == 8: return one(_memx(1, h >> 11 & 1, lo, mid, i5 * 2))
    if h >> 12 == 9: return one(_mem(h >> 11 & 1, 0, h >> 8 & 7, 13, (h & 255) * 4))
    if h >> 12 == 10:
        if h >> 11 & 1: return one(_dp('ADD', 0, h >> 8 & 7, 13, 1 << 25 | 0xF00 | h & 255))
        return one(_dp('ADD', 0, h >> 8 & 7, 15, 1 << 25 | 0xF00 | h & 255), (here & ~3) - 8)
    if h >> 12 == 11:
        if h >> 8 & 15 == 0: return one(_dp('SUB' if h >> 7 & 1 else 'ADD', 0, 13, 13, 1 << 25 | 0xF00 | h & 127))
        if h >> 8 & 5 == 1: return 'cbz', (lo, h >> 11 & 1, here + (h >> 3 & 0x40 | h >> 2 & 0x3E))
        if h >> 8 & 15 == 2: return one(E | (0x6B, 0x6A, 0x6F, 0x6E)[h >> 6 & 3] << 20 | 15 << 16 | lo << 12 | 0x70 | mid)
        if h >> 9 & 3 == 2:
            regs = h & 255 | (h >> 8 & 1) << (15 if h >> 11 & 1 else 14)
            return one(E | (0x8BD0000 if h >> 11 & 1 else 0x92D0000) | regs)
        if h >> 8 & 15 == 15 and h & 15: return 'it', (h >> 4 & 15, h & 15)
        if h & 0xFF0F == 0xBF00: return one(0xE320F000)   # nop and the hints
        if h >> 8 == 0xBE: return 'bkpt', (h & 255,)
        if h >> 8 == 0xBA and h >> 6 & 3 != 2: return one(E | {0: 0x6BF0F30, 1: 0x6BF0FB0, 3: 0x6FF0FB0}[h >> 6 & 3] | lo << 12 | mid)   # rev, rev16, revsh
        raise Unknown(f'{h:#06x}')
    if h >> 12 == 12:
        n, load = h >> 8 & 7, h >> 11 & 1
        wb = 0 if load and h >> n & 1 else 1
        return one(E | 0x8800000 | wb << 21 | load << 20 | n << 16 | h & 255)
    if h >> 12 == 13:
        if h >> 8 & 15 == 15: return 'svc', (h & 255,)
        if h >> 8 & 15 == 14: return 'udf', (h,)
        return 'b', (h >> 8 & 15, here + _sext(h & 255, 8) * 2)
    if top == 28: return 'b', (AL if cond is None else cond, here + _sext(h & 0x7FF, 11) * 2)
    raise Unknown(f'{h:#06x}')


def decode32(h, g, a, cond):
    """one 32-bit instruction (halfwords h, g) -> (kind, arg)"""
    one = lambda w, pc=a: ('arm', ((w, pc),))
    n, d, m = h & 15, g >> 8 & 15, g & 15
    t = g >> 12
    s = h >> 4 & 1
    here = a + 4
    lit = (here & ~3) - 8
    if h >> 9 == 0x74:   # ldm / stm, ldrd / strd, table jumps
        if not h >> 6 & 1:
            mode = {1: 0x8800000, 2: 0x9000000}.get(h >> 7 & 3)
            if mode is None or n == 15: raise Unknown('ldm form')
            return one(E | mode | (h >> 5 & 1) << 21 | s << 20 | n << 16 | g)
        p, u, w = h >> 8 & 1, h >> 7 & 1, h >> 5 & 1
        if not p and not w:
            if h & 0xFFF0 == 0xE8D0 and g & 0xFFE0 == 0xF000: return 'tb', (n, m, g >> 4 & 1)
            return _exclusive(h, g, a, n, d, m, t, s, u)
        t2, off = d, (g & 255) * 4
        if n == 15:
            if w or not s: raise Unknown('ldrd literal')
            off = off if u else -off
            return 'arm', tuple((_mem(1, 0, r, 15, abs(o), u=int(o >= 0)), lit) for r, o in ((t, off), (t2, off + 4)))
        first, second = off if u else -off, (off if u else -off) + 4
        def at(reg, o, **k): return _mem(s, 0, reg, n, abs(o), u=int(o >= 0), **k)
        if p and not w:   # a base the first load would overwrite is loaded last
            order = ((t2, second), (t, first)) if s and t == n else ((t, first), (t2, second))
            return 'arm', tuple((at(r, o), a) for r, o in order)
        if n in (t, t2): raise Unknown('ldrd writeback into its base')
        if p: return 'arm', ((at(t, first, w=1), a), (_mem(s, 0, t2, n, 4), a))
        return 'arm', ((_mem(s, 0, t2, n, 4), a), (at(t, first, p=0), a))
    if h >> 9 == 0x75:
        kind, amount = g >> 4 & 3, g >> 10 & 0x1C | g >> 6 & 3
        if h >> 4 & 31 == 12 and not kind & 1: return one(E | 0x6800010 | n << 16 | d << 12 | amount << 7 | (kind >> 1) << 6 | m)   # pkhbt, pkhtb
        op, s, d, n = _wide_op(h >> 5 & 15, s, d, n)
        if op == 'ORN':
            if s or (kind and not amount): raise Unknown('orn form')
            return 'orn', (d, n, m, kind, amount)
        return one(_dp(op, s, d, n, _reg(m, kind, amount)))
    if h >> 8 in (0xEC, 0xED, 0xEE) and g >> 9 & 7 == 5:   # VFP: the same word with a condition
        return one(E | (h & 0xFFF) << 16 | g, lit if h >> 8 == 0xED and n == 15 else a)
    if h >> 8 == 0xFE and g >> 9 & 7 == 5 and cond is None: return one(h << 16 | g)   # VFP without a condition (vsel, vmaxnm, vrint): the same word
    if h >> 8 in (0xEF, 0xFF): return one(0xF2000000 | (h >> 12 & 1) << 24 | (h & 0xFF) << 16 | g)   # NEON: A32 has the U bit where Thumb has a fixed 1
    if h >> 8 == 0xF9 and not h >> 4 & 1: return one(0xF4000000 | (h & 0xFF) << 16 | g)   # NEON loads and stores
    if h >> 8 == 0xEE and g >> 8 & 15 == 15 and g >> 4 & 1 and t != 15: return one(E | (h & 0xFFF) << 16 | g)   # mrc, mcr p15: the thread register, the old barriers
    if h >> 11 == 0x1E and not g >> 15:
        i12 = (h >> 10 & 1) << 11 | (g >> 12 & 7) << 8 | g & 255
        if not h >> 9 & 1:
            v, carry = _expand(i12)
            op, s, d, n = _wide_op(h >> 5 & 15, s, d, n)
            if op == 'ORN': return 'ornimm', (d, n, v, s, carry)
            x = _imm(v)
            if x is None:   # the complementary op with the negated or inverted value, else a mov in two halves
                other, w = {'ADD': ('SUB', -v), 'SUB': ('ADD', -v), 'CMP': ('CMN', -v), 'CMN': ('CMP', -v)}.get(op, (None, 0))
                if other is None and not s: other, w = {'AND': ('BIC', ~v), 'BIC': ('AND', ~v), 'MOV': ('MVN', ~v), 'MVN': ('MOV', ~v)}.get(op, (None, 0))
                if other and (x := _imm(w & 0xFFFFFFFF)) is not None: return one(_dp(other, s, d, n, 1 << 25 | x))
                if op == 'MOV' and not s:
                    half = lambda o, k: E | o | (k >> 12) << 16 | d << 12 | k & 0xFFF
                    return 'arm', ((half(0x3000000, v & 0xFFFF), a), (half(0x3400000, v >> 16), a))
            return one(_dpi(op, s, d, n, v, carry))
        op = h >> 4 & 31
        if op in (0, 10):
            return one(_dpi('ADD' if op == 0 else 'SUB', 0, d, n, i12), lit if n == 15 else a)
        if op in (4, 12):
            v = n << 12 | i12
            return one(E | (0x3000000 if op == 4 else 0x3400000) | (v >> 12) << 16 | d << 12 | v & 0xFFF)
        lsb = g >> 10 & 0x1C | g >> 6 & 3
        if op == 22: return one(E | 0x7C00010 | (g & 31) << 16 | d << 12 | lsb << 7 | n)
        if op in (20, 28): return one(E | (0x7A00050 if op == 20 else 0x7E00050) | (g & 31) << 16 | d << 12 | lsb << 7 | n)
        if op in (16, 18, 24, 26):   # ssat, usat, and their 16-bit pairs (an arithmetic shift of 0)
            base = 0x6A00010 if op < 20 else 0x6E00010
            if op & 2 and not lsb: return one(E | base | 0xF20 | (g & 15) << 16 | d << 12 | n)
            return one(E | base | (g & 31) << 16 | d << 12 | lsb << 7 | (op >> 1 & 1) << 6 | n)
        raise Unknown(f'plain immediate op {op}')
    if h >> 11 == 0x1E:
        S, j1, j2 = h >> 10 & 1, g >> 13 & 1, g >> 11 & 1
        if not g >> 12 & 1 and not g >> 14 & 1:
            c = h >> 6 & 15
            if c >= 14: return _control(h, g, a, one, n)
            if cond is not None: raise Unknown('conditional branch in an IT block')
            return 'b', (c, here + _sext(S << 20 | j2 << 19 | j1 << 18 | (h & 63) << 12 | (g & 0x7FF) << 1, 21))
        i1, i2 = 1 ^ j1 ^ S, 1 ^ j2 ^ S
        off = _sext(S << 24 | i1 << 23 | i2 << 22 | (h & 0x3FF) << 12 | (g & 0x7FF) << 1, 25)
        if not g >> 14 & 1: return 'b', (AL if cond is None else cond, here + off)
        if g >> 12 & 1: return 'bl', (here + off,)
        if g & 1: raise Unknown('blx form')
        return 'blx', ((here & ~3) + off,)
    if h >> 9 == 0x7C and h >> 5 & 3 != 3:   # single loads and stores
        size, load, sign, up = h >> 5 & 3, h >> 4 & 1, h >> 8 & 1, h >> 7 & 1
        if load and t == 15 and size != 2: return one(0xE320F000)   # pld, pldw, pli
        def mk(**k):
            if size == 2 and not sign: return _mem(load, 0, t, k.pop('n', n), **k)
            if size == 0 and not sign: return _mem(load, 1, t, k.pop('n', n), **k)
            op = {(1, 0): 1, (0, 1): 2, (1, 1): 3}.get((size, sign))
            if op is None or (sign and not load): raise Unknown('load form')
            return _memx(op, load, t, k.pop('n', n), **k)
        if n == 15:
            if not load: raise Unknown('store literal')
            return one(mk(off=g & 0xFFF, u=up), lit)
        if up: return one(mk(off=g & 0xFFF))
        if g >> 11 & 1:
            p, u, w = g >> 10 & 1, g >> 9 & 1, g >> 8 & 1
            if not (p or w): raise Unknown('load form')   # p, u and not w: the unprivileged forms, the same in user mode
            return one(mk(off=g & 255, p=p, u=u, w=w if p else 0))
        if g >> 6 & 63 & 0x1F: raise Unknown('load form')
        return one(mk(m=m, shift=g >> 4 & 3))
    if h >> 7 == 0x1F4 and g >> 12 == 15:
        if g >> 4 & 15 == 0: return one(_dp('MOV', s, d, 0, m << 8 | (h >> 5 & 3) << 5 | 1 << 4 | n))
        if g >> 7 & 1:
            op = {0: 0x6B, 1: 0x6F, 2: 0x68, 3: 0x6C, 4: 0x6A, 5: 0x6E}.get(h >> 4 & 7)
            if op is None: raise Unknown('extend form')
            return one(E | op << 20 | n << 16 | d << 12 | (g >> 4 & 3) << 10 | 0x70 | m)
    if h >> 7 == 0x1F5 and t == 15 and not g >> 7 & 1 and h >> 4 & 7 != 7:   # the parallel adds and subtracts
        way, op = {0: 1, 1: 2, 2: 3, 4: 5, 5: 6, 6: 7}.get(g >> 4 & 7), {0: 4, 1: 0, 2: 1, 4: 7, 5: 3, 6: 2}.get(h >> 4 & 7)
        if way and op is not None: return one(E | 0x6000F10 | way << 20 | n << 16 | d << 12 | op << 5 | m)
    if h >> 4 == 0xFA8 and t == 15 and g >> 6 & 3 == 2: return one(E | 0x1000050 | (0, 2, 1, 3)[g >> 4 & 3] << 21 | n << 16 | d << 12 | m)   # qadd, qdadd, qsub, qdsub
    if h >> 4 == 0xFAA and t == 15 and g >> 4 & 15 == 8: return one(E | 0x6800FB0 | n << 16 | d << 12 | m)   # sel
    if h >> 5 == 0x7D6 and t == 15 and g >> 6 & 3 == 2 and g >> 4 & 3 < 3: return one(E | 0x1000040 | (g >> 4 & 3) << 21 | n << 16 | d << 12 | (h >> 4 & 1) << 9 | m)   # crc32, crc32c
    if h >> 6 == 0x3EA and g >> 12 == 15 and n == m:
        op = {(1, 0): 0x6BF0F30, (1, 1): 0x6BF0FB0, (1, 2): 0x6FF0F30, (1, 3): 0x6FF0FB0, (3, 0): 0x16F0F10}.get((h >> 4 & 3, g >> 4 & 3))
        if op and g >> 6 & 3 == 2: return one(E | op | d << 12 | m)
    if h >> 4 == 0xFB0:
        if g >> 4 & 15 == 0: return one(E | (d << 16 | m << 8 | 0x90 | n if t == 15 else 1 << 21 | d << 16 | t << 12 | m << 8 | 0x90 | n))
        if g >> 4 & 15 == 1 and t != 15: return one(E | 3 << 21 | d << 16 | t << 12 | m << 8 | 0x90 | n)
    if h >> 7 == 0x1F6:   # 32-bit results; ra = 15: without the addition, as in A32
        op, op2, base = h >> 4 & 7, g >> 4 & 15, E | d << 16 | t << 12 | m << 8 | n
        alone = base & ~0xF000   # smulxy and smulwy have an opcode of their own in A32
        if op == 1 and op2 < 4: return one((base | 0x1000080 if t != 15 else alone | 0x1600080) | (op2 & 1) << 6 | (op2 >> 1) << 5)
        if op == 3 and op2 < 2: return one((base | 0x1200080 if t != 15 else alone | 0x12000A0) | op2 << 6)
        if op in (2, 4) and op2 < 2: return one(base | (0x7000010 if op == 2 else 0x7000050) | op2 << 5)
        if op == 5 and op2 < 2: return one(base | 0x7500010 | op2 << 5)
        if op == 6 and op2 < 2: return one(base | 0x75000D0 | op2 << 5)
        if op == 7 and op2 == 0: return one(base | 0x7800010)
    if h >> 7 == 0x1F7:
        op, op2 = h >> 4 & 7, g >> 4 & 15
        long = E | d << 16 | t << 12 | m << 8 | n
        if op == 4 and op2 >> 2 == 2: return one(long | 0x1400080 | (op2 & 1) << 6 | (op2 >> 1 & 1) << 5)
        if op in (4, 5) and op2 >> 1 == 6: return one(long | (0x7400010 if op == 4 else 0x7400050) | (op2 & 1) << 5)
        if (op, op2) == (6, 6): return one(long | 0x0400090)
        if (op, op2) in ((1, 15), (3, 15)) and t == 15: return one(E | (0x710F010 if op == 1 else 0x730F010) | d << 16 | m << 8 | n)
        if op in (0, 2, 4, 6) and op2 == 0: return one(E | {0: 6, 2: 4, 4: 7, 6: 5}[op] << 21 | d << 16 | t << 12 | m << 8 | 0x90 | n)
    raise Unknown(f'{h:#06x} {g:#06x}')


EXCLUSIVE = {4: ('B', 1, 0), 5: ('H', 1, 0), 7: ('D', 1, 0), 8: ('B', 0, 1), 9: ('H', 0, 1), 10: ('', 0, 1), 12: ('B', 1, 1), 13: ('H', 1, 1), 14: ('', 1, 1), 15: ('D', 1, 1)}


def _exclusive(h, g, a, n, d, m, t, load, byte_form):
    """ldrex / strex with their offset, and the byte, halfword, doubleword and acquire / release forms (the A32 ones for the last)"""
    if n == 15 or t == 15: raise Unknown('exclusive with pc')
    if not byte_form:
        if load and d != 15: raise Unknown('exclusive form')
        return 'ex', (load, t, n, (g & 255) * 4, d)
    size, ex, ordered = EXCLUSIVE.get(g >> 4 & 15, (None, 0, 0))
    if size is None: raise Unknown('exclusive form')
    pair = d if size == 'D' else 15
    if size == 'D' and (t & 1 or pair != t + 1): raise Unknown('exclusive pair')   # A32's takes only an even pair
    low = {(1, 0): 0xF90, (0, 1): 0xC90, (1, 1): 0xE90}[ex, ordered]
    w = E | 0x1800000 | {'': 0, 'D': 1, 'B': 2, 'H': 3}[size] << 21 | load << 20 | n << 16 | low
    if load: return 'arm', ((w | t << 12 | 15, a),)
    return 'arm', ((w | (m if ex else 15) << 12 | t, a),)


def _control(h, g, a, one, n):
    """hints, barriers, clrex and the status register"""
    if h == 0xF3BF and g & 0xFF00 == 0x8F00:
        op = g >> 4 & 15
        if op in (2, 4, 5, 6): return one(0xF57FF000 | {2: 0x1F}.get(op, op << 4 | g & 15))
    if h == 0xF3AF and g & 0xFF00 == 0x8000: return one(0xE320F000)   # nop, yield, wfe, wfi, sev, dbg
    if h == 0xF3EF and g & 0xF0FF == 0x8000: return one(E | 0x10F0000 | (g >> 8 & 15) << 12)
    if h >> 4 == 0xF38 and g & 0xF3FF == 0x8000: return one(E | 0x120F000 | (g >> 8 & 15) << 16 | n)
    if h >> 4 == 0xF7F and g >> 12 == 10: return 'udf', (h << 16 | g,)
    raise Unknown('misc control')


def _media(w): return w >> 25 & 7 == 3 and bool(w >> 4 & 1)   # the media space (multiplies, extends, bit fields), between the loads and stores


def _writes_pc(ins):
    """whether an 'arm' instruction ends the walk: a pop, ldm or ldr into pc"""
    for w, _ in ins.arg:
        if isinstance(w, tuple): continue   # none of those loads or computes pc
        if w >> 25 & 7 == 4 and w >> 20 & 1 and w >> 15 & 1: return True
        if w >> 28 == AL and w >> 26 & 3 == 1 and not _media(w) and w >> 20 & 1 and w >> 12 & 15 == 15: return True
    return False


def _sets(w, r):
    """whether an A32 word made here may write register r (compares and stores do not)"""
    if isinstance(w, tuple): return w[1].get('d') == r or w[1].get('t') == r or bool(w[1].get('n') == r and w[1].get('w'))
    if w >> 28 != AL or _media(w): return w >> 28 != AL or r in (w >> 12 & 15, w >> 16 & 15)
    if w >> 26 & 3 == 0 and w & 0x0E000090 != 0x90: return w >> 12 & 15 == r and w >> 23 & 3 != 2 or w >> 12 & 15 == r and bool(w >> 23 & 3 == 2 and not w >> 20 & 1)
    if w >> 26 & 3 in (0, 1): return bool(w >> 20 & 1) and w >> 12 & 15 == r or w >> 16 & 15 == r and (not w >> 24 & 1 or bool(w >> 21 & 1))
    if w >> 25 & 7 == 4: return bool(w >> 20 & 1 and w >> r & 1) or w >> 16 & 15 == r and bool(w >> 21 & 1)
    return True   # anything else (float moves): not told apart


def table(img, code, ins):
    """a table jump's targets by index: the count from the cmp #n; bhi before it"""
    n, m, half = ins.arg
    before = [code[a] for a in sorted(code) if ins.addr - 72 <= a < ins.addr]
    base, count = (ins.addr + 4 if n == 15 else None), None
    for x in reversed(before):
        if x.kind == 'b' and x.arg[0] == 8 and count is None: count = -1; continue   # bhi: the cmp before it bounds the index
        if x.kind != 'arm': continue
        w = x.arg[0][0]
        if isinstance(w, tuple): w = 0
        if base is None and w & 0x0FFF0000 == 0x028F0000 and w >> 12 & 15 == n:   # adr rn, table
            v, r = w & 255, 2 * (w >> 8 & 15)
            base = x.arg[0][1] + 8 + ((v >> r | v << (32 - r)) & 0xFFFFFFFF if r else v)
        if count == -1 and w & 0x0FF00000 == 0x03500000 and w >> 16 & 15 == m and not w & 0xF00: count = (w & 255) + 1; break
        if any(_sets(v, m) for v, _ in x.arg): break   # the index changed after any cmp
    if base is None or count is None or count < 1: raise Unknown(f'table jump at {ins.addr:#x}')
    vals = struct.unpack_from(f'<{count}{"H" if half else "B"}', img, base)
    return [ins.addr + 4 + 2 * v for v in vals]


def walk(img, lo, hi, entries):
    """ÃƒÆ’Ã‚Â¢ÃƒÂ¢Ã¢â€šÂ¬Ã‚Â ÃƒÂ¢Ã¢â€šÂ¬Ã¢â€žÂ¢ ({address: Ins}, {A32 addresses it branches to}). Raises Unknown at a form this file does not translate"""
    code, arm, work, tables = {}, set(), list(entries), {}
    while work:
        a = work.pop(); conds = []
        while a not in code:
            if not lo <= a < hi - 4 or a & 1 or len(code) > WALK_MAX: raise Unknown(f'walk left the code at {a:#x}')
            h, g = struct.unpack_from('<HH', img, a)
            wide = h >> 11 >= 0x1D
            cond = conds.pop(0) if conds else None
            kind, arg = decode32(h, g, a, cond) if wide else decode16(h, a, cond)
            ins = code[a] = Ins(a, 4 if wide else 2, AL if cond is None else cond, kind, arg)
            nxt = a + ins.size
            always = ins.cond == AL
            if kind == 'it':
                first, mask = arg
                n = 4 - (mask & -mask).bit_length() + 1
                conds = [first] + [first & 14 | mask >> (3 - k) & 1 for k in range(n - 1)]
                if first >= 14: raise Unknown('it al')
            elif kind == 'b':
                work.append(arg[1])
                if arg[0] == AL: break
            elif kind == 'cbz': work.append(arg[2])
            elif kind == 'bl': work.append(arg[0])
            elif kind == 'blx': arm.add(arg[0])
            elif kind == 'tb':
                if not always: raise Unknown('conditional table jump')
                tables[a] = table(img, code, ins); work += tables[a]; break
            elif kind == 'bxpc':
                arm.add(arg[0])
                if always: break
            elif always and (kind in ('bxr', 'udf', 'bkpt') or kind == 'arm' and _writes_pc(ins)): break
            a = nxt
    end = 0   # no instruction inside another
    for a in sorted(code):
        if a < end: raise Unknown(f'overlapping instructions at {a:#x}')
        end = a + code[a].size
    return code, arm, tables


class ThumbBlock(NamedTuple):
    code: bytes
    entries: dict     # Thumb address (bit 0 clear) -> host offset
    lookups: set      # the ones a guest register can hold: returns
    relocs: list
    far: list
    pairs: dict       # word address -> the host offset of the stub that tells its two lookups apart


def translate_thumb(code, tables, host_pc, lookup, jump_stub, starts=()):
    """starts: the function entries, which a guest register can hold as the returns can"""
    from . import emit_branch, emit_mem, emit_misc, emit_neon, emit_vfp   # noqa: F401  (register their emitters)
    out = _Out(0, 0, host_pc, 0, lookup, jump_stub)
    entries, lookups, fix = {}, set(), []

    def to(a, make):   # a branch to another Thumb instruction, patched when its offset is known
        fix.append((len(out.words), a, make)); out.words.append(A.nop())

    def to_arm(t, a):
        if lookup(a) != LATER: raise Unknown(f'branch to untranslated A32 code at {a:#x}')
        out.far.append((4 * len(out.words), a)); t.emit(A.nop())

    order = sorted(code)
    for k, a in enumerate(order):
        ins = code[a]
        entries[a] = 4 * len(out.words)
        t = T(out, a, 0, None)
        nxt = a + ins.size
        skip = None
        if ins.cond != AL and ins.kind != 'b': skip = len(out.words); t.emit(A.nop())
        if ins.kind == 'arm':
            for word, pc in ins.arg:
                insn = Insn(*word) if isinstance(word, tuple) else decode_any(word)
                what = word[0] if isinstance(word, tuple) else f'{word:#010x}'
                fn = EMITTERS.get(insn.name) if insn else None
                if fn is None: raise Unknown(f'no emitter for {what} at {a:#x}')
                n = len(out.undefs)
                f = T(out, pc, 0 if isinstance(word, tuple) else word, insn)
                fn(f)
                f.guest_fp()   # Thumb code keeps the NEON mode for one instruction only
                if len(out.undefs) != n: raise Unknown(f'{what} at {a:#x} has no translation')
        elif ins.kind == 'orn':
            d, n, m, kind, amount = ins.arg
            t.emit(A.orn_reg(d, n, m, ('lsl', 'lsr', 'asr', 'ror')[kind], amount))
        elif ins.kind == 'ornimm':
            d, n, v, s, carry = ins.arg
            t.const(W16, v)
            t.emit(A.orn_reg(d, n, W16))
            if s: set_nz(t, d, ('const', v >> 31) if carry else None)
        elif ins.kind == 'ex':
            load, r, n, off, d = ins.arg
            if off: t.emit(A.add_imm(W16, n, off))
            else: t.emit(A.mov_reg(W16, n))
            if load: t.emit(A.ldaxr(r, W16))
            else: t.emit(A.stlxr(W17, r, W16), A.mov_reg(d, W17))
        elif ins.kind == 'svc': t.exit(Exit.SVC, nxt | 1, ins.arg[0]); lookups.add(nxt)
        elif ins.kind == 'udf': t.exit(Exit.UNDEF, a | 1, ins.arg[0])
        elif ins.kind == 'bkpt': t.exit(Exit.BKPT, a | 1, ins.arg[0])
        elif ins.kind == 'bxpc': to_arm(t, ins.arg[0])
        elif ins.kind == 'b':
            c, target = ins.arg
            to(target, A.b if c == AL else lambda at, dst, c=c: A.b_cond(c, at, dst))
        elif ins.kind == 'cbz':
            r, nz, target = ins.arg
            to(target, lambda at, dst, r=r, nz=nz: (0x35000000 if nz else 0x34000000) | (dst - at >> 2 & 0x7FFFF) << 5 | r)
        elif ins.kind in ('bl', 'blx', 'blxr'):
            if ins.kind == 'blxr': t.emit(A.mov_reg(W15, ins.arg[0]))   # before lr changes
            t.gaddr(14, nxt | 1); lookups.add(nxt)
            if ins.kind == 'bl': to(ins.arg[0], A.b)
            elif ins.kind == 'blx': to_arm(t, ins.arg[0])
            else: pc_write(t)
        elif ins.kind == 'bxr':
            t.emit(A.mov_reg(W15, ins.arg[0])); pc_write(t)
        elif ins.kind == 'tb':   # adr x16, 1f; ldrsw x17, [x16, w<m>, uxtw #2]; add x16, x16, x17; br x16; 1: the offsets from here
            t.emit(0x10000000 | 4 << 5 | 16, 0xB8A05800 | ins.arg[1] << 16 | W16 << 5 | W17, 0x8B110210, A.br(16))
            base = len(out.words)
            for target in tables[a]: to(target, lambda at, dst, b=host_pc + 4 * base: (dst - b) & 0xFFFFFFFF)
        if skip is not None: out.words[skip] = A.b_cond(ins.cond ^ 1, host_pc + 4 * skip, t.here)
        ends = ins.cond == AL and (ins.kind in ('bxr', 'bxpc', 'udf', 'bkpt', 'tb') or ins.kind == 'b' and ins.arg[0] == AL or ins.kind == 'arm' and _writes_pc(ins))
        if not ends and (k + 1 == len(order) or order[k + 1] != nxt):
            if nxt not in code: raise Unknown(f'no code after {a:#x}')
            to(nxt, A.b)
    held, pairs = lookups | set(starts), {}
    for a in sorted(held):
        if a & 2 or a + 2 not in held: continue
        pairs[a] = 4 * len(out.words)   # tbnz w15, #1, over the first's branch
        out.words += [A.tbnz(W15, 1, 0, 8), A.nop(), A.nop()]
        fix += [(len(out.words) - 2, a, A.b), (len(out.words) - 1, a + 2, A.b)]
    for at, target, make in fix: out.words[at] = make(host_pc + 4 * at, host_pc + entries[target])
    return ThumbBlock(b''.join(w.to_bytes(4, 'little') for w in out.words), entries, lookups, out.relocs, out.far, pairs)
