/*
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */
// The RM objects one connection owns: client, handle, parent and class. A hash table that grows, because an app holds
// two or three objects per texture and a desktop thousands of textures. Plain C++ without the kernel, so
// tools/test_nvrml_objs.py runs it on the host; the includer supplies nvrml_objs_alloc (zeroed) and nvrml_objs_free.
#pragma once
#include <stdint.h>

struct NvrmlObj { uint32_t client, h, parent, cls : 24, engine : 7, kids : 1; };   // engine: a channel's, from its bind; kids: something was allocated below it; h 0 = empty slot

class NvrmlObjs {
    enum { kFirst = 256, kMost = 1u << 20 };
    NvrmlObj *t = nullptr;
    uint32_t cap = 0, used = 0;
    static uint32_t mix(uint32_t c, uint32_t h) { uint32_t x = h * 0x9e3779b1u ^ c * 0x85ebca6bu; return x ^ x >> 15; }
    void put(const NvrmlObj &o) { uint32_t i = mix(o.client, o.h) & (cap - 1); while (t[i].h) i = (i + 1) & (cap - 1); t[i] = o; used++; }
    // takes slot i out and moves later entries of the same run up, so a search never stops at a hole
    void take(uint32_t i) {
        used--;
        for (uint32_t j = i;;) {
            j = (j + 1) & (cap - 1);
            if (!t[j].h) break;
            const uint32_t want = mix(t[j].client, t[j].h) & (cap - 1);
            if (((j - want) & (cap - 1)) >= ((j - i) & (cap - 1))) { t[i] = t[j]; i = j; }
        }
        t[i] = NvrmlObj{};
    }
public:
    uint32_t count() const { return used; }
    NvrmlObj *find(uint32_t c, uint32_t h) const {
        if (!cap || !h) return nullptr;
        for (uint32_t i = mix(c, h) & (cap - 1); t[i].h; i = (i + 1) & (cap - 1)) if (t[i].h == h && t[i].client == c) return &t[i];
        return nullptr;
    }
    // Is there an object directly below h whose class ends in `low` (NVIDIA's engine classes: b0 decoder, b7 encoder)?
    bool below(uint32_t c, uint32_t h, uint8_t low) const {
        for (uint32_t i = 0; h && i < cap; i++) if (t[i].h && t[i].client == c && t[i].parent == h && (t[i].cls & 0xff) == low) return true;
        return false;
    }
    // The channel of client c's nth object whose class ends in `low`, 0 when there are no more.
    uint32_t above(uint32_t c, uint8_t low, uint32_t nth) const {
        for (uint32_t i = 0; i < cap; i++) if (t[i].h && t[i].client == c && (t[i].cls & 0xff) == low && !nth--) return t[i].parent;
        return 0;
    }
    // Client c's next object from slot i on whose class matches under `mask`; i moves past it. Nothing may be added or taken meanwhile.
    const NvrmlObj *next(uint32_t &i, uint32_t c, uint32_t cls, uint32_t mask) const {
        while (i < cap) { const NvrmlObj &o = t[i++]; if (o.h && o.client == c && (o.cls & mask) == cls) return &o; }
        return nullptr;
    }
    // Makes sure one more object fits: called before the RM creates it, so an object is never left unrecorded.
    bool room() {
        if (cap && used < cap / 4 * 3) return true;
        const uint32_t n = cap ? cap * 2 : kFirst;
        if (n > kMost) return false;
        NvrmlObj *old = t, *fresh = (NvrmlObj *)nvrml_objs_alloc(n * sizeof *t);
        if (!fresh) return false;
        const uint32_t was = cap;
        t = fresh; cap = n; used = 0;
        for (uint32_t i = 0; i < was; i++) if (old[i].h) put(old[i]);
        if (old) nvrml_objs_free(old, was * sizeof *t);
        return true;
    }
    // A handle recorded again (the RM reused it) replaces the old record. room() must have said yes.
    void add(uint32_t c, uint32_t h, uint32_t parent, uint32_t cls) {
        if (!h || !cap) return;
        if (NvrmlObj *p = find(c, parent)) p->kids = 1;
        if (NvrmlObj *o = find(c, h)) { o->parent = parent; o->cls = cls & 0xffffffu; o->engine = 0; return; }
        put(NvrmlObj{ c, h, parent, cls & 0xffffffu, 0, 0 });
    }
    // Forgets h and everything below it (h 0: the whole client), so no stale child can make a later free of a reused
    // handle look narrow.
    void drop(uint32_t c, uint32_t h) {
        if (!cap) return;
        if (h) if (NvrmlObj *o = find(c, h)) if (!o->kids) { take((uint32_t)(o - t)); return; }
        // Mark by class value 0x7fffffff: an object goes when its parent goes. One round per level of the tree.
        enum { kGone = 0xffffff };
        bool more = false;
        for (uint32_t i = 0; i < cap; i++) if (t[i].h && t[i].client == c && (!h || t[i].h == h || t[i].parent == h)) { t[i].cls = kGone; more = true; }
        while (h && more) {
            more = false;
            for (uint32_t i = 0; i < cap; i++) {
                if (!t[i].h || t[i].client != c || t[i].cls == kGone) continue;
                const NvrmlObj *p = find(c, t[i].parent);
                if (p && p->cls == kGone) { t[i].cls = kGone; more = true; }
            }
        }
        // take() may move an entry from the start of the table to its end, hence the second look
        for (bool again = true; again; ) {
            again = false;
            for (uint32_t i = 0; i < cap; i++) while (t[i].h && t[i].cls == kGone) { take(i); again = true; }
        }
    }
    void clear() { if (t) nvrml_objs_free(t, cap * sizeof *t); t = nullptr; cap = used = 0; }
};
