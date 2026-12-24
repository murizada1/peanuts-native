"""Data-processing instructions (AND .. MVN, in the imm, reg and rsr forms). A32's shifter operand and its carry-out follow
the ARM ARM: LSR/ASR #0 mean #32, ROR #0 is RRX, a register shift uses Rs[7:0] where 32 and more shift everything out
(A64's variable shifts take the amount modulo the width, so those are done in 64 bits and clamped). Arithmetic ops set NZCV
exactly as A64's adds/subs/adcs/sbcs do; logical ops with S set N and Z from the result, C from the shifter, V unchanged."""
from . import a64 as A
from .ctx import Exit
from .regmap import W15, W16, W17, W22, W23, W24, ZR
from .translate import emitter

ARITH = {'ADD', 'ADC', 'SUB', 'SBC', 'RSB', 'RSC', 'CMP', 'CMN'}
TESTS = {'TST', 'TEQ', 'CMP', 'CMN'}
OPS = ('AND', 'EOR', 'SUB', 'RSB', 'ADD', 'ADC', 'SBC', 'RSC', 'TST', 'TEQ', 'CMP', 'CMN', 'ORR', 'MOV', 'BIC', 'MVN')
KIND = ('lsl', 'lsr', 'asr', 'ror')


class Undef(Exception):
    pass


def _ror32(v, r): return (v >> r | v << (32 - r)) & 0xFFFFFFFF if r else v


def bfi(d, n, lsb, width): return A.bfm(d, n, -lsb % 32, width - 1)


def operand2(t, need_carry, allow_ror):
    """Emit what the shifter operand needs. Returns ((reg, shift, amount), carry): the operand as a register with an
    optional A64 shift, and the shifter carry-out: None (C unchanged), ('const', bit) or ('reg', 17)."""
    f, form = t.f, t.insn.name.rsplit('_', 1)[1]
    if form == 'imm':
        value = _ror32(f['v'], 2 * f['r'])
        t.const(W16, value)
        return (W16, 'lsl', 0), (None if f['r'] == 0 else ('const', value >> 31))
    if form == 'reg':
        src, kind, n5 = f['m'], KIND[f['r']], f['v']
        if src == 15:
            t.gaddr(W16, t.pc + 8); src = W16
        carry = ('reg', W17) if need_carry else None
        if kind == 'lsl':
            if n5 == 0: return (src, 'lsl', 0), None
            if need_carry: t.emit(A.ubfx(W17, src, 32 - n5, 1))
            return (src, 'lsl', n5), carry
        if kind in ('lsr', 'asr') and n5 == 0:   # #32
            if need_carry: t.emit(A.lsr_imm(W17, src, 31))
            t.emit(A.movz(W16, 0) if kind == 'lsr' else A.asr_imm(W16, src, 31))
            return (W16, 'lsl', 0), carry
        if kind == 'ror' and n5 == 0:   # RRX
            if need_carry: t.emit(A.ubfx(W17, src, 0, 1))
            t.emit(A.cset(W22, 'cs'), A.extr(W16, W22, src, 1))
            return (W16, 'lsl', 0), carry
        if need_carry: t.emit(A.ubfx(W17, src, n5 - 1, 1))
        if kind == 'ror' and not allow_ror:
            t.emit(A.ror_imm(W16, src, n5))
            return (W16, 'lsl', 0), carry
        return (src, kind, n5), carry
    # rsr: amount = Rs[7:0]; value into w16, carry into w17; the host flags are saved in x24 and put back
    s, m, kind = f['s'], f['m'], KIND[f['r']]
    if 15 in (s, m) or f.get('n') == 15 or f.get('d') == 15: raise Undef   # UNPREDICTABLE with pc
    t.emit(A.mrs_nzcv(W24), A.ubfx(W22, s, 0, 8))
    if kind == 'lsl':
        t.emit(A.lslv(W17, m, W22, sf=1), A.subs_imm(ZR, W22, 64), A.csel(W17, W17, ZR, 'lo', sf=1),
               A.ubfm(W23, W17, 32, 32, sf=1), A.mov_reg(W16, W17))
    elif kind == 'lsr':
        t.emit(A.ubfm(W17, m, 32, 31, sf=1), A.lsrv(W17, W17, W22, sf=1), A.subs_imm(ZR, W22, 64),
               A.csel(W17, W17, ZR, 'lo', sf=1), A.ubfx(W23, W17, 31, 1), A.ubfm(W16, W17, 32, 63, sf=1))
    elif kind == 'asr':
        t.emit(A.ubfm(W17, m, 32, 31, sf=1), A.movz(W23, 63), A.subs_imm(ZR, W22, 63), A.csel(W15, W22, W23, 'ls'),
               A.asrv(W17, W17, W15, sf=1), A.ubfx(W23, W17, 31, 1), A.ubfm(W16, W17, 32, 63, sf=1))
    else:
        t.emit(A.rorv(W16, m, W22), A.ubfx(W23, W16, 31, 1))
    if need_carry:   # amount 0: C unchanged
        t.emit(A.subs_imm(ZR, W22, 0), A.ubfx(W15, W24, 29, 1), A.csel(W17, W15, W23, 'eq'))
    t.emit(A.msr_nzcv(W24))
    return (W16, 'lsl', 0), (('reg', W17) if need_carry else None)


