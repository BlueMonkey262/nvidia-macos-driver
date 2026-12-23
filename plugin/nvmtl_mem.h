/* nvmtl_mem.h - every VkDeviceMemory this process allocates, with its base GPU address, for a fault report.

   NVK maps a device memory once: a buffer bound at offset 0 answers the memory's base address, and an image bound at
   offset O lives at base + O. So a fault address resolves to a memory (which kind of allocation, how large, created
   and died when) and, through the image binds recorded, to the image at that offset - the part the buffer registry
   cannot see. Pure over its own state; tools/test_slots.c proves it. */
#ifndef NVMTL_MEM_H
#define NVMTL_MEM_H
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef struct { const void *mem; uint64_t base, size, seq, died; uint32_t type, chain; char kind[40]; } nvmtl_mm_entry;   /* chain: the next older record in the same bucket, as 1 + its place */
enum { NVMTL_MM_HEADS = 4096 };
typedef struct { nvmtl_mm_entry *e; uint32_t n, cap; uint64_t live, unbased; uint32_t heads[NVMTL_MM_HEADS]; } nvmtl_mm_state;
typedef struct { const void *img, *mem; uint64_t off; uint64_t chain; } nvmtl_mb_entry;   /* chain: 1 + the number of the next older bind in the same bucket */
enum { NVMTL_MB_N = 4096 };
typedef struct { nvmtl_mb_entry e[NVMTL_MB_N]; uint64_t n; uint64_t heads[NVMTL_MB_N]; } nvmtl_mb_state;   /* the last image binds: image -> memory + offset */

/* Both tables are asked for every texture a program gets, also a recycled one. The first keeps every memory the process ever had,
   so walking it made a program slower the longer it ran. */
static inline uint32_t nvmtl_mem_bucket(const void *p) { uint64_t v = (uint64_t)(uintptr_t)p; v = (v >> 4) * 0x9E3779B97F4A7C15ull; return (uint32_t)(v >> 52); }   /* 0..4095 */
/* "ALIVE" or "DIED at seq N" */
static inline const char *nvmtl_mm_liveness(uint64_t died, char *buf, size_t cap) { if (died) snprintf(buf, cap, "DIED at seq %llu", (unsigned long long)died); else snprintf(buf, cap, "ALIVE"); return buf; }
static inline uint32_t nvmtl_mm_add(nvmtl_mm_state *s, const void *mem, uint64_t base, uint64_t size, uint32_t type, const char *kind, uint64_t seq)
{
    if (!mem) return 0;
    if (s->n == s->cap) { const uint32_t cap = s->cap ? s->cap * 2 : 1024; nvmtl_mm_entry *e = (nvmtl_mm_entry *)realloc(s->e, (size_t)cap * sizeof *e); if (!e) return 0; s->e = e; s->cap = cap; }
    nvmtl_mm_entry *e = &s->e[s->n++];
    e->mem = mem; e->base = base; e->size = size; e->type = type; e->seq = seq; e->died = 0; snprintf(e->kind, sizeof e->kind, "%s", kind ? kind : "?");
    { const uint32_t b = nvmtl_mem_bucket(mem); e->chain = s->heads[b]; s->heads[b] = s->n; }   /* s->n is already 1 + this entry */
    s->live++; if (!base) s->unbased++;
    return s->n;
}
/* the newest record of a memory handle, live or dead (handles are reused by the driver) */
static inline nvmtl_mm_entry *nvmtl_mm_by_mem(const nvmtl_mm_state *s, const void *mem)
{
    if (!mem) return NULL;
    for (uint32_t i = s->heads[nvmtl_mem_bucket(mem)]; i && i <= s->n; i = s->e[i - 1].chain) if (s->e[i - 1].mem == mem) return &s->e[i - 1];
    return NULL;
}
static inline void nvmtl_mm_died(nvmtl_mm_state *s, const void *mem, uint64_t seq)
{
    nvmtl_mm_entry *e = nvmtl_mm_by_mem(s, mem);
    if (e && !e->died) { e->died = seq ? seq : 1; s->live--; }
}
/* the newest memory, live or dead, whose base range held addr - or NULL: no memory this process mapped */
static inline const nvmtl_mm_entry *nvmtl_mm_at(const nvmtl_mm_state *s, uint64_t addr)
{
    for (uint32_t i = s->n; i-- > 0;) { const nvmtl_mm_entry *e = &s->e[i]; if (e->base && addr >= e->base && addr < e->base + e->size) return e; }
    return NULL;
}
static inline void nvmtl_mm_describe(const nvmtl_mm_state *s, uint64_t addr, char *line, size_t cap)
{
    const nvmtl_mm_entry *e = nvmtl_mm_at(s, addr);
    if (!e) { snprintf(line, cap, "0x%llx is in no memory this process ever mapped (%u memories, %llu without a base address)", (unsigned long long)addr, s->n, (unsigned long long)s->unbased); return; }
    char lv[40]; nvmtl_mm_liveness(e->died, lv, sizeof lv);
    snprintf(line, cap, "0x%llx = %s memory %p (base 0x%llx, size %llu, created seq %llu, %s) + offset %llu", (unsigned long long)addr, e->kind, e->mem,
             (unsigned long long)e->base, (unsigned long long)e->size, (unsigned long long)e->seq, lv, (unsigned long long)(addr - e->base));
}
static inline uint32_t nvmtl_mm_dump(const nvmtl_mm_state *s, FILE *f)
{
    for (uint32_t i = 0; i < s->n; i++) { const nvmtl_mm_entry *e = &s->e[i];
        fprintf(f, "memory %s mem %p base 0x%llx size %llu type %u seq %llu died %llu\n", e->kind, e->mem, (unsigned long long)e->base, (unsigned long long)e->size, e->type,
                (unsigned long long)e->seq, (unsigned long long)e->died); }
    return s->n;
}

static inline void nvmtl_mb_note(nvmtl_mb_state *s, const void *img, const void *mem, uint64_t off)
{
    nvmtl_mb_entry *e = &s->e[s->n % NVMTL_MB_N]; e->img = img; e->mem = mem; e->off = off; s->n++;
    const uint32_t b = nvmtl_mem_bucket(img); e->chain = s->heads[b]; s->heads[b] = s->n;
}
/* the newest bind of an image handle: its memory and offset; 0 when the ring no longer holds it */
static inline int nvmtl_mb_find(const nvmtl_mb_state *s, const void *img, const void **mem, uint64_t *off)
{
    /* a number older than the ring holds ends the walk: its place belongs to a newer bind by now */
    for (uint64_t i = s->heads[nvmtl_mem_bucket(img)]; i && i + NVMTL_MB_N > s->n; ) {
        const nvmtl_mb_entry *e = &s->e[(i - 1) % NVMTL_MB_N];
        if (e->img == img) { *mem = e->mem; *off = e->off; return 1; }
        i = e->chain;
    }
    return 0;
}
#endif
