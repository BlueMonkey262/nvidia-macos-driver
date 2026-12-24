/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvv_image.h: the format mkimage.py writes, and moving and connecting an image that is already in memory. Plain C without any
 * system call, so tools/test_nvv_image.c runs the same code in an ordinary process.
 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define NVV_MAGIC "NVVIMG01"

struct nvv_header {
    char     magic[8];
    uint64_t base, memSize, bodySize, rodataOff, dataOff;
    uint64_t nFix32, nFix64, nImports, nData, nExports;
    uint64_t slotsOff;                                              // in the image: the core's table of outside functions
    uint64_t fix32At, fix64At, importsAt, dataAt, exportsAt;        // in the file
};
#define NVV_BODY_AT 4096u

struct nvv_import { const char *name; void *fn; };
struct nvv_datum  { const char *name; const void *src; size_t bytes, room; };

static inline int nvv_in(uint64_t at, uint64_t bytes, uint64_t size) { return at <= size && bytes <= size - at; }

// The header describes a file of fileSize bytes whose every table lies inside it.
static inline int nvv_header_ok(const struct nvv_header *h, uint64_t fileSize)
{
    return memcmp(h->magic, NVV_MAGIC, 8) == 0 && h->memSize < (1ull << 30) && h->bodySize <= h->memSize
        && (h->base & 4095) == 0 && (h->memSize & 4095) == 0 && (h->rodataOff & 4095) == 0 && (h->dataOff & 4095) == 0
        && h->rodataOff <= h->dataOff && h->dataOff <= h->bodySize
        && h->nFix32 < (1u << 24) && h->nFix64 < (1u << 24) && h->nImports < 4096 && h->nData < 256 && h->nExports < 4096
        && nvv_in(NVV_BODY_AT, h->bodySize, fileSize) && nvv_in(h->fix32At, h->nFix32 * 4, fileSize)
        && nvv_in(h->fix64At, h->nFix64 * 4, fileSize) && nvv_in(h->importsAt, 1, fileSize)
        && nvv_in(h->dataAt, 1, fileSize) && nvv_in(h->exportsAt, 1, fileSize) && nvv_in(h->slotsOff, h->nImports * 8, h->memSize);
}

// Adds the distance between where the image was linked and where it is to every absolute address in it. Returns 0, or the
// 1-based number of the place that does not fit (only an image with 32-bit addresses left in it has such places).
static inline uint64_t nvv_move(const struct nvv_header *h, uint8_t *image, uint64_t at, const uint32_t *fix32, const uint32_t *fix64)
{
    const uint64_t delta = at - h->base;
    if (!delta) return 0;
    for (uint64_t i = 0; i < h->nFix32; i++) {
        int32_t v; if (!nvv_in(fix32[i], 4, h->bodySize)) return i + 1;
        memcpy(&v, image + fix32[i], 4);
        const int64_t n = (int64_t)((uint64_t)(int64_t)v + delta);
        if (n != (int64_t)(int32_t)n) return i + 1;
        v = (int32_t)n; memcpy(image + fix32[i], &v, 4);
    }
    for (uint64_t i = 0; i < h->nFix64; i++) {
        uint64_t v; if (!nvv_in(fix64[i], 8, h->bodySize)) return h->nFix32 + i + 1;
        memcpy(&v, image + fix64[i], 8); v += delta; memcpy(image + fix64[i], &v, 8);
    }
    return 0;
}

static inline const char *nvv_next(const char *s, const char *end) { while (s < end && *s) s++; return s < end ? s + 1 : NULL; }

// Fills the core's table of outside functions. A name the layer does not have is reported through *missing and left NULL.
static inline int nvv_bind_imports(const struct nvv_header *h, uint8_t *image, const char *names, const char *end,
                                   const struct nvv_import *have, size_t nHave, const char **missing)
{
    uint64_t *slot = (uint64_t *)(void *)(image + h->slotsOff);
    *missing = NULL;
    for (uint64_t i = 0; i < h->nImports; i++) {
        const char *n = names; if (!(names = nvv_next(names, end))) return 0;
        void *fn = NULL;
        for (size_t k = 0; k < nHave; k++) if (!strcmp(have[k].name, n)) { fn = have[k].fn; break; }
        if (!fn) { *missing = n; return 0; }
        slot[i] = (uint64_t)(uintptr_t)fn;
    }
    return 1;
}

// Finds NAME in a table of {uint32 offset, name}; returns the offset or -1.
static inline int64_t nvv_find(const uint8_t *t, const char *end, uint64_t n, const char *name)
{
    const char *p = (const char *)t;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t off; if (p + 4 >= end) return -1;
        memcpy(&off, p, 4);
        const char *s = p + 4; if (!(p = nvv_next(s, end))) return -1;
        if (!strcmp(s, name)) return off;
    }
    return -1;
}
