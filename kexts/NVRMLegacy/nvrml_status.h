/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
// What sysctl debug.nvrml_status says about the card, for the control app and other monitors. One line of key=value pairs in
// a fixed order; it starts with v=1. A value the card did not give is left out, never shown as 0. Keys are only ever added.
//   load, memload, enc, dec  percent busy over the RM's last sample (about 0.1 s)
//   mw, mwmin, mwdef, mwmax  board power now, and the range its limit may be set to
//   gfx, mem                 clocks in MHz
//   pstate                   0 is the fastest
//   vram, vramfree           MB
//   gen, lanes, maxgen, maxlanes   the PCI Express link
//   mwlim                    the power limit in force; only on a card that lets it be set (debug.nvrml_power_limit)
//   boost                    1: clocks above the rated one are allowed (debug.nvrml_boost)
//   ecc, eccnext             error correction of the memories: on now, and after the card starts again
//   eccbad, eccfixed         errors since the card started, not correctable and corrected; only with ecc=1
// Pure functions, so tools/test_nvrml_status.py runs them on the host.
#pragma once
#include <stdint.h>

enum { NVRML_ST_LOAD, NVRML_ST_MEMLOAD, NVRML_ST_ENC, NVRML_ST_DEC, NVRML_ST_MW, NVRML_ST_MWMIN, NVRML_ST_MWDEF, NVRML_ST_MWMAX, NVRML_ST_GFX,
       NVRML_ST_MEM, NVRML_ST_PSTATE, NVRML_ST_VRAM, NVRML_ST_VRAMFREE, NVRML_ST_GEN, NVRML_ST_LANES, NVRML_ST_MAXGEN, NVRML_ST_MAXLANES, NVRML_ST_MWLIM, NVRML_ST_BOOST, NVRML_ST_ECC, NVRML_ST_ECCNEXT, NVRML_ST_ECCBAD, NVRML_ST_ECCFIXED, NVRML_ST_COUNT };
static const char *const kNvrmlStatusKeys[NVRML_ST_COUNT] = { "load", "memload", "enc", "dec", "mw", "mwmin", "mwdef", "mwmax", "gfx",
                                                             "mem", "pstate", "vram", "vramfree", "gen", "lanes", "maxgen", "maxlanes", "mwlim",
                                                             "boost", "ecc", "eccnext", "eccbad", "eccfixed" };
typedef struct { uint32_t have, v[NVRML_ST_COUNT]; } NvrmlStatus;

static inline void nvrml_st_set(NvrmlStatus *s, int key, uint32_t v) { s->have |= 1u << key; s->v[key] = v; }
static inline void nvrml_st_percent(NvrmlStatus *s, int key, uint32_t v) { if (v <= 100) nvrml_st_set(s, key, v); }

// The RM's performance levels are bits, 1 << level. More than one bit, or none, is no answer.
static inline void nvrml_st_pstate(NvrmlStatus *s, uint32_t bits)
{
    if (!bits || (bits & (bits - 1))) return;
    uint32_t n = 0;
    while (bits >>= 1) n++;
    nvrml_st_set(s, NVRML_ST_PSTATE, n);
}

// PCI Express capability: link capabilities (+0x0c) and link status (+0x12); speed in bits 3:0, width in bits 9:4 of both.
static inline void nvrml_st_link(NvrmlStatus *s, uint32_t caps, uint16_t status)
{
    if (caps != 0xffffffffu && (caps & 15) && (caps >> 4 & 63)) { nvrml_st_set(s, NVRML_ST_MAXGEN, caps & 15); nvrml_st_set(s, NVRML_ST_MAXLANES, caps >> 4 & 63); }
    if (status != 0xffffu && (status & 15) && (status >> 4 & 63)) { nvrml_st_set(s, NVRML_ST_GEN, status & 15); nvrml_st_set(s, NVRML_ST_LANES, status >> 4 & 63); }
}

// Writes the line and returns its length without the final 0; cap must hold at least 8 bytes.
static inline unsigned nvrml_st_print(const NvrmlStatus *s, char *b, unsigned cap)
{
    unsigned at = 0;
    const char *p = "v=1";
    while (*p) b[at++] = *p++;
    for (int k = 0; k < NVRML_ST_COUNT; k++) {
        if (!(s->have >> k & 1)) continue;
        char d[10]; unsigned nd = 0, nk = 0; uint32_t v = s->v[k];
        do d[nd++] = (char)('0' + v % 10); while (v /= 10);
        while (kNvrmlStatusKeys[k][nk]) nk++;
        if (at + nk + nd + 3 > cap) break;           // whole pairs only
        b[at++] = ' ';
        for (unsigned i = 0; i < nk; i++) b[at++] = kNvrmlStatusKeys[k][i];
        b[at++] = '=';
        while (nd) b[at++] = d[--nd];
    }
    b[at] = 0;
    return at;
}
