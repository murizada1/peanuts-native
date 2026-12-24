"""Multiplies, bit and extend operations, bitfields, division, saturation, MOVW/MOVT, MRS/MSR, SVC, BKPT and the
user-accessible CP15 registers (TPIDRURO, TPIDRURW, the CP15 barrier operations). The sticky Q flag and GE[3:0] live in
Ctx; anything that needs the host flags as scratch saves the guest NZCV in x24 and puts it back."""
from . import a64 as A
from . import ctx as C
from .ctx import Exit
from .emit_dp import set_nz
from .regmap import W15, W16, W17, W22, W23, W24, ZR
from .translate import emitter


def _no_pc(t, *regs):
    if 15 in regs:
        t.undef()
        return False
    return True


def _q_or(t, flag):
    """Q |= w<flag> (0 or 1); uses w23"""
    t.emit(A.ldr_imm(W23, 28, C.Q), A.orr_reg(W23, W23, flag), A.str_imm(W23, 28, C.Q))


def _acc64(t, dst, hi, lo):
    """x<dst> = hi:lo"""
    t.emit(A.ubfm(dst, hi, 32, 31, sf=1), A.add_reg(dst, dst, lo, sf=1))


def _half(t, dst, src, high): t.emit(A.asr_imm(dst, src, 16) if high else A.sbfm(dst, src, 0, 15))


@emitter('arm_MOVW')
def movw(t):
    if _no_pc(t, t.f['d']): t.emit(A.movz(t.f['d'], t.f['v']))


@emitter('arm_MOVT')
def movt(t):
    if _no_pc(t, t.f['d']): t.emit(A.movk(t.f['d'], t.f['v'], 16))


@emitter('arm_MUL', 'arm_MLA', 'arm_MLS')
def mul(t):
    f, name = t.f, t.insn.name
    d, m, n, a = f['d'], f['m'], f['n'], f.get('a', ZR)
    if not _no_pc(t, d, m, n, a): return
    t.emit((A.msub if name == 'arm_MLS' else A.madd)(d, n, m, a if name != 'arm_MUL' else ZR))
    if f.get('S'): set_nz(t, d, None)


@emitter('arm_UMULL', 'arm_SMULL', 'arm_UMLAL', 'arm_SMLAL', 'arm_UMAAL')
def mull(t):
    f, name = t.f, t.insn.name
    hi, lo, m, n = f['d'], f['a'], f['m'], f['n']
    if not _no_pc(t, hi, lo, m, n) or hi == lo: return t.undef() if hi == lo else None
    signed = name in ('arm_SMULL', 'arm_SMLAL')
    mac = A.smaddl if signed else A.umaddl
    if name in ('arm_UMULL', 'arm_SMULL'): t.emit(mac(W15, n, m, ZR))
    elif name == 'arm_UMAAL': t.emit(A.umaddl(W15, n, m, lo), A.add_reg(W15, W15, hi, sf=1))
    else:
        _acc64(t, W22, hi, lo)
        t.emit(mac(W15, n, m, W22))
    if f.get('S'): set_nz(t, W15, None, sf=1)
    t.emit(A.mov_reg(lo, W15), A.ubfm(hi, W15, 32, 63, sf=1))


@emitter('arm_SMULxy', 'arm_SMLAxy', 'arm_SMLALxy')
def smulxy(t):
    f, name = t.f, t.insn.name
    d, m, n, a = f['d'], f['m'], f['n'], f.get('a')
    if not _no_pc(t, d, m, n, *(() if a is None else (a,))): return
    _half(t, W16, n, f['y'])
    _half(t, W17, m, f['x'])
    if name == 'arm_SMULxy': return t.emit(A.madd(d, W16, W17, ZR))
    if name == 'arm_SMLALxy':
        if d == a: return t.undef()
        _acc64(t, W22, d, a)
        return t.emit(A.smaddl(W15, W16, W17, W22), A.mov_reg(a, W15), A.ubfm(d, W15, 32, 63, sf=1))
    t.emit(A.madd(W15, W16, W17, ZR))
    _add_q(t, d, W15, a)


def _add_q(t, d, x, y):
    """wd = wx + wy, Q |= signed overflow; guest flags kept"""
    t.emit(A.mrs_nzcv(W24), A.adds_reg(W22, x, y), A.cset(W17, 'vs'))
    _q_or(t, W17)
    t.emit(A.mov_reg(d, W22), A.msr_nzcv(W24))


