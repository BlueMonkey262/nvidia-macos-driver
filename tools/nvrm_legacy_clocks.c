// nvrm_legacy_clocks [SECONDS [MS]]: what every clock of a Maxwell or Pascal card runs at (through NVRMLegacy), in MHz, once or
// again and again. Columns are the RM's clock numbers as bits: "actual/target". Build beside vendor/nvenc/src/rm.c.
#include "rm.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    Rm rm = { 0 };
    if (rm_open(&rm) || !rm.legacy) { fprintf(stderr, "no NVRMLegacy card\n"); return 1; }
    struct { NvU32 mask, kind; } d = { 0, 0 };
    if (rm_ctrl(&rm, rm.subdevice, 0x20801001, &d, sizeof d)) { fprintf(stderr, "the clock list was refused\n"); return 1; }
    const int ms = argc > 2 ? atoi(argv[2]) : 500, times = argc > 1 ? atoi(argv[1]) * 1000 / (ms > 0 ? ms : 1) : 1;
    printf("clocks 0x%x\n", d.mask);
    for (int t = 0; t < times; t++) {
        NvU32 c[32][5] = { { 0 } }, ps = 0; int n = 0;
        for (int b = 0; b < 32; b++) if (d.mask >> b & 1) c[n++][1] = 1u << b;
        struct { NvU32 flags, n; NvU64 list; } g = { 0, (NvU32)n, (NvU64)(uintptr_t)c };
        const NV_STATUS st = rm_ctrl(&rm, rm.subdevice, 0x20801002, &g, sizeof g), sp = rm_ctrl(&rm, rm.subdevice, 0x20802068, &ps, sizeof ps);
        if (st) printf("refused 0x%x", st);
        else for (int i = 0; i < n; i++) if (c[i][2] | c[i][3]) printf("%x:%u/%u ", c[i][1], c[i][2] / 1000, c[i][3] / 1000);
        printf(sp ? "level 0x%x?\n" : "level 0x%x\n", sp ? sp : ps); fflush(stdout);
        if (t + 1 < times) usleep((useconds_t)ms * 1000);
    }
    rm_close(&rm); return 0;
}
