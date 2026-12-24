"""VFP (scalar floating point). The guest register file lives in Ctx.vfp: d[n] at VFP + 8n, s[n] at VFP + 4n (s[2n] and
s[2n+1] are d[n]'s low and high halves). Arithmetic loads its operands into v16-v19, operates and stores back; moves,
loads and stores go through w16/x16/x17 without touching FP registers. Host FPCR holds FPSCR's mode bits (RMode, FZ, DN,
AHP sit at the same positions): the host sets it from Ctx.fpscr on entry and VMSR updates both. FPSCR.NZCV lives in
Ctx.fpscr. Cumulative exception flags are not modelled. Short vectors (FPSCR.Len/Stride) are not supported."""
from . import a64 as A
from . import ctx as C
from .regmap import W15, W16, W17, W24, ZR
from .translate import emitter

V0, V1, V2, V3 = 16, 17, 18, 19     # host FP registers used as scratch (caller-saved in AAPCS64)
FP_MODE_LSB, FP_MODE_WIDTH = 22, 5  # FPSCR/FPCR bits 26:22: AHP, DN, FZ, RMode


def S(v, b): return v << 1 | b
def Dr(v, b): return b << 4 | v
def rn(z, v, b): return Dr(v, b) if z else S(v, b)
def off(z, r): return C.VFP + (8 if z else 4) * r


def fload(t, z, host, r): t.emit(A.fldst('ldr', 'd' if z else 's', host, 28, off(z, r)))
def fstore(t, z, host, r): t.emit(A.fldst('str', 'd' if z else 's', host, 28, off(z, r)))
def gload(t, z, w, r): t.emit(A.ldst_imm('ldrx' if z else 'ldr', w, 28, off(z, r)))
def gstore(t, z, w, r): t.emit(A.ldst_imm('strx' if z else 'str', w, 28, off(z, r)))


def ops3(t):
    f, z = t.f, t.f['z']
    return z, rn(z, f['d'], f['D']), rn(z, f['n'], f['N']), rn(z, f['m'], f['M'])


SIMPLE3 = {'VADD': 'fadd', 'VSUB': 'fsub', 'VMUL': 'fmul', 'VDIV': 'fdiv', 'VMAXNM': 'fmaxnm', 'VMINNM': 'fminnm'}
FUSED = {'VFMA': 'fmadd', 'VFMS': 'fmsub', 'VFNMA': 'fnmadd', 'VFNMS': 'fnmsub'}   # A64 forms take the addend as a = d


@emitter(*(f'vfp_{k}' for k in list(SIMPLE3) + list(FUSED) + ['VNMUL', 'VMLA', 'VMLS', 'VNMLA', 'VNMLS', 'VSEL']))
def arith(t):
    name = t.insn.name[4:]
    z, d, n, m = ops3(t)
    fload(t, z, V1, n)
    fload(t, z, V2, m)
    if name in SIMPLE3: t.emit(A.fp2(SIMPLE3[name], z, V0, V1, V2))
    elif name == 'VSEL':
        cc = t.f['c']
        t.emit(A.fcsel(z, V0, V1, V2, ('eq', 'vs', 'ge', 'gt')[cc]))
    elif name == 'VNMUL': t.emit(A.fp2('fmul', z, V0, V1, V2), A.fp1('fneg', z, V0, V0))   # FPNeg(FPMul), as A32 defines it
    else:
        fload(t, z, V0, d)
        if name in FUSED: t.emit(A.fp3(FUSED[name], z, V0, V1, V2, V0))
        else:   # not fused: the product is rounded, then added (A32 VMLA/VMLS/VNMLA/VNMLS)
            t.emit(A.fp2('fmul', z, V3, V1, V2))
            if name in ('VMLS', 'VNMLA'): t.emit(A.fp1('fneg', z, V3, V3))
            if name in ('VNMLA', 'VNMLS'): t.emit(A.fp1('fneg', z, V0, V0))
            t.emit(A.fp2('fadd', z, V0, V0, V3))
    fstore(t, z, V0, d)


UNARY = {'VABS': 'fabs', 'VNEG': 'fneg', 'VSQRT': 'fsqrt', 'VRINTZ': 'frintz', 'VRINTR': 'frinti', 'VRINTX': 'frintx'}


