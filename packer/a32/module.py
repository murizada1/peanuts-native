"""Translate a whole 32-bit module: discover its code (discover.py), translate each run of contiguous code words as one
block, lay the blocks out after the exit veneer, patch the branches between runs, and build the dense guest -> host
table. Everything is relative to guest module base 0 and host code offset 0: the loader adds the real bases (rebase()
here is the reference for the movz/movk relocations). File formats: README.md, "Output files". Standard library only."""
import struct
from typing import NamedTuple

from . import a64 as A
from .decode import decode_any
from .discover import discover_report, Report
from .nso32 import read_module32
from .translate import translate_block, LATER
from .thumb import THUMB_ENTRY, translate_thumb

A32_FORMAT = 2
# The code blob starts with the veneer every exit branches to: ldr x16, #8; br x16; .quad <host exit stub>. The loader
# writes the stub address into the quad; x16 is scratch at every exit (the exit has stored what it needs in Ctx).
# A second one follows for jumps to a guest address in w15 (emit_dp.pc_write): the host's jump stub looks it up and goes there.
VENEER, JUMP = 32, 16   # both veneers' size; the second one's offset
EXIT_QUAD, JUMP_QUAD = 8, JUMP + 8
VENEER_CODE = 2 * struct.pack('<IIQ', 0x58000000 | 2 << 5 | 16, A.br(16), 0)
CODE_MAGIC, TABLE_MAGIC, IMAGE_MAGIC = b'A32C', b'A32T', b'A32I'


class Translation(NamedTuple):
    code: bytes          # host code, the veneer at 0
    table: bytes         # u32 per text word from code_lo: host code offset of its translation, 0 = none
    code_lo: int         # module offset of the first text word the table covers
    coverage: float      # translated words / text words
    misses: list         # guest offsets of reached words translated as an Exit.UNDEF (no emitter for their form)
    relocs: list         # code offsets of movz/movk pairs holding a guest address (module base 0)
    report: Report       # discovery's findings, for the log
    undefs: list         # (guest offset, word) for each miss


def rebase(code: bytearray, relocs, base):
    """add base to the guest address in every movz/movk pair (what plan 2's loader does with the module's load address)"""
    for at in relocs:
        lo, hi = struct.unpack_from('<II', code, at)
        v = ((lo >> 5 & 0xFFFF) | (hi >> 5 & 0xFFFF) << 16) + base & 0xFFFFFFFF
        struct.pack_into('<II', code, at, lo & ~(0xFFFF << 5) | (v & 0xFFFF) << 5, hi & ~(0xFFFF << 5) | (v >> 16) << 5)


def runs(addrs):
    """sorted word addresses -> [(start, count)] of contiguous runs"""
    out = []
    for a in addrs:
        if out and out[-1][0] + 4 * out[-1][1] == a: out[-1][1] += 1
        else: out.append([a, 1])
    return [tuple(r) for r in out]


def leftovers(img, lo, size, reached):
    """the text words the walk did not reach that decode as A32: literals, and the code behind jumps it could not follow. Translated too: a literal's
    translation is never run, and code without one stops the game"""
    seen, out = {}, set()   # word -> whether it decodes
    for i, (w,) in enumerate(struct.iter_unpack('<I', img[lo:lo + size - size % 4])):
        a = lo + 4 * i
        if a in reached: continue
        ok = seen.get(w)
        if ok is None: ok = seen[w] = decode_any(w) is not None
        if ok: out.add(a)
    return out


def _words(tcode, addrs): return {a + k & ~3 for a in addrs for k in range(0, tcode[a].size, 2)}


