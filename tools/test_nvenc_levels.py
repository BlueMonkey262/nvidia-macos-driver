#!/usr/bin/env python3
"""The level the encoder writes must cover the frame rate, and up to 60 fps it must stay what it was."""
import pathlib, re, subprocess, sys, tempfile
src = pathlib.Path(__file__).resolve().parents[1] / 'vendor/nvenc/src'
enc = (src / 'enc.c').read_text()
h264 = re.search(r'^int h264_level_for\(.*?^}\n', enc, re.S | re.M).group(0)
body = r'''
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include "hevchdr.h"
#include "av1hdr.h"
''' + h264 + r'''
static int bad; static void is(const char *n, int a, int b) { if (a != b) { bad++; printf("FAIL %s: %d, not %d\n", n, a, b); } }
int main(void)
{
    static const struct { int w, h, fps, h264, hevc, av1; } t[] = {
        { 1280, 720, 60, 51, 123, 5 }, { 1920, 1080, 24, 51, 123, 9 }, { 1920, 1080, 60, 51, 123, 9 }, { 2560, 1440, 60, 51, 153, 13 }, { 3840, 2160, 60, 51, 153, 13 }, { 7680, 4320, 60, 60, 183, 17 },
        { 1280, 720, 120, 51, 123, 9 }, { 1920, 1080, 90, 51, 150, 12 }, { 1920, 1080, 120, 51, 150, 12 }, { 1920, 1080, 144, 52, 153, 13 }, { 1920, 1080, 180, 52, 153, 13 }, { 1920, 1080, 240, 52, 153, 13 },
        { 2560, 1440, 120, 52, 153, 13 }, { 3840, 2160, 120, 60, 156, 14 }, { 3840, 2160, 240, 61, 183, 17 }, { 7680, 4320, 120, 62, 186, 18 } };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        char n[64]; snprintf(n, sizeof n, "%dx%d at %d", t[i].w, t[i].h, t[i].fps);
        is(n, h264_level_for((t[i].w + 15) / 16 * ((t[i].h + 15) / 16), t[i].fps), t[i].h264);
        is(n, hevc_level_for(t[i].w, t[i].h, t[i].fps), t[i].hevc);
        is(n, av1_level_for(t[i].w, t[i].h, t[i].fps), t[i].av1);
        HevcParams p = { .width = t[i].w, .height = t[i].h, .fps = t[i].fps, .log2_max_poc_lsb_minus4 = 4, .max_dec_pic_buffering = 2, .sps_rps_negative = 1, .num_ref_idx_l0_default = 1, .vui = 1 };
        uint8_t o[256]; const size_t k = hevc_write_vps(&p, o); int found = 0;   // the byte is in the header too
        for (size_t j = 0; j < k; j++) found |= o[j] == t[i].hevc;
        is("level in the VPS", found, 1);
    }
    printf("%d failed\n", bad); return bad != 0;
}
'''
with tempfile.TemporaryDirectory() as d:
    c = pathlib.Path(d) / 't.c'; c.write_text(body)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-I', src, '-o', d + '/t', c, src / 'hevchdr.c', src / 'av1hdr.c'], check=True)
    sys.exit(subprocess.run([d + '/t']).returncode)
