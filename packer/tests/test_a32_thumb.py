"""Thumb-2 code that A32 code enters by blx <imm> (a32/thumb.py): what each instruction becomes, that the module finds and links it, and that a form it does not
know leaves the code out as before. Standard library only: hand-made words, no game code. Also the NEON forms VRINT*, VMAXNM and VMINNM."""
import struct
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import a32_fixture as fx   # noqa: E402
import nso   # noqa: E402
from a32 import thumb   # noqa: E402
from a32.module import translate_module   # noqa: E402
from a32.translate import translate_block   # noqa: E402

BX_LR = 0xE12FFF1E


def pair(*h):
    """halfwords as the fixture's words"""
    h = list(h) + [0xBF00] * (len(h) % 2)   # nop
    return [h[k] | h[k + 1] << 16 for k in range(0, len(h), 2)]


def blx(frm, to):
    v = to - (frm + 8)
    return 0xFA000000 | (v >> 1 & 1) << 24 | v >> 2 & 0xFFFFFF


def module(code):
    raw, _ = fx.module(code, symbols=[('f', fx.CODE, True)])
    m = nso.load(raw, 'fixture')
    return translate_module(bytes(m.image), m.segments)


def entry(tr, at): return struct.unpack_from('<I', tr.table, (at - tr.code_lo) // 4 * 4)[0]


class Decode(unittest.TestCase):
    def walk(self, *half):
        b = struct.pack(f'<{len(half)}H', *half) + bytes(16)
        code, arm, tables = thumb.walk(b, 0, len(b), [0])
        return code, arm, tables

    def test_words(self):   # a Thumb instruction and the A32 word that does the same (ARM ARM, A32 and T32 encodings)
        for half, want in (((0x2005,), 0xE3B00005),            # movs r0, #5
                           ((0x1888,), 0xE0910002),            # adds r0, r1, r2
                           ((0x4408,), 0xE0800001),            # add r0, r1 (no flags)
                           ((0x6848,), 0xE5910004),            # ldr r0, [r1, #4]
                           ((0x7808,), 0xE5D10000),            # ldrb r0, [r1]
                           ((0xB510,), 0xE92D4010),            # push {r4, lr}
                           ((0xF44F, 0x7080), 0xE3A00C01),     # mov.w r0, #0x100
                           ((0xEB01, 0x0082), 0xE0810102)):    # add.w r0, r1, r2, lsl #2
            with self.subTest(hex(half[0])):
                ins = self.walk(*half, 0x4770)[0][0]
                self.assertEqual((ins.kind, ins.size), ('arm', 2 * len(half)))
                self.assertEqual([hex(w) for w, _ in ins.arg], [hex(want)])

    def test_it_block_gives_its_condition_and_no_flags(self):   # cmp r0, #0; ite eq; moveq r0, #1; movne r0, #2; bx lr
        code = self.walk(0x2800, 0xBF0C, 0x2001, 0x2002, 0x4770)[0]
        self.assertEqual([code[a].cond for a in (4, 6)], [0, 1])
        self.assertEqual([code[a].arg[0][0] for a in (4, 6)], [0xE3A00001, 0xE3A00002])   # mov, not movs; translate_thumb puts the condition

    def test_unknown_forms_raise(self):
        for half in ((0xDE00,), (0xE850, 0x0F00)):   # udf; ldrex
            with self.subTest(hex(half[0])), self.assertRaises(thumb.Unknown): self.walk(*half, 0x4770)


class Module(unittest.TestCase):
    T = fx.CODE + 8   # the Thumb function, after blx and bx lr

    def test_found_linked_and_in_the_table(self):   # f: blx t; bx lr. t: adds r0, r1, r2; bx lr
        tr = module([blx(fx.CODE, self.T), BX_LR] + pair(0x1888, 0x4770))
        self.assertEqual((tr.report.tentries, tr.report.thumb, tr.report.tnotes), ({self.T}, set(), []))
        e = entry(tr, self.T)
        self.assertEqual(e >> 31, 1)   # only an odd guest address takes it
        self.assertLess(e & 0x7FFFFFFF, len(tr.code))
        for a in (fx.CODE, fx.CODE + 4): self.assertTrue(entry(tr, a) and not entry(tr, a) >> 31, hex(a))
        targets = {at + (((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4 for at in range(0, len(tr.code), 4)
                   if (w := struct.unpack_from('<I', tr.code, at)[0]) >> 26 == 5}
        self.assertIn(e & 0x7FFFFFFF, targets)   # the call is a direct branch

    def test_a_form_it_does_not_know_leaves_the_code_out(self):   # t: udf
        tr = module([blx(fx.CODE, self.T), BX_LR] + pair(0xE850, 0x0F00, 0x4770))
        self.assertEqual((tr.report.tentries, tr.report.thumb), (set(), {self.T | 1}))
        self.assertEqual([a for a, _ in tr.report.tnotes], [self.T | 1])
        self.assertFalse(entry(tr, self.T) >> 31)

    def test_a_module_without_thumb_has_no_such_entry(self):
        tr = module([0xE3A00005, BX_LR])
        self.assertEqual((tr.report.tcode, tr.report.tentries), ({}, set()))
        self.assertFalse(any(x >> 31 for x in struct.unpack(f'<{len(tr.table) // 4}I', tr.table)))


class Neon(unittest.TestCase):
    def test_round_and_number_forms(self):   # d0, d1 (, d2): the A64 instruction, its registers and Q aside
        for word, want in ((0xF3BA0401, 0x0E218800),    # vrintn.f32
                           (0xF3BA0481, 0x2E219800),    # vrintx.f32
                           (0xF3BA0501, 0x2E218800),    # vrinta.f32
                           (0xF3BA0581, 0x0EA19800),    # vrintz.f32
                           (0xF3BA0681, 0x0E219800),    # vrintm.f32
                           (0xF3BA0781, 0x0EA18800),    # vrintp.f32
                           (0xF3010F12, 0x0E20C400),    # vmaxnm.f32
                           (0xF3210F12, 0x0EA0C400)):   # vminnm.f32
            with self.subTest(hex(word)):
                blk = translate_block([word], 0x1000, 0, 0, lambda g: None)
                self.assertEqual(blk.undefs, [])
                rm = 0x1F03FF if want >> 10 & 0x3F == 0x31 else 0x3FF
                got = [w & ~(0x40000000 | rm) for w in struct.unpack(f'<{len(blk.code) // 4}I', blk.code)]
                self.assertIn(hex(want), [hex(g) for g in got])


if __name__ == '__main__': unittest.main()
