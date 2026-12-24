"""Thumb-2 instructions translated (a32/thumb.py) against Unicorn's Thumb mode: the same state, the same result. One case a form, with operands no A32 word
holds among them, then random ones of every family. PC test bench only: skipped without Unicorn."""
import random
import struct
import unittest

import a32_diff as D
from a32 import thumb
from test_a32_translate_vfp import vfp_state

NEAREST = ~(3 << 22)   # Unicorn converts from fixed point under FPSCR's rounding mode; the manual, and the translation, round to nearest

FORMS = {   # what: halfwords
    'and.w #0x01010101': (0xF001, 0x3201), 'orrs.w #0xff00ff00': (0xF051, 0x22FF), 'eor.w #0x1fe0 (an odd turn)': (0xF481, 0x52FF), 'add.w #0x00ab00ab': (0xF101, 0x12AB),
    'cmp.w #0xabababab': (0xF1B1, 0x3FAB), 'tst.w #0x7f800000': (0xF011, 0x4FFF), 'movs.w #0x7f800000': (0xF05F, 0x42FF), 'addw #0xabc': (0xF601, 0x22BC),
    'subw #0xabc': (0xF6A1, 0x22BC), 'orn #0x01010101': (0xF061, 0x3201), 'orns #0x80000000': (0xF071, 0x4200), 'orn lsl #3': (0xEA61, 0x02C3),
    'pkhbt lsl #4': (0xEAC1, 0x1203), 'pkhtb asr #4': (0xEAC1, 0x1223), 'ldrh.w #0x7f2': (0xF8B1, 0x27F2), 'strh.w #0x7f2': (0xF8A1, 0x27F2), 'ldrsh lsl #1': (0xF931, 0x2013),
    'ldrsb lsl #3': (0xF911, 0x2033), 'strh lsl #1': (0xF821, 0x2013), 'ldrt #8': (0xF851, 0x2E08), 'ldrex #16 with strex': (0xE851, 0x2F04, 0xE841, 0x2404),
    'ldrexb': (0xE8D1, 0x2F4F), 'ldrexh': (0xE8D1, 0x2F5F), 'ldrexd': (0xE8D1, 0x237F), 'lda': (0xE8D1, 0x2FAF), 'stl': (0xE8C1, 0x2FAF), 'dmb ish': (0xF3BF, 0x8F5B),
    'clrex': (0xF3BF, 0x8F2F), 'ssat asr': (0xF321, 0x1247), 'usat lsl': (0xF381, 0x1247), 'ssat16': (0xF321, 0x0207), 'usat16': (0xF3A1, 0x0207), 'sadd8': (0xFA81, 0xF203),
    'uqsax': (0xFAE1, 0xF253), 'sel': (0xFAA1, 0xF283), 'qdsub': (0xFA81, 0xF2B3), 'crc32w': (0xFAC1, 0xF2A3), 'smlatb': (0xFB11, 0x4223), 'smulbt': (0xFB11, 0xF213),
    'smlawt': (0xFB31, 0x4213), 'smladx': (0xFB21, 0x4213), 'smmulr': (0xFB51, 0xF213), 'smmls': (0xFB61, 0x4203), 'usada8': (0xFB71, 0x4203), 'usad8': (0xFB71, 0xF203),
    'smlalbt': (0xFBC1, 0x4293), 'smlald': (0xFBC1, 0x42C3), 'smlsldx': (0xFBD1, 0x42D3), 'umaal': (0xFBE1, 0x4263), 'uxtab16': (0xFA31, 0xF293), 'sxtb16': (0xFA2F, 0xF283),
    'rev': (0xBA0A,), 'revsh': (0xBACA,), 'vadd.i32 q': (0xEF22, 0x0842), 'vmul.f32': (0xFF01, 0x0D12), 'vshr.u16': (0xFF9C, 0x0011), 'vld1.32 {d0}, [r1]!': (0xF921, 0x078D),
    'vst2.8 {d0, d1}, [r1]': (0xF901, 0x080F), 'msr nzcvqg, r2': (0xF382, 0x8C00)}


def translated(half):
    raw = struct.pack(f'<{len(half)}H', *half)
    img = bytes(D.A32_CODE) + raw + b'\x78\x47' + bytes(30)   # bx pc after it: to A32 code, a branch to patch
    code, _, _ = thumb.walk(img, D.A32_CODE, len(img), [D.A32_CODE])
    blk = thumb.translate_thumb(code, {}, D.HOST, lambda g: thumb.LATER, None)
    out = bytearray(blk.code)
    at = blk.far[-1][0]
    struct.pack_into('<I', out, at, 0x14000000 | (D.STUB - D.HOST - at >> 2) & 0x3FFFFFF)
    return type('Block', (), {'code': bytes(out)}), raw


