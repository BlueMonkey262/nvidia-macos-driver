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

// Blocks kept ready, so that WindowServer does not wait while a new surface's memory is made and cleared. The sizes are
// the ones asked for lately; of each as many are kept as were asked for in one burst, at most NVRML_STOCK_EACH and at
// most a quarter of the whole stock. A size asked for now takes the place of one that was not asked for as recently.
#define NVRML_STOCK_SIZES 64                              // about all there are up to 64 MB: see nvrml_stock_len
#define NVRML_STOCK_EACH 32u
struct nvrml_stock_size { uint64_t len, used; uint32_t burst, keep, have; };      // used: when last asked for, in ms
struct nvrml_stock { struct nvrml_stock_size s[NVRML_STOCK_SIZES]; uint64_t bytes, most; };

// A block may be up to an eighth larger than asked, so that windows of nearly the same size share a kind.
static inline uint64_t nvrml_stock_len(uint64_t len)
{
    unsigned top = 0;
    while (len >> top > 1) top++;
    const uint64_t step = top > 19 ? 1ull << (top - 3) : NVRML_VRAM_GRAIN;
    return (len + step - 1) & ~(step - 1);
}

// One request for a block of `len` (from nvrml_stock_len). Returns the size of the ready block that is then taken: `len`, or
// up to half as much again, since a window that is being resized asks for a new size with every picture. 0 = none is ready.
static inline uint64_t nvrml_stock_take(struct nvrml_stock *k, uint64_t len, uint64_t now)
{
    if (!len || len > k->most) return 0;
    struct nvrml_stock_size *at = 0, *old = 0;
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) {
        struct nvrml_stock_size *e = &k->s[i];
        if (e->len == len) { at = e; break; }
        if (!e->have && (!old || !e->len || (old->len && e->used < old->used))) old = e;
    }
    if (!at) {
        if (!old) return 0;                               // every kind still has blocks: they go when unused
        at = old; at->len = len; at->burst = at->keep = 0;
    }
    at->used = now;
    const uint64_t fit = k->most / 4 / len, each = fit > NVRML_STOCK_EACH ? NVRML_STOCK_EACH : fit ? fit : 1;
    if (at->burst < each) at->burst++;
    if (at->keep < at->burst) at->keep = at->burst;
    if (at->have) { at->have--; k->bytes -= len; return len; }
    struct nvrml_stock_size *more = 0;
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) {
        struct nvrml_stock_size *e = &k->s[i];
        if (e->have && e->len > len && e->len <= len + len / 2 && (!more || e->len < more->len)) more = e;
    }
    if (!more) return 0;
    more->keep = --more->have;                            // made again only when somebody asks for that size
    k->bytes -= more->len;
    return more->len;
}

// The size to make next, 0 when the stock is as it should be. The kind asked for last comes first.
static inline uint64_t nvrml_stock_make(const struct nvrml_stock *k)
{
    const struct nvrml_stock_size *best = 0;
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) {
        const struct nvrml_stock_size *e = &k->s[i];
        if (e->len && e->have < e->keep && k->bytes + e->len <= k->most && (!best || e->used > best->used)) best = e;
    }
    return best ? best->len : 0;
}

// 0 when nobody wants this size any more: the kinds may have changed while the block was made.
static inline int nvrml_stock_made(struct nvrml_stock *k, uint64_t len)
{
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) if (k->s[i].len == len) { k->s[i].have++; k->bytes += len; return 1; }
    return 0;
}

// A size to give one block back of, because nobody has asked for it in `idle` ms or because it was asked for longer ago
// than one that is short and does not fit; 0 when there is none.
static inline uint64_t nvrml_stock_drop(struct nvrml_stock *k, uint64_t now, uint64_t idle)
{
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) {
        struct nvrml_stock_size *e = &k->s[i];
        if (!e->len || now - e->used < idle) continue;
        e->keep = 0;
        if (e->have) { e->have--; k->bytes -= e->len; return e->len; }
    }
    struct nvrml_stock_size *old = 0, *want = 0;
    for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) {
        struct nvrml_stock_size *e = &k->s[i];
        if (e->have && (!old || e->used < old->used)) old = e;
        if (e->len && e->len <= k->most && e->have < e->keep && (!want || e->used > want->used)) want = e;
    }
    if (!want || !old || old->used >= want->used || k->bytes + want->len <= k->most) return 0;
    old->keep = --old->have;                              // so it is not made again until somebody asks
    k->bytes -= old->len;
    return old->len;
}

static inline void nvrml_stock_quiet(struct nvrml_stock *k) { for (unsigned i = 0; i < NVRML_STOCK_SIZES; i++) k->s[i].burst = 0; }
