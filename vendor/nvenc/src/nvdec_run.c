// nvdec_run.c: see nvdec_run.h.
#include <unistd.h>
#include "nvdec_run.h"
#include "nv_floor.h"
#include <stdio.h>
#include <string.h>
#include "class/clc56f.h"
#include "clc9b0.h"
#include "nvdec_drv.h"

enum { TRIES = 6 };
// How long a picture may take before the engine counts as stopped. A reset cuts short what other programs decode, and one while
// the bus is busy can leave the RM spinning with its lock held, which freezes the desktop: far worse than video that stands
// still a little longer. A 4K picture takes 8 ms alone, but up to 2 s with three programs decoding beside a shader that reads
// main memory without a pause (P100), and then it is right.
enum { WAIT_MS = 3000 };

bool nvdec_run(Chan *c, const RmMem *sem, NvU32 *semval, const RmMem *status, unsigned *again)
{
    const NvU32 *const from = c->segStart; const size_t words = (size_t)(c->cur - from);
    volatile NvU32 *const sv = sem->cpu; nvdec_status_s *const st = status->cpu;
    bool hung = false;
    for (int i = 0; ; i++) {
        // a value of its own each time: a late completion of an earlier try must not pass for this one
        const NvU32 val = ++*semval;
        chan_mthd(c, 0, NVC9B0_SEMAPHORE_A, 3, (NvU32)(sem->gpu >> 32), (NvU32)sem->gpu, val);
        chan_mthd(c, 0, NVC9B0_SEMAPHORE_D, 1, DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _ONE) |
                  DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) | DRF_DEF(C9B0, _SEMAPHORE_D, _PAYLOAD_SIZE, _32BIT));
        memset(st, 0, sizeof *st);
        // Not into a reset that is under way: it would cut this picture short as well.
        bool busy; NvU32 before = chan_resets(c, &busy);
        for (int n = 0; busy && n < 400; n++) { usleep(500); before = chan_resets(c, &busy); }
        if (chan_submit(c)) return false;
        const bool done = gpu_wait32_for(sv, val, WAIT_MS);
        const NvU32 err = done ? st->error_status : 0;
        // A picture cut short by another program's reset is reported complete, without an error and with every block decoded.
        const bool late = busy, cut = chan_resets(c, &busy) != before || late;
        if (done && !err && !cut && st->cycle_count) return true;
        // Nothing it is given later completes either, and freeing the channel then holds the RM's lock for good. Reset it,
        // unless somebody just did: then it only has to be sent again. Once: a reset is for one channel, and when it is this
        // one that hangs, the others' resets do not help anybody (three programs waited 18 s for each other).
        if (!done && (!cut || hung || i == TRIES - 1)) {
            if (chan_reset(c)) return false;
            hung = false;
        } else if (!done) hung = true;
        if (i == TRIES - 1 || chan_error(c) || (size_t)(c->end - c->cur) < words + 16) return done;
        ++*again;
        static _Atomic int said;
        if (said++ < 8) fprintf(stderr, "nvdec: picture %s (status 0x%x), decoded again\n", cut ? "was cut short by a reset" : done ? "failed" : "stopped the engine", err);
        if (!done) chan_mthd(c, 0, NVC56F_SET_OBJECT, 1, rm_class(c->rm, RM_CLS_NVDEC));
        memcpy(c->cur, from, words * sizeof *from); c->cur += words;
    }
}
