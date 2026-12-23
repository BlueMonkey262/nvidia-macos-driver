/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * What programs say about the surfaces they draw: "my GPU work into it is under way", "it has finished", and "its VRAM copy
 * is the newest, at this seed". WindowServer asks for that for every window it draws. It used to be kept in the surface's
 * own values, and one read there after any change fetches and decodes all values of the surface: about 0.15 ms for every
 * frame of every program, a tenth of WindowServer's time with nine animated windows. Here it is one short call.
 * Plain C with no kernel headers: NVAccel keeps the table, the plugin packs the words. The plugin is built from its own folder
 * alone, so this file is there and in kexts/NVRM; tools/test_app_surf.c tests it and that the two are the same.
 */
#pragma once
#include <stdint.h>

/* The request travels as the plane of NVRM_ESC_SURF_DIRTY with both of its flag bits set. An older accelerator takes surface 0
 * with these bits for its own probe and answers without NVAS_ANSWER, so the plugin keeps the surface's values there. */
#define NVAS_REQUEST   0xC0000000u
#define NVAS_ANSWER    0x40000000u     /* bits 31:30 = 01; every error has bit 31 set, or neither */
enum { NVAS_QUERY = 0, NVAS_PENDING = 1, NVAS_DONE = 2, NVAS_NEWEST = 3 };        /* bits 29:28 of a request */
enum { NVAS_NONE = 0, NVAS_IS_DONE = 1, NVAS_IS_PENDING = 2, NVAS_OWN = 3 };      /* bits 29:28 of an answer; OWN: the asker drew it */
#define NVAS_HAS_SEED  0x01000000u     /* an answer: bits 23:0 are the seed the VRAM copy was newest at */
#define NVAS_SEED      0x00FFFFFFu

static inline uint32_t nvas_request(uint32_t op, uint32_t plane, uint32_t seed) { return NVAS_REQUEST | op << 28 | (plane & 15u) << 24 | (seed & NVAS_SEED); }
static inline int nvas_is_request(uint32_t p) { return (p & NVAS_REQUEST) == NVAS_REQUEST; }
static inline int nvas_is_answer(uint32_t a) { return (a & NVAS_REQUEST) == NVAS_ANSWER; }
static inline uint32_t nvas_state(uint32_t a) { return a >> 28 & 3u; }
static inline int nvas_newest_at(uint32_t a, uint32_t seed) { return nvas_is_answer(a) && (a & NVAS_HAS_SEED) && (a & NVAS_SEED) == (seed & NVAS_SEED); }

#define NVAS_SETS 256u
#define NVAS_WAYS 4u
#define NVAS_STALE_NS 100000000ull      /* a program that died while drawing holds nobody up for longer */

struct nvas_entry { uint32_t id, seed; int32_t pid; uint8_t plane, pending, drawn, has_seed; uint64_t stamp; };
struct nvas_table { struct nvas_entry e[NVAS_SETS][NVAS_WAYS]; };

static inline struct nvas_entry *nvas_find(struct nvas_table *t, uint32_t id, uint32_t plane, int make, uint64_t now)
{
    struct nvas_entry *s = t->e[(id * 5u + plane) % NVAS_SETS], *pick = 0;
    uint32_t i;
    for (i = 0; i < NVAS_WAYS; i++) if (s[i].id == id && s[i].plane == plane) return &s[i];
    if (!make) return 0;
    for (i = 0; i < NVAS_WAYS; i++) {               /* a free one, else the oldest; one that is being drawn only when all are */
        const int busy = s[i].id && s[i].pending && now - s[i].stamp <= NVAS_STALE_NS;
        const int pickBusy = pick && pick->id && pick->pending && now - pick->stamp <= NVAS_STALE_NS;
        if (!pick || (pick->id && (!s[i].id || (busy < pickBusy) || (busy == pickBusy && s[i].stamp < pick->stamp)))) pick = &s[i];
    }
    pick->id = id; pick->plane = (uint8_t)plane; pick->pid = 0; pick->seed = 0; pick->pending = pick->drawn = pick->has_seed = 0; pick->stamp = now;
    return pick;
}

/* one request; the caller holds the table's lock and has checked that a program that changes something holds the surface */
static inline uint32_t nvas_do(struct nvas_table *t, uint32_t id, uint32_t request, int32_t pid, uint64_t now)
{
    const uint32_t op = request >> 28 & 3u, plane = request >> 24 & 15u;
    struct nvas_entry *e;
    uint32_t a = NVAS_ANSWER;
    if (!id) return a;                               /* the probe */
    e = nvas_find(t, id, plane, op != NVAS_QUERY && op != NVAS_DONE, now);
    if (!e) return a;
    if (op == NVAS_PENDING) { e->pid = pid; e->pending = e->drawn = 1; e->stamp = now; }
    else if (op == NVAS_DONE) { if (e->pid == pid) { e->pending = 0; e->stamp = now; } }     /* an older drawer's end is not the newer one's */
    else if (op == NVAS_NEWEST) { e->seed = request & NVAS_SEED; e->has_seed = 1; if (!e->pending) e->stamp = now; }
    else {
        if (e->drawn) a |= (uint32_t)(e->pid == pid ? NVAS_OWN : e->pending && now - e->stamp <= NVAS_STALE_NS ? NVAS_IS_PENDING : NVAS_IS_DONE) << 28;
        if (e->has_seed) a |= NVAS_HAS_SEED | e->seed;
    }
    return a;
}
