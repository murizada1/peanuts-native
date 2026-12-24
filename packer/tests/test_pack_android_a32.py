"""pack_android.py's 32-bit branch: a 32-bit game's modules go through the a32 translator, not patch_nso.py."""
import contextlib
import inspect
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'scripts'))
sys.path.insert(0, str(REPO / 'packer'))
sys.path.insert(0, str(REPO / 'packer/tests'))
import pack_android   # noqa: E402
import a32_fixture as fx   # noqa: E402


def synthetic_module():
    raw, _ = fx.module([0xE3A00007, 0xE12FFF1E], symbols=[('f', fx.CODE, True)], data_words=[1, 2])   # f: mov r0, #7; bx lr
    return raw


class A32Pack(unittest.TestCase):
    def test_is_32bit(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'main.npdm'
            p.write_bytes(fx.npdm(0x04)); self.assertTrue(pack_android.is_32bit(p))
            p.write_bytes(fx.npdm(0x05)); self.assertFalse(pack_android.is_32bit(p))

    def test_is_32bit_inside_a_nup(self):   # a file in a .nup is a path of its own kind (packer/nup.py): only its own read_bytes finds it
        class InNup:
            def __init__(self, b): self.b = b
            def __fspath__(self): return 'game.nup:update/1/exefs/main.npdm'
            def read_bytes(self): return self.b
        self.assertTrue(pack_android.is_32bit(InNup(fx.npdm(0x04)))); self.assertFalse(pack_android.is_32bit(InNup(fx.npdm(0x05))))

    def test_rewrite_a32_writes_the_module_files_and_its_key(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); src = d / 'main'; src.write_bytes(synthetic_module()); out = d / 'pack'; out.mkdir()
            pack_android.rewrite_a32({'main': src}, out, in_process=True)
            for ext in ('patched.bin', 'a32code', 'a32table', 'a32.log', 'android.key'):
                self.assertTrue((out / f'main.{ext}').is_file(), ext)
            self.assertEqual((out / 'main.patched.bin').read_bytes()[:4], b'A32I')   # the guest image, as the host maps it
            self.assertEqual((out / 'main.a32code').read_bytes()[:4], b'A32C')
            self.assertTrue((out / 'main.android.key').read_text().startswith('a32-'))
            self.assertFalse((out / '.rewrite-main').exists())

    def test_rewrite_a32_keeps_an_up_to_date_module(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); src = d / 'main'; src.write_bytes(synthetic_module()); out = d / 'pack'; out.mkdir()
            pack_android.rewrite_a32({'main': src}, out, in_process=True)
            t = (out / 'main.a32code').stat().st_mtime_ns
            os.utime(out / 'main.a32code', ns=(t - 10**9, t - 10**9))
            pack_android.rewrite_a32({'main': src}, out, in_process=True)
            self.assertEqual((out / 'main.a32code').stat().st_mtime_ns, t - 10**9)   # kept, not translated again
            src.write_bytes(synthetic_module()[:-4] + struct.pack('<I', 9))           # another module file: translated again
            pack_android.rewrite_a32({'main': src}, out, in_process=True)
            self.assertNotEqual((out / 'main.a32code').stat().st_mtime_ns, t - 10**9)

    def test_nros_are_refused(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); src = d / 'x.nro'; src.write_bytes(b'NRO0'); out = d / 'pack'; out.mkdir()
            with self.assertRaises(pack_android.Error): pack_android.rewrite_a32({'x.nro': src}, out, in_process=True)


    def phone(self, d, *args):   # pack_android.py as the phone's Prepare runs it (PackService: the rewrite step --code-only, the pack step --keep-code)
        argv = ['pack_android.py', str(d / 'game'), '--out', str(d / 'pack'), '--no-shaders', *args]
        with mock.patch.object(sys, 'argv', argv), mock.patch.object(pack_android.game, 'load', return_value=self.profile(d)), contextlib.redirect_stdout(io.StringIO()): pack_android.main()

    def profile(self, d):
        (d / 'profile').mkdir(exist_ok=True); tsv = d / 'profile/game.tsv'
        if not tsv.is_file(): tsv.write_text('id\t0100000000001000\nname\tA 32-bit game\nmodules\tmain sdk\n', encoding='utf-8')
        return pack_android.game.Game(d / 'profile')

    def test_the_phones_two_steps_make_a_whole_pack(self):   # the pack step asked every module for a 64-bit module's layout and stopped each 32-bit game's Prepare at its end
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); exe = d / 'game/base/exefs'; exe.mkdir(parents=True); (d / 'game/base/romfs').mkdir(); (d / 'game/base/romfs/x').write_bytes(b'x')
            for m in ('main', 'sdk'): (exe / m).write_bytes(synthetic_module())
            meta = bytearray(fx.npdm(0x04)); struct.pack_into('<II', meta, 0x70, len(meta), 0x40); aci = bytearray(0x40); aci[:4] = b'ACI0'; struct.pack_into('<Q', aci, 0x10, 0x0100000000001000)
            (exe / 'main.npdm').write_bytes(meta + aci)
            self.phone(d, '--code-only', '--in-process'); self.assertFalse((d / 'pack/pack.tsv').exists())
            self.phone(d, '--keep-code', '--in-process')
            rows = (d / 'pack/pack.tsv').read_text(encoding='utf-8').splitlines()
            self.assertIn('arch\ta32', rows); self.assertIn('modules\tmain sdk', rows)
            for m in ('main', 'sdk'): self.assertEqual(pack_android.missing_files(d / 'pack', m, True), [])
            (d / 'pack/sdk.a32table').unlink()
            with self.assertRaises(SystemExit) as e: self.phone(d, '--keep-code', '--in-process')
            self.assertIn('sdk (sdk.a32table missing)', str(e.exception))
            self.phone(d, '--code-only', '--in-process'); self.phone(d, '--keep-code', '--in-process')   # made again, not kept for its key alone

    def test_a_mods_patch_is_in_the_translation(self):   # exefs_patches of a 32-bit game: onto the module before it is translated, and in a pack the launcher starts
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); exe = d / 'game/base/exefs'; exe.mkdir(parents=True); (d / 'game/base/romfs').mkdir(); (d / 'game/base/romfs/x').write_bytes(b'x')
            for m in ('main', 'sdk'): (exe / m).write_bytes(synthetic_module())
            meta = bytearray(fx.npdm(0x04)); struct.pack_into('<II', meta, 0x70, len(meta), 0x40); aci = bytearray(0x40); aci[:4] = b'ACI0'; struct.pack_into('<Q', aci, 0x10, 0x0100000000001000)
            (exe / 'main.npdm').write_bytes(meta + aci)
            raw = bytearray(synthetic_module()); raw[0x40:0x50] = bytes(range(1, 17)); (exe / 'main').write_bytes(raw)   # a build ID, which names the patch
            self.phone(d, '--code-only', '--in-process'); plain = (d / 'pack/main.a32code').read_bytes(); key = (d / 'pack/main.android.key').read_text()
            build = bytes(raw[0x40:0x60]).hex(); (d / 'mod').mkdir()
            (d / f'mod/{build.upper()}.ips').write_bytes(b'PATCH' + (0x100 + fx.CODE).to_bytes(3, 'big') + b'\0\4' + struct.pack('<I', 0xE3A00009) + b'EOF')   # mov r0, #9
            self.phone(d, '--code-only', '--in-process', '--mod-patches', f'main={d / "mod"}'); self.phone(d, '--keep-code', '--in-process', '--mod-patches', f'main={d / "mod"}')
            self.assertNotEqual((d / 'pack/main.android.key').read_text(), key)
            code = (d / 'pack/main.a32code').read_bytes(); self.assertNotEqual(code, plain)
            words = lambda b: {struct.unpack_from('<I', b, i)[0] & ~31 for i in range(0, len(b) - 3, 4)}   # movz w<r0>, #n is 0x52800000 | n << 5, the register aside
            self.assertIn(0x52800000 | 7 << 5, words(plain)); self.assertIn(0x52800000 | 9 << 5, words(code)); self.assertNotIn(0x52800000 | 7 << 5, words(code))

    def test_the_pack_step_makes_a_shader_library_for_a_32_bit_game(self):   # its NVN shaders are the same as a 64-bit game's
        src = inspect.getsource(pack_android.main)
        self.assertIn('shaders = None if guest_vk or a.no_shaders else pack_shaders(', src)

    def test_the_phone_packer_has_the_translator(self):
        gradle = (REPO / 'app/build.gradle').read_text()
        self.assertIn("include 'packer/a32/*.py'", gradle)   # tools.zip: the phone's Prepare runs packer/a32
        check = (REPO / 'app/src/main/java/dev/peanuts/app/PackCheck.java').read_text()
        self.assertIn('n.startsWith(RewriteKey.A32)', check)   # PackCheck.tools: the files the a32 key hashes


