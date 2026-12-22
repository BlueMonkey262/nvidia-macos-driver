/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

// The arithmetic behind the bridge's video-memory grants, in plain C with no kernel headers so tools/test_nvrml_vram.py
// runs the same code on the host. Every grant is mapped through BAR1 for the kernel, so BAR1 is what runs out first.
#pragma once
#include <stdint.h>

#define NVRML_VRAM_GRAIN 0x10000ull                       // the RM's big page
#define NVRML_VRAM_SMALL_BUDGET (192ull << 20)            // same as NVRM_VRAM_BAR1_BUDGET: a 256 MB BAR1

// Bytes of BAR1 grants may use: half of a large BAR1 (Tesla P100: 16 GB), a fixed part of a small one.
static inline uint64_t nvrml_vram_budget(uint64_t bar1)
{
    if (bar1 >= (4ull << 30)) return bar1 / 2;
    return bar1 && bar1 < (256ull << 20) ? bar1 / 2 : NVRML_VRAM_SMALL_BUDGET;
}

// The size to allocate for a request, or 0 when it is empty or does not fit in what is left of the budget.
static inline uint64_t nvrml_vram_admit(uint64_t want, uint64_t used, uint64_t budget)
{
    if (!want || want > budget) return 0;                 // before rounding, so it cannot wrap
    want = (want + NVRML_VRAM_GRAIN - 1) & ~(NVRML_VRAM_GRAIN - 1);
    if (used > budget || want > budget - used) return 0;
    return want;
}

// Number of pages from `first` on that are physically consecutive (at least 1 when first < count).
static inline uint64_t nvrml_page_run(const unsigned long long *pages, uint64_t count, uint64_t first)
{
    uint64_t n = 0;
    while (first + n < count && pages[first + n] == pages[first] + n * 4096ull) n++;
    return n;
}
