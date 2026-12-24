"""AArch64 instruction encoders for the a32 translator: the integer, memory, exclusive, barrier and branch forms it emits.
Register numbers are 0-31 (31 is wzr/xzr or sp, as the instruction defines). sf=0 encodes the 32-bit (w) form, sf=1 the
64-bit (x) form. Every encoder raises ValueError for an operand it cannot encode. Standard library only."""

CONDS = {'eq': 0, 'ne': 1, 'cs': 2, 'hs': 2, 'cc': 3, 'lo': 3, 'mi': 4, 'pl': 5, 'vs': 6, 'vc': 7, 'hi': 8, 'ls': 9,
         'ge': 10, 'lt': 11, 'gt': 12, 'le': 13, 'al': 14, 'nv': 15}
SHIFTS = {'lsl': 0, 'lsr': 1, 'asr': 2, 'ror': 3}
BARRIERS = {'oshld': 1, 'oshst': 2, 'osh': 3, 'nshld': 5, 'nshst': 6, 'nsh': 7, 'ishld': 9, 'ishst': 10, 'ish': 11,
            'ld': 13, 'st': 14, 'sy': 15}


def reg(r):
    if not 0 <= r <= 31: raise ValueError(f'register {r}')
    return r


def _u(v, bits, what):
    if not 0 <= v < 1 << bits: raise ValueError(f'{what} {v:#x} does not fit {bits} bits')
    return v


def cond(c):
    if isinstance(c, int): return _u(c, 4, 'condition')
    if c not in CONDS: raise ValueError(f'condition {c!r}')
    return CONDS[c]


def _rrr(base, d, n, m, sf=0): return base | sf << 31 | reg(m) << 16 | reg(n) << 5 | reg(d)


# --- data processing, shifted register

def _shifted(base, d, n, m, shift, amount, sf, allow_ror):
    s = SHIFTS.get(shift)
    if s is None or (s == 3 and not allow_ror): raise ValueError(f'shift {shift!r}')
    _u(amount, 6 if sf else 5, 'shift amount')
    return base | sf << 31 | s << 22 | reg(m) << 16 | amount << 10 | reg(n) << 5 | reg(d)


def add_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x0B000000, d, n, m, shift, amount, sf, False)
def adds_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x2B000000, d, n, m, shift, amount, sf, False)
def sub_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x4B000000, d, n, m, shift, amount, sf, False)
def subs_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x6B000000, d, n, m, shift, amount, sf, False)
def and_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x0A000000, d, n, m, shift, amount, sf, True)
def bic_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x0A200000, d, n, m, shift, amount, sf, True)
def orr_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x2A000000, d, n, m, shift, amount, sf, True)
def orn_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x2A200000, d, n, m, shift, amount, sf, True)
def eor_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x4A000000, d, n, m, shift, amount, sf, True)
def eon_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x4A200000, d, n, m, shift, amount, sf, True)
def ands_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x6A000000, d, n, m, shift, amount, sf, True)
def bics_reg(d, n, m, shift='lsl', amount=0, sf=0): return _shifted(0x6A200000, d, n, m, shift, amount, sf, True)
def mov_reg(d, m, sf=0): return orr_reg(d, 31, m, sf=sf)


# --- immediates

def _addsub_imm(base, d, n, imm, shift12, sf):
    return base | sf << 31 | int(shift12) << 22 | _u(imm, 12, 'imm12') << 10 | reg(n) << 5 | reg(d)


def add_imm(d, n, imm, shift12=False, sf=0): return _addsub_imm(0x11000000, d, n, imm, shift12, sf)
def adds_imm(d, n, imm, shift12=False, sf=0): return _addsub_imm(0x31000000, d, n, imm, shift12, sf)
def sub_imm(d, n, imm, shift12=False, sf=0): return _addsub_imm(0x51000000, d, n, imm, shift12, sf)
def subs_imm(d, n, imm, shift12=False, sf=0): return _addsub_imm(0x71000000, d, n, imm, shift12, sf)


def _mov_wide(base, d, imm16, shift, sf):
    if shift % 16 or shift >= (64 if sf else 32): raise ValueError(f'move-wide shift {shift}')
    return base | sf << 31 | shift // 16 << 21 | _u(imm16, 16, 'imm16') << 5 | reg(d)


