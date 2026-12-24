"""NEON (Advanced SIMD). Operands come from Ctx.vfp (D register n at VFP + 8n; Q register n = D 2n:2n+1) into v16-v23,
the A64 vector instruction runs, the result goes back. Structure loads and stores are element loops in integer
registers, as A32 defines them (no alignment checks). Float vector ops run under the A32 "standard FPSCR value", whatever
FPSCR says (T.standard_fp)."""
from . import a64 as A
from . import ctx as C
from .regmap import W15, W16, W17, W22, ZR
from .translate import emitter

V0, V1, V2, V3, T0, T1, V6, V7 = 16, 17, 18, 19, 20, 21, 22, 23


def dreg(f, low, high): return f[high] << 4 | f[low]
def doff(r): return C.VFP + 8 * r


def vload(t, Q, host, r): t.emit(A.fldst('ldr', 'q' if Q else 'd', host, 28, doff(r)))
def vstore(t, Q, host, r): t.emit(A.fldst('str', 'q' if Q else 'd', host, 28, doff(r)))


def regs3(t, need=('d', 'n', 'm')):
    """D register numbers of the named operands; None (after an UNDEF exit) when a Q form names an odd one"""
    f = t.f
    Q = f.get('Q', 0)
    hi = {'d': 'D', 'n': 'N', 'm': 'M'}
    out = [dreg(f, x, hi[x]) for x in need]
    if Q and any(r & 1 for r in out):
        t.undef()
        return None
    return out


@emitter('asimd_VAND_reg', 'asimd_VBIC_reg', 'asimd_VORR_reg', 'asimd_VORN_reg', 'asimd_VEOR_reg', 'asimd_VBSL',
         'asimd_VBIT', 'asimd_VBIF')
