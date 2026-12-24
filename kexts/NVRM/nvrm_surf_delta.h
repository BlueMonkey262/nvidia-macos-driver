/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
/* What changed between a surface's system pages and the copy that was made of its video memory: a program that locks a
 * picture to draw a pointer into it changes a few pages of eight megabytes, and only those go back to the card.
 * Plain C, no kernel headers: tools/test_surf_delta.c runs the same code. */
#pragma once
#include <stdint.h>
#include <string.h>

#define NVSD_PAGE 4096u
#define NVSD_RUNS 24u                      /* more pieces than this: the whole picture goes, as before */
#define NVSD_GAP (8u * NVSD_PAGE)          /* unchanged pages between two pieces that go along: rows of one small shape are ~2 pages apart */
#define NVSD_MAX_BYTES (2u << 20)          /* the same for more bytes than this */
struct nvsd_run { uint32_t off, len; };

static inline int nvsd_differs(const uint64_t *a, const uint64_t *b, uint32_t bytes)
{
    uint32_t i = 0, n = bytes / 8;
    for (; i + 8 <= n; i += 8)
        if ((a[i] ^ b[i]) | (a[i + 1] ^ b[i + 1]) | (a[i + 2] ^ b[i + 2]) | (a[i + 3] ^ b[i + 3]) |
            (a[i + 4] ^ b[i + 4]) | (a[i + 5] ^ b[i + 5]) | (a[i + 6] ^ b[i + 6]) | (a[i + 7] ^ b[i + 7])) return 1;
    for (; i < n; i++) if (a[i] != b[i]) return 1;
    return memcmp((const char *)a + n * 8u, (const char *)b + n * 8u, bytes - n * 8u) != 0;
}
/* Finds the changed pages of `now` against `kept`, takes them over into `kept`, and lists them as runs. Returns the number
 * of runs, or -1 when there is too much; `kept` is then half taken over and must not be compared with again. */
static inline int nvsd_take(uint8_t *kept, const uint8_t *now, uint32_t len, struct nvsd_run *run)
{
    uint32_t off, total = 0; int n = 0;
    for (off = 0; off < len; off += NVSD_PAGE) {
        const uint32_t bytes = len - off < NVSD_PAGE ? len - off : NVSD_PAGE;
        if (!nvsd_differs((const uint64_t *)(const void *)(kept + off), (const uint64_t *)(const void *)(now + off), bytes)) continue;
        memcpy(kept + off, now + off, bytes);
        if (n && off - (run[n - 1].off + run[n - 1].len) <= NVSD_GAP) { total += off + bytes - (run[n - 1].off + run[n - 1].len); run[n - 1].len = off + bytes - run[n - 1].off; }
        else if (n == (int)NVSD_RUNS) return -1;
        else { run[n].off = off; run[n].len = bytes; total += bytes; n++; }
        if (total > NVSD_MAX_BYTES) return -1;
    }
    return n;
}