def movz(d, imm16, shift=0, sf=0): return _mov_wide(0x52800000, d, imm16, shift, sf)
def movk(d, imm16, shift=0, sf=0): return _mov_wide(0x72800000, d, imm16, shift, sf)
def movn(d, imm16, shift=0, sf=0): return _mov_wide(0x12800000, d, imm16, shift, sf)


def mov_imm32(d, value):
    """[words] loading a 32-bit constant into wd (one or two instructions)"""
    value &= 0xFFFFFFFF
    lo, hi = value & 0xFFFF, value >> 16
    if hi == 0: return [movz(d, lo)]
    if lo == 0: return [movz(d, hi, 16)]
    if hi == 0xFFFF: return [movn(d, lo ^ 0xFFFF)]
    return [movz(d, lo), movk(d, hi, 16)]


# --- carry, shifts by register, multiply, bit ops

def adc(d, n, m, sf=0): return _rrr(0x1A000000, d, n, m, sf)
def adcs(d, n, m, sf=0): return _rrr(0x3A000000, d, n, m, sf)
def sbc(d, n, m, sf=0): return _rrr(0x5A000000, d, n, m, sf)
def sbcs(d, n, m, sf=0): return _rrr(0x7A000000, d, n, m, sf)
def lslv(d, n, m, sf=0): return _rrr(0x1AC02000, d, n, m, sf)
def lsrv(d, n, m, sf=0): return _rrr(0x1AC02400, d, n, m, sf)
def asrv(d, n, m, sf=0): return _rrr(0x1AC02800, d, n, m, sf)
def rorv(d, n, m, sf=0): return _rrr(0x1AC02C00, d, n, m, sf)
def madd(d, n, m, a, sf=0): return _rrr(0x1B000000, d, n, m, sf) | reg(a) << 10
def msub(d, n, m, a, sf=0): return _rrr(0x1B008000, d, n, m, sf) | reg(a) << 10
def smaddl(d, n, m, a): return 0x9B200000 | reg(m) << 16 | reg(a) << 10 | reg(n) << 5 | reg(d)   # xd = xa + wn * wm, signed
def umaddl(d, n, m, a): return 0x9BA00000 | reg(m) << 16 | reg(a) << 10 | reg(n) << 5 | reg(d)
def sdiv(d, n, m, sf=0): return _rrr(0x1AC00C00, d, n, m, sf)   # x / 0 = 0, INT_MIN / -1 = INT_MIN, as A32's SDIV
def udiv(d, n, m, sf=0): return _rrr(0x1AC00800, d, n, m, sf)
def smsubl(d, n, m, a): return 0x9B208000 | reg(m) << 16 | reg(a) << 10 | reg(n) << 5 | reg(d)   # xd = xa - wn * wm, signed
def clz(d, n): return 0x5AC01000 | reg(n) << 5 | reg(d)
def rbit(d, n): return 0x5AC00000 | reg(n) << 5 | reg(d)
def rev(d, n): return 0x5AC00800 | reg(n) << 5 | reg(d)
def rev16(d, n): return 0x5AC00400 | reg(n) << 5 | reg(d)


def _bitfield(base, d, n, immr, imms, sf):
    w = 6 if sf else 5
    return base | sf << 31 | sf << 22 | _u(immr, w, 'immr') << 16 | _u(imms, w, 'imms') << 10 | reg(n) << 5 | reg(d)


def ubfm(d, n, immr, imms, sf=0): return _bitfield(0x53000000, d, n, immr, imms, sf)
def sbfm(d, n, immr, imms, sf=0): return _bitfield(0x13000000, d, n, immr, imms, sf)
def bfm(d, n, immr, imms, sf=0): return _bitfield(0x33000000, d, n, immr, imms, sf)
def extr(d, n, m, lsb): return 0x13800000 | reg(m) << 16 | _u(lsb, 5, 'lsb') << 10 | reg(n) << 5 | reg(d)
def ubfx(d, n, lsb, width): return ubfm(d, n, lsb, lsb + width - 1)
def sbfx(d, n, lsb, width): return sbfm(d, n, lsb, lsb + width - 1)
def lsl_imm(d, n, s): return ubfm(d, n, -s % 32, 31 - s) if s else mov_reg(d, n)
def lsr_imm(d, n, s): return ubfm(d, n, s, 31)
def asr_imm(d, n, s): return sbfm(d, n, s, 31)
def ror_imm(d, n, s): return extr(d, n, n, s)


