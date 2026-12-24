"""Loads and stores: LDR/STR(B), LDRH/STRH, LDRSB/LDRSH, LDRD/STRD in the imm, reg and literal forms with offset, pre- and
post-indexing; LDM/STM (IA, IB, DA, DB; push/pop); the exclusives; barriers and hints. The guest is identity-mapped, so a
guest address in a w register (whose upper half is zero) is the host address. The address is always built in w16, so a
load may overwrite its own base. A load into pc goes through emit_dp.pc_write (interworking checked)."""
from . import a64 as A
from .emit_dp import pc_write
from .regmap import W15, W16, W17, ZR
from .translate import emitter

KIND = ('lsl', 'lsr', 'asr', 'ror')


def shifted(t, dst, src, kind, n5):
    """dst = src shifted as an A32 immediate shift (LSR/ASR #0 = #32, ROR #0 = RRX), flags untouched"""
    if kind == 'lsl': t.emit(A.lsl_imm(dst, src, n5))
    elif kind == 'lsr': t.emit(A.lsr_imm(dst, src, n5) if n5 else A.movz(dst, 0))
    elif kind == 'asr': t.emit(A.asr_imm(dst, src, n5 or 31))
    elif n5: t.emit(A.ror_imm(dst, src, n5))
    else: t.emit(A.mrs_nzcv(W15), A.ubfx(W15, W15, 29, 1), A.extr(dst, W15, src, 1))   # RRX


def address(t, offset_imm=None, wide_reg=False):
    """Build the offset address in w16; returns (access register, writeback?). offset_imm: an int, or None for a register
    offset (wide_reg: LDR/STR's shifted register, else a plain Rm)"""
    f = t.f
    n, p, u, w = f['n'], f['p'], f['u'], f['w']
    base = n
    if n == 15:
        if not p or w: return None
        t.gaddr(W17, (t.pc + 8) & ~3); base = W17
    if offset_imm is not None:
        if offset_imm < 4096: t.emit((A.add_imm if u else A.sub_imm)(W16, base, offset_imm))
        else: t.const(W16, offset_imm); t.emit((A.add_reg if u else A.sub_reg)(W16, base, W16))
    else:
        m = f['m']
        if m == 15: return None
        if wide_reg:
            shifted(t, W16, m, KIND[f['r']], f['v'])
            t.emit((A.add_reg if u else A.sub_reg)(W16, base, W16))
        else:
            t.emit((A.add_reg if u else A.sub_reg)(W16, base, m, 'lsl', f.get('lsl', 0)))   # lsl: Thumb-2's, which A32's halfword loads have no form for
    if p: return W16, bool(w)
    if base == n: t.emit(A.mov_reg(W17, n))   # post-index: access at the old base
    return W17, True


LOADS = {'LDR': 'ldr', 'LDRB': 'ldrb', 'LDRH': 'ldrh', 'LDRSB': 'ldrsb', 'LDRSH': 'ldrsh'}
STORES = {'STR': 'str', 'STRB': 'strb', 'STRH': 'strh'}


def single(t, op, form):
    f = t.f
    if form == 'lit':
        addr = ((t.pc + 8) & ~3) + (f['v'] if f['u'] else -f['v'])
        t.gaddr(W16, addr)
        acc, wb = W16, False
    else:
        r = address(t, f['v'] if form == 'imm' else None, op in ('LDR', 'LDRB', 'STR', 'STRB'))
        if r is None: return t.undef()
        acc, wb = r
    tt, n = f['t'], f.get('n')
    if op in LOADS:
        if wb and tt == n: return t.undef()   # UNPREDICTABLE
        if tt == 15 and op != 'LDR': return t.undef()
        t.emit(A.ldst_imm(LOADS[op], tt if tt != 15 else W15, acc, 0))
        if wb: t.emit(A.mov_reg(n, W16))
        if tt == 15: pc_write(t)
    else:
        src = tt
        if tt == 15:
            if op != 'STR': return t.undef()
            t.gaddr(W15, t.pc + 8); src = W15
        t.emit(A.ldst_imm(STORES[op], src, acc, 0))
        if wb: t.emit(A.mov_reg(n, W16))


