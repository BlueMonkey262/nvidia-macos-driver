#!/usr/bin/env python3
"""The bright lines in the Dock's glass: WindowServer reads the redrawn background at half size and rounds the patch outwards, so a
patch that starts at an odd pixel brings in a column of the finished glass. The plugin cuts such a read back, and touches nothing
else. The numbers are from a recording of WindowServer (a 1920x1080 display, 2026-12-24)."""
import os, pathlib, subprocess, sys, tempfile

R = pathlib.Path(__file__).resolve().parents[1]
C = r'''
#include <stdio.h>
#include "nvmtl_backdrop_edge.h"
static float V[8][12];
static void quad(float x0, float y0, float x1, float y1, int s) { memset(V, 0, sizeof V); const float x[4] = { x0, x1, x1, x0 }, y[4] = { y0, y0, y1, y1 };
    for (int k = 0; k < 4; k++) { V[k][0] = V[k + 4][0] = x[k]; V[k][1] = y[k]; V[k + 4][1] = k < 2 ? y0 - 1 : y0; V[k][3] = V[k + 4][3] = 1; V[k][4] = x[k] * s; V[k][5] = y[k] * s; } }
static const float M[16] = { 2.f / 896, 0, 0, 0, 0, -2.f / 64, 0, 0, 0, 0, 0, 0, -1.078125f, 1.0625f, 0, 1 };   // small pixel = x - 35
static int fails;
// reads x0..x1 (display pixels) after redrawing r0..r1; wants the scissor to become a..b, or a = -1 for no change
static void t(const char *what, int x0, int x1, int r0, int r1, int a, int b, uint64_t cb, int s) {
    nvmtl_redrawn d = { 0 }; nvmtl_redrawn_add(&d, 7, 1, 0, 0, 0, 0); nvmtl_redrawn_add(&d, 7, 0, (uint32_t)r0, 991, (uint32_t)(r1 - r0), 84);
    nvmtl_redrawn_add(&d, 7, 0, 935, 990, 400, 1);               // the row above, beside the Dock: must not count
    quad((float)x0 / s, 2, (float)x1 / s, s == 2 ? 45 : 22.5f, s); uint32_t sc[4] = { 0, 0, 896, 60 };
    const int r = nvmtl_backdrop_trim(&d, cb, &V[0][0], 2, M, 896, 1080, sc);
    const int ok = a < 0 ? !r && sc[0] == 0 && sc[2] == 896 : r && (int)sc[0] == a && (int)(sc[0] + sc[2]) == b && sc[1] == 0 && sc[3] == 60;
    printf("%s %s (%d: %u +%u)\n", ok ? "ok  " : "FAIL", what, r, sc[0], sc[2]); fails += !ok; }
int main(void) {
    t("odd on both sides", 838, 1172, 839, 1171, 385, 550, 7, 2);
    t("odd on the left", 856, 1250, 857, 1250, 394, 896, 7, 2);
    t("odd on the right", 988, 1328, 988, 1327, 0, 628, 7, 2);
    t("even: nothing to do", 1056, 1396, 1056, 1396, -1, 0, 7, 2);
    t("a quarter-size read", 836, 1172, 839, 1172, 175, 896, 7, 4);
    t("the whole background was redrawn", 838, 1172, 0, 1920, -1, 0, 7, 2);
    t("the redrawn part is far inside", 838, 1172, 860, 1100, -1, 0, 7, 2);
    t("redrawn in another command buffer", 838, 1172, 839, 1171, -1, 0, 8, 2);
    nvmtl_redrawn d = { 0 }; for (int i = 0; i < 40; i++) nvmtl_redrawn_add(&d, 7, 0, 839, 991, 332, 84);
    uint32_t sc[4] = { 0, 0, 896, 60 }; quad(419, 2, 586, 45, 2); int r = nvmtl_backdrop_trim(&d, 7, &V[0][0], 2, M, 896, 1080, sc);
    printf("%s too many rectangles: left alone\n", r ? "FAIL" : "ok  "); fails += r;
    nvmtl_redrawn_add(&d, 7, 1, 0, 0, 0, 0); printf("%s a whole draw starts again\n", d.n ? "FAIL" : "ok  "); fails += d.n != 0;
    memset(&d, 0, sizeof d); nvmtl_redrawn_add(&d, 7, 0, 839, 991, 332, 84); quad(419, 2, 586, 45, 2); V[0][4] = 840; r = nvmtl_backdrop_trim(&d, 7, &V[0][0], 2, M, 896, 1080, sc);
    printf("%s another vertex layout: left alone\n", r ? "FAIL" : "ok  "); fails += r;
    return fails; }
'''
with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as t:
    c = pathlib.Path(t, "t.c"); c.write_text(C); x = pathlib.Path(t, "t")
    b = subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(R / "plugin"), "-o", str(x), str(c)], capture_output=True, text=True)
    if b.returncode: sys.exit("FAIL build\n" + b.stderr)
    bad = subprocess.run([str(x)]).returncode
s = (R / "plugin/NVMTLObjects.m").read_text()
for name, ok in (("only WindowServer is touched", '!strcmp(getprogname(), "WindowServer")' in s[s.index("static BOOL nvmtl_glass_edges"):][:400]),
                 ("the encoder's scissor is put back after the draw", "if (cut) nvmtl_vk_cmd_set_scissor(&_cb->_c, (int32_t)_sc[0]" in s),
                 ("the list goes with its texture", "free(_redrawn);" in s)):
    print(("ok   " if ok else "FAIL ") + name); bad += not ok
sys.exit(1 if bad else 0)