@emitter('arm_SMULWy', 'arm_SMLAWy')
def smulw(t):
    f = t.f
    d, m, n, a = f['d'], f['m'], f['n'], f.get('a')
    if not _no_pc(t, d, m, n, *(() if a is None else (a,))): return
    _half(t, W17, m, f['y'])
    t.emit(A.smaddl(W15, n, W17, ZR))
    if a is None: return t.emit(A.ubfm(d, W15, 16, 47, sf=1))
    t.emit(A.ubfm(W15, W15, 16, 47, sf=1))
    _add_q(t, d, W15, a)


@emitter('arm_SMMUL', 'arm_SMMLA', 'arm_SMMLS')
def smmul(t):
    f, name = t.f, t.insn.name
    d, m, n, a = f['d'], f['m'], f['n'], f.get('a', ZR)
    if not _no_pc(t, d, m, n, a): return
    if name == 'arm_SMMUL': t.emit(A.smaddl(W15, n, m, ZR))
    else:
        t.emit(A.ubfm(W22, a, 32, 31, sf=1))
        t.emit((A.smaddl if name == 'arm_SMMLA' else A.smsubl)(W15, n, m, W22))
    if f['R']:
        t.const(W16, 0x80000000)
        t.emit(A.add_reg(W15, W15, W16, sf=1))
    t.emit(A.ubfm(d, W15, 32, 63, sf=1))


@emitter('arm_CLZ', 'arm_REV', 'arm_REV16', 'arm_REVSH', 'arm_RBIT')
def bitop(t):
    d, m, name = t.f['d'], t.f['m'], t.insn.name
    if not _no_pc(t, d, m): return
    if name == 'arm_REVSH': return t.emit(A.rev16(W15, m), A.sbfm(d, W15, 0, 15))
    t.emit({'arm_CLZ': A.clz, 'arm_REV': A.rev, 'arm_REV16': A.rev16, 'arm_RBIT': A.rbit}[name](d, m))


EXTEND = {'SXTB': (A.sbfm, 7), 'SXTH': (A.sbfm, 15), 'UXTB': (A.ubfm, 7), 'UXTH': (A.ubfm, 15)}


@emitter(*(f'arm_{k}' for k in EXTEND), *(f'arm_{k[0]}XTA{k[3]}' for k in EXTEND))
def extend(t):
    f, name = t.f, t.insn.name[4:]
    d, m, n = f['d'], f['m'], f.get('n')
    if not _no_pc(t, d, m, *(() if n is None else (n,))): return
    fn, top = EXTEND[name.replace('XTA', 'XT')]
    src = m
    if f['r']:
        t.emit(A.ror_imm(W15, m, 8 * f['r'])); src = W15
    if n is None: return t.emit(fn(d, src, 0, top))
    t.emit(fn(W15, src, 0, top), A.add_reg(d, n, W15))


@emitter('arm_UBFX', 'arm_SBFX')
def bfx(t):
    f = t.f
    d, n, lsb, wm1 = f['d'], f['n'], f['v'], f['w']
    if not _no_pc(t, d, n): return
    if lsb + wm1 > 31: return t.undef()
    t.emit((A.ubfm if t.insn.name == 'arm_UBFX' else A.sbfm)(d, n, lsb, lsb + wm1))


@emitter('arm_BFI', 'arm_BFC')
def bfi(t):
    f = t.f
    d, n, msb, lsb = f['d'], f.get('n', ZR), f['v'] >> 5, f['v'] & 31
    if not _no_pc(t, d, n): return
    if msb < lsb: return t.undef()
    t.emit(A.bfm(d, n, -lsb % 32, msb - lsb))


@emitter('arm_SDIV', 'arm_UDIV')
def div(t):
    d, m, n = t.f['d'], t.f['m'], t.f['n']
    if _no_pc(t, d, m, n): t.emit((A.sdiv if t.insn.name == 'arm_SDIV' else A.udiv)(d, n, m))


