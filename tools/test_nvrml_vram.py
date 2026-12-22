#!/usr/bin/env python3
"""Video memory the legacy bridge grants to NVAccel (kexts/NVRMLegacy/nvrml_vram.h): how much of BAR1 may be used, how a
request is rounded and refused, and how a page list is split into physical runs. Compiles the kernel's own header."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
C = r'''
#include <assert.h>
#include "nvrml_vram.h"
int main(void) {
    const uint64_t M = 1ull << 20, G = 1ull << 30;
    assert(nvrml_vram_budget(16 * G) == 8 * G);      /* Tesla P100 */
    assert(nvrml_vram_budget(256 * M) == 192 * M);   /* GeForce without a large BAR1 */
    assert(nvrml_vram_budget(64 * M) == 32 * M);
    assert(nvrml_vram_budget(0) == 192 * M);         /* size unknown */
    assert(nvrml_vram_admit(1, 0, 192 * M) == 0x10000);
    assert(nvrml_vram_admit(0x10000, 0, 192 * M) == 0x10000);
    assert(nvrml_vram_admit(0x10001, 0, 192 * M) == 0x20000);
    assert(nvrml_vram_admit(0, 0, 192 * M) == 0);
    assert(nvrml_vram_admit(192 * M, 0, 192 * M) == 192 * M);
    assert(nvrml_vram_admit(1, 192 * M, 192 * M) == 0);
    assert(nvrml_vram_admit(M, 191 * M + 1, 192 * M) == 0);
    assert(nvrml_vram_admit(~0ull, 0, 192 * M) == 0); /* must not wrap to 0 and pass */
    assert(nvrml_vram_admit(M, 200 * M, 192 * M) == 0);
    unsigned long long p[] = { 0x1000, 0x2000, 0x3000, 0x9000, 0xa000, 0x4000 };
    assert(nvrml_page_run(p, 6, 0) == 3 && nvrml_page_run(p, 6, 3) == 2 && nvrml_page_run(p, 6, 5) == 1);
    assert(nvrml_page_run(p, 2, 0) == 2 && nvrml_page_run(p, 6, 6) == 0);
    return 0;
}
'''


class Vram(unittest.TestCase):
    def test_header(self):
        with tempfile.TemporaryDirectory() as d:
            src, exe = pathlib.Path(d, 't.c'), pathlib.Path(d, 't')
            src.write_text(C)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', ROOT / 'kexts/NVRMLegacy', src, '-o', exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