# --- conditional select and compare, flags

def csel(d, n, m, c, sf=0): return _rrr(0x1A800000, d, n, m, sf) | cond(c) << 12
def csinc(d, n, m, c, sf=0): return _rrr(0x1A800400, d, n, m, sf) | cond(c) << 12
def csinv(d, n, m, c, sf=0): return _rrr(0x5A800000, d, n, m, sf) | cond(c) << 12
def csneg(d, n, m, c, sf=0): return _rrr(0x5A800400, d, n, m, sf) | cond(c) << 12
def cset(d, c): return csinc(d, 31, 31, cond(c) ^ 1)
def ccmp_imm(n, imm5, nzcv, c, sf=0): return 0x7A400800 | sf << 31 | _u(imm5, 5, 'imm5') << 16 | cond(c) << 12 | reg(n) << 5 | _u(nzcv, 4, 'nzcv')
def ccmp_reg(n, m, nzcv, c, sf=0): return 0x7A400000 | sf << 31 | reg(m) << 16 | cond(c) << 12 | reg(n) << 5 | _u(nzcv, 4, 'nzcv')
def mrs_nzcv(t): return 0xD53B4200 | reg(t)
def msr_nzcv(t): return 0xD51B4200 | reg(t)


# --- loads and stores

_LDST = {   # name: (unsigned-offset base, scale, register-offset base)
    'ldr': (0xB9400000, 4, 0xB8600800), 'str': (0xB9000000, 4, 0xB8200800),
    'ldrx': (0xF9400000, 8, 0xF8600800), 'strx': (0xF9000000, 8, 0xF8200800),
    'ldrb': (0x39400000, 1, 0x38600800), 'strb': (0x39000000, 1, 0x38200800),
    'ldrh': (0x79400000, 2, 0x78600800), 'strh': (0x79000000, 2, 0x78200800),
    'ldrsb': (0x39C00000, 1, 0x38E00800), 'ldrsh': (0x79C00000, 2, 0x78E00800),
    'ldrsw': (0xB9800000, 4, 0xB8A00800),
}


