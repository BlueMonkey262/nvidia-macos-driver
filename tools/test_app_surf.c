/* The table of surfaces programs draw (kexts/NVRM/nvrm_app_surf.h). Run it from the top of the tree. */
#include <stdio.h>
#include <string.h>
#include "../kexts/NVRM/nvrm_app_surf.h"
static int bad;
static struct nvas_table t;
static void ok(const char *what, int is) { printf("%s %s\n", is ? "ok  " : "FAIL", what); bad += !is; }
static uint32_t ask(uint32_t id, uint32_t op, uint32_t plane, uint32_t seed, int pid, uint64_t now) { return nvas_do(&t, id, nvas_request(op, plane, seed), pid, now); }
static uint32_t state(uint32_t id, int pid, uint64_t now) { return nvas_state(ask(id, NVAS_QUERY, 0, 0, pid, now)); }
static int same(const char *a, const char *b)
{
    FILE *x = fopen(a, "r"), *y = fopen(b, "r"); int c = 0, d = 0;
    if (x && y) do { c = fgetc(x); d = fgetc(y); } while (c == d && c != EOF);
    return x && y && c == d;
}
int main(void)
{
    const uint32_t errors[] = { 0, 0x80000001u, 0x80000002u, 0x80000007u, 0x1Au, 0x65u, 0xFFFFFFFFu }; unsigned i; int none = 1;
    for (i = 0; i < sizeof errors / sizeof *errors; i++) none &= !nvas_is_answer(errors[i]);
    ok("the plugin's copy of the header is the driver's", same("kexts/NVRM/nvrm_app_surf.h", "plugin/nvrm_app_surf.h"));
    ok("no error and no older accelerator's answer looks like an answer", none);
    ok("the probe is answered", nvas_is_answer(ask(0, NVAS_QUERY, 0, 0, 1, 1)) && nvas_state(ask(0, NVAS_PENDING, 0, 0, 1, 1)) == NVAS_NONE);
    ok("a request keeps its three parts", nvas_is_request(nvas_request(NVAS_NEWEST, 15, 0xFFFFFFFFu)) && nvas_request(NVAS_NEWEST, 15, 0xABCDEF) == 0xFFABCDEFu);
    ok("an unknown surface", state(7, 1, 10) == NVAS_NONE);
    ask(7, NVAS_PENDING, 0, 0, 5, 10);
    ok("being drawn: seen by others, not a reason to wait for the one that draws", state(7, 1, 20) == NVAS_IS_PENDING && state(7, 5, 20) == NVAS_OWN);
    ok("the other plane is another matter", nvas_state(ask(7, NVAS_QUERY, 1, 0, 1, 20)) == NVAS_NONE);
    ask(7, NVAS_DONE, 0, 0, 6, 30);
    ok("a stranger cannot end it", state(7, 1, 40) == NVAS_IS_PENDING);
    ask(7, NVAS_DONE, 0, 0, 5, 50);
    ok("finished", state(7, 1, 60) == NVAS_IS_DONE);
    ask(7, NVAS_PENDING, 0, 0, 5, 1000);
    ok("a program that died while drawing holds nobody for more than 100 ms", state(7, 1, 1000 + NVAS_STALE_NS) == NVAS_IS_PENDING && state(7, 1, 1001 + NVAS_STALE_NS) == NVAS_IS_DONE);
    ok("no seed yet", !nvas_newest_at(ask(7, NVAS_QUERY, 0, 0, 1, 1100), 0));
    ask(7, NVAS_NEWEST, 0, 0x12345678u, 5, 1200);
    { const uint32_t a = ask(7, NVAS_QUERY, 0, 0, 1, 1300); ok("newest at its seed and no other, still being drawn", nvas_newest_at(a, 0x12345678u) && !nvas_newest_at(a, 0x12345679u) && nvas_state(a) == NVAS_IS_PENDING); }
    memset(&t, 0, sizeof t); ask(9, NVAS_NEWEST, 0, 3, 5, 1);
    ok("a seed alone does not make a surface somebody's drawing", state(9, 1, 2) == NVAS_NONE && nvas_newest_at(ask(9, NVAS_QUERY, 0, 0, 1, 2), 3));
    memset(&t, 0, sizeof t); ask(1, NVAS_PENDING, 0, 0, 5, 100);
    for (i = 1; i < 200; i++) { ask(1 + i * NVAS_SETS, NVAS_PENDING, 0, 0, 6, 100 + i); ask(1 + i * NVAS_SETS, NVAS_DONE, 0, 0, 6, 100 + i); }
    ok("many finished surfaces in one set do not push out one that is being drawn", state(1, 1, 400) == NVAS_IS_PENDING);
    ok("ending an unknown one makes no entry", (ask(5, NVAS_DONE, 0, 0, 5, 1), !nvas_find(&t, 5, 0, 0, 1)));
    printf("%s\n", bad ? "FAILED" : "PASS"); return bad != 0;
}
