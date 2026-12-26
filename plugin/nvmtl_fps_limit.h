/* nvmtl_fps_limit.h - a frame-rate limiter for applications, the equivalent of the Windows driver's "Max Frame Rate".
   The limit is applied where the application hands a drawable to the driver: the call sleeps just long enough that
   presents are at least one interval apart, so the application's own render loop slows down and the GPU idles in
   between (lower power and heat, steadier pacing). It never changes what is drawn.

   The setting is NVMTL_FPS_LIMIT, from the user's block of nvrm610.conf. Its value is either one number for every
   application ("60"), or a list of per-application entries ("Game=60,Other=144,*=0"). An entry names an executable
   (getprogname) exactly; "*" is the default for applications not named. 0 means unlimited. The window server and
   any process that is not an application with a window never reach the limiter (the caller passes the executable name
   and the limiter refuses system names). Values outside 10..1000 are rejected as a typing mistake, not clamped.

   Pure over its inputs (names, nanosecond clock), so tools/test_fps_limit.c proves it without a GPU. */
#ifndef NVMTL_FPS_LIMIT_H
#define NVMTL_FPS_LIMIT_H
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#define NVMTL_FPS_MIN 10
#define NVMTL_FPS_MAX 1000

/* Parse one number: 0 (unlimited) or NVMTL_FPS_MIN..NVMTL_FPS_MAX. Returns -1 for anything else (empty, text after the
   number, a negative, a value out of range). */
static inline int nvmtl_fps_parse_number(const char *s, size_t n)
{
    if (!s || !n) return -1;
    long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return -1;
        v = v * 10 + (s[i] - '0');
        if (v > 100000) return -1;
    }
    if (v == 0) return 0;
    return (v >= NVMTL_FPS_MIN && v <= NVMTL_FPS_MAX) ? (int)v : -1;
}

/* Processes the limiter never touches, whatever the setting says. */
static inline int nvmtl_fps_system_process(const char *exe)
{
    static const char *const names[] = { "WindowServer", "loginwindow", "Dock", "SystemUIServer", "launchd", "coreaudiod", "mediaanalysisd", 0 };
    if (!exe || !*exe) return 1;
    for (int i = 0; names[i]; i++) if (!strcmp(exe, names[i])) return 1;
    return 0;
}

/* The limit for one executable, from a setting string. 0 = unlimited. A malformed entry is skipped (so a typo costs
   that entry only); a malformed single number is unlimited. */
