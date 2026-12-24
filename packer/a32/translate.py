"""A32 -> A64 block translation. translate_block translates a run of guest ARM-mode words into host code under the fixed
register map (regmap.py): each guest instruction becomes a short host sequence, conditional ones skipped by a b.<inverse>,
branches inside the run patched to their host offset, branches elsewhere taken through lookup() or exited (Exit.LOOKUP)
to the host, which finds the target. Emitters per instruction family live in emit_*.py and register by dynarmic name."""
from typing import Callable, NamedTuple, Optional, Sequence

from . import a64 as A
from . import ctx as C
from .ctx import Exit
from .decode import decode_any
from .regmap import W15, W16

EMITTERS = {}   # dynarmic handler name -> fn(T)
# The VFP instructions that neither depend on FPCR's mode bits nor change them (moves, loads and stores)
MODE_FREE_VFP = frozenset(f'vfp_{k}' for k in (
    'VABS', 'VNEG', 'VDUP', 'VLDR', 'VSTR', 'VPUSH', 'VPOP', 'VLDM_a1', 'VLDM_a2', 'VSTM_a1', 'VSTM_a2', 'VMRS', 'VMOV_imm', 'VMOV_reg', 'VMOV_2f32_2u32',
    'VMOV_2u32_2f32', 'VMOV_2u32_f64', 'VMOV_f64_2u32', 'VMOV_f32_u32', 'VMOV_u32_f32', 'VMOV_f64_u32', 'VMOV_u32_f64', 'VMOV_from_i8',
    'VMOV_from_i16', 'VMOV_from_i32', 'VMOV_to_i8', 'VMOV_to_i16', 'VMOV_to_i32'))
LATER = -1      # lookup() result: the target is translated elsewhere in the module; the branch is left in Block.far to patch


def emitter(*names):
    def reg(fn):
        for n in names: EMITTERS[n] = fn
        return fn
    return reg


class Block(NamedTuple):
    code: bytes
    guest_end: int
    entries: dict      # guest address -> host offset in code
    relocs: list = []  # host offsets of the movz/movk pairs that hold a guest address (see gaddr)
    far: list = []     # (host offset of a placeholder b, guest target) for targets lookup() gave as LATER
    undefs: list = []  # (guest address, word) of each instruction translated as an Exit.UNDEF


class T:
    """One guest instruction being translated: its address, word, decoded fields, and the output stream"""

    def __init__(self, out, pc, word, insn):
        self.out, self.pc, self.word, self.insn = out, pc, word, insn
        self.f = insn.fields if insn else {}

    def emit(self, *words):
        for w in words:
            if isinstance(w, (list, tuple)): self.out.words.extend(w)
            else: self.out.words.append(w)

    @property
    def here(self): return self.out.host_pc + 4 * len(self.out.words)

    def const(self, reg, value): self.emit(A.mov_imm32(reg, value))

    def gaddr(self, reg, value):
        """w<reg> = a guest address: always movz + movk, recorded in Block.relocs, so the loader can add the module's base"""
        value &= 0xFFFFFFFF
        self.out.relocs.append(4 * len(self.out.words))
        self.emit(A.movz(reg, value & 0xFFFF), A.movk(reg, value >> 16, 16))

    def standard_fp(self):
        """FPCR = the mode A32's NEON float operations run in (FZ = DN = 1, round to nearest; no operation translated here reads AHP). It stays on
        for the instructions after this one until something needs FPSCR's own mode (guest_fp): writing FPCR costs as much as several operations"""
        if self.out.std: return
        self.emit(A.movz(W16, 0x0300, 16), A.msr_fpcr(W16))
        self.out.std = True

    def leaving(self):
        """Before a branch out of the run or to another instruction of it: every translation starts in FPSCR's mode. The mode on the path that does
        not take the branch is unchanged (out.std). Uses w16 only"""
        if self.out.std:
            self.emit(A.ldr_imm(W16, 28, C.FPSCR), A.and_fp_mode(W16, W16), A.msr_fpcr(W16))
            self.out.left = True

    def guest_fp(self):
        """FPCR = FPSCR's mode bits again, as the host's entry sets them (a32_entry.S)"""
        self.leaving()
        self.out.std = False

    def exit(self, reason, next_pc=None, arg=0):
        """Store next_pc (an int, or None when w15 already holds it), reason and arg into Ctx, branch to the exit stub"""
        self.leaving()
        if next_pc is not None: self.gaddr(W15, next_pc)
        self.emit(A.str_imm(W15, 28, C.NEXT_PC))
        self.const(W16, reason)
        self.emit(A.str_imm(W16, 28, C.EXIT_REASON))
        self.const(W16, arg)
        self.emit(A.str_imm(W16, 28, C.EXIT_ARG))
        self.emit(A.clrex())   # a store-exclusive after a trip through the host must fail, as after an exception on the console
        self.emit(A.b(self.here, self.out.exit_stub))

    def branch_to(self, target):
        """Direct branch to a guest address: inside this run (patched later), known to lookup(), or Exit.LOOKUP"""
        out = self.out
        if out.guest_pc <= target < out.guest_end and target % 4 == 0:
            self.leaving()
            out.fixups.append((len(out.words), target))
            self.emit(A.nop())
            return
        host = out.lookup(target)
        if host is not None: self.leaving()   # exit() does it itself
        if host == LATER:
            out.far.append((4 * len(out.words), target))
            self.emit(A.nop())
        elif host is not None: self.emit(A.b(self.here, host))
        else: self.exit(Exit.LOOKUP, target)

    def undef(self):
        self.out.undefs.append((self.pc, self.word))
        self.exit(Exit.UNDEF, self.pc, self.word)


