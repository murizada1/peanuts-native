"""Chain files: the committed chain version header (engine/gfx/nvn/dmsh_chain.h) holds the version the source tree gives; no game files or Xcode needed."""
import os
from pathlib import Path
import re
import subprocess
import sys
import unittest

REPO = Path(__file__).resolve().parents[2]


class Header(unittest.TestCase):
    def test_committed_current(self):   # a chain change committed without dmsh_chain.py --header
        env = {k: v for k, v in os.environ.items() if k != 'DM_GAME'}   # the version needs no game
        r = subprocess.run([sys.executable, str(REPO / 'packer/dmsh_chain.py')], env=env, capture_output=True, text=True, check=True)
        m = re.search(r'#define DMSH_CHAIN "(.*)"', (REPO / 'engine/gfx/nvn/dmsh_chain.h').read_text())
        self.assertEqual(m and m.group(1), r.stdout.split()[-1], 'engine/gfx/nvn/dmsh_chain.h is stale: run packer/dmsh_chain.py --header and commit it')


if __name__ == '__main__':
    unittest.main()