JAVA = REPO / 'app/src/main/java/dev/peanuts/app'
JTEST = REPO / 'app/src/jvmtest/java/dev/peanuts/app/RewriteKeyJvmTest.java'


@unittest.skipUnless(shutil.which('javac') and shutil.which('java'), 'no JDK')
class A32KeyJvm(unittest.TestCase):
    """The launcher's RewriteKey.a32Key is pack_android.py's a32_key: a 32-bit pack Prepare made counts as current (PackCheck.code)"""
    def test_the_same_key(self):
        with tempfile.TemporaryDirectory() as d:
            d = Path(d); tree = d / 'tree'; (tree / 'packer/a32').mkdir(parents=True)
            for f in (REPO / 'packer/a32').glob('*.py'): shutil.copyfile(f, tree / 'packer/a32' / f.name)
            shutil.copyfile(REPO / 'packer/nso.py', tree / 'packer/nso.py')
            mod = d / 'main'; mod.write_bytes(synthetic_module())
            subprocess.run(['javac', '-Xlint:all', '-Werror', '-d', str(d / 'classes'), str(JAVA / 'RewriteKey.java'), str(JAVA / 'KeyCache.java'), str(JTEST)],
                           check=True, capture_output=True, text=True)
            r = subprocess.run(['java', '-Da32=1', '-cp', str(d / 'classes'), 'dev.peanuts.app.RewriteKeyJvmTest', str(tree), str(mod), 'x/', 'main'],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.strip(), pack_android.a32_key(mod))
            (tree / 'packer/a32/regmap.py').write_bytes(b'# another translator\n')   # another translator file: another key
            r = subprocess.run(['java', '-Da32=1', '-cp', str(d / 'classes'), 'dev.peanuts.app.RewriteKeyJvmTest', str(tree), str(mod), 'x/', 'main'],
                               capture_output=True, text=True)
            self.assertNotEqual(r.stdout.strip(), pack_android.a32_key(mod))


if __name__ == '__main__':
    unittest.main()
