// The rules of plugin/nvmtl_image_park.h. cc -Iplugin tools/test_image_park.c && ./a.out
#include <stdio.h>
#include <stdlib.h>
#include "nvmtl_image_park.h"
static int bad;
static void ok(int c, const char *s) { printf("%s  %s\n", c ? "ok  " : "FAIL", s); bad += !c; }
int main(void)
{
    static nvmtl_ip p; const nvmtl_ip_key a = { 100, 50, 44, 4, 0, 1, 1, 2, 1 };
    const uint64_t cap = 1000;
    int i = nvmtl_ip_put(&p, &a, 400, 7, 10, cap);
    ok(i >= 0 && p.bytes == 400, "a dropped texture is parked and counted");
    ok(nvmtl_ip_take(&p, &a, 6) < 0, "it is not handed out while its last submit still runs");
    int differs = 1;
    for (unsigned f = 0; f < sizeof a / 4; f++) { nvmtl_ip_key b = a; ((uint32_t *)&b)[f]++; differs &= nvmtl_ip_take(&p, &b, 99) < 0; }
    ok(differs, "a request that differs in any one property does not get it");
    ok(nvmtl_ip_take(&p, &a, 7) == i && p.bytes == 0, "it is handed out once that submit has finished");
    ok(nvmtl_ip_take(&p, &a, 99) < 0, "and only once");
    ok(nvmtl_ip_put(&p, &a, 1001, 1, 0, cap) < 0 && nvmtl_ip_put(&p, &a, 0, 1, 0, cap) < 0, "too large or without memory: refused");
    nvmtl_ip_put(&p, &a, 600, 5, 0, cap);
    ok(nvmtl_ip_put(&p, &a, 401, 1, 0, cap) < 0 && nvmtl_ip_put(&p, &a, 400, 3, 50, cap) >= 0 && p.bytes == cap, "the limit holds for all of them together");
    ok(nvmtl_ip_expire(&p, 100, 100) < 0 && nvmtl_ip_expire(&p, 101, 100) >= 0 && p.bytes == 400 && nvmtl_ip_expire(&p, 101, 100) < 0, "old ones are given up, younger ones stay");
    memset(&p, 0, sizeof p); int n = 0; while (nvmtl_ip_put(&p, &a, 1, (uint64_t)(100 - n), 0, cap) >= 0) n++;
    ok(n == NVMTL_IP_SLOTS, "a full table refuses more");
    i = nvmtl_ip_take(&p, &a, 1000); ok(i == n - 1, "the one that finished longest ago goes first");
    // random use against a plain model: never two owners, never early, the byte count always right
    memset(&p, 0, sizeof p); static int held[NVMTL_IP_SLOTS]; static uint64_t seq[NVMTL_IP_SLOTS]; static uint32_t w[NVMTL_IP_SLOTS]; uint64_t fin = 0, now = 0; int wrong = 0; srand(1);
    for (int k = 0; k < 300000; k++) {
        nvmtl_ip_key q = a; q.w = (uint32_t)(rand() % 5); now++; if (rand() % 3 == 0) fin++;
        if (rand() % 2) { uint64_t s = fin + (uint64_t)(rand() % 4); int r = nvmtl_ip_put(&p, &q, 30, s, now, cap); if (r >= 0) { wrong += held[r]; held[r] = 1; seq[r] = s; w[r] = q.w; } }
        else { int r = nvmtl_ip_take(&p, &q, fin); if (r >= 0) { wrong += !held[r] || seq[r] > fin || w[r] != q.w; held[r] = 0; } }
        if (rand() % 50 == 0) { int r = nvmtl_ip_expire(&p, now, 40); if (r >= 0) { wrong += !held[r]; held[r] = 0; } }
        uint64_t b = 0; for (int j = 0; j < NVMTL_IP_SLOTS; j++) b += held[j] ? 30 : 0; wrong += b != p.bytes || b > cap;
    }
    ok(!wrong, "300000 random steps agree with a plain model");
    return bad != 0;
}