static inline int nvmtl_fps_limit_for(const char *spec, const char *exe)
{
    if (!spec || !*spec || nvmtl_fps_system_process(exe)) return 0;
    if (!strchr(spec, '=')) { int v = nvmtl_fps_parse_number(spec, strlen(spec)); return v > 0 ? v : 0; }
    int dflt = 0; size_t elen = strlen(exe);
    const char *p = spec;
    while (*p) {
        const char *end = strchr(p, ','); size_t len = end ? (size_t)(end - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (eq) {
            size_t klen = (size_t)(eq - p); int v = nvmtl_fps_parse_number(eq + 1, len - klen - 1);
            if (v >= 0) {
                if (klen == elen && !memcmp(p, exe, elen)) return v;
                if (klen == 1 && p[0] == '*') dflt = v;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return dflt;
}

typedef struct { uint64_t interval_ns; uint64_t next_ns; } nvmtl_fps_pacer;

static inline void nvmtl_fps_pacer_init(nvmtl_fps_pacer *p, int fps)
{
    p->interval_ns = fps > 0 ? 1000000000ull / (uint64_t)fps : 0; p->next_ns = 0;
}

/* Called at each present with the current monotonic time. Returns how long the caller sleeps before presenting (0 when
   no wait is needed). The schedule advances by exactly one interval per frame, so the average rate is the limit even
   when single frames jitter; after a stall longer than one interval (loading screen, window drag) it restarts from now
   instead of firing a burst of frames to catch up. */
static inline uint64_t nvmtl_fps_pace(nvmtl_fps_pacer *p, uint64_t now_ns)
{
    if (!p->interval_ns) return 0;
    if (!p->next_ns || now_ns >= p->next_ns + p->interval_ns) { p->next_ns = now_ns + p->interval_ns; return 0; }
    uint64_t wait = now_ns < p->next_ns ? p->next_ns - now_ns : 0;
    p->next_ns += p->interval_ns;
    return wait;
}

/* ---- the automatic limit: only while the application's own threads wait for a processor core ------------------------------
   With few cores, a game that draws as fast as it can takes the cores its own world logic needs: the picture counter reads
   190 while the world moves 7 times a second (Minecraft on 3 cores: its logic thread got a core 10 % of the time). Pictures
   above the refresh rate are never seen, so those go first. Steps are the refresh rate divided by 1, 2, 3 ... (every picture
   is then shown for the same number of refreshes), never below NVMTL_FPS_ADAPT_FLOOR. Nothing waits for a core: no limit.
   The signal is macOS's own count of the time the process's threads were ready to run, minus the time they ran, which is the
   average number of threads that stood waiting. Only with NVMTL_FPS_ADAPT=1, which the user chooses: it hides pictures the
   game could draw, and the world can still be late with it. A limit the user set replaces it. */
#define NVMTL_FPS_ADAPT_FLOOR 50
#define NVMTL_FPS_ADAPT_WINDOW_NS 250000000ull
/* Threads waiting, by measurement (Minecraft, 3 cores, streamed, P100): 60 pictures a second 0.5 with half the
   processor idle, 80: 1.35 and the world logic waits 8 % of the time, 120 or no limit: 3 and it waits 75 %. Short waits are
   normal, and garbage collection makes single windows of 3, so one window alone decides nothing. */
#define NVMTL_FPS_ADAPT_FULL 2.5    /* in two windows running: one step down */
#define NVMTL_FPS_ADAPT_BUSY 1.75   /* in the middle of the last four: one step down */
#define NVMTL_FPS_ADAPT_CALM 0.9    /* in the middle of the last four, for a while: one step up */

/* Which commits are a new picture, for applications that show their pictures themselves (Vulkan games: MoltenVK calls
   -[CAMetalDrawable present], the command buffer never hears of it). A window has at most 3 drawables and every picture goes
   into another one than the last, so a commit that drew into another surface than the one before is a new picture. More than
   3 surfaces in one window of time means several windows or a resize: nothing is counted then. */
typedef struct { uint32_t last, seen[3]; int n, many; uint64_t since; } nvmtl_fps_pictures;
static inline int nvmtl_fps_picture(nvmtl_fps_pictures *p, uint32_t surface, uint64_t now)
{
    if (now - p->since >= NVMTL_FPS_ADAPT_WINDOW_NS) { p->many = p->n > 3; p->n = 0; p->since = now; }
    int i = 0; while (i < p->n && i < 3 && p->seen[i] != surface) i++;
    if (i == p->n || i == 3) { if (p->n < 3) p->seen[p->n] = surface; if (p->n < 4) p->n++; }
    const int fresh = surface != p->last; p->last = surface;
    return fresh && !p->many && p->n <= 3;
}

typedef struct {
    int hz, step, calm, calm_needed, since_up, looks; double last[4];
    uint64_t at_ns, ready_ns, ran_ns;
    nvmtl_fps_pacer pacer;
} nvmtl_fps_adapt;

static inline void nvmtl_fps_adapt_init(nvmtl_fps_adapt *a, double hz)
{
    memset(a, 0, sizeof *a);
    a->hz = hz >= NVMTL_FPS_MIN && hz <= NVMTL_FPS_MAX ? (int)(hz + 0.5) : 60;
    a->calm_needed = 8; a->since_up = 1 << 20;
}
static inline int nvmtl_fps_adapt_limit(const nvmtl_fps_adapt *a) { return a->step ? a->hz / a->step : 0; }
static inline int nvmtl_fps_adapt_due(const nvmtl_fps_adapt *a, uint64_t now) { return now - a->at_ns >= NVMTL_FPS_ADAPT_WINDOW_NS; }

/* One look: the process's totals of ready time (running included) and running time. Returns 1 when the limit changed. */
static inline int nvmtl_fps_adapt_look(nvmtl_fps_adapt *a, uint64_t now, uint64_t ready_ns, uint64_t ran_ns)
{
    const uint64_t dt = now - a->at_ns; const int first = !a->at_ns, step = a->step;
    const double waiting = ((double)(ready_ns - a->ready_ns) - (double)(ran_ns - a->ran_ns)) / (double)(dt ? dt : 1);
    a->at_ns = now; a->ready_ns = ready_ns; a->ran_ns = ran_ns;
    if (first || dt > 8 * NVMTL_FPS_ADAPT_WINDOW_NS) { a->looks = 0; return 0; }    /* nothing was drawn for a while: the average says nothing */
    if (a->since_up < 1 << 20) a->since_up++;
    const double before = a->looks ? a->last[(a->looks - 1) & 3] : 0;
    a->last[a->looks++ & 3] = waiting;
    double lo = a->last[0], hi = lo, middle = lo;                   /* the middle of the last four: without the largest and the smallest */
    if (a->looks >= 4) {
        for (int i = 1; i < 4; i++) { const double w = a->last[i]; middle += w; if (w < lo) lo = w; if (w > hi) hi = w; }
        middle = (middle - lo - hi) / 2;
    }
    const int full = before > NVMTL_FPS_ADAPT_FULL && waiting > NVMTL_FPS_ADAPT_FULL;
    if (!full && a->looks < 4) return 0;
    if (full || middle > NVMTL_FPS_ADAPT_BUSY) {
        a->calm = 0;
        if (a->step == 0 || a->hz / (a->step + 1) >= NVMTL_FPS_ADAPT_FLOOR) {
            /* the last step up brought the waiting back at once: stay longer next time instead of swinging */
            if (a->since_up <= 12) a->calm_needed = a->calm_needed < 64 ? a->calm_needed * 2 : 64;
            else if (a->since_up > 240) a->calm_needed = 8;
            a->step++;
        }
    } else if (middle >= NVMTL_FPS_ADAPT_CALM) a->calm = 0;
    else if (a->step && ++a->calm >= a->calm_needed) { a->calm = 0; a->step--; a->since_up = 0; }
    if (a->step == step) return 0;
    a->looks = 0;                                                   /* what was seen at the old rate says nothing about the new one */
    nvmtl_fps_pacer_init(&a->pacer, nvmtl_fps_adapt_limit(a));
    return 1;
}
#endif