@emitter('vfp_VMOV_reg', *(f'vfp_{k}' for k in UNARY))
def unary(t):
    f, z, name = t.f, t.f['z'], t.insn.name
    d, m = rn(z, f['d'], f['D']), rn(z, f['m'], f['M'])
    if name == 'vfp_VMOV_reg':
        gload(t, z, W16, m); gstore(t, z, W16, d)
        return
    fload(t, z, V1, m)
    t.emit(A.fp1(UNARY[name[4:]], z, V0, V1))
    fstore(t, z, V0, d)


def _fpscr_nzcv_from_host(t):
    """Ctx.fpscr[31:28] = host NZCV (just set by an fcmp); guest NZCV restored from x24"""
    t.emit(A.mrs_nzcv(W16), A.ldr_imm(W17, 28, C.FPSCR), A.lsl_imm(W17, W17, 4), A.lsr_imm(W17, W17, 4),
           A.orr_reg(W17, W17, W16), A.str_imm(W17, 28, C.FPSCR), A.msr_nzcv(W24))


@emitter('vfp_VCMP', 'vfp_VCMP_zero')
def vcmp(t):   # vcmpe differs only in the exception flags it raises, which are not modelled
    f, z = t.f, t.f['z']
    fload(t, z, V0, rn(z, f['d'], f['D']))
    zero = t.insn.name == 'vfp_VCMP_zero'
    if not zero: fload(t, z, V1, rn(z, f['m'], f['M']))
    t.emit(A.mrs_nzcv(W24), A.fcmp(z, V0, None if zero else V1))
    _fpscr_nzcv_from_host(t)


@emitter('vfp_VMRS')
def vmrs(t):
    tt = t.f['t']
    if tt == 15:   # APSR_nzcv = FPSCR.NZCV
        t.emit(A.ldr_imm(W16, 28, C.FPSCR), A.lsr_imm(W16, W16, 28), A.lsl_imm(W16, W16, 28), A.msr_nzcv(W16))
    else: t.emit(A.ldr_imm(tt, 28, C.FPSCR))


@emitter('vfp_VMSR')
def vmsr(t):
    tt = t.f['t']
    if tt == 15: return t.undef()
    t.emit(A.str_imm(tt, 28, C.FPSCR), A.ubfx(W16, tt, FP_MODE_LSB, FP_MODE_WIDTH), A.lsl_imm(W16, W16, FP_MODE_LSB),
           A.msr_fpcr(W16))


@emitter('vfp_VCVT_from_int')
def cvt_from_int(t):
    f, z = t.f, t.f['z']
    t.emit(A.ldr_imm(W16, 28, off(0, S(f['m'], f['M']))), A.cvtf(bool(f['s']), z, V0, W16))
    fstore(t, z, V0, rn(z, f['d'], f['D']))


@emitter('vfp_VCVT_to_s32', 'vfp_VCVT_to_u32')
def cvt_to_int(t):
    f, z = t.f, t.f['z']
    fload(t, z, V1, rn(z, f['m'], f['M']))
    if not f['r']: t.emit(A.fp1('frinti', z, V1, V1))   # round by FPSCR.RMode first; the conversion is then exact
    t.emit(A.fcvtz(t.insn.name == 'vfp_VCVT_to_s32', z, W16, V1), A.str_imm(W16, 28, off(0, S(f['d'], f['D']))))


@emitter('vfp_VCVT_f_to_f')
def cvt_f_to_f(t):
    f, z = t.f, t.f['z']
    fload(t, z, V1, rn(z, f['m'], f['M']))
    t.emit(A.fp1('fcvt_s' if z else 'fcvt_d', z, V0, V1))
    fstore(t, 1 - z, V0, rn(1 - z, f['d'], f['D']))


def expand_imm(imm8, z):
    """VFPExpandImm"""
    sign, b6, rest = imm8 >> 7, imm8 >> 6 & 1, imm8 & 0x3F
    if z: return sign << 63 | ((0x3FC if b6 else 0x400) | rest >> 4) << 52 | (rest & 15) << 48
    return sign << 31 | ((0x7C if b6 else 0x80) | rest >> 4) << 23 | (rest & 15) << 19


