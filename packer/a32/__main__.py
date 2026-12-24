"""python3 -m a32 <module file> <out dir>: translate one 32-bit NSO/NRO. Writes <name>.a32code, <name>.a32table,
<name>.a32image and <name>.a32.log into <out dir> (README.md, "Output files") and prints "progress <n> 1000 <phase>" lines as patch_nso.py
does, for Prepare's bar."""
import collections
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import nso   # noqa: E402
from a32.decode import decode_any   # noqa: E402
from a32.module import translate_module, write, write_image, A32_FORMAT   # noqa: E402
from a32.nso32 import read_module32   # noqa: E402

PHASES = {'load': (0, 20), 'discover': (20, 180), 'translate': (200, 760), 'link': (960, 20), 'write': (980, 20)}
_at = [0.0, -1]


def progress(phase, done=0, total=1):
    start, width = PHASES[phase]
    v = start + width * min(done, total) // max(total, 1)
    now = time.monotonic()
    if v == _at[1] or (done and now - _at[0] < 1.0): return
    _at[:] = [now, v]
    print(f'progress {v} 1000 {phase}', flush=True)


def main(argv):
    if len(argv) != 3: sys.exit(__doc__)
    path, out = argv[1], argv[2]
    name = os.path.basename(path)
    t0 = time.monotonic()
    progress('load')
    m = nso.read(path)
    img = bytes(m.image)
    tr = translate_module(img, m.segments, read_module32(img), progress)
    progress('write')
    os.makedirs(out, exist_ok=True)
    write(tr, os.path.join(out, name + '.a32code'), os.path.join(out, name + '.a32table'))
    write_image(m, os.path.join(out, name + '.a32image'))
    rep = tr.report
    forms = collections.Counter((decode_any(w).name if decode_any(w) else '(undecoded)') for _, w in tr.undefs)
    with open(os.path.join(out, name + '.a32.log'), 'w') as f:
        print(f'format\t{A32_FORMAT}', file=f)
        print(f'module\t{name}\ttext\t{m.segments[0][0]:#x}+{m.segments[0][1]:#x}', file=f)
        print(f'coverage\t{tr.coverage:.4f}\treached\t{len(rep.reached)}\tseeds\t{rep.seeds}', file=f)
        print(f'code\t{len(tr.code)}\trelocs\t{len(tr.relocs)}\ttable\t{len(tr.table)}', file=f)
        print(f'undef\t{len(tr.undefs)}', file=f)
        for form, n in forms.most_common(): print(f'undef_form\t{form}\t{n}', file=f)
        print(f'thumb\t{len(rep.thumb)}', file=f)
        print(f'thumb_translated\t{len(rep.tcode)}\tfunctions\t{len(rep.tentries)}', file=f)
        for a, why in rep.tnotes: print(f'thumb_left_out\t{a:#x}\t{why}', file=f)
        for a in sorted(rep.thumb)[:100]: print(f'thumb_site\t{a:#x}', file=f)
        print(f'unbounded_table_jumps\t{len(rep.unbounded)}', file=f)
        for a in rep.unbounded[:100]: print(f'unbounded_site\t{a:#x}', file=f)
        print(f'undecoded_stops\t{len(rep.undecoded)}', file=f)
        print(f'seconds\t{time.monotonic() - t0:.1f}', file=f)
    progress('write', 1)


if __name__ == '__main__':
    main(sys.argv)
