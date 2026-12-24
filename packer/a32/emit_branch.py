"""Branches: B, BL (direct, through translate.T.branch_to), BX, BLX (register: interworking checked at run time) and
BLX (immediate), which always enters Thumb code: a direct branch when that is translated (thumb.py), else Exit.THUMB."""
from . import a64 as A
from .ctx import Exit
from .emit_dp import pc_write
from .regmap import W15
from .translate import LATER, emitter


def _sext(v, bits): return v - (1 << bits) if v >> (bits - 1) & 1 else v


@emitter('arm_B')
def b(t): t.branch_to(t.pc + 8 + _sext(t.f['v'] << 2, 26))


@emitter('arm_BL')
def bl(t):
    t.gaddr(14, t.pc + 4)
    t.branch_to(t.pc + 8 + _sext(t.f['v'] << 2, 26))


@emitter('arm_BX', 'arm_BXJ')
def bx(t):
    m = t.f['m']
    if m == 15: return t.branch_to(t.pc + 8)
    t.emit(A.mov_reg(W15, m))
    pc_write(t)


@emitter('arm_BLX_reg')
def blx_reg(t):
    m = t.f['m']
    if m == 15: return t.undef()   # UNPREDICTABLE
    t.emit(A.mov_reg(W15, m))   # before lr changes: blx lr branches to the old lr
    t.gaddr(14, t.pc + 4)
    pc_write(t)


@emitter('arm_BLX_imm')
def blx_imm(t):
    t.gaddr(14, t.pc + 4)
    target = (t.pc + 8 + _sext(t.f['v'] << 2 | t.f['h'] << 1, 26)) | 1
    if t.out.lookup(target) == LATER: return t.branch_to(target)
    t.exit(Exit.THUMB, target)
