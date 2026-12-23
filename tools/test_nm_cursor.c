/* The pointer laid over a virtual machine's screen (kexts/NMGopFB/nm_cursor.h): moving it never damages the picture. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kexts/NMGopFB/nm_cursor.h"
static int bad;
static void ok(const char *what, int is) { printf("%s %s\n", is ? "ok  " : "FAIL", what); bad += !is; }
int main(void)
{
    enum { W = 300, H = 200, P = 320 };
    static uint32_t pic[P * H], fb[P * H]; static struct nmcur c;
    unsigned i; int same = 1, inside = 1;
    srand(1);
    for (i = 0; i < P * H; i++) pic[i] = fb[i] = (uint32_t)rand() & 0xFFFFFF;
    c.w = 32; c.h = 48;
    for (i = 0; i < c.w * c.h; i++) c.img[i] = 0xFF000000u | i;
    for (i = 0; i < 20000; i++) {
        const int32_t x = rand() % (W + 200) - 100, y = rand() % (H + 200) - 100; unsigned k;
        nmcur_erase(&c, fb, P);
        if (memcmp(fb, pic, sizeof fb)) { same = 0; break; }
        nmcur_draw(&c, fb, P, W, H, x, y);
        if (i % 50 == 0) for (k = 0; k < P * H; k++) if (k % P >= W && fb[k] != pic[k]) inside = 0;
    }
    ok("20000 moves, also over every edge: the picture is whole after each", same);
    ok("nothing is drawn beside the visible width", inside);
    nmcur_erase(&c, fb, P); nmcur_draw(&c, fb, P, W, H, 10, 20);
    ok("an opaque pixel lands where it belongs", fb[(20 + 5) * P + 10 + 7] == 5 * 32 + 7);
    nmcur_erase(&c, fb, P); nmcur_draw(&c, fb, P, W, H, -4, -6);
    ok("a pointer over the corner shows its other part", fb[0] == 6 * 32 + 4 && c.dw == 28 && c.dh == 42);
    nmcur_erase(&c, fb, P); nmcur_draw(&c, fb, P, W, H, 2147483647, -2147483647 - 1);
    ok("far outside: nothing drawn", c.dw == 0 && !memcmp(fb, pic, sizeof fb));
    ok("clear, solid and half", nmcur_mix(0x102030, 0x00FFFFFF) == 0x102030 && nmcur_mix(0x102030, 0xFF405060) == 0x405060 && nmcur_mix(0, 0x80FFFFFF) == 0x808080);
    printf("%s\n", bad ? "FAILED" : "PASS"); return bad != 0;
}
