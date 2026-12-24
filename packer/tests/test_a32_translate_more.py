"""The instructions no game had needed when the translator was written: the SIMD-in-a-register media forms with their GE flags, half precision, VFP fixed point,
and the NEON forms dynarmic's tables leave out. Differential against Unicorn's A32, registers aliased at random. PC test bench only: skipped without Unicorn."""
import random
import unittest

import a32_diff as D
from a32.decode import _NEON, decode_any
from a32_diff import asm
from test_a32_translate_vfp import vfp_state

RUNS = 40


def neon(name, **f):   # a word from decode.py's own rows
    pattern = next(r[2] for r in _NEON if r[0] == name)
    word, left = 0, {ch: pattern.count(ch) for ch in set(pattern) - set('01')}
    for i, ch in enumerate(pattern):
        if ch in '01': word |= int(ch) << (31 - i); continue
        left[ch] -= 1; word |= (f.get(ch, 0) >> left[ch] & 1) << (31 - i)
    return word


@unittest.skipIf(D.U is None, 'Unicorn is not installed (PC test bench only)')
class More(unittest.TestCase):
    @classmethod
    def setUpClass(cls): cls.r = D.Runner()

    def core(self, make, runs=RUNS):
        rng = random.Random(21)
        for k in range(runs):
            w, st = make(rng), D.random_state(rng, mem=False)
            if rng.random() < 0.5:   # halfwords and bytes at the edges, where the flags turn
                st = st._replace(regs=tuple(int.from_bytes(bytes(rng.choice((0, 1, 0x7F, 0x80, 0x81, 0xFF)) for _ in range(4)), 'little') for _ in range(15)))
            want, got = D.same(self.r, [w], st)
            self.assertEqual(got, want, f'run {k}: {w:#010x} regs {[hex(x) for x in st.regs]} ge {st.ge:#x} q {st.q}')

    def float(self, make, runs=RUNS, modes=0xFFFFFFFF):
        rng = random.Random(22)
        for k in range(runs):
            w, st = make(rng), vfp_state(rng)
            st = st._replace(fpscr=st.fpscr & modes)
            want, got = D.same(self.r, [w], st)
            self.assertEqual(got, want, f'run {k}: {w:#010x} fpscr {st.fpscr:#x}')

    def test_parallel_with_ge(self):
        for s in 'SU':
            for op in ('ADD8', 'ADD16', 'SUB8', 'SUB16', 'ASX', 'SAX'):
                with self.subTest(s + op): self.core(lambda g: asm(f'arm_{s}{op}', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15)))

    def test_parallel_exchange(self):
        for s in ('Q', 'UQ', 'SH', 'UH'):
            for op in ('ASX', 'SAX'):
                with self.subTest(s + op): self.core(lambda g: asm(f'arm_{s}{op}', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15)))

    def test_sel_and_sums(self):
        self.core(lambda g: asm('arm_SEL', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15)), 80)
        self.core(lambda g: asm('arm_USAD8', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15)))
        self.core(lambda g: asm('arm_USADA8', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15), a=g.randrange(15)))

    def test_extend16(self):
        self.core(lambda g: asm('arm_SXTB16', d=g.randrange(15), m=g.randrange(15), r=g.randrange(4)))
        for name in ('SXTAB16', 'UXTAB16'): self.core(lambda g: asm(f'arm_{name}', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15), r=g.randrange(4)))

    def test_saturate16(self):
        for name in ('SSAT16', 'USAT16'): self.core(lambda g: asm(f'arm_{name}', d=g.randrange(15), n=g.randrange(15), v=g.randrange(16)), 80)

    def test_dual_multiply(self):
        for name in ('SMUAD', 'SMUSD', 'SMLAD', 'SMLSD'):
            with self.subTest(name): self.core(lambda g: asm(f'arm_{name}', d=g.randrange(15), n=g.randrange(15), m=g.randrange(15), a=g.randrange(15), M=g.randrange(2)), 80)
        for name in ('SMLALD', 'SMLSLD'):
            def make(g):
                d, a = g.sample(range(15), 2)
                return asm(f'arm_{name}', d=d, a=a, n=g.randrange(15), m=g.randrange(15), M=g.randrange(2))
            with self.subTest(name): self.core(make, 80)

    def test_hints(self):
        for w in (0xE320F005, 0xF1010000, 0xF455F010, 0xF6D5F001):   # sevl, setend le, pli [r5, #-16], pli [r5, r1]
            self.assertIsNotNone(decode_any(w), hex(w))
            self.assertFalse(D.translate([w]).undefs, hex(w))

    def test_a_condition_its_pattern_does_not_name(self):   # ldrbt<c> r3, [r1], #6 ran whatever the flags said
        rng = random.Random(8)
        for name in ('arm_LDRBT', 'arm_LDRT', 'arm_STRBT', 'arm_STRT'):
            for c in range(14):
                w = c << 28 | {'arm_LDRBT': 0x04F13006, 'arm_LDRT': 0x04B13006, 'arm_STRBT': 0x04E13006, 'arm_STRT': 0x04A13006}[name]
                self.assertEqual(decode_any(w).name, name)
                for _ in range(4):
                    st = D.random_state(rng, mem=True)
                    st = st._replace(regs=(st.regs[0], D.DATA + 0x100) + st.regs[2:])
                    want, got = D.same(self.r, [w], st)
                    self.assertEqual(got, want, hex(w))

    def test_half_precision(self):
        for name in ('VCVTB', 'VCVTT'):
            for o in (0, 1):
                for z in (0, 1):
                    with self.subTest(name, o=o, z=z):
                        self.float(lambda g: asm(f'vfp_{name}', o=o, z=z, d=g.randrange(16), D=g.randrange(2), m=g.randrange(16), M=g.randrange(2)), 80)

    def test_vfp_fixed(self):
        for way in ('from', 'to'):
            for z in (0, 1):
                for x in (0, 1):
                    for u in (0, 1):
                        def make(g):
                            imm = g.randrange(33 if x else 17)   # size - fraction bits
                            return asm(f'vfp_VCVT_{way}_fixed', z=z, x=x, U=u, d=g.randrange(16), D=g.randrange(2), v=imm >> 1 & 15, i=imm & 1)
                        # from fixed rounds to nearest whatever FPSCR says (the ARM manual's VCVT); Unicorn's QEMU is older than that fix, so it gets nearest there
                        with self.subTest(way, z=z, x=x, u=u): self.float(make, 80, ~(3 << 22) if way == 'from' else 0xFFFFFFFF)

    def test_from_fixed_rounds_to_nearest(self):   # the same result under every rounding mode
        w, rng = asm('vfp_VCVT_from_fixed', z=0, x=1, U=0, d=1, v=0, i=0), random.Random(5)
        for k in range(20):
            st = vfp_state(rng)
            out = {self.r.run_a64(D.translate([w]), st._replace(fpscr=m << 22)).d for m in range(4)}
            self.assertEqual(len(out), 1)

    def test_neon_narrow_and_doubling(self):
        q = lambda g: 2 * g.randrange(8)
        for name in ('VADDHN', 'VSUBHN'):
            for u in (0, 1):
                for z in range(3):
                    with self.subTest(name, u=u, z=z):
                        self.float(lambda g: neon(f'asimd_{name}', U=u, z=z, d=g.randrange(16), D=g.randrange(2), n=q(g), N=g.randrange(2), m=q(g), M=g.randrange(2)))
        for name in ('VQDMULL', 'VQDMLAL', 'VQDMLAL_scalar'):
            for z in (1, 2):
                for o in (0, 1):
                    with self.subTest(name, z=z, o=o):
                        self.float(lambda g: neon(f'asimd_{name}', o=o, z=z, d=q(g), D=g.randrange(2), n=g.randrange(16), N=g.randrange(2), m=g.randrange(16), M=g.randrange(2)))
        for z in (1, 2): self.float(lambda g: asm('asimd_VQDMULL_scalar', z=z, d=q(g), D=g.randrange(2), n=g.randrange(16), N=g.randrange(2), m=g.randrange(16), M=g.randrange(2)))

    def test_neon_rest(self):
        def same3(name, make, **f):
            def word(g):
                Q = g.randrange(2); r = (lambda: 2 * g.randrange(8)) if Q else (lambda: g.randrange(16))
                return make(name, Q=Q, d=r(), D=g.randrange(2), n=r(), N=g.randrange(2), m=r(), M=g.randrange(2), **f)
            return word
        for u in (0, 1):
            for z in range(4):
                with self.subTest('VQRSHL', u=u, z=z): self.float(same3('asimd_VQRSHL', neon, U=u, z=z), 80)
        self.float(same3('asimd_VABD_float', asm), 80)
        for x in 'ANPM':
            for o in (0, 1):
                with self.subTest('VCVT' + x, o=o): self.float(same3(f'v8_VCVT{x}', asm, z=2, o=o), 80)
        q = lambda g: 2 * g.randrange(8)
        self.float(lambda g: asm('asimd_VCVT_half', z=1, o=0, d=g.randrange(16), D=g.randrange(2), m=q(g), M=g.randrange(2)), 80)
        self.float(lambda g: asm('asimd_VCVT_half', z=1, o=1, d=q(g), D=g.randrange(2), m=g.randrange(16), M=g.randrange(2)), 80)
        self.float(lambda g: asm('asimd_VMULL', P=1, z=2, d=q(g), D=g.randrange(2), n=g.randrange(16), N=g.randrange(2), m=g.randrange(16), M=g.randrange(2)))


if __name__ == '__main__':
    unittest.main()