def ldst_imm(kind, t, n, offset):
    base, scale, _ = _LDST[kind]
    if offset % scale: raise ValueError(f'{kind} offset {offset:#x} not a multiple of {scale}')
    return base | _u(offset // scale, 12, 'scaled offset') << 10 | reg(n) << 5 | reg(t)


def ldst_reg(kind, t, n, m, extend='lsl', shift=False):
    """[xn, xm] (extend 'lsl') or [xn, wm, uxtw|sxtw], optionally scaled by the access size"""
    option = {'uxtw': 2, 'lsl': 3, 'sxtw': 6}[extend]
    return _LDST[kind][2] | reg(m) << 16 | option << 13 | int(shift) << 12 | reg(n) << 5 | reg(t)


def ldr_imm(t, n, off, sf=0): return ldst_imm('ldrx' if sf else 'ldr', t, n, off)
def str_imm(t, n, off, sf=0): return ldst_imm('strx' if sf else 'str', t, n, off)
def ldrb_imm(t, n, off): return ldst_imm('ldrb', t, n, off)
def ldrh_imm(t, n, off): return ldst_imm('ldrh', t, n, off)
def ldrsb_imm(t, n, off): return ldst_imm('ldrsb', t, n, off)
def ldrsh_imm(t, n, off): return ldst_imm('ldrsh', t, n, off)
def strb_imm(t, n, off): return ldst_imm('strb', t, n, off)
def strh_imm(t, n, off): return ldst_imm('strh', t, n, off)
def ldr_reg_uxtw(t, n, m): return ldst_reg('ldr', t, n, m, 'uxtw')
def ldr_reg(t, n, m, sf=0, shift=False): return ldst_reg('ldrx' if sf else 'ldr', t, n, m, 'lsl', shift)


# --- exclusives and barriers

def ldxr(t, n, sf=0): return (0xC85F7C00 if sf else 0x885F7C00) | reg(n) << 5 | reg(t)
def ldxrb(t, n): return 0x085F7C00 | reg(n) << 5 | reg(t)
def ldxrh(t, n): return 0x485F7C00 | reg(n) << 5 | reg(t)
def stxr(s, t, n, sf=0): return (0xC8007C00 if sf else 0x88007C00) | reg(s) << 16 | reg(n) << 5 | reg(t)
def stxrb(s, t, n): return 0x08007C00 | reg(s) << 16 | reg(n) << 5 | reg(t)
def stxrh(s, t, n): return 0x48007C00 | reg(s) << 16 | reg(n) << 5 | reg(t)
def ldxp(t, t2, n): return 0x887F0000 | reg(t2) << 10 | reg(n) << 5 | reg(t)
def stxp(s, t, t2, n): return 0x88200000 | reg(s) << 16 | reg(t2) << 10 | reg(n) << 5 | reg(t)
def ldar(t, n): return 0x88DFFC00 | reg(n) << 5 | reg(t)
def ldarb(t, n): return 0x08DFFC00 | reg(n) << 5 | reg(t)
def ldarh(t, n): return 0x48DFFC00 | reg(n) << 5 | reg(t)
def stlr(t, n): return 0x889FFC00 | reg(n) << 5 | reg(t)
def stlrb(t, n): return 0x089FFC00 | reg(n) << 5 | reg(t)
def stlrh(t, n): return 0x489FFC00 | reg(n) << 5 | reg(t)
def ldaxr(t, n): return 0x885FFC00 | reg(n) << 5 | reg(t)
def ldaxrb(t, n): return 0x085FFC00 | reg(n) << 5 | reg(t)
def ldaxrh(t, n): return 0x485FFC00 | reg(n) << 5 | reg(t)
def ldaxp(t, t2, n): return 0x887F8000 | reg(t2) << 10 | reg(n) << 5 | reg(t)
def stlxr(s, t, n): return 0x8800FC00 | reg(s) << 16 | reg(n) << 5 | reg(t)
def stlxrb(s, t, n): return 0x0800FC00 | reg(s) << 16 | reg(n) << 5 | reg(t)
def stlxrh(s, t, n): return 0x4800FC00 | reg(s) << 16 | reg(n) << 5 | reg(t)
def stlxp(s, t, t2, n): return 0x88208000 | reg(s) << 16 | reg(t2) << 10 | reg(n) << 5 | reg(t)
def dmb(kind='ish'): return 0xD50330BF | BARRIERS[kind] << 8
def dsb(kind='sy'): return 0xD503309F | BARRIERS[kind] << 8
def isb(): return 0xD5033FDF
def clrex(): return 0xD5033F5F


# --- branches and system

def _rel(frm, to, bits, what):
    off = to - frm
    if off % 4: raise ValueError(f'{what} target {to:#x} not word aligned')
    off >>= 2
    if not -(1 << (bits - 1)) <= off < 1 << (bits - 1): raise ValueError(f'{what} from {frm:#x} to {to:#x} out of range')
    return off & ((1 << bits) - 1)


def b(frm, to): return 0x14000000 | _rel(frm, to, 26, 'b')
def bl(frm, to): return 0x94000000 | _rel(frm, to, 26, 'bl')
def b_cond(c, frm, to): return 0x54000000 | _rel(frm, to, 19, 'b.cond') << 5 | cond(c)
def cbz(t, frm, to, sf=0): return 0x34000000 | sf << 31 | _rel(frm, to, 19, 'cbz') << 5 | reg(t)
def cbnz(t, frm, to, sf=0): return 0x35000000 | sf << 31 | _rel(frm, to, 19, 'cbnz') << 5 | reg(t)
def tbz(t, bit, frm, to): return 0x36000000 | (bit >> 5) << 31 | (_u(bit, 6, 'bit') & 31) << 19 | _rel(frm, to, 14, 'tbz') << 5 | reg(t)
def tbnz(t, bit, frm, to): return 0x37000000 | (bit >> 5) << 31 | (_u(bit, 6, 'bit') & 31) << 19 | _rel(frm, to, 14, 'tbnz') << 5 | reg(t)
def br(n): return 0xD61F0000 | reg(n) << 5
def blr(n): return 0xD63F0000 | reg(n) << 5
def ret(n=30): return 0xD65F0000 | reg(n) << 5
def brk(imm): return 0xD4200000 | _u(imm, 16, 'brk imm') << 5
def nop(): return 0xD503201F


# --- SIMD&FP: scalar floating point (ftype 0 single, 1 double) and SIMD&FP register loads/stores

FLDST = {('ldr', 's'): (0xBD400000, 4), ('str', 's'): (0xBD000000, 4), ('ldr', 'd'): (0xFD400000, 8),
         ('str', 'd'): (0xFD000000, 8), ('ldr', 'q'): (0x3DC00000, 16), ('str', 'q'): (0x3D800000, 16)}


def fldst(kind, size, t, n, offset=0):
    """ldr/str s|d|q<t>, [x<n>, #offset] (unsigned, scaled offset)"""
    base, scale = FLDST[(kind, size)]
    if offset % scale or not 0 <= offset // scale < 4096: raise ValueError(f'{kind} {size} offset {offset}')
    return base | (offset // scale) << 10 | reg(n) << 5 | reg(t)


FP2 = {'fmul': 0, 'fdiv': 1, 'fadd': 2, 'fsub': 3, 'fmax': 4, 'fmin': 5, 'fmaxnm': 6, 'fminnm': 7, 'fnmul': 8}
FP1 = {'fmov': 0, 'fabs': 1, 'fneg': 2, 'fsqrt': 3, 'fcvt_s': 4, 'fcvt_d': 5, 'frintn': 8, 'frintp': 9, 'frintm': 10,
       'frintz': 11, 'frinta': 12, 'frintx': 14, 'frinti': 15}
FP3 = {'fmadd': (0, 0), 'fmsub': (0, 1), 'fnmadd': (1, 0), 'fnmsub': (1, 1)}


def fp2(op, ft, d, n, m): return 0x1E200800 | ft << 22 | reg(m) << 16 | FP2[op] << 12 | reg(n) << 5 | reg(d)
def fp1(op, ft, d, n): return 0x1E204000 | ft << 22 | FP1[op] << 15 | reg(n) << 5 | reg(d)   # fcvt_s/_d: to single/double


def fp3(op, ft, d, n, m, a):
    o1, o0 = FP3[op]
    return 0x1F000000 | ft << 22 | o1 << 21 | reg(m) << 16 | o0 << 15 | reg(a) << 10 | reg(n) << 5 | reg(d)


def fcmp(ft, n, m):   # m None: compare with +0.0
    return 0x1E202000 | ft << 22 | (0 if m is None else reg(m)) << 16 | reg(n) << 5 | (8 if m is None else 0)


def fcsel(ft, d, n, m, c): return 0x1E200C00 | ft << 22 | reg(m) << 16 | cond(c) << 12 | reg(n) << 5 | reg(d)
def cvtf(signed, ft, d, n): return 0x1E220000 | ft << 22 | (0 if signed else 1) << 16 | reg(n) << 5 | reg(d)   # [su]cvtf from w<n>
def fcvtz(signed, ft, d, n): return 0x1E380000 | ft << 22 | (0 if signed else 1) << 16 | reg(n) << 5 | reg(d)  # fcvtz[su] to w<d>
def mrs_fpcr(t): return 0xD53B4400 | reg(t)
def msr_fpcr(t): return 0xD51B4400 | reg(t)
def and_fp_mode(d, n): return 0x120A1000 | reg(n) << 5 | reg(d)   # and wd, wn, #0x07C00000: FPSCR's mode bits (AHP, DN, FZ, RMode)


# --- SIMD vector (Q: 0 = 64-bit, 1 = 128-bit; size: element size 0 b, 1 h, 2 s, 3 d)

VLOGIC = {'and': 0x0E201C00, 'bic': 0x0E601C00, 'orr': 0x0EA01C00, 'orn': 0x0EE01C00, 'eor': 0x2E201C00,
          'bsl': 0x2E601C00, 'bit': 0x2EA01C00, 'bif': 0x2EE01C00}
VPERM = {'uzp1': 0x0E001800, 'trn1': 0x0E002800, 'zip1': 0x0E003800, 'uzp2': 0x0E005800, 'trn2': 0x0E006800,
         'zip2': 0x0E007800}


def vlogic(op, Q, d, n, m): return VLOGIC[op] | Q << 30 | reg(m) << 16 | reg(n) << 5 | reg(d)
def vnot(Q, d, n): return 0x2E205800 | Q << 30 | reg(n) << 5 | reg(d)
def vperm(op, Q, size, d, n, m): return VPERM[op] | Q << 30 | size << 22 | reg(m) << 16 | reg(n) << 5 | reg(d)
def vext(Q, d, n, m, imm4): return 0x2E000000 | Q << 30 | reg(m) << 16 | imm4 << 11 | reg(n) << 5 | reg(d)
def vrev(bits, Q, size, d, n): return {16: 0x0E201800, 32: 0x2E200800, 64: 0x0E200800}[bits] | Q << 30 | size << 22 | reg(n) << 5 | reg(d)
def dup_elem(Q, size, d, n, index): return 0x0E000400 | Q << 30 | (index << (size + 1) | 1 << size) << 16 | reg(n) << 5 | reg(d)


def tbl(Q, d, n, regs, m, tbx=False):
    """tbl/tbx Vd, {Vn..Vn+regs-1}.16b, Vm"""
    return 0x0E000000 | Q << 30 | reg(m) << 16 | (regs - 1) << 13 | int(tbx) << 12 | reg(n) << 5 | reg(d)


def movi8(Q, d, imm8): return 0x0F00E400 | Q << 30 | (imm8 >> 5) << 16 | (imm8 & 31) << 5 | reg(d)
def vfmov(Q, d, imm8): return 0x0F00F400 | Q << 30 | (imm8 >> 5) << 16 | (imm8 & 31) << 5 | reg(d)   # fmov Vd.2s/4s, #VFPExpandImm(imm8)
def cmhs(Q, size, d, n, m): return 0x2E203C00 | Q << 30 | size << 22 | reg(m) << 16 | reg(n) << 5 | reg(d)


V3SAME = {'fadd': 0x0E20D400, 'fsub': 0x0EA0D400, 'fmul': 0x2E20DC00, 'fmax': 0x0E20F400, 'fmin': 0x0EA0F400,
          'faddp': 0x2E20D400, 'frecps': 0x0E20FC00, 'frsqrts': 0x0EA0FC00, 'fcmeq': 0x0E20E400, 'fcmge': 0x2E20E400,
          'fcmgt': 0x2EA0E400, 'add': 0x0E208400, 'sub': 0x2E208400, 'addp': 0x0E20BC00, 'mul': 0x0E209C00,
          'mla': 0x0E209400, 'mls': 0x2E209400, 'cmeq': 0x2E208C00, 'cmgt': 0x0E203400, 'cmge': 0x0E203C00,
          'cmhi': 0x2E203400, 'cmhs': 0x2E203C00}
V2MISC = {'frecpe': 0x0EA1D800, 'frsqrte': 0x2EA1D800, 'urecpe': 0x0EA1C800, 'ursqrte': 0x2EA1C800, 'neg': 0x2E20B800,
          'fneg': 0x2EA0F800, 'cmeq0': 0x0E209800, 'cmge0': 0x2E208800, 'cmgt0': 0x0E208800, 'cmle0': 0x2E209800,
          'cmlt0': 0x0E20A800, 'fcmeq0': 0x0EA0D800, 'fcmge0': 0x2EA0C800, 'fcmgt0': 0x0EA0C800, 'fcmle0': 0x2EA0D800,
          'fcmlt0': 0x0EA0E800, 'scvtf': 0x0E21D800, 'ucvtf': 0x2E21D800, 'fcvtzs': 0x0EA1B800, 'fcvtzu': 0x2EA1B800,
          'aese': 0x4E284800, 'aesd': 0x4E285800, 'aesmc': 0x4E286800, 'aesimc': 0x4E287800, 'sha256su0': 0x5E282800,
          'sha1h': 0x5E280800, 'sha1su1': 0x5E281800}
SHA3 = {'sha1c': 0x5E000000, 'sha1p': 0x5E001000, 'sha1m': 0x5E002000, 'sha1su0': 0x5E003000, 'sha256h': 0x5E004000, 'sha256h2': 0x5E005000, 'sha256su1': 0x5E006000}
FCVT_RM = {'n': (0, 0), 'p': (1, 0), 'm': (2, 0), 'a': (0, 4)}   # rounding letter -> (rmode, opcode for signed)


def v3same(op, Q, size, d, n, m):
    """three-same vector op; for the float ops size is sz (0 single, 1 double)"""
    return V3SAME[op] | Q << 30 | size << 22 | reg(m) << 16 | reg(n) << 5 | reg(d)


def v2misc(op, Q, size, d, n):
    """two-register misc vector op (and the AES/SHA256SU0 forms, which take Q = size = 0)"""
    return V2MISC[op] | Q << 30 | size << 22 | reg(n) << 5 | reg(d)


def sha3(op, d, n, m): return SHA3[op] | reg(m) << 16 | reg(n) << 5 | reg(d)
def dup_gen(Q, size, d, n): return 0x0E000C00 | Q << 30 | (1 << size) << 16 | reg(n) << 5 | reg(d)


def fcvt_rm(rm, signed, ft, d, n):
    """fcvt{n,p,m,a}{s,u} w<d>, s|d<n>"""
    rmode, opcode = FCVT_RM[rm]
    return 0x1E200000 | ft << 22 | rmode << 19 | (opcode | (0 if signed else 1)) << 16 | reg(n) << 5 | reg(d)


V3SAME.update({'sqadd': 0x0E200C00, 'uqadd': 0x2E200C00, 'sqsub': 0x0E202C00, 'uqsub': 0x2E202C00, 'sqdmulh': 0x0E20B400,
               'smax': 0x0E206400, 'umax': 0x2E206400, 'smin': 0x0E206C00, 'umin': 0x2E206C00, 'pmul': 0x2E209C00,
               'sshl': 0x0E204400, 'ushl': 0x2E204400})
V2MISC['cnt'] = 0x0E205800
V3SAME.update({'fmaxnm': 0x0E20C400, 'fminnm': 0x0EA0C400})
V2MISC.update({'frintn': 0x0E218800, 'frintm': 0x0E219800, 'frintp': 0x0EA18800, 'frintz': 0x0EA19800, 'frinta': 0x2E218800, 'frintx': 0x2E219800})
SHIFT_IMM = {'shl': 0x0F005400, 'sshr': 0x0F000400, 'ushr': 0x2F000400, 'ssra': 0x0F001400, 'usra': 0x2F001400,
             'shrn': 0x0F008400, 'sqshrn': 0x0F009400, 'uqshrn': 0x2F009400, 'sqrshrn': 0x0F009C00, 'uqrshrn': 0x2F009C00,
             'sshll': 0x0F00A400, 'ushll': 0x2F00A400}
V3DIFF = {'smull': 0x0E20C000, 'umull': 0x2E20C000, 'pmull': 0x0E20E000, 'smlal': 0x0E208000, 'umlal': 0x2E208000,
          'smlsl': 0x0E20A000, 'umlsl': 0x2E20A000}


def shift_imm(op, Q, immhb, d, n):
    """vector shift by immediate; immhb = immh:immb (esize + shift for left shifts, 2 * esize - shift for right ones)"""
    return SHIFT_IMM[op] | Q << 30 | immhb << 16 | reg(n) << 5 | reg(d)


def shll(Q, size, d, n): return 0x2E213800 | Q << 30 | size << 22 | reg(n) << 5 | reg(d)
def xtn(Q, size, d, n): return 0x0E212800 | Q << 30 | size << 22 | reg(n) << 5 | reg(d)
def v3diff(op, Q, size, d, n, m): return V3DIFF[op] | Q << 30 | size << 22 | reg(m) << 16 | reg(n) << 5 | reg(d)
def msr_fpsr(t): return 0xD51B4420 | reg(t)
def mrs_fpsr(t): return 0xD53B4420 | reg(t)
def crc32(c, sz, d, n, m): return 0x1AC04000 | reg(m) << 16 | int(c) << 12 | sz << 10 | reg(n) << 5 | reg(d)


def _su(name, base): return {'s' + name: base, 'u' + name: base | 1 << 29}   # the signed and unsigned (U = 1) form of one op


for _name, _base in {'hadd': 0x0E200400, 'rhadd': 0x0E201400, 'hsub': 0x0E202400, 'rshl': 0x0E205400, 'qshl': 0x0E204C00, 'abd': 0x0E207400,
                     'aba': 0x0E207C00, 'maxp': 0x0E20A400, 'minp': 0x0E20AC00}.items(): V3SAME.update(_su(_name, _base))
V3SAME.update({'cmtst': 0x0E208C00, 'sqrdmulh': 0x2E20B400, 'fmaxp': 0x2E20F400, 'fminp': 0x2EA0F400, 'facge': 0x2E20EC00,
               'facgt': 0x2EA0EC00, 'fmla': 0x0E20CC00, 'fmls': 0x0EA0CC00})
for _name, _base in {'addl': 0x0E200000, 'addw': 0x0E201000, 'subl': 0x0E202000, 'subw': 0x0E203000, 'abal': 0x0E205000,
                     'abdl': 0x0E207000}.items(): V3DIFF.update(_su(_name, _base))
for _name, _base in {'addlp': 0x0E202800, 'adalp': 0x0E206800, 'qxtn': 0x0E214800}.items(): V2MISC.update(_su(_name, _base))
V2MISC.update({'abs': 0x0E20B800, 'fabs': 0x0EA0F800, 'sqabs': 0x0E207800, 'sqneg': 0x2E207800, 'clz': 0x2E204800, 'cls': 0x0E204800,
               'sqxtun': 0x2E212800})
for _name, _base in {'rshr': 0x0F002400, 'rsra': 0x0F003400, 'qshl': 0x0F007400, 'cvtf': 0x0F00E400}.items(): SHIFT_IMM.update(_su(_name, _base))
SHIFT_IMM.update({'sri': 0x2F004400, 'sli': 0x2F005400, 'sqshlu': 0x2F006400, 'rshrn': 0x0F008C00, 'sqshrun': 0x2F008400,
                  'sqrshrun': 0x2F008C00, 'fcvtzs': 0x0F00FC00, 'fcvtzu': 0x2F00FC00})


def fmov_ws(d, n): return 0x1E260000 | reg(n) << 5 | reg(d)   # w<d> = s<n>


V3SAME.update({'fabd': 0x2EA0D400, 'sqrshl': 0x0E205C00, 'uqrshl': 0x2E205C00})
V3DIFF.update({'addhn': 0x0E204000, 'raddhn': 0x2E204000, 'subhn': 0x0E206000, 'rsubhn': 0x2E206000, 'sqdmull': 0x0E20D000, 'sqdmlal': 0x0E209000,
               'sqdmlsl': 0x0E20B000})
V2MISC.update({'fcvtn': 0x0E216800, 'fcvtl': 0x0E217800, 'fcvtns': 0x0E21A800, 'fcvtnu': 0x2E21A800, 'fcvtps': 0x0EA1A800, 'fcvtpu': 0x2EA1A800,
               'fcvtms': 0x0E21B800, 'fcvtmu': 0x2E21B800, 'fcvtas': 0x0E21C800, 'fcvtau': 0x2E21C800})


def fmov_sw(d, n): return 0x1E270000 | reg(n) << 5 | reg(d)   # s<d> = w<n>, the rest of v<d> zero
def uaddlv8(d, n): return 0x2E303800 | reg(n) << 5 | reg(d)   # h<d> = the sum of v<n>'s 8 low bytes
def fcvt_half(to_half, ft, d, n): return ((0x1E23C000 | ft << 22) if to_half else (0x1EE24000 | ft << 15)) | reg(n) << 5 | reg(d)   # h<d> = s|d<n>, or s|d<d> = h<n>


def fixed(to_fixed, signed, ft, d, n, fbits):
    """fcvtz[su] w<d>, s|d<n>, #fbits or [su]cvtf s|d<d>, w<n>, #fbits (1 to 32)"""
    if not 1 <= fbits <= 32: raise ValueError(f'fraction bits {fbits}')
    return (0x1E180000 if to_fixed else 0x1E020000) | ft << 22 | (0 if signed else 1) << 16 | (64 - fbits) << 10 | reg(n) << 5 | reg(d)