def _sat(t, src, k, signed):
    """w15 = x<src> (a signed 64-bit value) saturated to a k-bit signed or unsigned range; Q |= saturated.
    The caller saves the guest flags. Uses x15, x22, x23."""
    t.const(W22, (1 << (k - 1)) - 1 if signed else (1 << k) - 1)
    t.emit(A.subs_reg(ZR, src, W22, sf=1), A.csel(W15, W22, src, 'gt', sf=1))
    if signed: t.emit(A.orn_reg(W22, ZR, W22, sf=1), A.subs_reg(ZR, W15, W22, sf=1), A.csel(W15, W22, W15, 'lt', sf=1))
    else: t.emit(A.subs_reg(ZR, W15, ZR, sf=1), A.csel(W15, ZR, W15, 'lt', sf=1))
    t.emit(A.subs_reg(ZR, W15, src, sf=1), A.cset(W22, 'ne'))
    _q_or(t, W22)


@emitter('arm_SSAT', 'arm_USAT')
def ssat(t):
    f = t.f
    d, n, sat, imm5, sh = f['d'], f['n'], f['v'] >> 5, f['v'] & 31, f['r']
    if not _no_pc(t, d, n): return
    t.emit(A.asr_imm(W16, n, imm5 or 31) if sh else A.lsl_imm(W16, n, imm5))
    t.emit(A.mrs_nzcv(W24), A.sbfm(W16, W16, 0, 31, sf=1))
    _sat(t, W16, sat + 1 if t.insn.name == 'arm_SSAT' else sat, t.insn.name == 'arm_SSAT')
    t.emit(A.mov_reg(d, W15), A.msr_nzcv(W24))


@emitter('arm_QADD', 'arm_QSUB', 'arm_QDADD', 'arm_QDSUB')
def qadd(t):
    f, name = t.f, t.insn.name
    d, n, m = f['d'], f['n'], f['m']
    if not _no_pc(t, d, n, m): return
    t.emit(A.mrs_nzcv(W24), A.sbfm(W16, m, 0, 31, sf=1), A.sbfm(W17, n, 0, 31, sf=1))
    if name in ('arm_QDADD', 'arm_QDSUB'):
        t.emit(A.add_reg(W17, W17, W17, sf=1))
        _sat(t, W17, 32, True)
        t.emit(A.sbfm(W17, W15, 0, 31, sf=1))
    t.emit((A.add_reg if name in ('arm_QADD', 'arm_QDADD') else A.sub_reg)(W16, W16, W17, sf=1))
    _sat(t, W16, 32, True)
    t.emit(A.mov_reg(d, W15), A.msr_nzcv(W24))


@emitter('arm_MRS')
def mrs(t):
    d = t.f['d']
    if not _no_pc(t, d): return
    t.emit(A.mrs_nzcv(W15), A.ldr_imm(W16, 28, C.Q), A.orr_reg(W15, W15, W16, 'lsl', 27),
           A.ldr_imm(W16, 28, C.GE), A.orr_reg(d, W15, W16, 'lsl', 16))


def _msr(t, mask, src):
    if mask & 0b1000:
        t.emit(A.lsr_imm(W15, src, 28), A.lsl_imm(W15, W15, 28), A.ubfx(W17, src, 27, 1), A.str_imm(W17, 28, C.Q))
    if mask & 0b0100:
        t.emit(A.ubfx(W17, src, 16, 4), A.str_imm(W17, 28, C.GE))
    if mask & 0b1000: t.emit(A.msr_nzcv(W15))


@emitter('arm_MSR_reg')
def msr_reg(t):
    if _no_pc(t, t.f['n']): _msr(t, t.f['m'], t.f['n'])


@emitter('arm_MSR_imm')
def msr_imm(t):
    v, r = t.f['v'], t.f['r']
    t.const(W16, (v >> 2 * r | v << (32 - 2 * r)) & 0xFFFFFFFF if r else v)
    _msr(t, t.f['m'], W16)


@emitter('arm_SVC')
def svc(t): t.exit(Exit.SVC, t.pc + 4, t.f['v'])


@emitter('arm_BKPT')
def bkpt(t): t.exit(Exit.BKPT, t.pc, t.f['v'])


# CP15 from user mode: o is opc1:opc2, N is CRn, M is CRm
TLS = {(0, 13, 0, 3): C.TPIDRURO, (0, 13, 0, 2): C.TPIDRURW}
BARRIER = {(0, 7, 10, 5): A.dmb('ish'), (0, 7, 10, 4): A.dsb('sy'), (0, 7, 5, 4): A.isb()}


def _cp15(f): return (f['o'] >> 3, f['N'], f['M'], f['o'] & 7)


