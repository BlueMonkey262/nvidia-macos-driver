#!/usr/bin/env python3
"""test_nvv_rewrite.py DIR [processes]: runs every instruction mkimage.py rewrote, and its original, in a processor emulator with the
same random registers and memory, and compares registers, flags and writes. The rewritten one also runs with the image at another
address, where every value may differ by exactly that distance and by nothing else. DIR is mkimage.py's output directory.
Needs unicorn and pyelftools."""
import os, random, struct, sys
from multiprocessing import Pool
from unicorn import Uc, UcError, UC_ARCH_X86, UC_MODE_64, UC_HOOK_MEM_WRITE, UC_HOOK_MEM_READ, UC_TLB_VIRTUAL
from unicorn.x86_const import *

D = sys.argv[1]
NPROC = int(sys.argv[2]) if len(sys.argv) > 2 else 6
BASE, MOVED = 0xffffffffa0000000, 0xffffff9012340000
SHIFT = (MOVED - BASE) & (1 << 64) - 1
REGS = [UC_X86_REG_RAX, UC_X86_REG_RBX, UC_X86_REG_RCX, UC_X86_REG_RDX, UC_X86_REG_RSI, UC_X86_REG_RDI, UC_X86_REG_RBP] + list(range(UC_X86_REG_R8, UC_X86_REG_R8 + 8))
STACK, LOW, M = 0x700000000000, 0x100000, (1 << 64) - 1


def load(at, image, size):
    u = Uc(UC_ARCH_X86, UC_MODE_64)
    u.ctl_set_tlb_mode(UC_TLB_VIRTUAL)      # by default addresses this high are cut to 52 bits
    room = (size + 0x1ffffff) & ~0xffffff
    u.mem_map(at, room)
    u.mem_write(at, image)
    u.mem_map(0, 0x800000)
    u.mem_map(STACK, 0x40000)
    u.log, u.read = [], []
    u.hook_add(UC_HOOK_MEM_READ, lambda uc, acc, a, n, v, x: uc.read.append((a & M, n)))
    u.hook_add(UC_HOOK_MEM_WRITE, lambda uc, acc, a, n, v, x: uc.log.append((a & M, n, bytes(uc.mem_read(a & M, n)))))
    return u


def run(u, base, at, end, regs, flags):
    u.log.clear()
    u.read.clear()
    for r, v in zip(REGS, regs):
        u.reg_write(r, v)
    u.reg_write(UC_X86_REG_RSP, STACK + 0x20000)
    u.reg_write(UC_X86_REG_EFLAGS, flags)
    err = None
    try:
        u.emu_start(base + at, base + end, count=12)
    except UcError as e:
        err = str(e)
    out = [u.reg_read(r) for r in REGS] + [u.reg_read(UC_X86_REG_RSP)]
    fl, ip = u.reg_read(UC_X86_REG_EFLAGS) & 0x8d5, u.reg_read(UC_X86_REG_RIP)
    mem = {}
    for a, n, old in u.log:
        now = bytes(u.mem_read(a, n))
        for i in range(n):
            mem[a + i] = now[i]
    for a, n, old in reversed(u.log):
        u.mem_write(a, old)
    return err, out, fl, ip, mem


def part(k):
    orig = open(os.path.join(D, "original.bin"), "rb").read()
    f = open(os.path.join(D, "core.img"), "rb")
    h = struct.unpack("<8s16Q", f.read(136))
    size, body, nfix = h[2], h[3], h[7]
    f.seek(4096)
    new = f.read(body)
    f.seek(h[13])
    fix = struct.unpack(f"<{nfix}I", f.read(4 * nfix))
    moved = bytearray(new)
    for o in fix:
        struct.pack_into("<Q", moved, o, (struct.unpack_from("<Q", moved, o)[0] + SHIFT) & M)
    pointer = {o + i for o in fix for i in range(8)}
    U = load(BASE, orig, size), load(BASE, new, size), load(MOVED, bytes(moved), size)
    sites = list(struct.iter_unpack("<III", open(os.path.join(D, "rewritten.bin"), "rb").read()))[k::NPROC]
    bad, ran = [], 0
    for at, n, stub in sites:
        rnd = random.Random(at)
        regs = [rnd.randrange(LOW, LOW + 0x4000) for _ in REGS]
        for _ in range(200):        # a division faults on most random numbers: look for some it can do
            if run(U[0], BASE, at, at + n, regs, 2)[3] == BASE + at + n:      # after a fault the emulator misses the next one: ask
                break                                                        # whether it got to the end, not whether it complained
            regs = [rnd.randrange(64) for _ in REGS]
            regs[3] = 0
        flags = 2 | (rnd.getrandbits(12) & 0x8d5)
        end = at + n
        a, b, c = (run(u, base, at, end, regs, flags) for u, base in zip(U, (BASE, BASE, MOVED)))
        why = None
        if a[0]:
            why = f"original: {a[0]}"
        elif b[0] or c[0]:
            why = f"rewritten: {b[0]} {c[0]}"
        elif b[3] != BASE + end or c[3] != MOVED + end or a[3] != BASE + end:
            why = "does not come back to the next instruction"
        elif a[1] != b[1]:
            why = "registers"
        elif a[2] != b[2]:
            why = "flags"
        else:
            sp = a[1][-1]
            extra = [x for x in b[4] if x not in a[4] and not STACK <= x < sp]
            if extra or any(b[4].get(x) != v for x, v in a[4].items()):
                why = "memory"
            # at the other address: equal, or different by exactly the distance (comparisons and sums of addresses move their flags too)
            # - unless it read a part of an address that has rightly moved, or combined one with xor
            elif any(y != x and (y - x) & M != SHIFT for x, y in zip(b[1], c[1])):
                target = struct.unpack_from("<i", orig, end - 4)[0] & M
                part_read = any((r - MOVED) & M < body and any((r - MOVED & M) + i in pointer for i in range(n)) for r, n in U[2].read)
                if not part_read and not all(y == x or y ^ x == target ^ ((target + SHIFT) & M) for x, y in zip(b[1], c[1])):
                    why = "registers at another address"
            elif len(b[4]) != len(c[4]):
                why = "memory at another address"
        ran += 1
        if why:
            bad.append((at, why))
    return ran, bad


if __name__ == "__main__":
    with Pool(NPROC) as p:
        R = p.map(part, range(NPROC))
    n, bad = sum(r[0] for r in R), sorted(b for r in R for b in r[1])
    kinds = {}
    for at, why in bad:
        kinds.setdefault(why, []).append(hex(at))
    for w, l in kinds.items():
        print(f"FAIL {len(l)}: {w}: {' '.join(l[:8])}")
    print(f"{n} instructions compared, {len(bad)} failed")
    sys.exit(bool(bad))
