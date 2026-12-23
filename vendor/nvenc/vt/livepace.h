/* livepace.h: when a live stream's encode call returns.
 * Normally only once its own picture is out, so the app gets it inside the call (one picture less delay). An app that calls
 * again as soon as the call returns is limited by that: 11 ms a picture are 90 pictures a second, whatever it asked for.
 * Then the call returns once the picture BEFORE its own is out, and the next picture is loaded while this one is encoded.
 * Measured, not configured: the share of the time between two calls that one picture spends in here. Plain C, tested by
 * tools/test_nvencvt_livepace.c. */
#pragma once
#include <stdbool.h>

typedef struct { double lastEntry, share; unsigned held; bool overlap; } LivePace;
enum { LIVEPACE_HOLD = 30 };   /* pictures between two changes of mind */

/* a picture arrives (entry, ms) after one that took `total` ms from its entry to its output; the answer: overlap? */
static inline bool livepace_next(LivePace *p, double entry, double total)
{
    const double gap = entry - p->lastEntry;
    const bool first = p->lastEntry <= 0;
    p->lastEntry = entry;
    if (first || total <= 0 || gap <= 0) return p->overlap;
    const double one = total / gap > 2 ? 2 : total / gap;      /* one stalled picture does not decide */
    p->share += (one - p->share) / 16;
    if (++p->held < LIVEPACE_HOLD) return p->overlap;
    if (!p->overlap && p->share > 0.85) { p->overlap = true; p->held = 0; }
    else if (p->overlap && p->share < 0.6) { p->overlap = false; p->held = 0; }
    return p->overlap;
}