@emitter('arm_MRC')
def mrc(t):
    f = t.f
    off = TLS.get(_cp15(f)) if f['p'] == 15 else None
    if off is None or f['t'] == 15: return t.undef()
    t.emit(A.ldr_imm(f['t'], 28, off))


@emitter('arm_MCR')
def mcr(t):
    f = t.f
    key = _cp15(f) if f['p'] == 15 else None
    if key in BARRIER: return t.emit(BARRIER[key])
    if TLS.get(key) == C.TPIDRURW and f['t'] != 15: return t.emit(A.str_imm(f['t'], 28, C.TPIDRURW))
    t.undef()


@emitter('arm_UDF')
def udf(t): t.exit(Exit.UNDEF, t.pc, t.word)   # a deliberate trap (abort paths): translated, not a miss


@emitter('arm_UXTB16')
def uxtb16(t):
    d, m, rr = t.f['d'], t.f['m'], t.f['r']
    if not _no_pc(t, d, m): return
    src = m
    if rr: t.emit(A.ror_imm(W16, m, 8 * rr)); src = W16
    t.const(W17, 0x00FF00FF)
    t.emit(A.and_reg(d, src, W17))


@emitter('arm_PKHBT', 'arm_PKHTB')
def pkh(t):
    f = t.f
    d, n, m, imm = f['d'], f['n'], f['m'], f['v']
    if not _no_pc(t, d, n, m): return
    if t.insn.name == 'arm_PKHBT':   # bottom half from n, top half from m lsl imm
        t.emit(A.lsl_imm(W16, m, imm), A.bfm(W16, n, 0, 15), A.mov_reg(d, W16))
    else:                            # top half from n, bottom half from m asr imm (imm 0: asr 32)
        t.emit(A.asr_imm(W16, m, imm or 31), A.mov_reg(W17, n), A.bfm(W17, W16, 0, 15), A.mov_reg(d, W17))


@emitter('arm_CRC32', 'arm_CRC32C')
def crc32(t):
    f = t.f
    if f['z'] == 3: return t.undef()
    if _no_pc(t, f['d'], f['n'], f['m']): t.emit(A.crc32(t.insn.name == 'arm_CRC32C', f['z'], f['d'], f['n'], f['m']))


@emitter('arm_LDRHT', 'arm_LDRSBT', 'arm_LDRSHT', 'arm_STRHT', 'arm_LDRBT', 'arm_LDRT', 'arm_STRT', 'arm_STRBT')
def unprivileged(t):
    """user mode: the ...T forms are the post-indexed forms (W cleared)"""
    from .decode import decode_any
    from .translate import EMITTERS
    insn = decode_any(t.word & ~(1 << 21))
    fn = EMITTERS.get(insn.name) if insn else None
    if fn is None or insn.name == t.insn.name: return t.undef()
    t.insn, t.f = insn, insn.fields
    fn(t)


PARALLEL = {'Q': 'sq', 'UQ': 'uq', 'SH': 'sh', 'UH': 'uh'}


@emitter(*(f'arm_{k}{op}{bits}' for k in PARALLEL for op in ('ADD', 'SUB') for bits in (8, 16)))
def parallel(t):
    """per-byte or per-halfword saturating and halving adds and subtracts: the vector op on the two words. They set no flags (the GE
    forms, SADD8 and friends: parallel_ge); _qc_begin clears the host's QC before anything reads it"""
    f, name = t.f, t.insn.name[4:]
    d, n, m = f['d'], f['n'], f['m']
    if not _no_pc(t, d, n, m): return
    bits = 8 if name.endswith('8') else 16
    kind, op = name[:-len(str(bits))][:-3], name[:-len(str(bits))][-3:].lower()
    t.emit(A.dup_gen(0, 2, 16, n), A.dup_gen(0, 2, 17, m), A.v3same(PARALLEL[kind] + op, 0, 0 if bits == 8 else 1, 16, 16, 17),
           A.fmov_ws(d, 16))


def _swap_half(t, d, m): t.emit(A.ror_imm(d, m, 16))


def _vector2(t, op, bits, n, m):
    """v16 = op over the bytes or halfwords of w<n> and w<m>"""
    t.emit(A.dup_gen(0, 2, 16, n), A.dup_gen(0, 2, 17, m), A.v3same(op, 0, 0 if bits == 8 else 1, 16, 16, 17))


