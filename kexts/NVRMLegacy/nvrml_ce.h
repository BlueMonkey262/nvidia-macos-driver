/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
// The words the bridge's copy-engine channel sends (Kepler to Pascal: classes A0B5, B0B5, C0B5, C1B5 share them), in
// plain C with no kernel headers so tools/test_nvrml_ce.py runs the same code on the host.
#pragma once
#include <stdint.h>

enum {
    kCePiece = 1u << 20,       // one copy command; the CPU takes a piece while the next is on its way
    kCePieces = 8,             // the staging buffer, in pieces
    kCeRing = 512,             // ring entries, 8 bytes each: the first page of the control memory
    kCePush = 0x1000,          // command words
    kCeSem = 0x2000,           // the finished counter
    kCeNotify = 0x3000,        // the RM's error notifier
    kCeControl = 0x4000,       // size of the control memory
    kCeWords = 32,             // room per command
};

static inline uint32_t nvrml_ce_mthd(uint32_t mthd, uint32_t count) { return 1u << 29 | count << 16 | 4u << 13 | mthd >> 2; }

// The copy and channel classes of a chip (the architecture field of PMC_BOOT_0: 0x120 Maxwell 2nd gen, 0x130 Pascal).
static inline uint32_t nvrml_ce_class(uint32_t arch, uint32_t impl)
{
    if (arch == 0x130) return impl == 0 ? 0xc0b5 : 0xc1b5;
    return arch == 0x110 || arch == 0x120 ? 0xb0b5 : arch >= 0xe0 && arch < 0x110 ? 0xa0b5 : 0;
}
static inline uint32_t nvrml_channel_class(uint32_t arch)
{
    return arch == 0x130 ? 0xc06f : arch == 0x120 ? 0xb06f : arch >= 0xe0 && arch <= 0x110 ? 0xa06f : 0;
}

// One linear copy (src != 0) or clear to zero (src == 0) that stores `done` at `sem` when it has landed. Returns the
// number of words written, at most kCeWords.
static inline unsigned nvrml_ce_copy(uint32_t *w, uint32_t cls, uint64_t src, uint64_t dst, uint32_t bytes, uint64_t sem, uint32_t done)
{
    unsigned n = 0;
    w[n++] = nvrml_ce_mthd(0x0000, 1); w[n++] = cls;                       // SET_OBJECT
    w[n++] = nvrml_ce_mthd(0x0240, 3);                                     // SET_SEMAPHORE_A, _B, _PAYLOAD
    w[n++] = (uint32_t)(sem >> 32); w[n++] = (uint32_t)sem; w[n++] = done;
    if (!src) {
        w[n++] = nvrml_ce_mthd(0x0700, 1); w[n++] = 0;                     // SET_REMAP_CONST_A
        w[n++] = nvrml_ce_mthd(0x0708, 1); w[n++] = 4u | 3u << 16;         // one 4-byte component, from CONST_A
    }
    w[n++] = nvrml_ce_mthd(0x0400, 8);                                     // OFFSET_IN, OFFSET_OUT, PITCH_IN, _OUT, LINE_*
    w[n++] = (uint32_t)((src ? src : dst) >> 32); w[n++] = (uint32_t)(src ? src : dst);
    w[n++] = (uint32_t)(dst >> 32); w[n++] = (uint32_t)dst;
    w[n++] = bytes; w[n++] = bytes; w[n++] = src ? bytes : bytes / 4; w[n++] = 1;
    w[n++] = nvrml_ce_mthd(0x0300, 1);                                     // LAUNCH_DMA: not pipelined, flush, release
    w[n++] = 2u | 1u << 2 | 1u << 3 | 1u << 7 | 1u << 8 | (src ? 0 : 1u << 10);      // one word, pitch to pitch
    return n;
}

static inline void nvrml_ce_entry(uint32_t e[2], uint64_t va, unsigned words)
{
    e[0] = (uint32_t)va;
    e[1] = (uint32_t)(va >> 32) | words << 10;
}

// The counter wraps, so "reached" is a signed distance.
static inline int nvrml_ce_reached(uint32_t now, uint32_t want) { return (int32_t)(now - want) >= 0; }