def dual(t, load, form):
    f = t.f
    tt = f['t']
    if tt % 2 or tt == 14: return t.undef()
    if form == 'lit':
        t.gaddr(W16, ((t.pc + 8) & ~3) + (f['v'] if f['u'] else -f['v'])); acc, wb = W16, False
    else:
        r = address(t, f['v'] if form == 'imm' else None)
        if r is None: return t.undef()
        acc, wb = r
    n = f.get('n')
    if load:
        if wb and n in (tt, tt + 1): return t.undef()
        if acc != W16: t.emit(A.mov_reg(W15, acc)); acc = W15
        t.emit(A.ldr_imm(tt, acc, 0), A.ldr_imm(tt + 1, acc, 4))
    else:
        t.emit(A.str_imm(tt, acc, 0), A.str_imm(tt + 1, acc, 4))
    if wb: t.emit(A.mov_reg(n, W16))


for _op in ('LDR', 'LDRB', 'STR', 'STRB'):
    for _form in ('imm', 'reg') + (('lit',) if _op in ('LDR', 'LDRB') else ()):
        emitter(f'arm_{_op}_{_form}')(lambda t, op=_op, form=_form: single(t, op, form))
for _op in ('LDRH', 'LDRSB', 'LDRSH', 'STRH'):
    for _form in ('imm', 'reg') + (('lit',) if _op != 'STRH' else ()):
        emitter(f'arm_{_op}_{_form}')(lambda t, op=_op, form=_form: single(t, op, form))
for _form in ('imm', 'reg', 'lit'):
    emitter(f'arm_LDRD_{_form}')(lambda t, form=_form: dual(t, True, form))
for _form in ('imm', 'reg'):
    emitter(f'arm_STRD_{_form}')(lambda t, form=_form: dual(t, False, form))


def multiple(t, load, mode):
    f = t.f
    n, w, regs = f['n'], f['w'], [i for i in range(16) if f['x'] >> i & 1]
    if n == 15 or not regs or (load and w and n in regs): return t.undef()
    if not load and 15 in regs: t.gaddr(W15, t.pc + 8)
    size = 4 * len(regs)
    start = {'IA': 0, 'IB': 4, 'DA': 4 - size, 'DB': -size}[mode]
    t.emit(A.add_imm(W16, n, start) if start >= 0 else A.sub_imm(W16, n, -start))
    for k, r in enumerate(regs):
        if load: t.emit(A.ldr_imm(r if r != 15 else W15, W16, 4 * k))
        else: t.emit(A.str_imm(r if r != 15 else W15, W16, 4 * k))
    if w: t.emit(A.add_imm(n, n, size) if mode in ('IA', 'IB') else A.sub_imm(n, n, size))
    if load and 15 in regs: pc_write(t)


for _mode, _sfx in (('IA', ''), ('IB', 'IB'), ('DA', 'DA'), ('DB', 'DB')):
    emitter(f'arm_LDM{_sfx}')(lambda t, m=_mode: multiple(t, True, m))
    emitter(f'arm_STM{_sfx}')(lambda t, m=_mode: multiple(t, False, m))


# exclusives: the status of a store-exclusive goes through w17, which differs from the data and address registers as A64 requires

def _ex_regs_ok(*rs): return 15 not in rs


@emitter('arm_LDREX', 'arm_LDREXB', 'arm_LDREXH', 'arm_LDREXD')
def ldrex(t):
    n, d, name = t.f['n'], t.f['d'], t.insn.name
    if not _ex_regs_ok(n, d): return t.undef()
    if name == 'arm_LDREXD':
        if d % 2 or d == 14: return t.undef()
        return t.emit(A.ldaxp(d, d + 1, n))
    t.emit({'arm_LDREX': A.ldaxr, 'arm_LDREXB': A.ldaxrb, 'arm_LDREXH': A.ldaxrh}[name](d, n))


