// nvdec_run.c: see nvdec_run.h.
#include "nvdec_run.h"
#include "nv_floor.h"
#include <stdio.h>
#include <string.h>
#include "clc9b0.h"
#include "nvdec_drv.h"

enum { TRIES = 4 };

bool nvdec_run(Chan *c, const RmMem *sem, NvU32 *semval, const RmMem *status, unsigned *again)
{
    const NvU32 *const from = c->segStart; const size_t words = (size_t)(c->cur - from);
    volatile NvU32 *const sv = sem->cpu; const nvdec_status_s *const st = status->cpu;
    for (int i = 0; ; i++) {
        // a value of its own each time: a late completion of an earlier try must not pass for this one
        const NvU32 val = ++*semval;
        chan_mthd(c, 0, NVC9B0_SEMAPHORE_A, 3, (NvU32)(sem->gpu >> 32), (NvU32)sem->gpu, val);
        chan_mthd(c, 0, NVC9B0_SEMAPHORE_D, 1, DRF_DEF(C9B0, _SEMAPHORE_D, _STRUCTURE_SIZE, _ONE) |
                  DRF_DEF(C9B0, _SEMAPHORE_D, _OPERATION, _RELEASE) | DRF_DEF(C9B0, _SEMAPHORE_D, _PAYLOAD_SIZE, _32BIT));
        memset(status->cpu, 0, sizeof *st);
        if (chan_submit(c)) return false;
        const bool done = gpu_wait32_for(sv, val, i ? 1000 : 300);
        const NvU32 err = done ? st->error_status : 0;
        if ((done && !err) || i == TRIES - 1 || chan_error(c) || (size_t)(c->end - c->cur) < words + 16) return done;
        ++*again;
        static _Atomic int said;
        if (said++ < 8) fprintf(stderr, "nvdec: picture %s (status 0x%x), decoded again\n", done ? "failed" : "did not complete", err);
        memcpy(c->cur, from, words * sizeof *from); c->cur += words;
    }
}