def bitwise(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    Q, op = t.f['Q'], t.insn.name[6:].replace('_reg', '').lower()[1:]
    if op in ('bsl', 'bit', 'bif'): vload(t, Q, V0, d)
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.emit(A.vlogic(op, Q, V0, V1, V2))
    vstore(t, Q, V0, d)


@emitter('asimd_VMVN_reg')
def vmvn(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None or t.f['z']: return t.undef() if rr is not None else None
    d, m = rr
    vload(t, t.f['Q'], V1, m)
    t.emit(A.vnot(t.f['Q'], V0, V1))
    vstore(t, t.f['Q'], V0, d)


@emitter('asimd_VSWP')
def vswp(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q = t.f['Q']
    vload(t, Q, V0, d); vload(t, Q, V1, m)
    vstore(t, Q, V1, d); vstore(t, Q, V0, m)


@emitter('asimd_VZIP', 'asimd_VUZP', 'asimd_VTRN')
def permute(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q, z, name = t.f['Q'], t.f['z'], t.insn.name[6:].lower()
    if z == 3 or (name != 'vtrn' and not Q and z == 2): return t.undef()
    op = name[1:]
    vload(t, Q, V1, d); vload(t, Q, V2, m)
    t.emit(A.vperm(op + '1', Q, z, V0, V1, V2), A.vperm(op + '2', Q, z, V3, V1, V2))
    vstore(t, Q, V0, d); vstore(t, Q, V3, m)


@emitter('asimd_VEXT')
def vext(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    Q, imm = t.f['Q'], t.f['i']
    if not Q and imm > 7: return t.undef()
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.emit(A.vext(Q, V0, V1, V2, imm))
    vstore(t, Q, V0, d)


@emitter('asimd_VREV')
def vrev(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q, z, o = t.f['Q'], t.f['z'], t.f['o']
    if o + z >= 3: return t.undef()
    vload(t, Q, V1, m)
    t.emit(A.vrev((64, 32, 16)[o], Q, z, V0, V1))
    vstore(t, Q, V0, d)


@emitter('asimd_VDUP_scalar')
def vdup_scalar(t):
    f = t.f
    Q, i = f['Q'], f['i']
    d, m = dreg(f, 'd', 'D'), dreg(f, 'm', 'M')
    if Q and d & 1: return t.undef()
    size = 0 if i & 1 else 1 if i & 2 else 2 if i & 4 else None
    if size is None: return t.undef()
    vload(t, 0, V1, m)
    t.emit(A.dup_elem(Q, size, V0, V1, i >> (size + 1)))
    vstore(t, Q, V0, d)


@emitter('asimd_VTBL', 'asimd_VTBX')
def vtbl(t):
    f = t.f
    d, n, m, length = dreg(f, 'd', 'D'), dreg(f, 'n', 'N'), dreg(f, 'm', 'M'), f['z'] + 1
    if n + length > 32: return t.undef()
    tbx = t.insn.name == 'asimd_VTBX'
    # the table: d[n..n+length-1] packed into v20 (and v21); a 1- or 3-register table leaves zeros above it
    t.emit(A.add_imm(W16, 28, doff(n), sf=1))
    if length >= 2: t.emit(A.fldst('ldr', 'q', T0, W16))
    else: t.emit(A.fldst('ldr', 'd', T0, W16))
    if length == 3: t.emit(A.fldst('ldr', 'd', T1, 28, doff(n + 2)))
    if length == 4: t.emit(A.add_imm(W16, 28, doff(n + 2), sf=1), A.fldst('ldr', 'q', T1, W16))
    vload(t, 0, V1, m)
    # indexes at or past the table's 8 * length bytes become 0xFF: out of range for A64 as well, so tbl gives 0 and
    # tbx keeps the destination byte, as A32 does
    t.emit(A.movi8(0, V6, 8 * length), A.cmhs(0, 0, V7, V1, V6), A.vlogic('orr', 0, V1, V1, V7))
    if tbx: vload(t, 0, V0, d)
    t.emit(A.tbl(0, V0, T0, 1 if length <= 2 else 2, V1, tbx=tbx))
    vstore(t, 0, V0, d)


def _const64(t, reg, v):
    """x<reg> = v (movz + movk for each non-zero 16-bit part)"""
    t.emit(A.movz(reg, v & 0xFFFF, 0, sf=1))
    for s in (16, 32, 48):
        if v >> s & 0xFFFF: t.emit(A.movk(reg, v >> s & 0xFFFF, s, sf=1))


def expand_imm(op, cmode, imm8):
    """AdvSIMDExpandImm"""
    def rep(v, bits): return sum(v << (bits * i) for i in range(64 // bits))
    c = cmode >> 1
    if c == 0: return rep(imm8, 32)
    if c == 1: return rep(imm8 << 8, 32)
    if c == 2: return rep(imm8 << 16, 32)
    if c == 3: return rep(imm8 << 24, 32)
    if c == 4: return rep(imm8, 16)
    if c == 5: return rep(imm8 << 8, 16)
    if c == 6: return rep((imm8 << 8 | 0xFF) if not cmode & 1 else (imm8 << 16 | 0xFFFF), 32)
    if not cmode & 1 and not op: return rep(imm8, 8)
    if not cmode & 1: return sum(0xFF << (8 * i) for i in range(8) if imm8 >> i & 1)
    v = (imm8 >> 7) << 31 | (0x3E000000 if imm8 >> 6 & 1 else 0x40000000) | (imm8 & 0x3F) << 19
    return rep(v, 32)


MOV_IMM_KIND = {}
for _k in (0b00000, 0b00100, 0b01000, 0b01100, 0b10000, 0b10100, 0b11000, 0b11010, 0b11100, 0b11101, 0b11110): MOV_IMM_KIND[_k] = 'mov'
for _k in (0b00001, 0b00101, 0b01001, 0b01101, 0b10001, 0b10101, 0b11001, 0b11011): MOV_IMM_KIND[_k] = 'mvn'
for _k in (0b00010, 0b00110, 0b01010, 0b01110, 0b10010, 0b10110): MOV_IMM_KIND[_k] = 'orr'
for _k in (0b00011, 0b00111, 0b01011, 0b01111, 0b10011, 0b10111): MOV_IMM_KIND[_k] = 'bic'


@emitter('asimd_VMOV_imm')
def vmov_imm(t):
    f = t.f
    Q, d = f['Q'], dreg(f, 'V', 'D')
    if Q and d & 1: return t.undef()
    imm8 = f['a'] << 7 | f['b'] << 6 | f['c'] << 5 | f['d'] << 4 | f['e'] << 3 | f['f'] << 2 | f['g'] << 1 | f['h']
    kind = MOV_IMM_KIND.get(f['m'] << 1 | f['o'])
    if kind is None: return t.undef()
    v = expand_imm(f['o'], f['m'], imm8)
    if kind in ('mvn', 'bic'): v ^= (1 << 64) - 1
    _const64(t, W16, v)
    for k in range(1 + Q):
        at = doff(d + k)
        if kind in ('orr', 'bic'):
            t.emit(A.ldst_imm('ldrx', W17, 28, at),
                   (A.orr_reg if kind == 'orr' else A.and_reg)(W17, W17, W16, sf=1),
                   A.ldst_imm('strx', W17, 28, at))
        else: t.emit(A.ldst_imm('strx', W16, 28, at))


# --- structure loads and stores

LDST = {1: ('ldrb', 'strb'), 2: ('ldrh', 'strh'), 4: ('ldr', 'str'), 8: ('ldrx', 'strx')}

TYPES = {0b0111: (1, 1, 0), 0b1010: (1, 2, 0), 0b0110: (1, 3, 0), 0b0010: (1, 4, 0), 0b1000: (2, 1, 1),
         0b1001: (2, 1, 2), 0b0011: (2, 2, 2), 0b0100: (3, 1, 1), 0b0101: (3, 1, 2), 0b0000: (4, 1, 1), 0b0001: (4, 1, 2)}


def _type_ok(typ, size, align):
    if typ in (0b0111, 0b0110): return not align & 2
    if typ == 0b1010: return align != 3
    if typ in (0b1000, 0b1001): return size != 3 and align != 3
    if typ == 0b0011: return size != 3
    if typ in (0b0100, 0b0101): return size != 3 and not align & 2
    if typ in (0b0000, 0b0001): return size != 3
    return typ == 0b0010


def _writeback(t, n, m, total):
    if m == 15: return
    if m == 13: t.emit(A.add_imm(n, n, total))
    else: t.emit(A.add_reg(n, n, m))


def _element(t, load, ebytes, mem_off, reg, lane):
    ld, st = LDST[ebytes]
    at = doff(reg) + lane * ebytes
    if load: t.emit(A.ldst_imm(ld, W17, W16, mem_off), A.ldst_imm(st, W17, 28, at))
    else: t.emit(A.ldst_imm(ld, W17, 28, at), A.ldst_imm(st, W17, W16, mem_off))


@emitter('v8_VLD_multiple', 'v8_VST_multiple')
def vldst_multiple(t):
    f = t.f
    load = t.insn.name == 'v8_VLD_multiple'
    d, n, m, size, typ = dreg(f, 'd', 'D'), f['n'], f['m'], f['z'], f['x']
    if typ not in TYPES or not _type_ok(typ, size, f['a']): return t.undef()
    nelem, regs, inc = TYPES[typ]
    if n == 15 or d + inc * (nelem - 1) + regs > 32: return t.undef()
    ebytes = 1 << size
    t.emit(A.mov_reg(W16, n))
    if nelem == 1:   # VLD1/VST1: the registers are contiguous in memory too
        for r in range(regs): _element(t, load, 8, 8 * r, d + r, 0)
    else:
        off = 0
        for r in range(regs):
            for e in range(8 // ebytes):
                for i in range(nelem):
                    _element(t, load, ebytes, off, d + i * inc + r, e)
                    off += ebytes
    _writeback(t, n, m, 8 * nelem * regs)


@emitter('v8_VLD_single', 'v8_VST_single')
def vldst_single(t):
    f = t.f
    load = t.insn.name == 'v8_VLD_single'
    d, n, m, sz, nelem, ia = dreg(f, 'd', 'D'), f['n'], f['m'], f['z'], f['N'] + 1, f['a']
    if sz == 3 or (nelem == 1 and ia >> sz & 1): return t.undef()
    ebytes = 1 << sz
    index = ia >> (sz + 1)
    inc = 2 if sz and ia >> sz & 1 else 1
    a = ia & ((1 << sz) - 1) if sz else ia & 1
    if (nelem == 1 and inc == 2) or (nelem == 1 and sz == 2 and a not in (0, 3)) or (nelem == 2 and a & 2) \
            or (nelem == 3 and a) or (nelem == 4 and a == 3):
        return t.undef()
    if n == 15 or d + inc * (nelem - 1) >= 32: return t.undef()
    t.emit(A.mov_reg(W16, n))
    for i in range(nelem): _element(t, load, ebytes, i * ebytes, d + i * inc, index)
    _writeback(t, n, m, nelem * ebytes)


@emitter('v8_VLD_all_lanes')
def vld_all_lanes(t):
    f = t.f
    d, n, m, sz, nelem, T, a = dreg(f, 'd', 'D'), f['n'] >> 2, f['m'], f['z'], (f['n'] & 3) + 1, f['T'], f['a']
    if (nelem == 1 and (sz == 3 or (sz == 0 and a))) or (nelem == 2 and sz == 3) or (nelem == 3 and (sz == 3 or a)) \
            or (nelem == 4 and sz == 3 and not a):
        return t.undef()
    ebytes = 4 if sz == 3 else 1 << sz
    inc = 2 if T else 1
    regs = inc if nelem == 1 else 1
    if n == 15 or d + inc * (nelem - 1) + regs > 32: return t.undef()
    t.emit(A.mov_reg(W16, n))
    for i in range(nelem):
        t.emit(A.ldst_imm(LDST[ebytes][0], W17, W16, i * ebytes))
        bits = 8 * ebytes
        while bits < 64:   # replicate the element across 64 bits
            t.emit(A.orr_reg(W17, W17, W17, 'lsl', bits, sf=1))
            bits *= 2
        for r in range(regs): t.emit(A.ldst_imm('strx', W17, 28, doff(d + i * inc + r)))
    _writeback(t, n, m, nelem * ebytes)


# --- arithmetic

FLOAT3 = {'asimd_VADD_float': 'fadd', 'asimd_VSUB_float': 'fsub', 'asimd_VMUL_float': 'fmul', 'asimd_VMIN_float': 'fmin',
          'asimd_VMAX_float': 'fmax', 'asimd_VPADD_float': 'faddp', 'asimd_VRSQRTS': 'frsqrts', 'asimd_VRECPS': 'frecps',
          'asimd_VCEQ_reg_float': 'fcmeq', 'asimd_VCGE_reg_float': 'fcmge', 'asimd_VCGT_reg_float': 'fcmgt',
          'v8_VMAXNM': 'fmaxnm', 'v8_VMINNM': 'fminnm', 'asimd_VABD_float': 'fabd'}


@emitter(*FLOAT3, 'asimd_VMLA_float', 'asimd_VMLS_float')
def float3(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    Q, name = t.f['Q'], t.insn.name
    if t.f['z'] or (name == 'asimd_VPADD_float' and Q): return t.undef()   # z: half precision (not ARMv8.0)
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.standard_fp()
    if name in ('asimd_VRECPS', 'asimd_VRSQRTS'):
        # 2 - n * m, or (3 - n * m) / 2, with the product rounded (A64's are fused). A NaN product is left to the fused form: 0 * inf
        # counts as 0 in both, and an operand's NaN gives the default one
        recps = name == 'asimd_VRECPS'
        t.emit(A.v3same('fmul', Q, 0, V3, V1, V2), A.v3same(FLOAT3[name], Q, 0, V1, V1, V2),
               A.vfmov(Q, V0, 0x00 if recps else 0x08), A.v3same('fsub', Q, 0, V2, V0, V3))   # 2.0 or 3.0
        if not recps: t.emit(A.vfmov(Q, V0, 0x60), A.v3same('fmul', Q, 0, V2, V2, V0))   # 0.5
        t.emit(A.v3same('fcmeq', Q, 0, V0, V3, V3), A.vlogic('bsl', Q, V0, V2, V1))
    elif name in FLOAT3: t.emit(A.v3same(FLOAT3[name], Q, 0, V0, V1, V2))
    else:   # not fused: d + (n * m) rounded, or d + -(n * m)
        vload(t, Q, V0, d)
        t.emit(A.v3same('fmul', Q, 0, V3, V1, V2))
        if name == 'asimd_VMLS_float': t.emit(A.v2misc('fneg', Q, 0, V3, V3))
        t.emit(A.v3same('fadd', Q, 0, V0, V0, V3))
    vstore(t, Q, V0, d)


@emitter(*(f'v8_VRINT{x}' for x in 'NXAZMP'))
def vrint(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q = t.f['Q']
    if t.f['z'] != 2: return t.undef()   # half precision (not ARMv8.0)
    vload(t, Q, V1, m)
    t.standard_fp()
    t.emit(A.v2misc('frint' + t.insn.name[-1].lower(), Q, 0, V0, V1))
    vstore(t, Q, V0, d)


@emitter('asimd_VMUL_scalar', 'asimd_VMLA_scalar')
def by_scalar(t):
    f = t.f
    Q, z, F, o = f['Q'], f['z'], f['F'], f.get('o', 0)
    d, n = dreg(f, 'd', 'D'), dreg(f, 'n', 'N')
    if z not in (1, 2) or (F and z != 2) or (Q and (d & 1 or n & 1)): return t.undef()
    m, index = (f['m'] & 7, f['M'] << 1 | f['m'] >> 3) if z == 1 else (f['m'], f['M'])
    vload(t, Q, V1, n)
    vload(t, 0, V2, m)
    t.emit(A.dup_elem(Q, z, V2, V2, index))
    mla = t.insn.name == 'asimd_VMLA_scalar'
    if mla: vload(t, Q, V0, d)
    if F:
        t.standard_fp()
        t.emit(A.v3same('fmul', Q, 0, V3, V1, V2))
        if mla:
            if o: t.emit(A.v2misc('fneg', Q, 0, V3, V3))
            t.emit(A.v3same('fadd', Q, 0, V0, V0, V3))
    elif mla: t.emit(A.v3same('mls' if o else 'mla', Q, z, V0, V1, V2))
    else: t.emit(A.v3same('mul', Q, z, V0, V1, V2))
    vstore(t, Q, V0 if mla or not F else V3, d)


@emitter('asimd_VRSQRTE', 'asimd_VRECPE')
def estimate(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q, F = t.f['Q'], t.f['F']
    if t.f['z'] != 2: return t.undef()
    op = ('f' if F else 'u') + ('rsqrte' if t.insn.name == 'asimd_VRSQRTE' else 'recpe')
    vload(t, Q, V1, m)
    if F: t.standard_fp()
    t.emit(A.v2misc(op, Q, 0, V0, V1))
    vstore(t, Q, V0, d)


INT3 = {'asimd_VADD_int': 'add', 'asimd_VSUB_int': 'sub', 'asimd_VCEQ_reg': 'cmeq', 'asimd_VPADD': 'addp'}


@emitter(*INT3, 'asimd_VCGT_reg', 'asimd_VCGE_reg')
def int3(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    Q, z, name = t.f['Q'], t.f['z'], t.insn.name
    if (z == 3 and name not in ('asimd_VADD_int', 'asimd_VSUB_int')) or (name == 'asimd_VPADD' and Q): return t.undef()
    op = INT3.get(name) or {('asimd_VCGT_reg', 0): 'cmgt', ('asimd_VCGT_reg', 1): 'cmhi', ('asimd_VCGE_reg', 0): 'cmge',
                            ('asimd_VCGE_reg', 1): 'cmhs'}[(name, t.f['U'])]
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.emit(A.v3same(op, 1 if z == 3 else Q, z, V0, V1, V2))   # A64 has no .1d form: .2d, of which only the low half is stored
    vstore(t, Q, V0, d)


ZERO_CMP = {'asimd_VCEQ_zero': 'cmeq0', 'asimd_VCGE_zero': 'cmge0', 'asimd_VCGT_zero': 'cmgt0', 'asimd_VCLE_zero': 'cmle0',
            'asimd_VCLT_zero': 'cmlt0', 'asimd_VNEG': 'neg'}


@emitter(*ZERO_CMP)
def zero_cmp(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q, z, F = t.f['Q'], t.f['z'], t.f['F']
    if z == 3 or (F and z != 2): return t.undef()
    op = ZERO_CMP[t.insn.name]
    if F: op = 'f' + op
    vload(t, Q, V1, m)
    fp = F and op != 'fneg'
    if fp: t.standard_fp()
    t.emit(A.v2misc(op, Q, z if not F else 0, V0, V1))
    vstore(t, Q, V0, d)


@emitter('asimd_VCVT_integer')
def vcvt_integer(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q, o, U = t.f['Q'], t.f['o'], t.f['U']
    if t.f['z'] != 2: return t.undef()
    op = ('fcvtzu' if U else 'fcvtzs') if o else ('ucvtf' if U else 'scvtf')
    vload(t, Q, V1, m)
    t.standard_fp()
    t.emit(A.v2misc(op, Q, 0, V0, V1))
    vstore(t, Q, V0, d)


@emitter('v8_AESE', 'v8_AESD', 'v8_AESMC', 'v8_AESIMC', 'v8_SHA256SU0', 'v8_SHA1H', 'v8_SHA1SU1')
def crypto2(t):
    f, name = t.f, t.insn.name
    d, m = dreg(f, 'd', 'D'), dreg(f, 'm', 'M')
    if d & 1 or m & 1 or f['z'] != (2 if '_SHA' in name else 0): return t.undef()
    op = name[3:].lower()
    if name in ('v8_AESE', 'v8_AESD', 'v8_SHA256SU0', 'v8_SHA1SU1'): vload(t, 1, V0, d)   # these read the destination too
    vload(t, 1, V1, m)
    t.emit(A.v2misc(op, 0, 0, V0, V1))
    vstore(t, 1, V0, d)


@emitter('v8_SHA256H', 'v8_SHA256H2', 'v8_SHA256SU1', 'v8_SHA1C', 'v8_SHA1P', 'v8_SHA1M', 'v8_SHA1SU0')
def crypto3(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    if not t.f['Q']: return t.undef()
    vload(t, 1, V0, d); vload(t, 1, V1, n); vload(t, 1, V2, m)
    t.emit(A.sha3(t.insn.name[3:].lower(), V0, V1, V2))
    vstore(t, 1, V0, d)


@emitter('vfp_VMOV_to_i16', 'vfp_VMOV_to_i8', 'vfp_VMOV_from_i16', 'vfp_VMOV_from_i8')
def lane_core(t):
    f, name = t.f, t.insn.name
    tt = f['t']
    if tt == 15: return t.undef()
    ebytes = 2 if name.endswith('16') else 1
    at = doff(dreg(f, 'n', 'N')) + ebytes * f['i']
    if '_to_' in name:
        kind = ('ldrh' if f['U'] else 'ldrsh') if ebytes == 2 else ('ldrb' if f['U'] else 'ldrsb')
        t.emit(A.ldst_imm(kind, tt, 28, at))
    else: t.emit(A.ldst_imm('strh' if ebytes == 2 else 'strb', tt, 28, at))


@emitter('vfp_VDUP')
def vdup_core(t):
    f = t.f
    Q, d, tt, be = f['Q'], dreg(f, 'd', 'D'), f['t'], f['B'] << 1 | f['E']
    if (Q and d & 1) or tt == 15 or be == 3: return t.undef()
    t.emit(A.dup_gen(Q, (2, 1, 0)[be], V0, tt))
    vstore(t, Q, V0, d)


RM_LETTER = 'anpm'   # VRINT{A,N,P,M} / VCVT{A,N,P,M}: the rm field


@emitter('vfp_VRINT_rm', 'vfp_VCVT_rm')
def directed(t):
    from .emit_vfp import rn, fload, fstore
    f, z = t.f, t.f['z']
    rm, m = f['m'] >> 4, rn(z, f['m'] & 15, f['M'])
    letter = RM_LETTER[rm]
    fload(t, z, V1, m)
    if t.insn.name == 'vfp_VRINT_rm':
        t.emit(A.fp1('frint' + letter, z, V0, V1))
        fstore(t, z, V0, rn(z, f['d'], f['D']))
    else:
        t.emit(A.fcvt_rm(letter, bool(f['U']), z, W16, V1), A.str_imm(W16, 28, C.VFP + 4 * rn(0, f['d'], f['D'])))


# --- shifts, narrowing, saturation, long multiplies and the rest of the integer three-same ops

def _qc_begin(t): t.emit(A.msr_fpsr(ZR))


def _qc_end(t):
    """FPSCR.QC |= the host's FPSR.QC (same bit, 27), which _qc_begin cleared"""
    t.emit(A.mrs_fpsr(W17), A.ubfx(W17, W17, 27, 1), A.ldr_imm(W16, 28, C.FPSCR), A.orr_reg(W16, W16, W17, 'lsl', 27),
           A.str_imm(W16, 28, C.FPSCR))


def _esize(L, imm6):
    if L: return 64
    for e in (32, 16, 8):
        if imm6 >= e: return e
    return None


@emitter('asimd_VSHL', 'asimd_SHR', 'asimd_SRA')
def shift_imm(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    f, name = t.f, t.insn.name
    Q, e = f['Q'], _esize(f['L'], f['i'])
    if e is None: return t.undef()
    opQ = 1 if e == 64 else Q   # A64 has no .1d shift: .2d, of which only the low half is stored
    vload(t, Q, V1, m)
    if name == 'asimd_VSHL':
        shift = f['i'] if e == 64 else f['i'] - e
        t.emit(A.shift_imm('shl', opQ, e + shift, V0, V1))
    else:
        shift = 64 - f['i'] if e == 64 else 2 * e - f['i']
        op = ('u' if f['U'] else 's') + ('shr' if name == 'asimd_SHR' else 'sra')
        if name == 'asimd_SRA': vload(t, Q, V0, d)
        t.emit(A.shift_imm(op, opQ, 2 * e - shift, V0, V1))
    vstore(t, Q, V0, d)


@emitter('asimd_VSHRN', 'asimd_VQSHRN', 'asimd_VQRSHRN')
def narrow_shift(t):
    f, name = t.f, t.insn.name
    d, m = dreg(f, 'd', 'D'), dreg(f, 'm', 'M')
    if m & 1 or f['i'] < 8: return t.undef()
    op = {'asimd_VSHRN': 'shrn', 'asimd_VQSHRN': 'qshrn', 'asimd_VQRSHRN': 'qrshrn'}[name]
    if op != 'shrn': op = ('u' if f['U'] else 's') + op
    vload(t, 1, V1, m)
    if op != 'shrn': _qc_begin(t)
    t.emit(A.shift_imm(op, 0, f['i'], V0, V1))   # A32's imm6 is A64's immh:immb for these
    if op != 'shrn': _qc_end(t)
    vstore(t, 0, V0, d)


@emitter('asimd_VSHLL', 'asimd_VSHLL_max', 'asimd_VMOVN')
def widen_narrow(t):
    f, name = t.f, t.insn.name
    d, m = dreg(f, 'd', 'D'), dreg(f, 'm', 'M')
    wide_dst = name != 'asimd_VMOVN'
    if (d if wide_dst else m) & 1: return t.undef()
    vload(t, 0 if wide_dst else 1, V1, m)
    if name == 'asimd_VSHLL':
        if f['i'] < 8: return t.undef()
        t.emit(A.shift_imm('ushll' if f['U'] else 'sshll', 0, f['i'], V0, V1))
    elif name == 'asimd_VSHLL_max':
        if f['z'] == 3: return t.undef()
        t.emit(A.shll(0, f['z'], V0, V1))
    else:
        if f['z'] == 3: return t.undef()
        t.emit(A.xtn(0, f['z'], V0, V1))
    vstore(t, 1 if wide_dst else 0, V0, d)


@emitter('asimd_VQADD', 'asimd_VQSUB', 'asimd_VQDMULH')
def saturating3(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    f, name = t.f, t.insn.name
    Q, z = f['Q'], f['z']
    if name == 'asimd_VQDMULH':
        if z not in (1, 2): return t.undef()
        op = 'sqdmulh'
    else: op = ('u' if f['U'] else 's') + ('qadd' if name == 'asimd_VQADD' else 'qsub')
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    _qc_begin(t)
    t.emit(A.v3same(op, 1 if z == 3 else Q, z, V0, V1, V2))
    _qc_end(t)
    vstore(t, Q, V0, d)


@emitter('asimd_VMULL', 'asimd_VMLAL')
def long_mul(t):
    f, name = t.f, t.insn.name
    d, n, m, z = dreg(f, 'd', 'D'), dreg(f, 'n', 'N'), dreg(f, 'm', 'M'), f['z']
    if d & 1 or z == 3: return t.undef()
    if name == 'asimd_VMULL' and f['P']:
        if z == 1 or f['U']: return t.undef()
        op = 'pmull'
        if z == 2: z = 3   # VMULL.P64, the crypto extension's: A64's .1q form
    elif name == 'asimd_VMULL': op = 'umull' if f['U'] else 'smull'
    else: op = ('u' if f['U'] else 's') + ('mlsl' if f['o'] else 'mlal')
    vload(t, 0, V1, n); vload(t, 0, V2, m)
    if name == 'asimd_VMLAL': vload(t, 1, V0, d)
    t.emit(A.v3diff(op, 0, z, V0, V1, V2))
    vstore(t, 1, V0, d)


@emitter('asimd_VMAX')
def vmax(t):
    f = t.f
    Q, z = f['Q'], f['z']
    d, n, m = f['D'] << 4 | f['m'] >> 4, dreg(f, 'n', 'N'), f['M'] << 4 | (f['m'] & 15)   # Vd and Vm share the letter m
    if z == 3 or (Q and (d | n | m) & 1): return t.undef()
    op = ('u' if f['U'] else 's') + ('min' if f['o'] else 'max')
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.emit(A.v3same(op, Q, z, V0, V1, V2))
    vstore(t, Q, V0, d)


@emitter('asimd_VMUL', 'asimd_VMLA', 'asimd_VCNT', 'asimd_VSHL_reg')
def int3_more(t):
    f, name = t.f, t.insn.name
    rr = regs3(t, ('d', 'm') if name == 'asimd_VCNT' else ('d', 'n', 'm'))
    if rr is None: return
    Q, z = f['Q'], f['z']
    if name == 'asimd_VCNT':
        if z: return t.undef()
        d, m = rr
        vload(t, Q, V1, m)
        t.emit(A.v2misc('cnt', Q, 0, V0, V1))
        return vstore(t, Q, V0, d)
    d, n, m = rr
    if name == 'asimd_VSHL_reg':   # Vd = Vm shifted by Vn's elements
        vload(t, Q, V1, m); vload(t, Q, V2, n)
        t.emit(A.v3same('ushl' if f['U'] else 'sshl', 1 if z == 3 else Q, z, V0, V1, V2))
        return vstore(t, Q, V0, d)
    if z == 3: return t.undef()
    if name == 'asimd_VMUL':
        if f['P'] and z: return t.undef()
        op = 'pmul' if f['P'] else 'mul'
    else: op = 'mls' if f['o'] else 'mla'
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    if name == 'asimd_VMLA': vload(t, Q, V0, d)
    t.emit(A.v3same(op, Q, z, V0, V1, V2))
    vstore(t, Q, V0, d)


# --- the rest of the three-same, long and two-register families

SIGNED3 = {'asimd_VHADD': 'hadd', 'asimd_VRHADD': 'rhadd', 'asimd_VHSUB': 'hsub', 'asimd_VABD': 'abd', 'asimd_VABA': 'aba',
           'asimd_VRSHL': 'rshl', 'asimd_VQSHL_reg': 'qshl', 'asimd_VQRSHL': 'qrshl', 'asimd_VPMAX_int': None}


@emitter(*SIGNED3)
def signed3(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    f, name = t.f, t.insn.name
    Q, z = f['Q'], f['z']
    by_reg, pairwise, sat = name in ('asimd_VRSHL', 'asimd_VQSHL_reg', 'asimd_VQRSHL'), name == 'asimd_VPMAX_int', name in ('asimd_VQSHL_reg', 'asimd_VQRSHL')
    if (z == 3 and not by_reg) or (pairwise and Q): return t.undef()
    op = ('u' if f['U'] else 's') + (('minp' if f['o'] else 'maxp') if pairwise else SIGNED3[name])
    if by_reg: n, m = m, n   # Vd = Vm shifted by Vn's elements
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    if name == 'asimd_VABA': vload(t, Q, V0, d)
    if sat: _qc_begin(t)
    t.emit(A.v3same(op, 1 if z == 3 else Q, z, V0, V1, V2))
    if sat: _qc_end(t)
    vstore(t, Q, V0, d)


@emitter('asimd_VTST')
def vtst(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    Q, z = t.f['Q'], t.f['z']
    if z == 3: return t.undef()
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    t.emit(A.v3same('cmtst', Q, z, V0, V1, V2))
    vstore(t, Q, V0, d)


@emitter('asimd_VFMA', 'asimd_VFMS', 'asimd_VACGE', 'asimd_VPMAX_float', 'asimd_VPMIN_float')
def float3_more(t):
    rr = regs3(t)
    if rr is None: return
    d, n, m = rr
    f, name = t.f, t.insn.name
    Q = f['Q']
    if f['z'] or (Q and name.startswith('asimd_VPM')): return t.undef()   # z: half precision (not ARMv8.0)
    op = {'asimd_VFMA': 'fmla', 'asimd_VFMS': 'fmls', 'asimd_VPMAX_float': 'fmaxp', 'asimd_VPMIN_float': 'fminp'}.get(name) \
        or ('facgt' if f['o'] else 'facge')
    vload(t, Q, V1, n); vload(t, Q, V2, m)
    if op in ('fmla', 'fmls'): vload(t, Q, V0, d)
    t.standard_fp()
    t.emit(A.v3same(op, Q, 0, V0, V1, V2))
    vstore(t, Q, V0, d)


@emitter('asimd_VADDL', 'asimd_VSUBL', 'asimd_VABDL', 'asimd_VABAL')
def long3(t):
    f, name = t.f, t.insn.name[6:]
    d, n, m, z = dreg(f, 'd', 'D'), dreg(f, 'n', 'N'), dreg(f, 'm', 'M'), f['z']
    wide = f.get('o', 0)   # VADDW/VSUBW: the first operand is a Q register
    if d & 1 or z == 3 or (wide and n & 1): return t.undef()
    op = ('u' if f['U'] else 's') + {'VADDL': 'addl', 'VSUBL': 'subl', 'VABDL': 'abdl', 'VABAL': 'abal'}[name]
    if wide: op = op[:-1] + 'w'
    vload(t, wide, V1, n); vload(t, 0, V2, m)
    if name == 'VABAL': vload(t, 1, V0, d)
    t.emit(A.v3diff(op, 0, z, V0, V1, V2))
    vstore(t, 1, V0, d)


def _scalar(t, z):
    """Dm[x] of a by-scalar form into every element of V2"""
    f = t.f
    m, index = (f['m'] & 7, f['M'] << 1 | f['m'] >> 3) if z == 1 else (f['m'], f['M'])
    vload(t, 0, V2, m)
    t.emit(A.dup_elem(1, z, V2, V2, index))


@emitter('asimd_VQDMULH_scalar', 'asimd_VQRDMULH_scalar', 'asimd_VQRDMULH')
def high_mul(t):
    f, name = t.f, t.insn.name
    Q, z, d, n = f['Q'], f['z'], dreg(f, 'd', 'D'), dreg(f, 'n', 'N')
    if z not in (1, 2) or (Q and (d | n) & 1): return t.undef()
    if name.endswith('_scalar'): _scalar(t, z)
    else:
        m = dreg(f, 'm', 'M')
        if Q and m & 1: return t.undef()
        vload(t, Q, V2, m)
    vload(t, Q, V1, n)
    _qc_begin(t)
    t.emit(A.v3same('sqdmulh' if name == 'asimd_VQDMULH_scalar' else 'sqrdmulh', Q, z, V0, V1, V2))
    _qc_end(t)
    vstore(t, Q, V0, d)


@emitter('asimd_VMULL_scalar', 'asimd_VMLAL_scalar')
def long_mul_scalar(t):
    f, mla = t.f, t.insn.name == 'asimd_VMLAL_scalar'
    z, n = f['z'], dreg(f, 'n', 'N')
    d = f['d'] if mla else dreg(f, 'd', 'D')   # VMLAL's pattern writes D with the letter d: one 5-bit field
    if z not in (1, 2) or d & 1: return t.undef()
    vload(t, 0, V1, n)
    _scalar(t, z)
    if mla: vload(t, 1, V0, d)
    t.emit(A.v3diff(('u' if f['U'] else 's') + (('mlsl' if f['o'] else 'mlal') if mla else 'mull'), 0, z, V0, V1, V2))
    vstore(t, 1, V0, d)


@emitter('asimd_VABS', 'asimd_VQABS', 'asimd_VQNEG', 'asimd_VCLZ', 'asimd_VCLS', 'asimd_VPADDL', 'asimd_VPADAL')
def two_reg(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    f, name = t.f, t.insn.name[6:]
    Q, z = f['Q'], f['z']
    if z == 3 or (f.get('F') and z != 2): return t.undef()
    if name in ('VPADDL', 'VPADAL'): op = ('u' if f['o'] else 's') + ('addlp' if name == 'VPADDL' else 'adalp')
    else: op = {'VABS': 'fabs' if f.get('F') else 'abs', 'VQABS': 'sqabs', 'VQNEG': 'sqneg', 'VCLZ': 'clz', 'VCLS': 'cls'}[name]
    vload(t, Q, V1, m)
    if name == 'VPADAL': vload(t, Q, V0, d)
    if op[:2] == 'sq': _qc_begin(t)
    t.emit(A.v2misc(op, Q, 0 if f.get('F') else z, V0, V1))
    if op[:2] == 'sq': _qc_end(t)
    vstore(t, Q, V0, d)


@emitter('asimd_VQMOVN', 'asimd_VQMOVUN')
def saturating_narrow(t):
    f = t.f
    d, m, z = dreg(f, 'd', 'D'), dreg(f, 'm', 'M'), f['z']
    if m & 1 or z == 3: return t.undef()
    op = 'sqxtun' if t.insn.name == 'asimd_VQMOVUN' else 'uqxtn' if f['o'] else 'sqxtn'
    vload(t, 1, V1, m)
    _qc_begin(t)
    t.emit(A.v2misc(op, 0, z, V0, V1))
    _qc_end(t)
    vstore(t, 0, V0, d)


@emitter('asimd_VRSHR', 'asimd_VRSRA', 'asimd_VSRI', 'asimd_VSLI', 'asimd_VQSHL')
def shift_imm_more(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    f, name = t.f, t.insn.name[6:]
    Q, e = f['Q'], _esize(f['L'], f['i'])
    if e is None: return t.undef()
    su = 'u' if f.get('U') else 's'
    if name == 'VQSHL':
        if not f['o'] and not f['U']: return t.undef()
        op = su + 'qshl' if f['o'] else 'sqshlu'
    else: op = {'VRSHR': su + 'rshr', 'VRSRA': su + 'rsra', 'VSRI': 'sri', 'VSLI': 'sli'}[name]
    vload(t, Q, V1, m)
    if name in ('VRSRA', 'VSRI', 'VSLI'): vload(t, Q, V0, d)
    if name == 'VQSHL': _qc_begin(t)
    t.emit(A.shift_imm(op, 1 if e == 64 else Q, f['L'] << 6 | f['i'], V0, V1))   # A32's L:imm6 is A64's immh:immb; no .1d form: .2d
    if name == 'VQSHL': _qc_end(t)
    vstore(t, Q, V0, d)


@emitter('asimd_VRSHRN', 'asimd_VQSHRUN', 'asimd_VQRSHRUN')
def narrow_shift_more(t):
    f, name = t.f, t.insn.name
    d, m = dreg(f, 'd', 'D'), dreg(f, 'm', 'M')
    if m & 1 or f['i'] < 8: return t.undef()
    sat = name != 'asimd_VRSHRN'
    vload(t, 1, V1, m)
    if sat: _qc_begin(t)
    t.emit(A.shift_imm({'asimd_VRSHRN': 'rshrn', 'asimd_VQSHRUN': 'sqshrun', 'asimd_VQRSHRUN': 'sqrshrun'}[name], 0, f['i'], V0, V1))
    if sat: _qc_end(t)
    vstore(t, 0, V0, d)


@emitter('asimd_VCVT_fixed')
def vcvt_fixed(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    f = t.f
    if f['i'] < 32: return t.undef()
    su = 'u' if f['U'] else 's'
    vload(t, f['Q'], V1, m)
    t.standard_fp()
    t.emit(A.shift_imm('fcvtz' + su if f['o'] else su + 'cvtf', f['Q'], f['i'], V0, V1))   # both encode 64 - fraction bits
    vstore(t, f['Q'], V0, d)


@emitter('asimd_VADDHN', 'asimd_VSUBHN')
def narrow_high(t):
    """the high half of each sum or difference of two Q registers, rounded with U (VRADDHN, VRSUBHN)"""
    f = t.f
    d, n, m = dreg(f, 'd', 'D'), dreg(f, 'n', 'N'), dreg(f, 'm', 'M')
    if f['z'] == 3 or (n | m) & 1: return t.undef()
    vload(t, 1, V1, n); vload(t, 1, V2, m)
    t.emit(A.v3diff(('r' if f['U'] else '') + ('addhn' if t.insn.name == 'asimd_VADDHN' else 'subhn'), 0, f['z'], V0, V1, V2))
    vstore(t, 0, V0, d)


@emitter('asimd_VQDMULL', 'asimd_VQDMLAL', 'asimd_VQDMULL_scalar', 'asimd_VQDMLAL_scalar')
def doubling_long(t):
    f, name = t.f, t.insn.name
    d, n, z = dreg(f, 'd', 'D'), dreg(f, 'n', 'N'), f['z']
    if z not in (1, 2) or d & 1: return t.undef()
    mla = 'VQDMLAL' in name
    vload(t, 0, V1, n)
    if name.endswith('_scalar'): _scalar(t, z)
    else: vload(t, 0, V2, dreg(f, 'm', 'M'))
    if mla: vload(t, 1, V0, d)
    _qc_begin(t)
    t.emit(A.v3diff(('sqdmlsl' if f['o'] else 'sqdmlal') if mla else 'sqdmull', 0, z, V0, V1, V2))
    _qc_end(t)
    vstore(t, 1, V0, d)


@emitter(*(f'v8_VCVT{x}' for x in 'ANPM'))
def vcvt_rounded(t):
    rr = regs3(t, ('d', 'm'))
    if rr is None: return
    d, m = rr
    Q = t.f['Q']
    if t.f['z'] != 2: return t.undef()   # half precision (not ARMv8.0)
    vload(t, Q, V1, m)
    t.standard_fp()
    t.emit(A.v2misc(f'fcvt{t.insn.name[-1].lower()}{"u" if t.f["o"] else "s"}', Q, 0, V0, V1))
    vstore(t, Q, V0, d)


@emitter('asimd_VCVT_half')
def vcvt_half(t):
    """four halves to or from four singles. The one NEON operation that reads FPSCR.AHP, which the mode the others share leaves clear"""
    f = t.f
    d, m, widen = dreg(f, 'd', 'D'), dreg(f, 'm', 'M'), f['o']
    if f['z'] != 1 or (d if widen else m) & 1: return t.undef()
    vload(t, 1 - widen, V1, m)
    t.guest_fp()
    t.emit(A.ldr_imm(W16, 28, C.FPSCR), A.ubfx(W16, W16, 26, 1), A.lsl_imm(W16, W16, 26), A.movz(W17, 0x0300, 16), A.orr_reg(W16, W16, W17), A.msr_fpcr(W16),
           A.v2misc('fcvtl' if widen else 'fcvtn', 0, 0, V0, V1), A.ldr_imm(W16, 28, C.FPSCR), A.and_fp_mode(W16, W16), A.msr_fpcr(W16))
    vstore(t, widen, V0, d)