@emitter(*(f'arm_{k}{op}' for k in PARALLEL for op in ('ASX', 'SAX')))
def parallel_exchange(t):
    """ASX: the top halfwords n + m's bottom, the bottom ones n - m's top; SAX the other way round"""
    f, name = t.f, t.insn.name[4:]
    d, n, m = f['d'], f['n'], f['m']
    if not _no_pc(t, d, n, m): return
    kind = PARALLEL[name[:-3]]
    top, bottom = ('add', 'sub') if name.endswith('ASX') else ('sub', 'add')
    _swap_half(t, W15, m)
    _vector2(t, kind + top, 16, n, W15)
    t.emit(A.fmov_ws(W16, 16))
    _vector2(t, kind + bottom, 16, n, W15)
    t.emit(A.fmov_ws(W17, 16), A.bfm(W16, W17, 0, 15), A.mov_reg(d, W16))


def _ge_from(t, halved, bits, on_set):
    """GE = one bit a byte of the result: the top bit of w<halved>'s byte or halfword (the halving form of the operation keeps the exact result's sign or
    carry there), or its opposite. Uses w16, w17"""
    t.const(W17, 0x80808080 if bits == 8 else 0x80008000)
    t.emit((A.and_reg if on_set else A.bic_reg)(W16, W17 if not on_set else halved, halved if not on_set else W17))
    if bits == 16: t.emit(A.orr_reg(W16, W16, W16, 'lsr', 8))
    t.emit(A.lsr_imm(W16, W16, 7))
    t.const(W17, 0x10204080)   # bits 0, 8, 16, 24 to 28 to 31, with no carry between the partial products
    t.emit(A.madd(W16, W16, W17, ZR), A.lsr_imm(W16, W16, 28), A.str_imm(W16, 28, C.GE))


@emitter(*(f'arm_{s}{op}' for s in 'SU' for op in ('ADD8', 'ADD16', 'SUB8', 'SUB16', 'ASX', 'SAX')))
def parallel_ge(t):
    """the wrapping parallel adds and subtracts, which set GE: a signed result that is not negative, an unsigned add that carries, a subtract that does not borrow"""
    f, name = t.f, t.insn.name[4:]
    d, n, m = f['d'], f['n'], f['m']
    if not _no_pc(t, d, n, m): return
    signed, op = name[0] == 'S', name[1:]
    half = 'sh' if signed else 'uh'
    if op in ('ASX', 'SAX'):
        top, bottom = ('add', 'sub') if op == 'ASX' else ('sub', 'add')
        _swap_half(t, W15, m)
        for reg, o in ((W22, top), (W23, bottom)):   # the two halving results, then the two wrapped ones
            _vector2(t, half + o, 16, n, W15)
            t.emit(A.fmov_ws(reg, 16))
        if not signed: t.emit(A.eor_reg(*(W22, W22, ZR) if top == 'sub' else (W23, W23, ZR)))
        for reg, o in ((W24, top), (W17, bottom)):
            _vector2(t, o, 16, n, W15)
            t.emit(A.fmov_ws(reg, 16))
        t.emit(A.bfm(W24, W17, 0, 15), A.bfm(W22, W23, 0, 15))
        if signed: on = False
        else:   # the carry of the add and the borrow of the subtract have the same sign bit but opposite meanings: turn the subtract's half round
            t.const(W17, 0x8000 if bottom == 'sub' else 0x80000000)
            t.emit(A.eor_reg(W22, W22, W17))
            on = True
        t.emit(A.mov_reg(W15, W24))
        _ge_from(t, W22, 16, on)
        return t.emit(A.mov_reg(d, W15))
    bits = 8 if op.endswith('8') else 16
    o = op[:3].lower()
    _vector2(t, half + o, bits, n, m)
    t.emit(A.fmov_ws(W22, 16))
    _vector2(t, o, bits, n, m)
    t.emit(A.fmov_ws(W15, 16))
    _ge_from(t, W22, bits, not signed and o == 'add')
    t.emit(A.mov_reg(d, W15))


@emitter('arm_SEL')
def sel(t):
    """each byte from n where its GE bit is set, else from m"""
    d, n, m = t.f['d'], t.f['n'], t.f['m']
    if not _no_pc(t, d, n, m): return
    t.emit(A.ldr_imm(W16, 28, C.GE))
    t.const(W17, 0x00204081)
    t.emit(A.madd(W16, W16, W17, ZR))
    t.const(W17, 0x01010101)
    t.emit(A.and_reg(W16, W16, W17), A.lsl_imm(W17, W16, 8), A.sub_reg(W16, W17, W16),   # 0 or 1 a byte, times 255
           A.and_reg(W17, n, W16), A.bic_reg(W16, m, W16), A.orr_reg(d, W16, W17))


