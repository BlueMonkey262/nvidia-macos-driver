// nvenc_h264_roundtrip FILE.264 [WIDTH HEIGHT FRAMES KBITS]: encodes a moving test picture with vendor/nvenc and writes the
// stream and the original frames (FILE.264.nv12), so a decoder on any machine can say how close they are.
// KBITS 0 = constant QP. Prints one line per failed frame and a summary.
// ENC_SPEED=N: afterwards N pictures without a pause (the last two in turn), for the engine's own speed.
// ENC_INPUT=FILE.nv12: encode these pictures instead (no FILE.264.nv12 then). ENC_FPS=N: rate for KBITS, default 60.
// ENC_QUALITY=1: NVIDIA's p4 controls. ENC_NOBOOST=1: leave the clocks alone. ENC_DEPTH=N: pictures in flight. ENC_ENGINE=N.
#include "enc.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char **argv)
{
    if (argc < 2) { fprintf(stderr, "usage: [ENC_HEVC=1] %s FILE [WIDTH HEIGHT FRAMES KBITS]\n", argv[0]); return 2; }
    const int W = argc > 3 ? atoi(argv[2]) : 640, H = argc > 3 ? atoi(argv[3]) : 368, N = argc > 4 ? atoi(argv[4]) : 30, K = argc > 5 ? atoi(argv[5]) : 0;
    EncConfig cfg = { .codec = getenv("ENC_HEVC") ? ENC_HEVC : ENC_H264, .width = W, .height = H, .qp_i = 24, .qp_p = 26, .num_refs = 1, .depth = getenv("ENC_DEPTH") ? atoi(getenv("ENC_DEPTH")) : 1, .engine = getenv("ENC_ENGINE") ? atoi(getenv("ENC_ENGINE")) : 0, .fps = getenv("ENC_FPS") ? atoi(getenv("ENC_FPS")) : 60, .cabac = true,
                      .h264_profile = 100, .verbose = getenv("ENC_VERBOSE") != NULL,
                      .quality = getenv("ENC_QUALITY") != NULL, .no_boost = getenv("ENC_NOBOOST") != NULL };
    if (K) { cfg.rc_mode = 2; cfg.bitrate = K * 1000; cfg.vbv_bits = K * 1000 / 4; }
    static Enc e;
    if (enc_open(&e, &cfg)) { fprintf(stderr, "the encoder did not open\n"); return 1; }
    char raw[1024]; snprintf(raw, sizeof raw, "%s.nv12", argv[1]);
    FILE *f = fopen(argv[1], "wb"), *in = getenv("ENC_INPUT") ? fopen(getenv("ENC_INPUT"), "rb") : NULL, *r = in ? NULL : fopen(raw, "wb");
    uint8_t *y = malloc((size_t)W * H * 3 / 2), *uv = y + (size_t)W * H, h[256];
    if (!f || (!r && !in) || !y) return 1;
    fwrite(h, 1, enc_headers(&e, h), f);
    int bad = 0; size_t bytes = 0; double ms = 0, worst = 0;
    for (int n = 0; n < N; n++) {
        if (in) { if (fread(y, 1, (size_t)W * H * 3 / 2, in) != (size_t)W * H * 3 / 2) break; }
        else {
        for (int j = 0; j < H; j++) for (int i = 0; i < W; i++) {
            const int box = (i + W - n * 5 % W) % W < W / 5 && j > H / 4 && j < H / 2;
            y[(size_t)j * W + i] = (uint8_t)(box ? 60 + ((i - n * 5) ^ j) % 120 : 16 + (i * 90 / W + j * 90 / H + ((i / 8 + j / 8) & 1) * 30));
        }
        for (int j = 0; j < H / 2; j++) for (int i = 0; i < W / 2; i++) {
            uv[(size_t)j * W + 2 * i] = (uint8_t)(64 + (i + n) * 128 / W); uv[(size_t)j * W + 2 * i + 1] = (uint8_t)(64 + j * 128 / H * 2);
        }
        }
        EncFrame o; enc_load_nv12(&e, y, W, uv, W);
        if (enc_encode(&e, false, &o)) { fprintf(stderr, "frame %d failed (microcode error 0x%x, %u bits)\n", n, o.ucode_error, o.bits); if (++bad > 3) break; continue; }
        fwrite(o.data, 1, o.size, f); if (r) fwrite(y, 1, (size_t)W * H * 3 / 2, r); bytes += o.size; ms += o.ms; if (o.ms > worst) worst = o.ms;
    }
    fclose(f); if (r) fclose(r);
    if (in) fclose(in);
    printf("%dx%d: %d frames, %d failed, %zu bytes, %.2f ms per frame, longest %.2f ms\n", W, H, N, bad, bytes, ms / N, worst);
    if (getenv("ENC_SPEED")) {
        const int M = atoi(getenv("ENC_SPEED")); int lost = 0; struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
        const NvU32 D = (NvU32)cfg.depth; NvU32 t = 0; EncFrame o;
        for (int n = 0; n < M; n++) {
            if (n >= (int)D && enc_wait(&e, t - D + 1, &o)) lost++;
            if (enc_submit(&e, false, &t)) lost++;
        }
        for (NvU32 k = t - D + 1; (int32_t)(t - k) >= 0; k++) if (enc_wait(&e, k, &o)) lost++;
        clock_gettime(CLOCK_MONOTONIC, &b);
        const double s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
        printf("without a pause: %d pictures in %.2f s, %.0f per second, %d failed\n", M, s, M / s, lost);
    }
    enc_close(&e); return bad != 0;
}
