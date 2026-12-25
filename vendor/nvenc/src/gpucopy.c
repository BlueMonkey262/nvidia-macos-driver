// gpucopy.c: see gpucopy.h.
#include "gpucopy.h"
#include "nv_floor.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "class/clc0b5.h"
#include "class/clc0b5sw.h"
#include "class/clc56f.h"
#include "class/cl2080_notification.h"

enum { SUB = 4 };   // the subchannel copy objects live on
#define LD(f, v) DRF_DEF(C0B5, _LAUNCH_DMA, f, v)

static double now_ms(void) { struct timespec t; NV_CLOCK_GETTIME(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

bool gpu_wait32(volatile NvU32 *p, NvU32 want) { return gpu_wait32_for(p, want, 1000); }
bool gpu_wait32_for(volatile NvU32 *p, NvU32 want, double ms)
{
    const double t0 = now_ms();
    while (*p != want) {
        const double t = now_ms() - t0;
        if (t > ms) return false;
        if (t > 0.05) usleep(100);
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return true;
}

int gpucopy_open(GpuCopy *g, Rm *rm, size_t stageBytes, NvU32 ce)
{
    memset(g, 0, sizeof *g); g->rm = rm; g->cur = -1;
    const NvU32 cls = rm_class(rm, RM_CLS_COPY) ? rm_class(rm, RM_CLS_COPY) : 0xc0b5;   // the same methods in both
    for (;; ce = 0) {
        NVC0B5_ALLOCATION_PARAMETERS cp = { .version = 0, .engineType = ce };   // version 0: the copy engine by its number
        if (!chan_create(rm, &g->chan, NV2080_ENGINE_TYPE_COPY0 + ce, cls, &cp)) break;
        chan_destroy(&g->chan);
        if (!ce) { fprintf(stderr, "gpucopy: channel failed\n"); return -1; }   // else a card without that engine shares the first one
    }
    if (rm_mem_alloc(rm, &g->stage, stageBytes, 0x1000, true, true, true) || rm_mem_alloc(rm, &g->sem, 0x1000, 0x1000, true, true, true)) {
        fprintf(stderr, "gpucopy: alloc failed\n"); return -1;
    }
    memset(g->sem.cpu, 0, g->sem.size);
    chan_mthd(&g->chan, SUB, NVC56F_SET_OBJECT, 1, cls);
    return 0;
}

static void drop(GpuCopy *g, int i)
{
    if (!g->t[i].owner) return;
    rm_mem_free(g->rm, &g->t[i].mem); CFRelease(g->t[i].owner);
    memset(&g->t[i], 0, sizeof g->t[i]);
}

void gpucopy_target(GpuCopy *g, const void *owner, void *base, size_t size)
{
    g->cur = -1;
    size = (size + 0xfff) & ~(size_t)0xfff;                      // an IOSurface is mapped in whole pages, whatever its size says
    if (!g->rm || !owner || g->refused || ((uintptr_t)base & 0xfff) || !size) return;
    int lru = 0;
    for (int i = 0; i < GPUCOPY_TARGETS; i++) {
        if (g->t[i].owner == owner && g->t[i].base == base && g->t[i].size == size && !g->t[i].src) { g->t[i].used = ++g->clock; g->cur = i; return; }
        if (!g->t[i].owner ? g->t[lru].owner != NULL : g->t[lru].owner && g->t[i].used < g->t[lru].used) lru = i;
    }
    drop(g, lru);
    if (rm_mem_import(g->rm, &g->t[lru].mem, base, size)) { memset(&g->t[lru], 0, sizeof g->t[lru]); g->refused = true; return; }   // from now on through the stage
    CFRetain(owner);
    g->t[lru].owner = owner; g->t[lru].base = base; g->t[lru].size = size; g->t[lru].used = ++g->clock; g->cur = lru;
}

bool gpucopy_surface(GpuCopy *g, IOSurfaceRef s)
{
    enum { MISSES = 8 };
    g->cur = -1; g->wrote = false;
    if (!g->rm || !rm_video_on_card(g->rm) || !s || g->cardMiss >= MISSES) return false;
    uint8_t *base = IOSurfaceGetBaseAddress(s);
    if (!base) return false;
    int at = -1, lru = 0;
    for (int i = 0; i < GPUCOPY_TARGETS; i++) {
        if (g->t[i].owner == s && g->t[i].src) { at = i; break; }
        if (!g->t[i].owner ? g->t[lru].owner != NULL : g->t[lru].owner && g->t[i].used < g->t[lru].used) lru = i;
    }
    // Asked for every picture: the kernel may have moved the surface to other memory since.
    RmMem m; NvU64 src = 0; const NvU64 have = at >= 0 ? g->t[at].src : 0;
    if (rm_mem_surface(g->rm, &m, IOSurfaceGetID(s), IOSurfaceGetAllocSize(s), have, &src, false)) { g->cardMiss++; return false; }
    g->cardMiss = 0;
    if (!have || src != have) {
        if (at < 0) at = lru;
        drop(g, at);
        CFRetain(s); g->t[at].owner = s; g->t[at].src = src; g->t[at].mem = m;
    }
    g->t[at].base = base; g->t[at].size = IOSurfaceGetAllocSize(s); g->t[at].used = ++g->clock; g->cur = at;
    return true;
}

void gpucopy_close(GpuCopy *g)
{
    if (!g->rm) return;
    chan_destroy(&g->chan);
    for (int i = 0; i < GPUCOPY_TARGETS; i++) drop(g, i);
    rm_mem_free(g->rm, &g->stage); rm_mem_free(g->rm, &g->sem);
    memset(g, 0, sizeof *g);
}

static void addr(Chan *c, NvU64 in, NvU64 out)
{
    chan_mthd(c, SUB, NVC0B5_OFFSET_IN_UPPER, 4, (NvU32)(in >> 32), (NvU32)in, (NvU32)(out >> 32), (NvU32)out);
}

static NvU32 release(GpuCopy *g)   // the semaphore the last copy writes; returns its launch bits
{
    chan_mthd(&g->chan, SUB, NVC0B5_SET_SEMAPHORE_A, 3, (NvU32)(g->sem.gpu >> 32), (NvU32)g->sem.gpu, ++g->val);
    return LD(_SEMAPHORE_TYPE, _RELEASE_ONE_WORD_SEMAPHORE) | LD(_FLUSH_ENABLE, _TRUE);
}

static int run(GpuCopy *g)
{
    if (chan_submit(&g->chan) || !gpu_wait32(g->sem.cpu, g->val)) { fprintf(stderr, "gpucopy: no completion (error notifier 0x%x)\n", chan_error(&g->chan)); return -1; }
    chan_done(&g->chan);
    return 0;
}

int gpucopy_clear(GpuCopy *g, const RmMem *m)
{
    Chan *c = &g->chan;
    chan_rewind(c);
    addr(c, m->gpu, m->gpu);
    chan_mthd(c, SUB, NVC0B5_LINE_LENGTH_IN, 2, (NvU32)(m->size / 4), 1u);
    chan_mthd(c, SUB, NVC0B5_SET_REMAP_CONST_A, 3, 0u, 0u, DRF_DEF(C0B5, _SET_REMAP_COMPONENTS, _DST_X, _CONST_A) |
              DRF_DEF(C0B5, _SET_REMAP_COMPONENTS, _COMPONENT_SIZE, _FOUR));
    const NvU32 r = release(g);
    chan_mthd(c, SUB, NVC0B5_LAUNCH_DMA, 1, r | LD(_DATA_TRANSFER_TYPE, _NON_PIPELINED) | LD(_SRC_MEMORY_LAYOUT, _PITCH) |
              LD(_DST_MEMORY_LAYOUT, _PITCH) | LD(_REMAP_ENABLE, _TRUE));
    return run(g);
}

int gpucopy_planes(GpuCopy *g, const GpuPlane *p, int n)
{
    Chan *c = &g->chan;
    size_t off = 0;
    const int cur = g->cur; g->cur = -1; g->wrote = false;
    bool direct = cur >= 0;
    for (int i = 0; direct && i < n; i++)
        direct = p[i].dst >= g->t[cur].base && p[i].dst + p[i].stride * (p[i].height - 1) + p[i].width <= g->t[cur].base + g->t[cur].size;
    if (cur >= 0 && g->t[cur].src && !direct) return -1;         // the pages of such a surface are not locked for the CPU
    chan_rewind(c);
    for (int i = 0; i < n; i++) {
        const size_t row = direct ? p[i].stride : (p[i].width + 63) & ~(size_t)63;
        if (!direct && off + row * p[i].height > g->stage.size) { fprintf(stderr, "gpucopy: the picture is larger than the session\n"); c->cur = c->segStart; return -1; }
        addr(c, p[i].src->gpu, direct ? g->t[cur].mem.gpu + (NvU64)(p[i].dst - g->t[cur].base) : g->stage.gpu + off);
        chan_mthd(c, SUB, NVC0B5_PITCH_IN, 4, (NvU32)p[i].pitch, (NvU32)row, (NvU32)p[i].width, (NvU32)p[i].height);
        chan_mthd(c, SUB, NVC0B5_SET_SRC_BLOCK_SIZE, 6, DRF_DEF(C0B5, _SET_SRC_BLOCK_SIZE, _WIDTH, _ONE_GOB) |
                  DRF_DEF(C0B5, _SET_SRC_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) | DRF_DEF(C0B5, _SET_SRC_BLOCK_SIZE, _DEPTH, _ONE_GOB) |
                  DRF_DEF(C0B5, _SET_SRC_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8),
                  (NvU32)p[i].pitch, (NvU32)((p[i].rows + 15) & ~(size_t)15), 1u, 0u,
                  DRF_NUM(C0B5, _SET_SRC_ORIGIN, _X, (NvU32)p[i].x) | DRF_NUM(C0B5, _SET_SRC_ORIGIN, _Y, (NvU32)p[i].y));
        const NvU32 r = i == n - 1 ? release(g) : 0;
        chan_mthd(c, SUB, NVC0B5_LAUNCH_DMA, 1, r | LD(_DATA_TRANSFER_TYPE, _NON_PIPELINED) | LD(_SRC_MEMORY_LAYOUT, _BLOCKLINEAR) |
                  LD(_DST_MEMORY_LAYOUT, _PITCH) | LD(_MULTI_LINE_ENABLE, _TRUE));
        off += row * p[i].height;
    }
    if (run(g)) return -1;
    if (direct) { g->wrote = true; return 0; }
    off = 0;
    for (int i = 0; i < n; i++) {
        const size_t row = (p[i].width + 63) & ~(size_t)63;
        const uint8_t *s = (const uint8_t *)g->stage.cpu + off;
        if (row == p[i].stride) memcpy(p[i].dst, s, row * p[i].height - (row - p[i].width));
        else for (size_t y = 0; y < p[i].height; y++) memcpy(p[i].dst + y * p[i].stride, s + y * row, p[i].width);
        off += row * p[i].height;
    }
    return 0;
}

int gpucopy_tile(GpuCopy *g, const GpuTile *p, int n)
{
    Chan *c = &g->chan;
    chan_rewind(c);
    for (int i = 0; i < n; i++) {
        addr(c, p[i].src, p[i].dst);
        chan_mthd(c, SUB, NVC0B5_PITCH_IN, 4, (NvU32)p[i].stride, (NvU32)p[i].pitch, (NvU32)p[i].width, (NvU32)p[i].height);
        chan_mthd(c, SUB, NVC0B5_SET_DST_BLOCK_SIZE, 6, DRF_DEF(C0B5, _SET_DST_BLOCK_SIZE, _WIDTH, _ONE_GOB) |
                  DRF_DEF(C0B5, _SET_DST_BLOCK_SIZE, _HEIGHT, _TWO_GOBS) | DRF_DEF(C0B5, _SET_DST_BLOCK_SIZE, _DEPTH, _ONE_GOB) |
                  DRF_DEF(C0B5, _SET_DST_BLOCK_SIZE, _GOB_HEIGHT, _GOB_HEIGHT_FERMI_8),
                  (NvU32)p[i].pitch, (NvU32)((p[i].rows + 15) & ~(size_t)15), 1u, 0u, 0u);
        const NvU32 r = i == n - 1 ? release(g) : 0;
        chan_mthd(c, SUB, NVC0B5_LAUNCH_DMA, 1, r | LD(_DATA_TRANSFER_TYPE, _NON_PIPELINED) | LD(_SRC_MEMORY_LAYOUT, _PITCH) |
                  LD(_DST_MEMORY_LAYOUT, _BLOCKLINEAR) | LD(_MULTI_LINE_ENABLE, _TRUE));
    }
    return run(g);
}