@emitter('arm_USAD8', 'arm_USADA8')
def usad8(t):
    f = t.f
    d, n, m, a = f['d'], f['n'], f['m'], f.get('a')
    if not _no_pc(t, d, n, m, *(() if a is None else (a,))): return
    t.emit(A.fmov_sw(16, n), A.fmov_sw(17, m), A.v3same('uabd', 0, 0, 16, 16, 17), A.uaddlv8(16, 16), A.fmov_ws(W16, 16))
    t.emit(A.mov_reg(d, W16) if a is None else A.add_reg(d, W16, a))


@emitter('arm_SXTB16', 'arm_SXTAB16', 'arm_UXTAB16')
def extend16(t):
    """two bytes of m (rotated) widened to halfwords, added to n's halfwords in the A forms"""
    f, name = t.f, t.insn.name[4:]
    d, m, n = f['d'], f['m'], f.get('n')
    if not _no_pc(t, d, m, *(() if n is None else (n,))): return
    fn = A.sbfm if name[0] == 'S' else A.ubfm
    src = m
    if f['r']: t.emit(A.ror_imm(W15, m, 8 * f['r'])); src = W15
    t.emit(fn(W16, src, 0, 7), fn(W17, src, 16, 23))
    if n is not None: t.emit(A.add_reg(W16, W16, n), A.add_reg(W17, W17, n, 'lsr', 16))
    t.emit(A.bfm(W16, W17, 16, 15), A.mov_reg(d, W16))


@emitter('arm_SSAT16', 'arm_USAT16')
def ssat16(t):
    f, signed = t.f, t.insn.name == 'arm_SSAT16'
    d, n, sat = f['d'], f['n'], f['v']
    if not _no_pc(t, d, n): return
    t.emit(A.mrs_nzcv(W24), A.sbfm(W16, n, 0, 15, sf=1))
    _sat(t, W16, sat + 1 if signed else sat, signed)
    t.emit(A.mov_reg(W17, W15), A.sbfm(W16, n, 16, 31, sf=1))
    _sat(t, W16, sat + 1 if signed else sat, signed)
    t.emit(A.bfm(W17, W15, 16, 15), A.mov_reg(d, W17), A.msr_nzcv(W24))


@emitter('arm_SMUAD', 'arm_SMUSD', 'arm_SMLAD', 'arm_SMLSD', 'arm_SMLALD', 'arm_SMLSLD')
def dual_mul(t):
    """n's halfwords times m's (exchanged by M), the two products added or subtracted, plus a word or a doubleword. Q: the 32-bit sum does not fit"""
    f, name = t.f, t.insn.name[4:]
    d, n, m, a = f['d'], f['n'], f['m'], f.get('a')
    if not _no_pc(t, d, n, m, *(() if a is None else (a,))): return
    long, minus = name in ('SMLALD', 'SMLSLD'), name in ('SMUSD', 'SMLSD', 'SMLSLD')
    if long and d == a: return t.undef()
    _half(t, W16, n, 0); _half(t, W17, m, f['M'])
    if long: _acc64(t, W22, d, a)
    elif a is not None: t.emit(A.sbfm(W22, a, 0, 31, sf=1))
    t.emit(A.smaddl(W15, W16, W17, ZR if a is None else W22))
    _half(t, W16, n, 1); _half(t, W17, m, 1 - f['M'])
    t.emit((A.smsubl if minus else A.smaddl)(W15, W16, W17, W15))
    if long: return t.emit(A.mov_reg(a, W15), A.ubfm(d, W15, 32, 63, sf=1))
    t.emit(A.sbfm(W22, W15, 0, 31, sf=1), A.eor_reg(W22, W22, W15, sf=1), A.ubfm(W22, W22, 63, 63, sf=1))   # bit 63 of the difference: it did not fit
    _q_or(t, W22)
    t.emit(A.mov_reg(d, W15))


@emitter('arm_SETEND')
def setend(t):
    if t.f['e']: t.undef()   # little-endian, which it always is here; big-endian data is not translated
