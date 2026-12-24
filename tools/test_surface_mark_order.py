#!/usr/bin/env python3
"""NVAccel's wait for a surface's drawing (nvSurfMark, nvSurfWaitReady), run here from the source with a stand-in lock and clock:
a swap waits for the drawings that began before it, a CPU read for all of them, an unnumbered mark (older plugin) as before."""
import pathlib, subprocess, tempfile
R = pathlib.Path(__file__).resolve().parent.parent
s = (R / 'kexts/NVRM/accel/nvrm-accel.cpp').read_text()
part = s[s.index('struct NVSurfPending {'):s.index('// True when a GPU write to this surface is still marked pending')]
code = r'''
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <functional>
#include "nvrm_surfshare_abi.h"
typedef long long SInt64; struct IOLock {}; static IOLock L; static uint64_t now; static std::function<void()> step;
#define kMillisecondScale 1000000
#define THREAD_UNINT 0
static IOLock *IOLockAlloc() { return &L; } static void IOLockFree(IOLock *) {} static void IOLockLock(IOLock *) {} static void IOLockUnlock(IOLock *) {}
static void IOLockWakeup(IOLock *, void *, bool) {} static void IOLockSleepDeadline(IOLock *, void *, uint64_t, int) { now += 1000000; step(); }
static bool OSCompareAndSwapPtr(void *a, void *b, void *volatile *p) { if (*p != a) return false; *p = b; return true; }
static uint64_t mach_absolute_time() { return now; } static void clock_interval_to_deadline(unsigned n, unsigned u, uint64_t *d) { *d = now + (uint64_t)n * u; }
static void absolutetime_to_nanoseconds(uint64_t a, uint64_t *n) { *n = a; } static void OSAddAtomic64(SInt64 n, SInt64 *p) { *p += n; }
static void proc_selfname(char *b, int) { b[0] = 0; }
#define ALOG(...) do {} while (0)
static int gSurfGpuOn = 1, gSurfWaitMaxUs; static const unsigned kSurfGpuWaitMs = 100;
static SInt64 gCntSurfMarks, gCntSurfWaits, gCntSurfTimeouts, gCntSurfAgain, gCntSurfLate, gCntSurfLong;
static bool nvSurfWaitReady(unsigned int id, bool all = false);
''' + part + r'''
// drawing k begins at 5k ms and takes 7 ms: they overlap without a gap. The plugin's marks for that.
static void marks(bool numbered, int upto) {
    static int done; const int ms = (int)(now / 1000000); static int last = -1; if (ms == 0) { last = -1; done = 0; } if (ms == last) return; last = ms;
    if (ms % 5 == 0 && ms / 5 < upto) nvSurfMark(4, true, numbered ? (unsigned)(ms / 5 + 1) << 1 | 1u : 1u);
    if (ms >= 7 && (ms - 7) % 5 == 0 && (ms - 7) / 5 < upto) { const int k = (ms - 7) / 5; done = k + 1; const int begun = ms / 5 + 1 < upto ? ms / 5 + 1 : upto;
        if (begun > done) { if (numbered) nvSurfMark(4, true, NVRM_SS_MARK_OLDEST | (unsigned)(done + 1) << 1 | 1u); } else nvSurfMark(4, false, 0); }
}
static int run(bool numbered, bool all, int upto, bool *ok) { memset(gSurfPend, 0, sizeof gSurfPend); now = 0; step = [=] { marks(numbered, upto); }; step();
    while (now < 21000000) { now += 1000000; step(); } const uint64_t t = now; *ok = nvSurfWaitReady(4, all); return (int)((now - t) / 1000000); }
int main() { int bad = 0; bool ok; int w;
#define CHECK(c, ...) do { const bool g = (c); bad += !g; printf(g ? "ok   " : "FAIL "); printf(__VA_ARGS__); puts(""); } while (0)
    w = run(true, false, 1000, &ok); CHECK(ok && w == 6, "a swap waits for the drawing before it only: %d ms", w);
    w = run(true, true, 1000, &ok);  CHECK(!ok && w == 100, "a CPU read waits for all: %d ms, its limit", w);
    w = run(true, true, 6, &ok);     CHECK(ok && w == 11, "a CPU read goes on when the last one ended: %d ms", w);
    w = run(false, false, 1000, &ok); CHECK(!ok && w == 100, "without numbers as before: %d ms", w);
    w = run(true, false, 1, &ok);    CHECK(ok && w == 0, "nothing drawn: %d ms", w);
    nvSurfMark(9, true, NVRM_SS_MARK_OLDEST | 3u); now = 0; step = [] {}; w = nvSurfWaitReady(9); CHECK(w && now == 0, "an \"oldest\" for a surface nobody draws leaves no mark");
    printf("%d failed\n", bad); return bad != 0; }
'''
with tempfile.TemporaryDirectory() as d:
    p = pathlib.Path(d); (p / 't.cpp').write_text(code)
    subprocess.run(['c++', '-std=c++17', '-w', '-I', str(R / 'kexts/NVRM'), '-o', str(p / 't'), str(p / 't.cpp')], check=True)
    raise SystemExit(subprocess.run([str(p / 't')]).returncode)
