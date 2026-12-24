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
    struct nvrml_stock k = { .most = 64 * M };
    assert(!nvrml_stock_make(&k) && !nvrml_stock_take(&k, 128 * M, 1) && !k.s[0].len);  /* larger than the whole stock */
    assert(!nvrml_stock_take(&k, 8 * M, 1) && !nvrml_stock_take(&k, 8 * M, 1) && !nvrml_stock_take(&k, M, 2));
    assert(nvrml_stock_make(&k) == M); assert(nvrml_stock_made(&k, M));  /* last asked for comes first */
    assert(nvrml_stock_make(&k) == 8 * M); nvrml_stock_made(&k, 8 * M);
    nvrml_stock_made(&k, 8 * M);
    assert(!nvrml_stock_make(&k) && k.bytes == 17 * M);
    assert(!nvrml_stock_made(&k, 2 * M) && k.bytes == 17 * M);           /* a kind that was replaced meanwhile */
    nvrml_stock_quiet(&k);
    assert(nvrml_stock_take(&k, 8 * M, 5) && nvrml_stock_take(&k, 8 * M, 5) && !nvrml_stock_take(&k, 8 * M, 5) && k.bytes == M);
    for (int i = 0; i < 90; i++) nvrml_stock_take(&k, M, 6);             /* one kind: a quarter of the stock */
    for (int i = 0; i < 90; i++) nvrml_stock_take(&k, 0x10000, 7);       /* small ones: NVRML_STOCK_EACH */
    for (int i = 0; i < 90; i++) nvrml_stock_take(&k, 48 * M, 8);        /* large ones: at least one */
    for (uint64_t l; (l = nvrml_stock_make(&k)); ) nvrml_stock_made(&k, l);
    uint32_t have = 0; for (int i = 0; i < NVRML_STOCK_SIZES; i++) { have += k.s[i].have; assert(k.s[i].have <= k.s[i].keep); }
    assert(k.bytes == 48 * M + 2 * M + 14 * M && have == 1 + 32 + 14);   /* never above `most`: 14 of 16 fit */
    nvrml_stock_quiet(&k);
    assert(!nvrml_stock_drop(&k, 9, 1000));                              /* nothing newer is short of room */
    assert(!nvrml_stock_take(&k, 16 * M, 9) && !nvrml_stock_make(&k));   /* a new kind, and no room for it */
    int dropped = 0; while (nvrml_stock_drop(&k, 9, 1000)) dropped++;
    assert(dropped == 14 + 32);                                          /* the oldest kinds go until it fits ... */
    while (nvrml_stock_drop(&k, 9, 1000)) dropped++;
    if (k.bytes == 48 * M) assert(nvrml_stock_make(&k) == 16 * M);
    nvrml_stock_made(&k, 16 * M);
    assert(!nvrml_stock_make(&k) && !nvrml_stock_drop(&k, 9, 1000));     /* ... and are not made again: it settles */
    while (nvrml_stock_drop(&k, 9000, 1000));
    assert(!k.bytes && !nvrml_stock_make(&k));
    for (int i = 0; i < 90; i++) assert(!nvrml_stock_take(&k, (uint64_t)(i + 1) << 16, 9001 + i));
    assert(nvrml_stock_make(&k) == 90ull << 16);                         /* new kinds push out the oldest */
    struct nvrml_stock z = { .most = 64 * M };                           /* a size that changes with every picture */
    assert(!nvrml_stock_take(&z, 6 * M, 1) && nvrml_stock_made(&z, 6 * M));
    assert(!nvrml_stock_take(&z, 7 * M, 2) && !nvrml_stock_take(&z, 3 * M, 2) && z.bytes == 6 * M);  /* larger, or half: no */
    assert(nvrml_stock_take(&z, 4 * M, 3) == 6 * M && !z.bytes);         /* half as much again will do */
    assert(nvrml_stock_make(&z) == 4 * M); nvrml_stock_made(&z, 4 * M);
    assert(nvrml_stock_make(&z) != 6 * M && nvrml_stock_take(&z, 4 * M, 4) == 4 * M);   /* the one lent is not made again */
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