@unittest.skipIf(D.U is None, 'Unicorn is not installed (PC test bench only)')
class Thumb(unittest.TestCase):
    @classmethod
    def setUpClass(cls): cls.r = D.Runner()

    def run_t32(self, code, st):
        u, UA = self.r.a32, D.UA
        u.mem_write(D.A32_CODE, code)
        u.ctl_remove_cache(D.A32_CODE, D.A32_CODE + 0x100)
        u.mem_write(D.DATA, st.mem)
        u.reg_write(UA.UC_ARM_REG_CPSR, st.nzcv | st.q << 27 | st.ge << 16 | 0x30)
        for q, v in zip(D.A32_REGS, st.regs): u.reg_write(q, v)
        u.reg_write(UA.UC_ARM_REG_FPEXC, 0x40000000)
        u.reg_write(UA.UC_ARM_REG_FPSCR, st.fpscr)
        for i, v in enumerate(st.d): u.reg_write(UA.UC_ARM_REG_D0 + i, v)
        u.emu_start(D.A32_CODE | 1, D.A32_CODE + len(code))
        cpsr = u.reg_read(UA.UC_ARM_REG_CPSR)
        return D.State(tuple(u.reg_read(q) for q in D.A32_REGS), cpsr & 0xF0000000, bytes(u.mem_read(D.DATA, D.DATA_SIZE)), (), cpsr >> 27 & 1, cpsr >> 16 & 15,
                       tuple(u.reg_read(UA.UC_ARM_REG_D0 + i) for i in range(32)), u.reg_read(UA.UC_ARM_REG_FPSCR) & D.FPSCR_MASK)

    def state(self, rng):
        st = vfp_state(rng, mem=True)
        regs = [rng.randrange(32) if i == 3 else D.DATA + 0x4000 + 8 * rng.randrange(0x400) if i == 1 or rng.random() < 0.3 else v for i, v in enumerate(st.regs)]
        return st._replace(regs=tuple(regs), fpscr=st.fpscr & NEAREST)

    def same(self, half, rng, what):
        blk, raw = translated(half)
        st = self.state(rng)
        self.assertEqual(self.r.run_a64(blk, st)._replace(exit=()), self.run_t32(raw, st), what)

    def test_forms(self):
        rng = random.Random(31)
        for what, half in FORMS.items():
            with self.subTest(what):
                for _ in range(12): self.same(half, rng, what)

    def test_the_address_of_the_next_words(self):   # adr r2, #8 and ldr r2, [pc, #8]: from pc rounded down, at a word and between two
        rng = random.Random(32)
        for half in ((0xA202,), (0xBF00, 0xA202), (0xF20F, 0x0208)):
            blk, raw = translated(half)
            st = self.state(rng)
            self.assertEqual(self.r.run_a64(blk, st).regs, self.run_t32(raw, st).regs, half)

    def test_an_it_block(self):   # cmp r3, #9; itete hi; movhi r0, #1; ldrhls r0, [r1, #2]; addhi.w r2, r2, #0x01010101; strls r2, [r1]
        rng = random.Random(33)
        for _ in range(40): self.same((0x2B09, 0xBF8B, 0x2001, 0x8848, 0xF102, 0x3201, 0x600A), rng, 'it')

    def test_random_words_of_every_family(self):
        rng, done = random.Random(34), 0
        for _ in range(6000):
            h = rng.choice((0xE800, 0xEA00, 0xF000, 0xF200, 0xF800, 0xF900, 0xFA00, 0xFB00, 0xFB80, 0xEE00, 0xEF00, 0xFF00)) | rng.getrandbits(8)
            g = rng.getrandbits(16)
            if h >> 11 == 0x1E: g &= 0x7FFF
            if h & 15 in (13, 15) or 15 in (g >> 8 & 15, g & 15) or 13 in (g >> 12, g >> 8 & 15, g & 15) or h >> 9 == 0x7C and g >> 12 == 15: continue   # sp and pc: mostly unpredictable
            if h >> 9 == 0x74 or h >> 9 == 0x7C and h & 15 == g >> 12: continue   # pairs and writeback into the base: the same
            try: blk, raw = translated((h, g))
            except thumb.Unknown: continue
            st = self.state(rng)
            try: want = self.run_t32(raw, st)
            except D.U.UcError: continue   # not an instruction, or an address outside the window
            done += 1
            self.assertEqual(self.r.run_a64(blk, st)._replace(exit=()), want, f'{h:04x} {g:04x}')
        self.assertGreater(done, 1200)


if __name__ == '__main__':
    unittest.main()
