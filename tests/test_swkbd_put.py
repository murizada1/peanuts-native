"""The keyboard's write-back into the game's String (engine/host/hle_swkbd.c swkbd_put) with UTF-16 output stays inside the String's capacity, down to a 1-byte String.
The code from swkbd_u16_to_u8 to the end of swkbd_put is compiled as it is."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SRC = Path(__file__).resolve().parents[1] / 'engine/host/hle_swkbd.c'

HARNESS = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
enum { ARG_UTF8 = 0x3bd };
static int dm_guest_ptr4;   // a 64-bit game (dm.h); t_a32_reach.c has the other
#include "excerpt.c"
int main(void) {   // prints, per capacity, the String's first 6 bytes (0xAA = untouched)
    static uint8_t arg[0x400];   // isUseUtf8 = 0: UTF-16 output
    for (uint64_t cap = 1; cap <= 4; cap++) {
        uint8_t b[6]; memset(b, 0xAA, sizeof b); uint8_t *p = b; uint8_t out[16]; memcpy(out, &p, 8); memcpy(out + 8, &cap, 8);
        swkbd_put(out, arg, 16, "AB");
        for (int i = 0; i < 6; i++) printf("%02x", b[i]);
        printf("\n");
    }
    return 0;
}
'''


def excerpt():
    s = SRC.read_text(encoding='utf-8')
    a = s.index('size_t swkbd_u16_to_u8(const uint16_t *s')
    b = s.index('\n}\n', s.index('static void swkbd_put(', a)) + 3
    return s[a:b]


@unittest.skipUnless(shutil.which('cc'), 'needs a C compiler')
class SwkbdPut(unittest.TestCase):
    def test_utf16_small_capacity(self):
        with tempfile.TemporaryDirectory() as d:
            Path(d, 'excerpt.c').write_text(excerpt())
            Path(d, 'h.c').write_text(HARNESS)
            exe = Path(d, 'h')
            subprocess.run(['cc', '-std=gnu11', '-O1', '-w', '-o', str(exe), str(Path(d, 'h.c'))], check=True)
            r = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr)
            self.assertEqual(r.stdout.split(), ['00aaaaaaaaaa', '0000aaaaaaaa', '000000aaaaaa', '41000000aaaa'])


if __name__ == '__main__':
    unittest.main()
