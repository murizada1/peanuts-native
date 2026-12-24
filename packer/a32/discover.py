"""Which words of a 32-bit module's text are A32 code: seeds from the module itself (its first word, DT_INIT/DT_FINI, the
init and fini arrays, defined function symbols, every relocation whose target is in text, every .ARM.exidx function
start), then recursive descent: direct branches and calls, fall-through, and the two A32 jump-table forms bounded by the
cmp before them (`ldr pc, [pc, rX, lsl #2]` + a table of addresses, `add pc, pc, rX, lsl #2` + a table of branches).
Literal pools after a return or an unconditional branch are never walked. An odd target is Thumb: reported, never
translated. Standard library only: this runs in the phone's Prepare."""
import struct
from typing import NamedTuple

from .decode import decode_any
from . import thumb as thumb2

R_ARM_ABS32, R_ARM_GLOB_DAT, R_ARM_JUMP_SLOT, R_ARM_RELATIVE = 2, 21, 22, 23
DT_INIT, DT_FINI, DT_INIT_ARRAY, DT_FINI_ARRAY, DT_INIT_ARRAYSZ, DT_FINI_ARRAYSZ = 12, 13, 25, 26, 27, 28
COND_AL, COND_CC, COND_HI, COND_LS, COND_CS = 14, 3, 8, 9, 2
BOUND_LOOKBACK = 4   # instructions searched before a table jump for its cmp
RELATIVE_LOOKBACK = 12   # the same before the load of a table of offsets (_relative_table), whose bound the compiler schedules further back


class Report(NamedTuple):
    reached: set        # every word address walked as A32 code
    thumb: set          # odd (Thumb) targets found and not translated
    unbounded: list     # table-jump sites whose bound was not found (their cases reach the host's lookup at run time)
    undecoded: list     # addresses where a walk met a word no A32 pattern takes (the walk stops there)
    seeds: int
    tcode: dict = {}    # Thumb code reached by blx <imm>: address -> thumb.Ins
    ttables: dict = {}  # its table jumps: address -> targets by index
    tentries: set = frozenset()   # the Thumb functions walked: those blx <imm> enters, and every odd address the module itself holds (bit 0 clear)
    tnotes: list = []   # (entry, why) for Thumb code left out
    troots: dict = {}   # Thumb function -> (its instructions' addresses, its table jumps), to leave one out (module.py)


def _u32(img, at): return struct.unpack_from('<I', img, at)[0]


def _sext(v, bits): return v - (1 << bits) if v >> (bits - 1) & 1 else v


def _rot_imm(f): r = 2 * f['r']; v = f['v']; return (v >> r | v << (32 - r)) & 0xFFFFFFFF if r else v