@emitter('vfp_VMOV_imm')
def vmov_imm(t):
    f, z = t.f, t.f['z']
    d = rn(z, f['d'], f['D'])
    v = expand_imm(f['v'], z)
    if z:
        t.const(W16, v >> 32)
        t.emit(A.str_imm(ZR, 28, off(1, d)), A.str_imm(W16, 28, off(1, d) + 4))
    else:
        t.const(W16, v)
        t.emit(A.str_imm(W16, 28, off(0, d)))


def _core(t, *regs):
    if 15 in regs:
        t.undef()
        return False
    return True


@emitter('vfp_VMOV_u32_f32', 'vfp_VMOV_f32_u32')
def vmov_s_core(t):
    f = t.f
    if not _core(t, f['t']): return
    at = off(0, S(f['n'], f['N']))
    t.emit((A.str_imm if t.insn.name == 'vfp_VMOV_u32_f32' else A.ldr_imm)(f['t'], 28, at))


@emitter('vfp_VMOV_u32_f64', 'vfp_VMOV_f64_u32', 'vfp_VMOV_from_i32', 'vfp_VMOV_to_i32')
def vmov_lane_core(t):
    f, name = t.f, t.insn.name
    if not _core(t, f['t']): return
    if name == 'vfp_VMOV_u32_f64': d, store = Dr(f['d'], f['D']), True
    else: d, store = Dr(f['n'], f['N']), name in ('vfp_VMOV_from_i32',)
    at = off(1, d) + 4 * f.get('i', 0)
    t.emit((A.str_imm if store else A.ldr_imm)(f['t'], 28, at))


@emitter('vfp_VMOV_2u32_f64', 'vfp_VMOV_f64_2u32', 'vfp_VMOV_2u32_2f32', 'vfp_VMOV_2f32_2u32')
def vmov_pair_core(t):
    f, name = t.f, t.insn.name
    tt, t2 = f['t'], f['u']
    if not _core(t, tt, t2): return
    to_fp = name in ('vfp_VMOV_2u32_f64', 'vfp_VMOV_2u32_2f32')
    if name.endswith('f64') or name == 'vfp_VMOV_f64_2u32': at = off(1, Dr(f['m'], f['M']))
    else:
        s = S(f['m'], f['M'])
        if s == 31: return t.undef()
        at = off(0, s)
    if not to_fp and tt == t2: return t.undef()
    op = A.str_imm if to_fp else A.ldr_imm
    t.emit(op(tt, 28, at), op(t2, 28, at + 4))


def _transfer(t, load, z, first, count, base=W16):
    """count S (z=0) or D (z=1) registers from first, to or from guest memory at [x<base>]"""
    size = 8 if z else 4
    for i in range(count):
        if load: t.emit(A.ldst_imm('ldrx' if z else 'ldr', W17, base, size * i)); gstore(t, z, W17, first + i)
        else: gload(t, z, W17, first + i); t.emit(A.ldst_imm('strx' if z else 'str', W17, base, size * i))


@emitter('vfp_VLDR', 'vfp_VSTR')
def vldr(t):
    f, z = t.f, t.f['z']
    n, imm = f['n'], 4 * f['v']
    if n == 15: t.gaddr(W16, ((t.pc + 8) & ~3) + (imm if f['U'] else -imm))
    else: t.emit((A.add_imm if f['U'] else A.sub_imm)(W16, n, imm))
    _transfer(t, t.insn.name == 'vfp_VLDR', z, rn(z, f['d'], f['D']), 1)


def _count(t, z, first, imm8):
    count = imm8 >> 1 if z else imm8
    if count == 0 or first + count > 32 or (z and count > 16):
        t.undef()
        return None
    return count


@emitter('vfp_VPUSH', 'vfp_VPOP')
def vpush(t):
    f, z = t.f, t.f['z']
    first = rn(z, f['d'], f['D'])
    count = _count(t, z, first, f['v'])
    if count is None: return
    if t.insn.name == 'vfp_VPUSH':
        t.emit(A.sub_imm(13, 13, 4 * f['v']))
        _transfer(t, False, z, first, count, base=13)
    else:
        _transfer(t, True, z, first, count, base=13)
        t.emit(A.add_imm(13, 13, 4 * f['v']))


