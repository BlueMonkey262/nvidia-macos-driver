/* cc -I vendor/nvenc/vt tools/test_nvencvt_livepace.c -o /tmp/t && /tmp/t : a stream through an encoder with one loading and one encoding step */
#include "livepace.h"
#include <stdio.h>
static int fails;
#define ARM(n, c) do { int ok = !!(c); printf("%s %s\n", ok ? "ok  " : "FAIL", n); fails += !ok; } while (0)
/* pictures come every `period` ms (an app with a backlog calls at once); load + enc ms of work; answers the rate, delay and changes of mind */
static double run(double period, double load, double enc, int n, int force, double *delay, int *turns, bool *end)
{
    LivePace p = { 0 }; double ready = 0, engine = 0, outPrev = 0, total = 0, sum = 0; bool last = false; int t = 0; double start = 0, out = 0;
    for (int i = 0; i < n; i++) {
        double due = 1 + i * period, entry = ready > due ? ready : due;
        bool o = livepace_next(&p, entry, total); if (force >= 0) o = force; if (o != last) { t++; last = o; }
        double loaded = entry + load, begin = loaded > engine ? loaded : engine; out = begin + enc; engine = out;
        ready = o ? (outPrev > loaded ? outPrev : loaded) : out; total = out - entry; outPrev = out;
        if (i == n / 2) start = out;
        if (i > n / 2) sum += total;
    }
    *delay = sum / (n / 2 - 1); *turns = t; *end = last; return 1000.0 * (n - 1 - n / 2) / (out - start);
}
int main(void)
{
    double d, r; int t; bool e;
    r = run(1000 / 120.0, 4.5, 7, 2000, 0, &d, &t, &e); ARM("control: waiting for each picture holds a 120 stream under 90", r < 90);
    r = run(1000 / 120.0, 4.5, 7, 2000, -1, &d, &t, &e); ARM("the same work overlapped reaches 120", r > 119 && e); ARM("it changes its mind once", t == 1);
    r = run(1000 / 60.0, 4.5, 7, 2000, -1, &d, &t, &e); ARM("a 60 stream that keeps up is never overlapped", r > 59.5 && !e && t == 0);
    r = run(1000 / 120.0, 0.8, 4, 2000, -1, &d, &t, &e); ARM("a fast encoder at 120 is never overlapped", r > 119 && !e && t == 0);
    r = run(1000 / 120.0, 1, 6.5, 4000, -1, &d, &t, &e); ARM("work close to the period does not flip back and forth", r > 119 && t <= 1);
    { LivePace p = { 0 }; double x = 1; for (int i = 0; i < 200; i++) { x += 8.33; livepace_next(&p, x, i % 40 ? 5 : 60); } ARM("a single slow picture now and then does not switch it on", !p.overlap); }
    { LivePace p = { 0 }; double x = 1; for (int i = 0; i < 200; i++) { x += 11; livepace_next(&p, x, 11); } bool on = p.overlap; for (int i = 0; i < 200; i++) { x += 200; livepace_next(&p, x, 11); } ARM("a screen that goes still gives the short delay back", on && !p.overlap); }
    printf("%s\n", fails ? "FAILED" : "PASS"); return fails != 0;
}
