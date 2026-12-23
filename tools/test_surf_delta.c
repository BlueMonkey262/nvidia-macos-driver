/* cc -Wall -Wextra -Werror -O2 -o /tmp/t tools/test_surf_delta.c && /tmp/t : applying the runs always gives the new picture */
#include "../kexts/NVRM/nvrm_surf_delta.h"
#include <stdio.h>
#include <stdlib.h>
int main(void)
{
    enum { N = 8294400 }; int fails = 0, full = 0;
    uint8_t *vram = malloc(N), *kept = malloc(N), *now = malloc(N); struct nvsd_run run[NVSD_RUNS];
    srand(1); for (int i = 0; i < N; i++) vram[i] = (uint8_t)rand();
    memcpy(kept, vram, N); memcpy(now, vram, N);
    for (int t = 0; t < 400; t++) {
        const int kind = t % 5;
        if (kind == 1) now[rand() % N] ^= 1;                                         /* one bit */
        if (kind == 2) { int x = rand() % 1880, y = rand() % 1040; for (int r = 0; r < 40; r++) memset(now + (y + r) * 7680 + x * 4, rand(), 160); }   /* a pointer */
        if (kind == 3) now[N - 1] ^= 0x80;                                           /* the last byte */
        if (kind == 4 && t % 20 == 4) for (int i = 0; i < N; i += 4096) now[i] ^= 3;    /* everything */
        const int n = nvsd_take(kept, now, N, run);
        if (n < 0) { if (kind != 4) fails++;   /* small changes never send everything */
            full++; memcpy(vram, now, N); memcpy(kept, now, N); continue; }
        for (int i = 0; i < n; i++) { if (run[i].off % NVSD_PAGE || run[i].off + run[i].len > N || !run[i].len) fails++; memcpy(vram + run[i].off, kept + run[i].off, run[i].len); }
        if (memcmp(vram, now, N) || memcmp(kept, now, N)) fails++;
        if (kind == 0 && n) fails++;
    }
    /* an odd length */
    memcpy(kept, vram, N); memcpy(now, vram, N); now[5000] ^= 1; int n = nvsd_take(kept, now, 5001, run); if (n != 1 || run[0].off != 4096 || run[0].len != 905) fails++;
    printf("%d failed (%d went whole)\n", fails, full); return fails || !full;
}
