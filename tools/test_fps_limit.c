/* test_fps_limit.c - the frame-rate limiter's rules. cc -I plugin tools/test_fps_limit.c -o /tmp/test_fps_limit && /tmp/test_fps_limit
   Each arm is a sentence about something the limiter must do or refuse. */
#include <stdio.h>
#include "nvmtl_fps_limit.h"
static int fails;
static void arm(const char *what, int ok) { printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) fails++; }
int main(void)
{
    arm("one number limits every application", nvmtl_fps_limit_for("60", "Game") == 60);
    arm("an empty or missing setting means unlimited", nvmtl_fps_limit_for("", "Game") == 0 && nvmtl_fps_limit_for(0, "Game") == 0);
    arm("0 means unlimited", nvmtl_fps_limit_for("0", "Game") == 0);
    arm("a value below 10 or above 1000 is a typing mistake and is ignored, not clamped",
        nvmtl_fps_limit_for("5", "Game") == 0 && nvmtl_fps_limit_for("1001", "Game") == 0 && nvmtl_fps_limit_for("60000000", "Game") == 0);
    arm("text after the number is rejected", nvmtl_fps_limit_for("60fps", "Game") == 0 && nvmtl_fps_limit_for("-60", "Game") == 0);
    arm("a per-application entry applies to that executable only",
        nvmtl_fps_limit_for("Game=60,Other=144", "Game") == 60 && nvmtl_fps_limit_for("Game=60,Other=144", "Other") == 144 && nvmtl_fps_limit_for("Game=60,Other=144", "Third") == 0);
    arm("the * entry is the default for applications not named", nvmtl_fps_limit_for("Game=60,*=90", "Third") == 90 && nvmtl_fps_limit_for("Game=60,*=90", "Game") == 60);
    arm("a named entry beats * wherever * appears", nvmtl_fps_limit_for("*=90,Game=60", "Game") == 60);
    arm("an executable whose name only starts with an entry's name is not matched", nvmtl_fps_limit_for("Game=60", "GameLauncher") == 0 && nvmtl_fps_limit_for("Game=60", "Gam") == 0);
    arm("a malformed entry costs only that entry", nvmtl_fps_limit_for("Game=abc,Other=120", "Other") == 120 && nvmtl_fps_limit_for("Game=abc,Other=120", "Game") == 0);
    arm("the window server and system processes are never limited, even by *=30 or a bare number",
        nvmtl_fps_limit_for("30", "WindowServer") == 0 && nvmtl_fps_limit_for("*=30", "WindowServer") == 0 && nvmtl_fps_limit_for("WindowServer=30", "WindowServer") == 0 && nvmtl_fps_limit_for("30", "") == 0);

    nvmtl_fps_pacer p; nvmtl_fps_pacer_init(&p, 100);   /* 10 ms */
    uint64_t t = 1000000000ull, slept = 0;
    arm("the first present never waits", nvmtl_fps_pace(&p, t) == 0);
    int frames = 1; uint64_t start = t;
    for (int i = 0; i < 99; i++) {                       /* an application that renders in 1 ms */
        t += 1000000; uint64_t w = nvmtl_fps_pace(&p, t); slept += w; t += w; frames++;
    }
    arm("a fast application is held to the limit: 100 frames take 990 ms to the last present (99 intervals)", t - start == 990000000ull);
    arm("it sleeps only the unused part of each interval", slept == 99ull * 9000000ull);
    nvmtl_fps_pacer_init(&p, 100); t = 5000000000ull; nvmtl_fps_pace(&p, t);
    t += 30000000; arm("a frame slower than the limit is not delayed further", nvmtl_fps_pace(&p, t) == 0);
    t += 1000000; uint64_t w1 = nvmtl_fps_pace(&p, t);
    arm("after a stall it restarts from now instead of firing a burst to catch up", w1 > 0 && w1 <= 10000000ull);
    nvmtl_fps_pacer_init(&p, 0);
    arm("a limit of 0 never waits", nvmtl_fps_pace(&p, 1) == 0 && nvmtl_fps_pace(&p, 2) == 0);
    {   /* the automatic limit */
        nvmtl_fps_adapt a; nvmtl_fps_adapt_init(&a, 120); uint64_t now = 1000000000ull, ready = 0, ran = 0; const uint64_t W = NVMTL_FPS_ADAPT_WINDOW_NS;
#define LOOK(threads_waiting) (now += W, ran += W, ready += W + (uint64_t)((threads_waiting) * W), nvmtl_fps_adapt_look(&a, now, ready, ran))
        nvmtl_fps_adapt_look(&a, now, ready, ran);
        for (int i = 0; i < 40; i++) LOOK(0.0);
        arm("nothing waits for a core: no automatic limit", nvmtl_fps_adapt_limit(&a) == 0);
        for (int i = 0; i < 12; i++) LOOK(i % 4 ? 0.4 : 4.0);
        arm("single windows of waiting (garbage collection) decide nothing", nvmtl_fps_adapt_limit(&a) == 0);
        for (int i = 0; i < 4; i++) LOOK(0.0);
        LOOK(3.0); LOOK(3.0); arm("threads wait: first the refresh rate", nvmtl_fps_adapt_limit(&a) == 120);
        LOOK(3.0); LOOK(3.0); arm("they still wait: half the refresh rate", nvmtl_fps_adapt_limit(&a) == 60);
        for (int i = 0; i < 40; i++) LOOK(9.0);
        arm("never below the floor, however many wait", nvmtl_fps_adapt_limit(&a) == 60);
        for (int i = 0; i < 40; i++) LOOK(1.3);
        arm("between the two marks nothing changes", nvmtl_fps_adapt_limit(&a) == 60);
        int n = 0; while (nvmtl_fps_adapt_limit(&a) == 60 && n < 100) { LOOK(0.0); n++; }
        arm("it lifts after a few calm seconds", n >= 8 && n <= 12 && nvmtl_fps_adapt_limit(&a) == 120);
        int swings = 0;                                    /* 120 always brings the waiting back, 60 never does */
        for (int i = 0; i < 240; i++) swings += LOOK(nvmtl_fps_adapt_limit(&a) == 60 ? 0.0 : 3.0);
        arm("a rate that keeps failing is tried ever less often", swings <= 12 && swings >= 2);
        for (int i = 0; i < 400; i++) LOOK(0.0);
        arm("and it still ends without a limit when nothing waits", nvmtl_fps_adapt_limit(&a) == 0);
        const int before = nvmtl_fps_adapt_limit(&a); now += 60 * W; ready += 600 * W; nvmtl_fps_adapt_look(&a, now, ready, ran);
        arm("a long pause in drawing decides nothing", nvmtl_fps_adapt_limit(&a) == before);
        nvmtl_fps_adapt_init(&a, 240); nvmtl_fps_adapt_look(&a, now, ready, ran); int at80 = 0;   /* the measured game on a 240 Hz screen */
        for (int i = 0; i < 1200; i++) { const int l = nvmtl_fps_adapt_limit(&a); LOOK(!l || l > 80 ? 3.0 + (i % 3) * 0.4 : (l == 80 ? 1.1 : 0.4) + (i % 11 ? (i % 4) * 0.12 : 2.5)); at80 += i >= 200 && l == 80; }
        arm("a game that runs well at 80 is kept there, not at 60", at80 > 900);
        nvmtl_fps_adapt_init(&a, 60); nvmtl_fps_adapt_look(&a, now, ready, ran); for (int i = 0; i < 9; i++) LOOK(5.0);
        arm("a 60 Hz screen is never cut to 30", nvmtl_fps_adapt_limit(&a) == 60);
        nvmtl_fps_adapt_init(&a, 0); nvmtl_fps_adapt_look(&a, now, ready, ran); LOOK(5.0); LOOK(5.0);
        arm("an unknown refresh rate counts as 60", nvmtl_fps_adapt_limit(&a) == 60);
    }

    {   /* which commits are a new picture */
        nvmtl_fps_pictures q; memset(&q, 0, sizeof q); uint64_t now = 5000000000ull; int n = 0;
        for (int i = 0; i < 300; i++) { now += 8000000; n += nvmtl_fps_picture(&q, 10 + i % 3, now); n += nvmtl_fps_picture(&q, 10 + i % 3, now); }
        arm("three drawables, two commits a picture: every picture counts once", n == 300);
        memset(&q, 0, sizeof q); n = 0; for (int i = 0; i < 300; i++) { now += 4000000; n += nvmtl_fps_picture(&q, (i & 1 ? 20 : 30) + (i / 2) % 2, now); }
        arm("two windows are never slowed after the first moment", n <= 3);
        memset(&q, 0, sizeof q); n = 0; for (int i = 0; i < 300; i++) { now += 8000000; n += nvmtl_fps_picture(&q, 7, now); }
        arm("one surface drawn again and again is not counted", n <= 1);
    }
    printf(fails ? "FAILED %d\n" : "PASS all arms\n", fails);
    return fails != 0;
}
