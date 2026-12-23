/*
 * NullMoth NVIDIA driver for macOS
 * Copyright (c) 2026 NullMoth Systems.
 * SPDX-License-Identifier: GPL-3.0-only
 */

/*
 * The pointer of a screen that has no pointer plane. Without one macOS draws the pointer into the picture, and every mouse
 * move costs WindowServer a whole pass (5.8 ms of processor time each on a virtual machine). Here the pointer is
 * laid over the finished picture: the pixels under it are kept, and put back before it moves or a new picture is copied.
 * Plain C with no kernel headers, so tools/test_nm_cursor.c runs the same code on the host.
 */
#ifndef NM_CURSOR_H
#define NM_CURSOR_H
#include <stdint.h>

#define NMCUR_DIM 128u    /* the largest pointer image, in pixels each way */

struct nmcur {
    uint32_t w, h;                              /* image size, 0 when there is none */
    uint32_t img[NMCUR_DIM * NMCUR_DIM];        /* straight-alpha ARGB, w pixels a row */
    uint32_t under[NMCUR_DIM * NMCUR_DIM];      /* the screen's pixels under the drawn pointer, dw pixels a row */
    uint32_t dx, dy, dw, dh;                    /* what is drawn now; dw is 0 when nothing is */
};

static inline uint32_t nmcur_mix(uint32_t under, uint32_t over)
{
    const uint32_t a = over >> 24;
    uint32_t out = 0, s;
    if (a == 255) return over & 0xFFFFFFu;
    if (!a) return under;
    for (s = 0; s < 24; s += 8) out |= ((((over >> s) & 255) * a + ((under >> s) & 255) * (255 - a) + 127) / 255) << s;
    return out;
}

/* puts the kept pixels back; the screen is then the picture alone */
static inline void nmcur_erase(struct nmcur *c, volatile uint32_t *fb, uint32_t pitch_px)
{
    uint32_t x, y;
    for (y = 0; y < c->dh; y++) for (x = 0; x < c->dw; x++)
        fb[(uint64_t)(c->dy + y) * pitch_px + c->dx + x] = c->under[y * c->dw + x];
    c->dw = c->dh = 0;
}

/* draws the image with its upper left corner at (px, py), which may lie outside the screen; nothing may be drawn before */
static inline void nmcur_draw(struct nmcur *c, volatile uint32_t *fb, uint32_t pitch_px, uint32_t sw, uint32_t sh, int32_t px, int32_t py)
{
    const int64_t x0 = px < 0 ? 0 : px, y0 = py < 0 ? 0 : py;
    int64_t x1 = (int64_t)px + c->w, y1 = (int64_t)py + c->h;
    uint32_t x, y;
    c->dw = c->dh = 0;
    if (x1 > sw) x1 = sw;
    if (y1 > sh) y1 = sh;
    if (x0 >= x1 || y0 >= y1) return;
    c->dx = (uint32_t)x0; c->dy = (uint32_t)y0; c->dw = (uint32_t)(x1 - x0); c->dh = (uint32_t)(y1 - y0);
    for (y = 0; y < c->dh; y++) for (x = 0; x < c->dw; x++) {
        const uint64_t at = (uint64_t)(c->dy + y) * pitch_px + c->dx + x;
        const uint32_t o = c->img[((uint32_t)(y0 - py) + y) * c->w + (uint32_t)(x0 - px) + x], u = fb[at];
        c->under[y * c->dw + x] = u;
        if (o >> 24) fb[at] = nmcur_mix(u, o);
    }
}
#endif
