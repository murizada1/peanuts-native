# SPDX-License-Identifier: GPL-3.0-only
# Copyright (C) 2026 davdxpx
"""The APK's `.pnk` trust anchor: assets/pnk-trust/root_keys.toml holds exactly the official peanuts-root key, so a swapped file fails CI."""

from __future__ import annotations

import base64
import hashlib
import tomllib
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ROOT_KEYS = ROOT / "app/src/main/assets/pnk-trust/root_keys.toml"
PNK_TRUST_JAVA = ROOT / "app/src/main/java/dev/peanuts/build/PnkTrust.java"

# peanuts-root, created 2026-12-17 (offline; only this public half is in the repository)
KEY_ID = "4a264e92aec74b19"
PUBKEY_B64 = "m1SfvQaoOdRbCh+xG7WIG0TtqNrXZ9RhaQgYAOpOvlk="
FINGERPRINT = "4a26 4e92 aec7 4b19 a1fc d774 6a81 b475 3f0a e234 63a4 a44f 4292 8137 fcc5 ffe8"


class BundledRootKeysTest(unittest.TestCase):
    def test_exactly_the_official_root_key(self):
        raw = ROOT_KEYS.read_bytes()
        self.assertNotIn(b"\r", raw, "pnk-format reads trust files as LF-only UTF-8")
        self.assertFalse(raw.startswith(b"\xef\xbb\xbf"), "no BOM")
        self.assertEqual(tomllib.loads(raw.decode("utf-8")), {"root_keys": {KEY_ID: PUBKEY_B64}})

    def test_key_id_and_fingerprint_follow_from_the_public_key(self):
        pubkey = base64.b64decode(PUBKEY_B64, validate=True)
        self.assertEqual(len(pubkey), 32)
        digest = hashlib.sha256(pubkey).hexdigest()
        self.assertEqual(digest, FINGERPRINT.replace(" ", ""))
        self.assertEqual(digest[:16], KEY_ID)

    def test_the_app_reads_the_bundled_folder(self):
        self.assertIn('DIR = "pnk-trust/"', PNK_TRUST_JAVA.read_text(encoding="utf-8"))
        for name in ("root_keys.toml", "delegations.toml", "revocations.toml"):
            self.assertIn(f'"{name}"', PNK_TRUST_JAVA.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
