// nvdec_roundtrip.c: decode an Annex B stream (.264 / .265) with vendor/nvenc's NVDEC sessions, without VideoToolbox.
//   nvdec_roundtrip classes                              the card's engines and their classes
//   nvdec_roundtrip h264|hevc in out.yuv W H [depth]     decode; W H is the largest picture. out "-" writes nothing
// Pictures are written as NV12 / P010 in decoding order. DEC_LIMIT=n stops after n pictures, DEC_VERBOSE=1 prints each one.
#include "rm.h"
#include "dec.h"
#include "hevcdec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ctrl/ctrl2080/ctrl2080gpu.h"

static Rm rm; static FILE *out; static long pics, bad, limit; static double engine, worst;

static int classes(void)
{
    NV2080_CTRL_GPU_GET_ENGINES_V2_PARAMS l = { 0 };
    if (rm_ctrl(&rm, rm.subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINES_V2, &l, sizeof l)) return 1;
    for (NvU32 i = 0; i < l.engineCount; i++) {
        NvU32 cls[64] = { 0 }; NV2080_CTRL_GPU_GET_ENGINE_CLASSLIST_PARAMS p = { .engineType = l.engineList[i], .numClasses = 64, .classList = (NvP64)cls };
        if (rm_ctrl(&rm, rm.subdevice, NV2080_CTRL_CMD_GPU_GET_ENGINE_CLASSLIST, &p, sizeof p)) continue;
        printf("engine 0x%x:", l.engineList[i]);
        for (NvU32 k = 0; k < p.numClasses && k < 64; k++) printf(" %04x", cls[k]);
        puts("");
    }
    return 0;
}

static void put(const uint8_t *y, const uint8_t *uv, size_t w, size_t h, size_t bps)
{
    if (out) { fwrite(y, w * bps, h, out); fwrite(uv, w * bps, h / 2, out); }
}

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: see the top of the source\n"); return 2; }
    if (rm_open(&rm) || rm_va_init(&rm)) { fprintf(stderr, "no NVIDIA card\n"); return 1; }
    if (!strcmp(argv[1], "classes")) { int r = classes(); rm_close(&rm); return r; }
    if (argc < 6) { fprintf(stderr, "usage: see the top of the source\n"); return 2; }
    const int hevc = !strcmp(argv[1], "hevc"), depth = argc > 6 ? atoi(argv[6]) : 8;
    const unsigned W = (unsigned)atoi(argv[4]), H = (unsigned)atoi(argv[5]);
    if (getenv("DEC_LIMIT")) limit = atol(getenv("DEC_LIMIT"));
    FILE *f = fopen(argv[2], "rb"); if (!f) { perror(argv[2]); return 1; }
    fseek(f, 0, SEEK_END); size_t n = (size_t)ftell(f); rewind(f);
    uint8_t *b = malloc(n + 4); if (fread(b, 1, n, f) != n) return 1;
    fclose(f);
    if (strcmp(argv[3], "-")) out = fopen(argv[3], "wb");
    static HevcDec hd; static H264Dec ad;
    if (hevc ? hevcdec_open(&hd, &rm, W, H, depth, 1) : h264dec_open(&ad, &rm, W, H)) { rm_close(&rm); return 1; }
    hd.verbose = ad.verbose = getenv("DEC_VERBOSE") != NULL;
    const size_t bps = depth > 8 ? 2 : 1;
    uint8_t *y = malloc((size_t)W * H * bps), *uv = malloc((size_t)W * H * bps);
    size_t i = 0; int fail = 0, last = 0;
    while (i + 3 < n && !(b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1)) i++;
    while (!last && !fail) {
        size_t s = i + 3, e = s;
        const int flush = s >= n || i >= n;
        int r;
        if (flush) { last = 1; r = hevc ? hevcdec_flush(&hd) : h264dec_flush(&ad); }
        else {
            while (e + 3 < n && !(b[e] == 0 && b[e + 1] == 0 && b[e + 2] == 1)) e++;
            const size_t next = e + 3 < n ? e : n;
            size_t end = next; while (end > s && b[end - 1] == 0) end--;
            r = hevc ? hevcdec_nal(&hd, b + s, end - s) : h264dec_nal(&ad, b + s, end - s);
            i = next;
        }
        if (r < 0) { fail = 1; break; }
        if (!r) continue;
        if (hevc) {
            if (hd.err_status) bad++;
            engine += hd.engine_ms; if (hd.engine_ms > worst) worst = hd.engine_ms;
            if (out) hevcdec_read_nv12(&hd, hd.cur_surf, y, (size_t)hd.cur_w * bps, uv, (size_t)hd.cur_w * bps, (unsigned)hd.cur_w, (unsigned)hd.cur_h, (unsigned)hd.cur_crop[0], (unsigned)hd.cur_crop[2]);
            put(y, uv, (size_t)hd.cur_w, (size_t)hd.cur_h, bps); hevcdec_release(&hd, hd.cur_surf); pics++;
        } else {
            if (ad.err_status) bad++;
            engine += ad.engine_ms; if (ad.engine_ms > worst) worst = ad.engine_ms;
            while (h264dec_pop(&ad)) {
                if (out) h264dec_read_nv12(&ad, ad.cur_surf, y, (size_t)ad.cur_w, uv, (size_t)ad.cur_w, (unsigned)ad.cur_w, (unsigned)ad.cur_h);
                put(y, uv, (size_t)ad.cur_w, (size_t)ad.cur_h, 1); h264dec_release(&ad, ad.cur_surf); pics++;
            }
        }
        if (limit && pics >= limit) break;
    }
    printf("%ld pictures, %ld with an error status%s, engine %.2f ms each, worst %.2f ms\n", pics, bad, fail ? ", STOPPED" : "", pics ? engine / (double)pics : 0.0, worst);
    if (hevc) hevcdec_close(&hd); else h264dec_close(&ad);
    if (out) fclose(out);
    rm_close(&rm); return fail || bad;
}
