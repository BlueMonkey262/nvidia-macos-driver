/* cc -O2 -pthread -o test_host_diff tools/test_host_diff.c && ./test_host_diff */
#include "../plugin/nvmtl_host_diff.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#define N (3 * 4096 + 5)
static uint32_t seed = 7; static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }

/* the old way, to show that the test catches it */
static int whole; static size_t in(nvmtl_host_diff *d, void *g, const void *h, size_t n) { if (whole) { memcpy(g, h, n); return n; } return nvmtl_host_diff_in(d, g, h, n); }
static size_t out(nvmtl_host_diff *d, const void *g, void *h, size_t n) { if (whole) { memcpy(h, g, n); return n; } return nvmtl_host_diff_out(d, g, h, n); }

/* Submissions that overlap: each owns random bytes, some that the app fills before it and some that the GPU fills during it. */
static int overlap(void)
{
    static uint8_t host[N], gpu[N], app[N], want[N], owner[N]; nvmtl_host_diff d = { 0 }; int wrong = 0;
    for (int i = 0; i < N; i++) host[i] = want[i] = app[i] = (uint8_t)rnd();
    in(&d, gpu, host, N);
    for (int round = 0; round < 4000; round++) {
        /* 0 free, 1/2 written by the app for submission A/B, 3/4 written by the GPU in A/B */
        const int at = rnd() % N, len = 1 + rnd() % 200;
        memset(owner, 0, N); for (int i = at; i < at + len && i < N; i++) owner[i] = rnd() % 5;
        #define APP(k) for (int i = at; i < at + len && i < N; i++) if (owner[i] == k) host[i] = want[i] = (uint8_t)rnd();
        #define GPU(k) for (int i = at; i < at + len && i < N; i++) if (owner[i] == k) gpu[i] = want[i] = (uint8_t)rnd();
        #define SEES(k) for (int i = at; i < at + len && i < N; i++) if (owner[i] == k && gpu[i] != want[i]) wrong++;
        APP(1) in(&d, gpu, host, N);            /* A goes to the GPU */
        GPU(3)                                   /* A has written some of its results */
        APP(2) in(&d, gpu, host, N);            /* B is submitted while A runs */
        SEES(1) SEES(2) GPU(4)
        out(&d, gpu, host, N);                   /* A ends */
        APP(1) out(&d, gpu, host, N);           /* the app writes on while B ends */
        if (memcmp(host, want, N)) { wrong++; memcpy(host, want, N); if (whole) memcpy(gpu, want, N); }
    }
    nvmtl_host_diff_drop(&d); return wrong;
}
static uint8_t H[1 << 16], G[1 << 16]; static nvmtl_host_diff D; static atomic_int stop; static int lost;
static void *gpuside(void *a) { (void)a; uint8_t v = 0;     /* odd bytes belong to the GPU */
    while (!atomic_load(&stop)) { v++; for (int i = 1; i < (int)sizeof G; i += 2) ((volatile uint8_t *)G)[i] = v; out(&D, G, H, sizeof G); for (int i = 1; i < (int)sizeof H; i += 2) if (((volatile uint8_t *)H)[i] != v) lost++; } return NULL; }
static int threads(void)
{
    memset(&D, 0, sizeof D); memset(H, 0, sizeof H); memset(G, 0, sizeof G); lost = 0; atomic_store(&stop, 0); in(&D, G, H, sizeof H);
    pthread_t t; pthread_create(&t, NULL, gpuside, NULL); int wrong = 0; uint8_t v = 0;
    for (int r = 0; r < 3000; r++) { v++; for (int i = 0; i < (int)sizeof H; i += 2) ((volatile uint8_t *)H)[i] = v; in(&D, G, H, sizeof H); for (int i = 0; i < (int)sizeof G; i += 2) if (((volatile uint8_t *)G)[i] != v) wrong++; }
    atomic_store(&stop, 1); pthread_join(t, NULL); if (!whole) nvmtl_host_diff_drop(&D); return wrong + lost;
}
int main(void)
{
    static uint8_t h[N], g[N]; nvmtl_host_diff d = { 0 };
    memset(h, 5, N); assert(nvmtl_host_diff_in(&d, g, h, N) == N && !memcmp(h, g, N));
    assert(nvmtl_host_diff_in(&d, g, h, N) == 0 && nvmtl_host_diff_out(&d, g, h, N) == 0);
    h[N - 1] = 9; assert(nvmtl_host_diff_in(&d, g, h, N) == 1 && g[N - 1] == 9);
    g[4096] = 3; h[4097] = 4; assert(nvmtl_host_diff_out(&d, g, h, N) == 1 && h[4096] == 3 && h[4097] == 4);
    assert(nvmtl_host_diff_in(&d, g, h, N) == 1 && g[4097] == 4); nvmtl_host_diff_drop(&d);
    const int a = overlap(), b = threads(); whole = 1; const int c = overlap(), e = threads();
    printf("changed bytes only: %d wrong overlapping, %d wrong with two threads; whole copies: %d and %d\n", a, b, c, e);
    assert(!a && !b && c && e); puts("PASS"); return 0;
}
