#!/usr/bin/env python3
"""kexts/NVRMLegacy/nvrml_ce.h, the bridge's copy-engine commands, decoded and run on the host against a model of the engine.

usage: test_nvrml_ce.py"""
import ctypes, pathlib, subprocess, sys, tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
C = '''#include "nvrml_ce.h"
unsigned copy(uint32_t *w, uint32_t c, uint64_t s, uint64_t d, uint32_t n, uint64_t sem, uint32_t v) { return nvrml_ce_copy(w, c, s, d, n, sem, v); }
void entry(uint32_t *e, uint64_t va, unsigned n) { nvrml_ce_entry(e, va, n); }
int reached(uint32_t a, uint32_t b) { return nvrml_ce_reached(a, b); }
uint32_t cls(uint32_t a, uint32_t i) { return nvrml_ce_class(a, i); }
uint32_t chan(uint32_t a) { return nvrml_channel_class(a); }
unsigned room(void) { return kCeWords; }
int fits(void) { return kCePieces * kCeWords * 4 <= 0x1000 && kCeRing * 8 <= kCePush && kCePieces < kCeRing; }
'''
fails = 0


def arm(name, ok, info=''):
    global fails
    print(('ok   ' if ok else 'FAIL ') + name + ('' if ok else f'  {info}')); fails += not ok


with tempfile.TemporaryDirectory() as d:
    so = pathlib.Path(d) / 'ce.so'
    subprocess.run(['cc', '-shared', '-fPIC', '-Wall', '-Werror', '-I', str(ROOT / 'kexts/NVRMLegacy'), '-x', 'c', '-', '-o', str(so)], input=C.encode(), check=True)
    L = ctypes.CDLL(str(so)); u64 = ctypes.c_uint64
    L.copy.argtypes = [ctypes.c_void_p, ctypes.c_uint32, u64, u64, ctypes.c_uint32, u64, ctypes.c_uint32]; L.entry.argtypes = [ctypes.c_void_p, u64, ctypes.c_uint]


def decode(cls, src, dst, n, sem, v):
    w = (ctypes.c_uint32 * 64)(); k = L.copy(w, cls, src, dst, n, sem, v); m = {}; i = 0
    while i < k:
        h = w[i]; assert h >> 29 == 1 and (h >> 13) & 7 == 4, hex(h)
        for j in range((h >> 16) & 0x1fff): m[(h & 0xfff) * 4 + j * 4] = w[i + 1 + j]
        i += 1 + ((h >> 16) & 0x1fff)
    return k, m


S, D, Q = 0x3_1234_5000, 0x2_ffff_f000, 0x2_0000_2000
k, m = decode(0xc0b5, S, D, 1 << 20, Q, 77)
at = lambda r: m[r] << 32 | m[r + 4]
arm('a copy fits its slot and names the class', k <= L.room() and m[0] == 0xc0b5, (k, m))
arm('source, target and length', (at(0x400), at(0x408), m[0x418], m[0x41c]) == (S, D, 1 << 20, 1), m)
arm('the finished counter', at(0x240) == Q and m[0x248] == 77, m)
arm('launch: waits, flushes, one-word release, linear both ways, virtual addresses, no remap', m[0x300] == 0b1_1000_1110, bin(m[0x300]))
k, m = decode(0xc0b5, 0, D, 4096, Q, 78)
arm('a clear writes zeros of 4 bytes and counts in them', k <= L.room() and m[0x700] == 0 and m[0x708] == 0x30004 and m[0x418] == 1024 and m[0x300] >> 10 & 1 == 1, m)
e = (ctypes.c_uint32 * 2)(); L.entry(e, 0x3_4567_8900, 21)
arm('ring entry', e[0] == 0x45678900 and e[1] == (3 | 21 << 10), list(e))
arm('the counter may wrap', L.reached(3, 0xfffffffe) and not L.reached(0xfffffffe, 3) and L.reached(5, 5))
arm('classes', [L.cls(0x130, 0), L.cls(0x130, 4), L.cls(0x120, 0), L.cls(0xf0, 0), L.cls(0x160, 0)] == [0xc0b5, 0xc1b5, 0xb0b5, 0xa0b5, 0] and L.chan(0x130) == 0xc06f and L.chan(0x160) == 0)
arm('commands in flight fit the ring and the command area', L.fits())
print(f'{fails} failed'); sys.exit(1 if fails else 0)
