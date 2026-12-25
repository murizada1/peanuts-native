"""The A32 decoder (packer/a32/decode.py): dynarmic's ARM, VFP and ASIMD tables, on hand-assembled words, without game files."""
import sys
import random
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from a32.decode import decode, decode_any   # noqa: E402
from a32.arm_table import ARM, VFP, ASIMD, UPSTREAM_COUNTS   # noqa: E402


class Decode(unittest.TestCase):
    def test_add_reg(self):      # add r0, r1, r2
        i = decode(0xE0810002)
        self.assertEqual(i.name, 'arm_ADD_reg')
        self.assertEqual((i.fields['c'], i.fields['n'], i.fields['d'], i.fields['m'], i.fields['S']), (14, 1, 0, 2, 0))

    def test_bl(self):           # bl with imm24 = 0
        i = decode(0xEB000000)
        self.assertEqual((i.name, i.fields['v']), ('arm_BL', 0))

    def test_ldr_literal(self):  # ldr r0, [pc, #4]
        i = decode(0xE59F0004)
        self.assertEqual((i.name, i.fields['t'], i.fields['v']), ('arm_LDR_lit', 0, 4))

    def test_vadd_f32(self):     # vadd.f32 s0, s1, s2
        self.assertEqual(decode(0xEE300A81, VFP).name, 'vfp_VADD')

    def test_udf(self):          # udf #0: dynarmic names it, the translator turns it into an UNDEF exit
        self.assertEqual(decode(0xE7F000F0).name, 'arm_UDF')

    def test_table_sizes_match_upstream(self):   # every INST(...) line of dynarmic's .inc files is in the table
        self.assertEqual((len(ARM), len(VFP), len(ASIMD)), UPSTREAM_COUNTS)

    def test_more_specific_pattern_wins(self):   # mov r0, r1 is ORR-family-free MOV (reg), not a generic data-processing form
        self.assertEqual(decode(0xE1A00001).name, 'arm_MOV_reg')

    def test_decode_any_tries_vfp_asimd_then_arm(self):   # dynarmic's translate_arm.cpp order
        self.assertEqual(decode_any(0xEE300A81).name, 'vfp_VADD')
        self.assertEqual(decode_any(0xF2000D40).name, 'asimd_VADD_float')   # vadd.f32 q0, q0, q0
        self.assertEqual(decode_any(0xE0810002).name, 'arm_ADD_reg')

    def test_condition_1111_is_no_condition(self):   # an unconditional word is never a conditional ARM instruction (0xF2008C6C was read as an AND)
        for w in (0xF2048C6C, 0xF1A00001, 0xF0800001, 0xF3E00DAF):
            i = decode_any(w)
            self.assertFalse(i and i.name.startswith('arm_') and 'c' in i.fields, (hex(w), i))

    def test_fields_of_a_vfp_single(self):   # vadd.f32 s1, s3, s5: Sd = d:D, so s1 is d=0 D=1, s3 n=1 N=1, s5 m=2 M=1
        word = 0xEE300A00 | 1 << 22 | 1 << 16 | 0 << 12 | 1 << 7 | 1 << 5 | 2
        i = decode(word, VFP)
        self.assertEqual((i.name, i.fields['D'], i.fields['d'], i.fields['N'], i.fields['n'], i.fields['M'], i.fields['m']),
                         ('vfp_VADD', 1, 0, 1, 1, 1, 2))

    def test_repeated_letter_concatenates_msb_first(self):   # a letter split by fixed bits reads as one number, high part first
        from a32.decode import extract
        self.assertEqual(extract('aa00aa' + '0' * 26, 0b11001000 << 24, 'a'), 0b1110)


class DecodeAny(unittest.TestCase):
    def test_it_answers_as_the_three_tables_in_turn(self):   # it looks a word up by a few of its bits: each pattern's own words, the ones two tables claim among them, and any word
        from a32 import decode as d
        rng = random.Random(32)
        words = [rng.getrandbits(32) & ~m.mask | m.expect for m in d._ARM + d._vfp + d._asimd for _ in range(12)] + [rng.getrandbits(32) for _ in range(8000)]
        words += [w | 0xF0000000 for w in words[:2000]]
        for w in words:
            want = d.decode(w, d.VFP) or d.decode(w, d.ASIMD) or d.decode(w, d.ARM)
            self.assertEqual(d.decode_any(w), want, hex(w))


if __name__ == '__main__':
    unittest.main()
