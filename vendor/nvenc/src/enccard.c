// enccard.c: pictures that never leave video memory (Pascal through NVRMLegacy, and Volta). The Metal plugin draws a two-plane video surface
// in video memory that every process holding the surface can share. Read back for the CPU and uploaded for the engine, a 1080p
// picture crosses the bus twice, which took a third of a frame at 120 Hz on a card in a 4-lane slot.
#include "enc.h"
#include "gpucopy.h"
#include <IOSurface/IOSurface.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CARD_SURFACES = 16 };
struct EncCard {
    GpuCopy copy; bool refused;
    RmMem in[ENC_MAX_DEPTH];                                                  // NVENC's layout, one per frame in flight
    struct { IOSurfaceRef surf; NvU64 src; RmMem mem; NvU32 used; } s[CARD_SURFACES];
    NvU32 clock;
};

// The plugin's mark on the surface (NVMTLDevice.m, nvmtl_vram_tag): the seed at which video memory held the newest pixels.
static bool newest(IOSurfaceRef s)
{
    struct { uint32_t magic, seed, gen; } t = { 0, 0, 0 };
    CFTypeRef v = IOSurfaceCopyValue(s, CFSTR("NVMTLVramAt:p0"));
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength(v) == (CFIndex)sizeof t) memcpy(&t, CFDataGetBytePtr(v), sizeof t);
    if (v) CFRelease(v);
    return t.magic == 0x564d5634u && t.seed == IOSurfaceGetSeed(s);
}

static bool card_takes_it(const Enc *e) { return e->rm.legacy || rm_class((Rm *)&e->rm, RM_CLS_NVENC) == 0xc3b7; }

bool enc_surface_ready(const Enc *e, IOSurfaceRef s)
{
    if (!s || !card_takes_it(e) || e->bps != 1 || e->cfg.chroma444 || e->cfg.aq || (e->card && e->card->refused)) return false;
    const OSType f = IOSurfaceGetPixelFormat(s);
    if ((f != '420v' && f != '420f') || IOSurfaceGetPlaneCount(s) != 2) return false;
    if (IOSurfaceGetWidth(s) < (size_t)e->cfg.width || IOSurfaceGetHeight(s) < (size_t)e->cfg.height) return false;
    return newest(s);
}

static void drop(Enc *e, int i)
{
    struct EncCard *c = e->card;
    if (!c->s[i].surf) return;
    rm_mem_free(&e->rm, &c->s[i].mem); CFRelease(c->s[i].surf);
    memset(&c->s[i], 0, sizeof c->s[i]);
}

void enc_card_close(Enc *e)
{
    struct EncCard *c = e->card;
    if (!c) return;
    for (int i = 0; i < CARD_SURFACES; i++) drop(e, i);
    for (int d = 0; d < ENC_MAX_DEPTH; d++) if (c->in[d].hPhys) rm_mem_free(&e->rm, &c->in[d]);
    gpucopy_close(&c->copy);
    free(c); e->card = NULL; e->extInput = 0;
}

static int card_open(Enc *e)
{
    const char *k = getenv("NVENC_SURFACE_VRAM");
    if (!(e->card = calloc(1, sizeof *e->card))) return -1;
    if (k && k[0] == '0') { e->card->refused = true; return -1; }
    // Engine 0: on a Tesla P100 with a busy desktop a 1080p picture took 0.2 ms there, 1.0 on engine 2 and 2.8 on engine 1,
    // where it waits behind other copies.
    if (gpucopy_open(&e->card->copy, &e->rm, 0x1000, 0)) { e->card->refused = true; return -1; }
    for (int d = 0; d < e->cfg.depth; d++)
        if (rm_mem_alloc_tiled(&e->rm, &e->card->in[d], e->lumaSz + e->chromaSz + (64 << 10)) || gpucopy_clear(&e->card->copy, &e->card->in[d])) {
            fprintf(stderr, "enc: no video memory for pictures on the card\n"); e->card->refused = true; return -1; }
    return 0;
}

int enc_load_surface(Enc *e, IOSurfaceRef s)
{
    if (!enc_surface_ready(e, s) || (!e->card && card_open(e))) return -1;
    struct EncCard *c = e->card;
    const uint32_t seed = IOSurfaceGetSeed(s);
    int at = -1, lru = 0;
    for (int i = 0; i < CARD_SURFACES; i++) {
        if (c->s[i].surf == s) { at = i; break; }
        if (!c->s[i].surf ? c->s[lru].surf != NULL : c->s[lru].surf && c->s[i].used < c->s[lru].used) lru = i;
    }
    // Asked for every picture: the kernel may have moved the surface to other memory since.
    RmMem m; NvU64 src = 0;
    const NvU64 have = at >= 0 ? c->s[at].src : 0;
    const NV_STATUS st = rm_mem_surface(&e->rm, &m, IOSurfaceGetID(s), IOSurfaceGetAllocSize(s), have, &src, true);
    if (st) { static int said; if (said++ < 4) fprintf(stderr, "enc: surface %u stays on the slow path (0x%x)\n", IOSurfaceGetID(s), st); return -1; }
    if (!have || src != have) {
        if (at < 0) at = lru;
        drop(e, at);
        CFRetain(s); c->s[at].surf = s; c->s[at].src = src; c->s[at].mem = m;
    }
    c->s[at].used = ++c->clock;
    const uintptr_t base = (uintptr_t)IOSurfaceGetBaseAddress(s);
    const NvU64 from = c->s[at].mem.gpu; RmMem *in = &c->in[e->seq % (NvU32)e->cfg.depth];
    const GpuTile p[2] = {
        { from + ((uintptr_t)IOSurfaceGetBaseAddressOfPlane(s, 0) - base), IOSurfaceGetBytesPerRowOfPlane(s, 0), (size_t)e->cfg.width, (size_t)e->cfg.height, in->gpu, e->pitch, (size_t)e->cfg.height },
        { from + ((uintptr_t)IOSurfaceGetBaseAddressOfPlane(s, 1) - base), IOSurfaceGetBytesPerRowOfPlane(s, 1), ((size_t)e->cfg.width + 1) & ~(size_t)1, ((size_t)e->cfg.height + 1) / 2,
          in->gpu + e->lumaSz, e->pitch, ((size_t)e->cfg.height + 1) / 2 } };
    if (gpucopy_tile(&c->copy, p, 2)) { c->refused = true; return -1; }
    if (IOSurfaceGetSeed(s) != seed) return -1;                              // somebody wrote it meanwhile
    e->extInput = in->gpu;
    return 0;
}