def _only_thumb(rep):
    """the report without the Thumb functions whose words the A32 walk went through as well: an odd address that is no Thumb code. The exception table names a
    Thumb function without bit 0, so the A32 walk starts in a real one too, but soon stops: a few words are no sign"""
    out = {e for e, (addrs, _) in rep.troots.items() if len((w := _words(rep.tcode, addrs)) & rep.reached) * 8 > len(w)}
    if not out: return rep
    keep = {e: r for e, r in rep.troots.items() if e not in out}
    addrs, jumps = set().union(*(a for a, _ in keep.values())), set().union(*(j for _, j in keep.values()))
    return rep._replace(tcode={a: i for a, i in rep.tcode.items() if a in addrs}, ttables={a: v for a, v in rep.ttables.items() if a in jumps}, tentries=set(keep),
                        troots=keep, thumb=rep.thumb | {e | 1 for e in out}, tnotes=rep.tnotes + [(e | 1, 'its words are A32 code') for e in sorted(out)])


def translate_module(img, segments, mod=None, progress=None) -> Translation:
    progress = progress or (lambda phase, done=0, total=1: None)
    mod = mod or read_module32(img)
    lo, size = segments[0]
    progress('discover')
    rep = discover_report(mod, img, (lo, size))
    rep = _only_thumb(rep)
    twords = _words(rep.tcode, rep.tcode)   # the words Thumb code is in: not A32
    reached = (rep.reached | leftovers(img, lo, size, rep.reached)) - twords
    table = [0] * (size // 4)
    code = bytearray(VENEER_CODE)
    relocs, far, undefs = [], [], []

    def lookup(g): return LATER if (g & ~1 in rep.tentries if g & 1 else g in reached) else None

    rs = runs(sorted(reached))
    for k, (start, n) in enumerate(rs):
        if k % 256 == 0: progress('translate', k, len(rs))
        words = struct.unpack_from(f'<{n}I', img, start)
        base = len(code)
        blk = translate_block(words, start, base, 0, lookup, JUMP)
        for g, off in blk.entries.items(): table[(g - lo) // 4] = base + off
        relocs += [base + r for r in blk.relocs]
        far += [(base + at, t) for at, t in blk.far]
        undefs += [u for u in blk.undefs if u[0] in rep.reached]
        code += blk.code
    thumb_at = {}
    if rep.tcode:
        base = len(code)
        blk = translate_thumb(rep.tcode, rep.ttables, base, lookup, JUMP, rep.tentries)
        thumb_at = {a: base + off for a, off in blk.entries.items()}
        relocs += [base + r for r in blk.relocs]
        far += [(base + at, t) for at, t in blk.far]
        code += blk.code
        for a in blk.lookups | set(rep.tentries):   # what a guest register can hold: the runtime finds it by its word
            table[(a - lo) // 4] = (base + blk.pairs[a & ~3] if a & ~3 in blk.pairs else thumb_at[a]) | THUMB_ENTRY
    progress('link')
    for at, t in far:
        struct.pack_into('<I', code, at, A.b(at, thumb_at[t & ~1] if t & 1 else table[(t - lo) // 4]))
    return Translation(bytes(code), struct.pack(f'<{len(table)}I', *table), lo, len(reached) / max(1, size // 4),
                       [g for g, _ in undefs], relocs, rep, undefs)


def write(tr: Translation, code_path, table_path):
    """the two output files (README.md, "Output files")"""
    with open(code_path, 'wb') as f:
        f.write(CODE_MAGIC + struct.pack('<IIIII', A32_FORMAT, tr.code_lo, len(tr.code), len(tr.relocs), len(tr.table) // 4)
                + bytes(8))
        f.write(tr.code)
        f.write(struct.pack(f'<{len(tr.relocs)}I', *tr.relocs))
    with open(table_path, 'wb') as f:
        f.write(TABLE_MAGIC + struct.pack('<III', A32_FORMAT, tr.code_lo, len(tr.table) // 4))
        f.write(tr.table)


def write_image(m, path):
    """the guest image file the host maps (README.md, "Output files"): header, then text + ro + data as loaded"""
    with open(path, 'wb') as f:
        f.write(IMAGE_MAGIC + struct.pack('<III', A32_FORMAT, len(m.image), m.bss)
                + struct.pack('<6I', *(x for seg in m.segments for x in seg)) + bytes(m.build_id))
        f.write(bytes(m.image))