def set_nz(t, res, carry, sf=0):
    """N, Z from w<res> (x<res> with sf=1); C from carry (None: unchanged); V unchanged"""
    t.emit(A.mrs_nzcv(W22), A.ands_reg(ZR, res, res, sf=sf), A.mrs_nzcv(W23))
    if carry is None:
        t.emit(A.lsr_imm(W22, W22, 28), bfi(W23, W22, 28, 2))
    else:
        if carry[0] == 'const': t.emit(A.movz(W17, carry[1]))
        t.emit(bfi(W23, W17, 29, 1), A.lsr_imm(W22, W22, 28), bfi(W23, W22, 28, 1))
    t.emit(A.msr_nzcv(W23))


def pc_write(t):
    """w15 holds a new guest pc: an odd one enters Thumb (Exit.THUMB), an even one is looked up (Exit.LOOKUP), both by the jump stub when there is one"""
    t.leaving()
    if t.out.jump_stub is not None: return t.emit(A.b(t.here, t.out.jump_stub))
    at = len(t.out.words)
    t.emit(A.nop())
    t.exit(Exit.THUMB)
    t.out.words[at] = A.tbz(W15, 0, t.out.host_pc + 4 * at, t.here)
    t.exit(Exit.LOOKUP)


def dp(t, op):
    f = t.f
    s = 1 if op in TESTS else f['S']
    d = f.get('d')
    n = f.get('n')
    logical = op not in ARITH
    if d == 15 and s: return t.undef()   # exception return: not user code
    try:
        if n == 15:
            if t.insn.name.endswith('_rsr'): raise Undef
            t.gaddr(W22, t.pc + 8); n = W22
        (r, sh, amt), carry = operand2(t, bool(s and logical), logical)
    except Undef:
        return t.undef()
    hd = ZR if op in ('CMP', 'CMN') else W15 if op in ('TST', 'TEQ') or d == 15 else d

    def plain():   # the operand as one register without a shift
        if amt: t.emit(A.add_reg(W16, ZR, r, sh, amt) if sh != 'ror' else A.ror_imm(W16, r, amt)); return W16
        return r

    if op in ('ADD', 'CMN'): t.emit((A.adds_reg if s else A.add_reg)(hd, n, r, sh, amt))
    elif op in ('SUB', 'CMP'): t.emit((A.subs_reg if s else A.sub_reg)(hd, n, r, sh, amt))
    elif op == 'RSB': t.emit((A.subs_reg if s else A.sub_reg)(hd, plain(), n))
    elif op == 'ADC': t.emit((A.adcs if s else A.adc)(hd, n, plain()))
    elif op == 'SBC': t.emit((A.sbcs if s else A.sbc)(hd, n, plain()))
    elif op == 'RSC': t.emit((A.sbcs if s else A.sbc)(hd, plain(), n))
    else:
        fn, src = {'AND': (A.and_reg, n), 'TST': (A.and_reg, n), 'EOR': (A.eor_reg, n), 'TEQ': (A.eor_reg, n),
                   'ORR': (A.orr_reg, n), 'BIC': (A.bic_reg, n), 'MOV': (A.orr_reg, ZR), 'MVN': (A.orn_reg, ZR)}[op]
        t.emit(fn(hd, src, r, sh, amt))
        if s: set_nz(t, hd, carry)
    if d == 15: pc_write(t)


for _op in OPS:
    emitter(*(f'arm_{_op}_{form}' for form in ('imm', 'reg', 'rsr')))(lambda t, op=_op: dp(t, op))