@emitter('vfp_VLDM_a1', 'vfp_VLDM_a2', 'vfp_VSTM_a1', 'vfp_VSTM_a2')
def vldm(t):
    f, name = t.f, t.insn.name
    z = int(name.endswith('a1'))
    p, u, w, n = f['p'], f['u'], f['w'], f['n']
    if p == u or n == 15: return t.undef()   # p == u: VLDR/VSTR's space or undefined; pc base: unpredictable with writeback
    first = rn(z, f['d'], f['D'])
    count = _count(t, z, first, f['v'])
    if count is None: return
    imm = 4 * f['v']
    if p: t.emit(A.sub_imm(W16, n, imm))   # DB
    else: t.emit(A.mov_reg(W16, n))       # IA
    _transfer(t, name.startswith('vfp_VLDM'), z, first, count)
    if w: t.emit(A.sub_imm(n, n, imm) if p else A.add_imm(n, n, imm))


@emitter('vfp_VCVTB', 'vfp_VCVTT')
def cvt_half(t):
    """half precision in the bottom (B) or top (T) half of a single register; writing one leaves the other half alone"""
    f, z = t.f, t.f['z']
    top = 2 if t.insn.name == 'vfp_VCVTT' else 0
    if f['o']:
        fload(t, z, V1, rn(z, f['m'], f['M']))
        t.emit(A.fcvt_half(True, z, V0, V1), A.fmov_ws(W16, V0), A.strh_imm(W16, 28, off(0, S(f['d'], f['D'])) + top))
    else:
        t.emit(A.ldrh_imm(W16, 28, off(0, S(f['m'], f['M'])) + top), A.fmov_sw(V1, W16), A.fcvt_half(False, z, V0, V1))
        fstore(t, z, V0, rn(z, f['d'], f['D']))


@emitter('vfp_VCVT_from_fixed', 'vfp_VCVT_to_fixed')
def cvt_fixed(t):
    """fixed point (16 or 32 bits, any number of fraction bits) in the register itself. To fixed rounds toward zero; from fixed rounds to nearest whatever FPSCR says"""
    f, z, signed = t.f, t.f['z'], not t.f['U']
    d, size = rn(z, f['d'], f['D']), 32 if f['x'] else 16
    fbits = size - (f['v'] << 1 | f['i'])
    if fbits < 0: return t.undef()
    ext = A.sbfm if signed else A.ubfm
    if t.insn.name == 'vfp_VCVT_from_fixed':
        t.emit(A.ldr_imm(W16, 28, off(z, d)))
        if size == 16: t.emit(ext(W16, W16, 0, 15))
        nearest = size == 32 and not z   # 32 bits do not fit a single's 24: the only inexact one
        if nearest: t.emit(A.mrs_fpcr(W24), A.bfm(W24, ZR, 10, 1), A.msr_fpcr(W24))   # RMode (bits 23:22) = nearest
        t.emit(A.fixed(False, signed, z, V0, W16, fbits) if fbits else A.cvtf(signed, z, V0, W16))
        if nearest: t.emit(A.ldr_imm(W24, 28, C.FPSCR), A.and_fp_mode(W24, W24), A.msr_fpcr(W24))
        return fstore(t, z, V0, d)
    fload(t, z, V1, d)
    t.emit(A.fixed(True, signed, z, W16, V1, fbits) if fbits else A.fcvtz(signed, z, W16, V1))
    if size == 16:   # saturated to 32 bits so far
        t.emit(A.mrs_nzcv(W24))
        t.const(W17, 0x7FFF if signed else 0xFFFF)
        t.emit(A.subs_reg(ZR, W16, W17), A.csel(W16, W17, W16, 'gt' if signed else 'hi'))
        if signed: t.emit(A.movn(W17, 0x7FFF), A.subs_reg(ZR, W16, W17), A.csel(W16, W17, W16, 'lt'))
        t.emit(A.msr_nzcv(W24))
    if z: t.emit(A.sbfm(W16, W16, 0, 31, sf=1) if signed else A.mov_reg(W16, W16))   # to the register's own size
    gstore(t, z, W16, d)