def seeds(mod, img, lo, hi):
    out = [lo]
    d = mod.dynamic
    out += [d[t] for t in (DT_INIT, DT_FINI) if t in d]
    for arr, size in ((DT_INIT_ARRAY, DT_INIT_ARRAYSZ), (DT_FINI_ARRAY, DT_FINI_ARRAYSZ)):
        if arr in d: out += [_u32(img, d[arr] + 4 * i) for i in range(d.get(size, 0) // 4)]
    out += [s.value for s in mod.symbols if s.defined and s.is_func]
    for r in mod.relocs:
        if r.type == R_ARM_RELATIVE: out.append(_u32(img, r.offset))
        elif r.type in (R_ARM_ABS32, R_ARM_GLOB_DAT, R_ARM_JUMP_SLOT) and 0 < r.sym <= len(mod.symbols):
            s = mod.symbols[r.sym - 1]
            if s.defined: out.append(s.value + (_u32(img, r.offset) if r.type == R_ARM_ABS32 else 0))
    out += mod.exidx_functions
    return [v & 0xFFFFFFFF for v in out]


def _table_count(img, lo, pc, index, cond, lookback=BOUND_LOOKBACK):
    """number of table entries a jump at pc indexed by r<index> under condition cond can take, from the cmp before it, within lookback
    instructions; a plain mov r<index>, r<x> after the cmp is followed to r<x>. None when not found"""
    for k in range(1, lookback + 1):
        at = pc - 4 * k
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None: return None
        f = insn.fields
        if insn.name == 'arm_CMP_imm' and f['n'] == index:
            n = _rot_imm(f)
            if cond == COND_LS: return n + 1
            if cond == COND_CC: return n
            if cond == COND_AL:   # an unconditional jump, bounded between the cmp and it by a branch or return to the default under hi / cs,
                for j in range(1, k):   # or by a branch to the jump's code under ls / cc (with an unconditional b to the default after it)
                    at = pc - 4 * j
                    word = _u32(img, at)
                    g = decode_any(word)
                    if g is None: continue
                    c = word >> 28
                    leaves = g.name in ('arm_B', 'arm_BX') or g.fields.get('d') == 15 or (g.name.startswith('arm_LDR') and g.fields.get('t') == 15) \
                        or ((g.name.startswith('arm_LDM') or g.name.startswith('arm_POP')) and g.fields.get('x', 0) >> 15 & 1)
                    if leaves and c == COND_HI: return n + 1
                    if leaves and c == COND_CS: return n
                    if g.name == 'arm_B' and c in (COND_LS, COND_CC) and at < pc:
                        if c == COND_LS: return n + 1
                        return n
            return None
        if insn.name == 'arm_MOV_reg' and f['d'] == index and not f['S'] and f['v'] == 0 and f['r'] == 0 and f['m'] != 15 \
                and (_u32(img, at) >> 28) == COND_AL:
            index = f['m']; continue   # the index copied from the bounded register
        if _writes(insn, index): return None   # the index register changed after any cmp
    return None


def _writes(insn, r):
    """whether a decoded instruction may write register r: its d or t field (a store's t is read), its base on writeback, a load or pop with r in its list"""
    f = insn.fields
    if insn.name.startswith(('vfp_', 'asimd_')):   # d, n, m name its own registers: a core one only as t / t2 (a move to it, vmrs), or a base it writes back
        if insn.name.startswith(('asimd_VLD', 'asimd_VST')): return f.get('n') == r and f.get('m') != 15
        if f.get('n') == r and f.get('w'): return True
        return f.get('t') == r or f.get('t2') == r
    if f.get('n') == r and (f.get('w') or f.get('p') == 0): return True   # writeback: pre-indexed with !, or post-indexed
    if insn.name.startswith('arm_ST') or insn.name.startswith('arm_PUSH'): return False
    if f.get('d') == r or f.get('t') == r: return True
    if insn.name.startswith('arm_LDM') or insn.name.startswith('arm_POP'): return bool(f.get('x', 0) >> r & 1)
    return False


def _relative_table(img, lo, pc, t, v):
    """a jump add pc, r<t>, r<v> through a table of offsets from its own start: (the table, its count) when, within a few instructions before it,
    ldr r<v>, [r<t>, r<i>, lsl #2] loads the entry and adr r<t>, table (add r<t>, pc, #imm) before that makes the table's address, nothing between
    changes the registers they hand on (up to 8 instructions), and a cmp bounds r<i> before the load (_table_count); else None"""
    ld_at = None
    for k in range(1, 9):
        at = pc - 4 * k
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None: return None
        g = insn.fields
        if insn.name == 'arm_LDR_reg' and g['t'] == v and g['n'] == t and g['p'] and g['u'] and not g['w'] and g['r'] == 0 and g['v'] == 2:
            ld_at, i = at, g['m']; break
        if _writes(insn, t) or _writes(insn, v): return None
    if ld_at is None or i in (t, 15): return None
    for k in range(1, 5):
        at = ld_at - 4 * k
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None: return None
        h = insn.fields
        if insn.name == 'arm_ADD_imm' and h['n'] == 15 and h['d'] == t and not h['S']:
            count = _table_count(img, lo, ld_at, i, COND_AL, RELATIVE_LOOKBACK)
            return None if count is None else (at + 8 + _rot_imm(h), count)
        if _writes(insn, t) or _writes(insn, i): return None
    return None


def _pc_literal(img, lo, hi, pc, r):
    """the value of ldr r<r>, [pc, #imm] within 8 instructions before pc, nothing between writing r<r>; else None"""
    for k in range(1, 9):
        at = pc - 4 * k
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None: return None
        f = insn.fields
        if insn.name == 'arm_LDR_lit' and f['t'] == r and (_u32(img, at) >> 28) == COND_AL:
            lit = at + 8 + (f['v'] if f['u'] else -f['v'])
            return _u32(img, lit) if lo <= lit and lit + 4 <= hi else None
        if _writes(insn, r): return None
    return None


def _ladder(img, lo, pc, x):
    """the targets of bx r<x> into an unrolled ladder, as compiler-rt's __udivsi3 / __umodsi3 / __divsi3 / __modsi3 make it: adr r<x>, end;
    sub r<x>, r<x>, r<i>, lsl #n (once or more: a step of the sum of 1 << n bytes); bx r<x>, where r<i> = clz(a) - clz(b) is 0..31, so
    the entries are end - step * k for k in 0..31. None when the code before the jump is not that"""
    at, step, i, base = pc, 0, None, None
    for _ in range(8):
        at -= 4
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None or _u32(img, at) >> 28 != COND_AL: return None
        f = insn.fields
        if insn.name == 'arm_SUB_reg' and f['d'] == x and f['n'] == x and not f['S'] and f['r'] == 0 and (i is None or f['m'] == i):
            i, step = f['m'], step + (1 << f['v'])
        elif insn.name == 'arm_ADD_imm' and f['n'] == 15 and f['d'] == x and not f['S'] and i is not None:
            base = at + 8 + _rot_imm(f); break
        elif _writes(insn, x) or (i is not None and _writes(insn, i)): return None
    if base is None: return None
    clz = set()   # r<i> = clz(a) - clz(b): its sub and the two clz before it, within 4 instructions
    for _ in range(4):
        at -= 4
        if at < lo: return None
        insn = decode_any(_u32(img, at))
        if insn is None: return None
        f = insn.fields
        if insn.name == 'arm_SUB_reg' and f['d'] == i and f['v'] == 0 and f['r'] == 0 and not clz:
            clz = {f['n'], f['m']}
        elif insn.name == 'arm_CLZ' and f['d'] in clz:
            clz.discard(f['d'])
            if not clz: return [base - step * k for k in range(32)]
        elif clz and any(_writes(insn, r) for r in clz): return None
    return None


def discover_report(mod, img, text) -> Report:
    lo, size = text
    hi = lo + size
    reached, thumb, unbounded, undecoded = set(), set(), [], []
    work = []

    def target(v):
        if not lo <= v < hi: return
        if v & 1: thumb.add(v)
        elif v & 3 == 0 and v not in reached: work.append(v)

    tried, tcode, ttables, tentries, tnotes, troots = set(), {}, {}, set(), [], {}

    def thumb_code():
        """walks the Thumb functions newly found, by a call or as an address a symbol, a relocation or the code holds; the A32 code they call joins the
        work. One with a form the translator does not know stays out alone"""
        for v in sorted(thumb - tried):
            tried.add(v)
            try:
                code, arm, tables = thumb2.walk(img, lo, hi, [v & ~1])
                thumb2.translate_thumb(code, tables, 0, lambda g: thumb2.LATER, 16)
            except (thumb2.Unknown, ValueError) as e: tnotes.append((v, str(e))); continue
            tcode.update(code); ttables.update(tables); tentries.add(v & ~1); troots[v & ~1] = (frozenset(code), frozenset(tables))
            for a in arm: target(a)
        return bool(work)

    s = seeds(mod, img, lo, hi)
    for v in s: target(v)
    while work or thumb_code():
        pc = work.pop()
        while lo <= pc < hi and pc not in reached:
            word = _u32(img, pc)
            insn = decode_any(word)
            if insn is None:
                undecoded.append(pc)
                break
            reached.add(pc)
            name, f = insn.name, insn.fields
            cond = f.get('c', COND_AL) if word >> 28 != 0xF else COND_AL
            falls = True
            if name == 'arm_ADD_reg' and f['d'] != 15 and 15 in (f['n'], f['m']) and f['v'] == 0 and f['r'] == 0:   # ldr rX, [pc, #lit]; add rd, pc, rX
                lit = _pc_literal(img, lo, hi, pc, f['m'] if f['n'] == 15 else f['n'])   # a pc-relative address: code (a function) when it lands in text
                if lit is not None: target((lit + pc + 8) & 0xFFFFFFFF)
            if name in ('arm_B', 'arm_BL'):
                target(pc + 8 + _sext(f['v'] << 2, 26))
                falls = name == 'arm_BL' or cond != COND_AL
            elif name == 'arm_BLX_imm':
                v = (pc + 8 + _sext(f['v'] << 2 | f['h'] << 1, 26)) | 1
                target(v)
            elif name == 'arm_UDF':
                falls = False
            elif name.startswith('arm_') and name != 'arm_BLX_reg' and (
                    name in ('arm_BX', 'arm_BXJ') or f.get('d') == 15
                    or (name.startswith('arm_LDR') and f.get('t') == 15)
                    or (name.startswith('arm_LDM') and f.get('x', 0) >> 15 & 1)):
                falls = cond != COND_AL
                if name == 'arm_LDR_reg' and f['n'] == 15 and f['t'] == 15 and f['p'] and f['u'] and not f['w'] \
                        and f['r'] == 0 and f['v'] == 2:
                    count = _table_count(img, lo, pc, f['m'], cond)
                    if count is None: unbounded.append(pc)
                    else:
                        for i in range(count):
                            if pc + 8 + 4 * i + 4 <= hi: target(_u32(img, pc + 8 + 4 * i))
                elif name == 'arm_ADD_reg' and f['n'] == 15 and f['d'] == 15 and not f['S'] and f['r'] == 0 and f['v'] == 2:
                    count = _table_count(img, lo, pc, f['m'], cond)
                    if count is None: unbounded.append(pc)
                    else:
                        for i in range(count): target(pc + 8 + 4 * i)
                elif name == 'arm_BX' and cond == COND_AL and f['m'] != 14:
                    for t in _ladder(img, lo, pc, f['m']) or (): target(t)
                elif name == 'arm_ADD_reg' and f['d'] == 15 and f['n'] != 15 and not f['S'] and f['r'] == 0 and f['v'] == 0:
                    tbl = _relative_table(img, lo, pc, f['n'], f['m'])   # adr rT, table; ldr rI, [rT, rI, lsl #2]; add pc, rT, rI
                    if tbl is None: unbounded.append(pc)
                    else:
                        base, count = tbl
                        for i in range(count):
                            if base + 4 * i + 4 <= hi: target((base + _sext(_u32(img, base + 4 * i), 32)) & 0xFFFFFFFF)
            if not falls: break
            pc += 4
    return Report(reached, thumb - {a | 1 for a in tentries}, unbounded, undecoded, len(s), tcode, ttables, tentries, tnotes, troots)


def discover(mod, img, text) -> set:
    return discover_report(mod, img, text).reached
