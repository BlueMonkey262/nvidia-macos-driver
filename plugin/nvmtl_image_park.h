/* nvmtl_image_park.h - dropped textures kept for the next one of the same kind.
   The window server makes and drops the same few textures on every redraw. Behind an old RM each of them costs an address
   reservation, a mapping and a free, about half a millisecond and now and then far more.
   A texture is parked with the last submit that can still read it and is handed out only once that submit has finished.
   Pure: no locking, no clock, no Vulkan. The caller holds its own lock and supplies time and submit numbers; what is
   parked is an index into the caller's own array, so tools/test_image_park.c proves every rule on the host. */
#ifndef NVMTL_IMAGE_PARK_H
#define NVMTL_IMAGE_PARK_H
#include <stdint.h>
#include <string.h>
#define NVMTL_IP_SLOTS 48
typedef struct { uint32_t w, h, fmt, bpp, a8, mips, storage, type, layers; } nvmtl_ip_key;   /* what the texture was asked for */
typedef struct { nvmtl_ip_key key; uint64_t bytes, seq, since; int used; } nvmtl_ip_slot;
typedef struct { nvmtl_ip_slot s[NVMTL_IP_SLOTS]; uint64_t bytes; } nvmtl_ip;

/* The slot of a parked texture with exactly this key whose last submit has finished, now free again, or -1. The one that
   finished longest ago goes first. */
static inline int nvmtl_ip_take(nvmtl_ip *p, const nvmtl_ip_key *k, uint64_t finished)
{
    int best = -1;
    for (int i = 0; i < NVMTL_IP_SLOTS; i++) {
        const nvmtl_ip_slot *e = &p->s[i];
        if (e->used && e->seq <= finished && !memcmp(&e->key, k, sizeof *k) && (best < 0 || e->seq < p->s[best].seq)) best = i;
    }
    if (best >= 0) { p->bytes -= p->s[best].bytes; p->s[best].used = 0; }
    return best;
}
/* A free slot for a dropped texture, or -1 when it does not fit under `cap` or every slot is taken: destroy it as before. */
static inline int nvmtl_ip_put(nvmtl_ip *p, const nvmtl_ip_key *k, uint64_t bytes, uint64_t seq, uint64_t now, uint64_t cap)
{
    if (!bytes || bytes > cap || p->bytes > cap - bytes) return -1;
    for (int i = 0; i < NVMTL_IP_SLOTS; i++) {
        nvmtl_ip_slot *e = &p->s[i];
        if (e->used) continue;
        e->key = *k; e->bytes = bytes; e->seq = seq; e->since = now; e->used = 1; p->bytes += bytes;
        return i;
    }
    return -1;
}
/* Frees one slot parked for longer than `age` and returns it (the caller destroys what it held), or -1. */
static inline int nvmtl_ip_expire(nvmtl_ip *p, uint64_t now, uint64_t age)
{
    for (int i = 0; i < NVMTL_IP_SLOTS; i++) {
        nvmtl_ip_slot *e = &p->s[i];
        if (!e->used || now < e->since || now - e->since <= age) continue;
        p->bytes -= e->bytes; e->used = 0;
        return i;
    }
    return -1;
}
#endif
