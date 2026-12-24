/*
 * SPDX-License-Identifier: GPL-3.0-only
 */
// Where the 387.10.10.10.40.140 RM's request formats differ from the SDK headers this kext is built with. Pure
// functions, so tools/test_nvrml_abi387.py runs them on the host.
//
// The old RM compares a control's parameter size with its own command table and answers NV_ERR_INVALID_PARAM_STRUCT
// (0x3a) unless they are equal. The sizes below were read from the command tables in NVDAResmanWeb; the test reads
// them again from the binary when LEGACYRM_RESMAN names it.
#pragma once
#include <stdint.h>
#include <string.h>

typedef struct { uint32_t cmd; uint16_t now, old; } NvrmlCtrl;

// Every pointer-free control the bridge passes through: size in the SDK, size in the 387 RM.
#ifdef __cplusplus
constexpr            // the kext checks the SDK sizes at compile time
#endif
static const NvrmlCtrl kNvrmlCtrls[] = {
    { 0x00801707u,  12,  12 },   // NV0080 FIFO_GET_ENGINE_CONTEXT_PROPERTIES
    { 0x20800110u,  68, 132 },   // NV2080 GPU_GET_NAME_STRING: the name was a union with a 128-byte Unicode form
    { 0x20800111u,  64,  64 },   // NV2080 GPU_GET_SHORT_NAME_STRING
    { 0x20800147u, 144, 144 },   // NV2080 GPU_GET_ENGINE_PARTNERLIST
    { 0x20800403u,   8,   8 },   // NV2080 TIMER_GET_TIME
    { 0x20801208u,  24,  24 },   // NV2080 GR_CTXSW_ZCULL_BIND
    { 0x20801210u,  32,  16 },   // NV2080 GR_SET_CTXSW_PREEMPTION_MODE: no route info
    { 0x20801211u, 112,  80 },   // NV2080 GR_CTXSW_PREEMPTION_BIND: 7 buffers instead of 9, no route info
    { 0x20801701u,  16,  16 },   // NV2080 MC_GET_ARCH_INFO
    { 0x2080200au,   8,   8 },   // NV2080 PERF_BOOST
    { 0x20801001u,   8,   8 },   // NV2080 CLK_GET_DOMAINS (gone from the 610 headers): the clock mask back, the kind asked for
    { 0x20802068u,   4,   4 },   // NV2080 PERF_GET_CURRENT_PSTATE
    { 0x906f0106u, 104,  44 },   // NV906F GET_MMU_FAULT_INFO: no shader addresses
    { 0xa06f0103u,   3,   1 },   // NVA06F GPFIFO_SCHEDULE: bEnable only
    { 0xa06f0104u,   4,   4 },   // NVA06F BIND
    { 0xa06f0109u,   4,   4 },   // NVA06F SET_INTERLEAVE_LEVEL: how often the caller's own channel gets its turn
    { 0xa06f0110u,   4,   4 },   // NVA06F GET_INTERLEAVE_LEVEL
};

static inline const NvrmlCtrl *nvrml_ctrl_find(uint32_t cmd)
{
    for (unsigned i = 0; i < sizeof kNvrmlCtrls / sizeof kNvrmlCtrls[0]; i++)
        if (kNvrmlCtrls[i].cmd == cmd) return &kNvrmlCtrls[i];
    return 0;
}

static inline int nvrml_all_zero(const uint8_t *p, unsigned n)
{
    while (n--) if (*p++) return 0;
    return 1;
}

// Rewrites a caller's block (c->now bytes, in a buffer of at least the larger size) into the old layout.
// Returns 0 when the caller asks for something the old layout cannot say; the block is then unchanged.
static inline int nvrml_ctrl_to_old(const NvrmlCtrl *c, uint8_t *b)
{
    switch (c->cmd) {
    case 0x20800110u:                             // flags 1 would select the Unicode form
        memset(b, 0, c->old);
        return 1;
    case 0x20801211u:                             // vMemPtrs[7], [8] at 72..87; the two modes at 88 move to 72
        if (!nvrml_all_zero(b + 72, 16)) return 0;
        memmove(b + 72, b + 88, 8);
        return 1;
    case 0xa06f0103u:                             // bSkipSubmit, bSkipEnable
        return nvrml_all_zero(b + 1, 2);
    }
    return 1;                                     // same layout, or the old one is a prefix
}

// Puts the answer back into the caller's layout.
static inline void nvrml_ctrl_from_old(const NvrmlCtrl *c, uint8_t *b)
{
    if (c->cmd == 0x20801211u) {
        memmove(b + 88, b + 72, 8);
        memset(b + 72, 0, 16);
    } else if (c->old < c->now) {
        memset(b + c->old, 0, c->now - c->old);   // fields the old RM does not know read as zero
    }
}

// The old RM's allocation exports take the new object's handle by value and return none, while callers written for
// newer RMs pass 0 and read the handle back. The bridge names those objects from this range.
enum { kNvrmlHandleBase = 0x4e4d0000u, kNvrmlHandleCount = 0x10000u };
static inline uint32_t nvrml_handle(uint32_t n) { return (uint32_t)kNvrmlHandleBase + n % (uint32_t)kNvrmlHandleCount; }

// Graphics facts (GR_GET_INFO). Newer RMs have one list for device and subdevice. This one has two: the device's own
// first three, and the subdevice's, which starts at what is now number 3. Read on a Tesla P100: 9 is the SM version
// (0x600), 6 the TPC count (28), 17 the GPC count (6), 26 the core count (3584). Returns the subdevice's number, or -1.
static inline int nvrml_gr_index(uint32_t now)
{
    return now >= 3 && now <= 0x20 ? (int)now - 3 : -1;
}

// System memory. This RM answers NvRmAlloc(NV01_MEMORY_SYSTEM) with "invalid argument" whatever the attributes;
// NVIDIA's own GeForceWeb.kext uses NvRmAllocMemory64, whose flags (NVOS02) are made here from the attributes (NVOS32).
// The coherency numbers are the same in both. GeForceWeb passes 0x1010 (cached) and 0x2010 (write-combined).
static inline uint32_t nvrml_sysmem_flags(uint32_t attr, uint32_t attr2)
{
    const uint32_t coherency = attr >> 29, contiguous = ((attr >> 27) & 3) == 2, gpuCached = ((attr2 >> 2) & 3) == 1;
    return (contiguous ? 0u : 1u << 4) | coherency << 12 | gpuCached << 18 | 1u << 30 /* no kernel mapping yet */;
}

// Memory allocation blocks (NV_MEMORY_ALLOCATION_PARAMS, classes 0x40 and 0x50a0). The old block has one more word before
// `attr`, taken from the padding before `rangeLo`: attr, attr2, format, comprCovg and zcullCovg sit one word later, all
// else is in place. Without this the RM ignores the attributes without a word: the page kind, for one, stays 0 (linear).
// Read on a Tesla P100, whose page tables show the kind asked for only in this layout. Which of the words 3..6 is the
// extra one is not known; callers here leave width, height and pitch at 0.
static inline void nvrml_memparams_to_old(uint32_t *w)
{
    for (int i = 11; i > 6; i--) w[i] = w[i - 1];
    w[6] = 0;
}
static inline void nvrml_memparams_from_old(uint32_t *w)
{
    for (int i = 6; i < 11; i++) w[i] = w[i + 1];
    w[11] = 0;
}
