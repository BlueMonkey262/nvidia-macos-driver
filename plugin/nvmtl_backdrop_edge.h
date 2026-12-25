// nvmtl_backdrop_edge.h: the bright lines in the Dock's glass.
// WindowServer redraws only a changed patch of the desktop, starting with the background. For glass it then reads that background
// into a smaller texture (1/2 or 1/4) it keeps between frames, and rounds the patch outwards to whole small pixels. On a display
// without Retina scaling a patch may start at an odd pixel (background drawn from x 839, read from x 838): the extra column still
// holds the finished glass of the frame before, and the blur spreads it into the new patch as a bright line.
// So such a read is cut back to the small pixels that lie wholly in what was redrawn. The left-out ones keep the background they had.
#pragma once
#include <stdint.h>
#include <string.h>

enum { NVMTL_RD_MAX = 24 };
typedef struct { uint32_t n; uint64_t cb; int32_t r[NVMTL_RD_MAX][4]; } nvmtl_redrawn;   // x0 y0 x1 y1, from the top left

// A background draw limited to a rectangle, in the command buffer numbered cb. A draw over the whole target makes the list start again.
static inline void nvmtl_redrawn_add(nvmtl_redrawn *d, uint64_t cb, int whole, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    if (whole || d->cb != cb) { d->n = 0; d->cb = cb; }
    if (whole || !w || !h || d->n > NVMTL_RD_MAX) return;
    if (d->n == NVMTL_RD_MAX) { d->n++; return; }                // too many to be sure: leave every read of this frame alone
    int32_t *r = d->r[d->n++]; r[0] = (int32_t)x; r[1] = (int32_t)y; r[2] = (int32_t)(x + w); r[3] = (int32_t)(y + h);
}

// The read edge at `at` (dir +1: the low edge, -1: the high edge) on the given axis, for the span lo..hi of the other one.
// Returns how far inside it the redrawn part starts, when that is less than one small pixel; 0 = leave it.
static inline int nvmtl_edge_gap(const nvmtl_redrawn *d, int axis, int at, int dir, int scale, int lo, int hi)
{
    int gap = 0;
    for (uint32_t i = 0; i < d->n; i++) {
        const int32_t *r = d->r[i];
        const int o0 = r[axis ? 0 : 1] > lo ? r[axis ? 0 : 1] : lo, o1 = r[(axis ? 0 : 1) + 2] < hi ? r[(axis ? 0 : 1) + 2] : hi;
        if ((o1 - o0) * 2 < hi - lo) continue;                   // beside the edge only for a small part of it
        const int a = r[axis], b = r[axis + 2];
        if (dir > 0 ? a <= at && b > at : b >= at && a < at) return 0;   // something was drawn on the edge itself
        const int g = dir > 0 ? a - at : at - b;
        if (g > 0 && g < scale && (!gap || g < gap)) gap = g;
    }
    return gap;
}

// v: the draw's vertices as WindowServer lays them out (12 floats: position 4, texture coordinates in pixels 2, 6 more), 4 per
// quad, quads of them; m: its 4x4 matrix. Source pixels count from the bottom. sc: the draw's scissor in the small target.
// Returns 1 with a smaller sc when an edge has to go, 0 when the draw is anything else or needs no change.
static inline int nvmtl_backdrop_trim(const nvmtl_redrawn *d, uint64_t cb, const float *v, uint32_t quads, const float *m,
                                      float vw, uint32_t srcH, uint32_t sc[4])
{
    if (!d->n || d->n > NVMTL_RD_MAX || d->cb != cb || !quads) return 0;
    const float *a = v, *c = v + 24;                             // opposite corners of the first quad
    const float dw = c[0] - a[0], dh = c[1] - a[1], sw = c[4] - a[4], sh = c[5] - a[5];
    if (!(dw >= 1) || !(dh >= 1) || a[3] != 1 || c[3] != 1 || m[1] || m[4] || m[3] || m[7] || m[15] != 1 || !(m[0] > 0) || !m[5]) return 0;
    const int s = (int)(sw / dw + .5f);
    if ((s != 2 && s != 4 && s != 8) || sw != dw * s || sh != dh * s) return 0;
    if (a[4] != a[0] * s || a[5] != a[1] * s) return 0;
    const int x0 = (int)a[4], x1 = (int)c[4], yb = (int)a[5], yt = (int)c[5];
    for (uint32_t q = 1; q < quads; q++) for (int k = 0; k < 4; k++) {   // the other quads only extend the first one's edges
        const float x = v[(q * 4 + (uint32_t)k) * 12]; if (x < a[0] - 1 || x > c[0] + 1) return 0; }
    const int y0 = (int)srcH - yt, y1 = (int)srcH - yb;
    const int L = nvmtl_edge_gap(d, 0, x0, 1, s, y0, y1), R = nvmtl_edge_gap(d, 0, x1, -1, s, y0, y1);
    if (!L && !R) return 0;
    // the first and last small pixel that stay, in the target
    const float px0 = ((m[0] * (a[0] + (L ? 1 : 0)) + m[12]) + 1) * .5f * vw, px1 = ((m[0] * (c[0] - (R ? 1 : 0)) + m[12]) + 1) * .5f * vw;
    const int t0 = (int)(px0 + .5f), t1 = (int)(px1 + .5f);
    if (px0 - t0 > .02f || t0 - px0 > .02f || px1 - t1 > .02f || t1 - px1 > .02f || t1 <= t0 || t1 <= 0) return 0;
    int s0 = (int)sc[0], s1 = (int)(sc[0] + sc[2]);
    if (L && t0 > s0) s0 = t0;
    if (R && t1 < s1) s1 = t1;
    if (s1 <= s0 || (s0 == (int)sc[0] && s1 == (int)(sc[0] + sc[2]))) return 0;
    sc[0] = (uint32_t)s0; sc[2] = (uint32_t)(s1 - s0);
    return 1;
}