@emitter('arm_STREX', 'arm_STREXB', 'arm_STREXH', 'arm_STREXD')
def strex(t):
    n, d, m, name = t.f['n'], t.f['d'], t.f['m'], t.insn.name
    if not _ex_regs_ok(n, d, m) or d in (n, m): return t.undef()
    if name == 'arm_STREXD':
        if m % 2 or m == 14 or d == m + 1: return t.undef()
        t.emit(A.stlxp(W17, m, m + 1, n))
    else:
        t.emit({'arm_STREX': A.stlxr, 'arm_STREXB': A.stlxrb, 'arm_STREXH': A.stlxrh}[name](W17, m, n))
    t.emit(A.mov_reg(d, W17))


@emitter('arm_CLREX')
def clrex(t): t.emit(A.clrex())


@emitter('arm_DMB')
def dmb(t): t.emit(0xD50330BF | t.f['o'] << 8)   # A32's option field is A64's CRm


@emitter('arm_DSB')
def dsb(t): t.emit(0xD503309F | t.f['o'] << 8)


@emitter('arm_ISB')
def isb(t): t.emit(A.isb())


@emitter('arm_PLD_imm', 'arm_PLD_reg', 'arm_PLI_imm', 'arm_PLI_reg', 'arm_NOP', 'arm_YIELD', 'arm_WFE', 'arm_WFI', 'arm_SEV', 'arm_SEVL')
def hint(t): t.emit(A.nop())


# ARMv8 AArch32 load-acquire / store-release and their exclusives

@emitter('arm_LDA', 'arm_LDAB', 'arm_LDAH')
def lda(t):
    d, n = t.f['d'], t.f['n']
    if 15 in (d, n): return t.undef()
    t.emit({'arm_LDA': A.ldar, 'arm_LDAB': A.ldarb, 'arm_LDAH': A.ldarh}[t.insn.name](d, n))


@emitter('arm_STL', 'arm_STLB', 'arm_STLH')
def stl(t):
    v, n = t.f.get('t', t.f.get('m')), t.f['n']
    if 15 in (v, n): return t.undef()
    t.emit({'arm_STL': A.stlr, 'arm_STLB': A.stlrb, 'arm_STLH': A.stlrh}[t.insn.name](v, n))


@emitter('arm_LDAEX', 'arm_LDAEXB', 'arm_LDAEXH', 'arm_LDAEXD')
def ldaex(t):
    d, n, name = t.f['d'], t.f['n'], t.insn.name
    if 15 in (d, n): return t.undef()
    if name == 'arm_LDAEXD':
        if d % 2 or d == 14: return t.undef()
        return t.emit(A.ldaxp(d, d + 1, n))
    t.emit({'arm_LDAEX': A.ldaxr, 'arm_LDAEXB': A.ldaxrb, 'arm_LDAEXH': A.ldaxrh}[name](d, n))


@emitter('arm_STLEX', 'arm_STLEXB', 'arm_STLEXH', 'arm_STLEXD')
def stlex(t):
    d, n, name = t.f['d'], t.f['n'], t.insn.name
    v = t.f.get('t', t.f.get('m'))
    if 15 in (d, n, v) or d in (n, v): return t.undef()
    if name == 'arm_STLEXD':
        if v % 2 or v == 14 or d == v + 1: return t.undef()
        t.emit(A.stlxp(W17, v, v + 1, n))
    else:
        t.emit({'arm_STLEX': A.stlxr, 'arm_STLEXB': A.stlxrb, 'arm_STLEXH': A.stlxrh}[name](W17, v, n))
    t.emit(A.mov_reg(d, W17))