class _Out:
    def __init__(self, guest_pc, n, host_pc, exit_stub, lookup, jump_stub):
        self.jump_stub = jump_stub   # where a jump to the guest address in w15 goes (module.JUMP); None: exits with Exit.LOOKUP / THUMB
        self.guest_pc, self.guest_end, self.host_pc, self.exit_stub, self.lookup = guest_pc, guest_pc + 4 * n, host_pc, exit_stub, lookup
        self.words, self.fixups, self.relocs, self.far, self.undefs = [], [], [], [], []
        self.std = False    # FPCR holds the NEON mode here (T.standard_fp)
        self.left = False   # the instruction being translated has a branch away that put FPSCR's mode back


def translate_block(words: Sequence[int], guest_pc: int, host_pc: int, exit_stub: int,
                    lookup: Callable[[int], Optional[int]], jump_stub: Optional[int] = None) -> Block:
    from . import emit_dp, emit_branch, emit_mem, emit_misc, emit_vfp, emit_neon   # noqa: F401  (register their emitters)
    out = _Out(guest_pc, len(words), host_pc, exit_stub, lookup, jump_stub)
    entries, inside = {}, []   # inside: the instructions the run gets to in the NEON mode
    for k, word in enumerate(words):
        pc = guest_pc + 4 * k
        insn = decode_any(word)
        t = T(out, pc, word, insn)
        if out.std and insn and insn.name.startswith('vfp_') and insn.name not in MODE_FREE_VFP: t.guest_fp()
        out.left = False
        entries[pc] = 4 * len(out.words)
        if out.std: inside.append(pc)
        fn = EMITTERS.get(insn.name) if insn else None
        c = word >> 28 if insn and word >> 28 != 0xF else 14   # not the field: some patterns (LDRT and its like) leave the condition's bits open
        skip = None
        if fn and c != 14:
            skip = len(out.words)
            t.emit(A.nop())   # b.<inverse> over the translation, patched below
        if fn: fn(t)
        else: t.undef()
        if skip is not None:
            if out.std and inside[-1:] != [pc]: t.guest_fp()   # both ways past a skipped one must be in the same mode
            out.words[skip] = A.b_cond(c ^ 1, host_pc + 4 * skip, t.here)
        elif out.left: t.guest_fp()   # it always branches away, or nearly: what follows is entered from elsewhere
    T(out, out.guest_end, 0, None).branch_to(out.guest_end)   # fall through past the run
    out.std = False
    for pc in inside:   # a branch or jump to one of them comes in FPSCR's mode: through a switch of its own
        t, at = T(out, pc, 0, None), host_pc + entries[pc]
        entries[pc] = 4 * len(out.words)
        t.standard_fp()
        t.emit(A.b(t.here, at))
        out.std = False
    for at, target in out.fixups:
        out.words[at] = A.b(host_pc + 4 * at, host_pc + entries[target])
    return Block(b''.join(w.to_bytes(4, 'little') for w in out.words), out.guest_end, entries, out.relocs, out.far, out.undefs)
