"""The licence texts the APK carries in assets/licenses/ for third-party code under a licence that asks for its text with the binary (Apache-2.0 section 4(a)):
each is a byte-for-byte copy of the licence file in its third_party/ folder, so the copy cannot drift from what is vendored."""
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
ASSETS = REPO / 'app/src/main/assets/licenses'

# asset name -> the licence file it copies
COPIES = {
    'zerofg-Apache-2.0.txt': 'third_party/zerofg/LICENSE',
    'mbedtls-Apache-2.0.txt': 'third_party/mbedtls/LICENSE',   # (both of Mbed TLS's texts, Apache-2.0 and GPL-2.0-or-later, as its LICENSE holds them)
}


class LicenseAssets(unittest.TestCase):
    def test_each_copy_is_its_licence_file(self):
        for name, src in COPIES.items():
            self.assertEqual((ASSETS / name).read_bytes(), (REPO / src).read_bytes(), f'{name} differs from {src}: copy it again')

    def test_apache_text(self):
        for name in COPIES:
            self.assertIn('Apache License', (ASSETS / name).read_text(encoding='utf-8'), name)


if __name__ == '__main__':
    unittest.main()
