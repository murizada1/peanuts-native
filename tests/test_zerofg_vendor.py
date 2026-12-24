"""ZeroFG (third_party/zerofg), the frame generation engine used when there is no Lossless.dll: vendored unmodified from ZeroFG 1.3.0.
ZEROFG.sha256 names the upstream commit and every file's SHA-256; a file changed, added or taken away fails here, so a change comes as a
version bump (third_party/zerofg/PEANUTS.md). Both license texts stay as shipped, and app/NOTICE.md credits it under the license chosen."""
import hashlib
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
LIB = REPO / 'third_party/zerofg'
OURS = ('ZEROFG.sha256', 'PEANUTS.md')


class Vendored(unittest.TestCase):
    def listed(self):
        lines = (LIB / 'ZEROFG.sha256').read_text(encoding='utf-8').splitlines()
        self.assertRegex(lines[0], r'^# zerofg [0-9a-f]{40} v\d+\.\d+\.\d+$', 'the first line names the ZeroFG commit and tag')
        out = {}
        for line in lines[1:]:
            m = re.fullmatch(r'([0-9a-f]{64})  (\S+)', line)
            self.assertIsNotNone(m, line)
            out[m.group(2)] = m.group(1)
        return out

    def test_the_copy_is_unchanged(self):
        listed = self.listed()
        here = {p.relative_to(LIB).as_posix() for p in LIB.rglob('*') if p.is_file() and p.name not in OURS}
        self.assertEqual(here, set(listed), 'files added to or taken from the copy: a ZeroFG update is a version bump (PEANUTS.md)')
        for path, digest in listed.items():
            self.assertEqual(hashlib.sha256((LIB / path).read_bytes()).hexdigest(), digest, f'{path} differs from ZeroFG')

    def test_only_the_engine(self):
        self.assertEqual(sorted(p.name for p in LIB.iterdir()),
                         ['ATTRIBUTION.md', 'CMakeLists.txt', 'INTEGRATION.md', 'LICENSE', 'LICENSE-GPL-2.0', 'PEANUTS.md', 'README.md',
                          'ZEROFG.sha256', 'include', 'shaders', 'src', 'tools'])
        self.assertEqual(sorted(p.name for p in (LIB / 'tools').iterdir()), ['compile_vulkan13_shader.py'])

    def test_both_licenses_and_the_credit(self):
        self.assertIn('Apache License', (LIB / 'LICENSE').read_text(encoding='utf-8'))
        self.assertIn('GNU GENERAL PUBLIC LICENSE', (LIB / 'LICENSE-GPL-2.0').read_text(encoding='utf-8'))
        commit = (LIB / 'ZEROFG.sha256').read_text(encoding='utf-8').split()[2]
        notice = (REPO / 'app/NOTICE.md').read_text(encoding='utf-8')
        self.assertIn('third_party/zerofg/', notice)
        self.assertIn('Used under: Apache-2.0', notice)
        self.assertIn(commit[:7], notice)
        self.assertIn(commit[:7], (REPO / 'third_party/README.md').read_text(encoding='utf-8'))

    def test_shipped_spirv_only(self):
        # every shader the engine's CMakeLists.txt compiles is shipped compiled, so a build never needs glslang
        prebuilt = {p.stem for p in (LIB / 'shaders/prebuilt/rc3').glob('*.h')}
        self.assertGreaterEqual(len(prebuilt), 60)
        for h in prebuilt:
            self.assertTrue((LIB / 'shaders/prebuilt/rc3' / (h + '.h')).read_text(encoding='utf-8').startswith('// Generated from '), h)


if __name__ == '__main__':
    unittest.main()
