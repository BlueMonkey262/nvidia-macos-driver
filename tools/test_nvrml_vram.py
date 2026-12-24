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
    assert(nvrml_stock_len(0x10000) == 0x10000 && nvrml_stock_len(0x90000) == 0x90000);
    assert(nvrml_stock_len(1920 * 1080 * 4) == 8 * M && nvrml_stock_len(8 * M + 1) == 9 * M);
    for (uint64_t l = 0x10000; l < 64 * M; l += 0x70000) { uint64_t r = nvrml_stock_len(l); assert(r >= l && r <= l + l / 8 + 0x10000 && !(r & 0xffff) && nvrml_stock_len(r) == r); }
    struct nvrml_stock k = { .most = 32 * M };
    assert(!nvrml_stock_make(&k) && !nvrml_stock_take(&k, 64 * M, 1) && !k.s[0].len);   /* larger than the whole stock */
    assert(!nvrml_stock_take(&k, 8 * M, 1) && !nvrml_stock_take(&k, 8 * M, 1) && !nvrml_stock_take(&k, M, 2));
    assert(nvrml_stock_make(&k) == M); nvrml_stock_made(&k, M);          /* last asked for comes first */
    assert(nvrml_stock_make(&k) == 8 * M); nvrml_stock_made(&k, 8 * M);
    nvrml_stock_made(&k, 8 * M);
    assert(!nvrml_stock_make(&k) && k.bytes == 17 * M);
    nvrml_stock_quiet(&k);
    assert(nvrml_stock_take(&k, 8 * M, 5) && nvrml_stock_take(&k, 8 * M, 5) && !nvrml_stock_take(&k, 8 * M, 5) && k.bytes == M);
    for (int i = 0; i < 50; i++) nvrml_stock_take(&k, 8 * M, 6);
    int made = 0; while (nvrml_stock_make(&k)) { nvrml_stock_made(&k, nvrml_stock_make(&k)); made++; }
    assert(made == 3 && k.bytes == 25 * M);                             /* never above `most` */
    assert(nvrml_stock_drop(&k, 1002, 1000) == M && !nvrml_stock_drop(&k, 1002, 1000));
    assert(nvrml_stock_make(&k) == 8 * M);                              /* there is room again, but not for what was given back */
    assert(!nvrml_stock_made(&k, 2 * M) && k.bytes == 24 * M);          /* a kind that was replaced meanwhile */
    while (nvrml_stock_drop(&k, 9000, 1000)) made--;
    assert(!made && !k.bytes);
    for (int i = 0; i < 40; i++) assert(!nvrml_stock_take(&k, (uint64_t)(i + 1) << 16, 9001 + i));
    assert(nvrml_stock_make(&k) == 40ull << 16);                        /* new kinds push out the oldest */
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
