// nvvcompute: is Metal compute on the card right, and how fast does it really run?
//   nvvcompute clock             the shader clock, worked out from how long a fixed piece of work takes
//   nvvcompute soak MINUTES      compute with exactly known results for that long, all of it checked; a line every 10 s
// The clock is worked out in two ways, and nothing the driver says about clocks goes into either.
//   chain: one SIMD group runs multiply-adds in which each needs the result of the one before. Our shader compiler (NAK, sm70.rs, instr_latency)
//          puts a fixed wait of 6 clocks into every such step on Volta, and the card waits exactly that long: clock = 6 * steps / time. A second
//          chain twice as long must take twice as long; the difference of the two takes start-up costs out.
//   floor: the whole card runs multiply-adds that do not wait for each other. A V100 has 5120 units for them and each finishes at most one per
//          clock, so the clock cannot be lower than multiply-adds / time / 5120. This one needs no knowledge of the compiler.
// Ends with 0 only when every result was right and no command buffer failed.
// build: clang -arch x86_64 -O2 -fobjc-arc -framework Foundation -framework Metal -framework CoreGraphics nvvcompute.m -o nvvcompute
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <dispatch/dispatch.h>

static NSString *const kSource = @R"MSL(
#include <metal_stdlib>
using namespace metal;
#define S4(x)  x = fma(x, a, b); x = fma(x, a, b); x = fma(x, a, b); x = fma(x, a, b);
#define S16(x) S4(x) S4(x) S4(x) S4(x)
#define S64(x) S16(x) S16(x) S16(x) S16(x)
kernel void chain(device float *out [[buffer(0)]], constant uint &loops [[buffer(1)]], constant float2 &k [[buffer(2)]], uint i [[thread_position_in_grid]])
{
    float x = float(i), a = k.x, b = k.y;
    for (uint n = 0; n < loops; n++) { S64(x) S64(x) S64(x) S64(x) }
    out[i] = x;
}
#define V4  p = fma(p, a, b); q = fma(q, a, b); r = fma(r, a, b); s = fma(s, a, b);
#define V16 V4 V4 V4 V4
#define V64 V16 V16 V16 V16
kernel void peak(device float *out [[buffer(0)]], constant uint &loops [[buffer(1)]], constant float2 &k [[buffer(2)]], uint i [[thread_position_in_grid]])
{
    float4 p = float4(i, i + 1, i + 2, i + 3), q = p + 4, r = p + 8, s = p + 12; const float a = k.x, b = k.y;
    for (uint n = 0; n < loops; n++) { V64 }
    p += q + r + s; if (p.x + p.y + p.z + p.w == 12345.678f) out[i & 255] = 1;
}
inline uint mix1(uint x) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x * 2654435761u + 0x9e3779b9u; }
kernel void hash(device uint *out [[buffer(0)]], constant uint2 &p [[buffer(1)]], uint i [[thread_position_in_grid]])
{
    uint x = i ^ p.x;
    for (uint n = 0; n < p.y; n++) x = mix1(x);
    out[i] = x;
}
// c = a * b, 512 x 512, whole numbers small enough that float is exact
kernel void matmul(device const float *A [[buffer(0)]], device const float *B [[buffer(1)]], device float *C [[buffer(2)]], uint2 g [[thread_position_in_grid]])
{
    float s = 0;
    for (uint k = 0; k < 512; k++) s = fma(A[g.y * 512 + k], B[k * 512 + g.x], s);
    C[g.y * 512 + g.x] = s;
}
kernel void fill(device uint *m [[buffer(0)]], constant uint &seed [[buffer(1)]], uint i [[thread_position_in_grid]]) { m[i] = mix1(i ^ seed); }
kernel void check(device const uint *m [[buffer(0)]], constant uint &seed [[buffer(1)]], device atomic_uint *bad [[buffer(2)]], uint i [[thread_position_in_grid]])
{ if (m[i] != mix1(i ^ seed)) atomic_fetch_add_explicit(bad, 1u, memory_order_relaxed); }
)MSL";

static id<MTLDevice> dev; static id<MTLCommandQueue> q; static id<MTLLibrary> lib; static unsigned long failed;
static id<MTLComputePipelineState> kernelNamed(NSString *n)
{
    NSError *e = nil; id<MTLComputePipelineState> p = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:n] error:&e];
    if (!p) { fprintf(stderr, "nvvcompute: %s: %s\n", n.UTF8String, e.localizedDescription.UTF8String); exit(2); }
    return p;
}
static double finish(id<MTLCommandBuffer> cb)       // seconds the card spent on it
{
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) { failed++; fprintf(stderr, "command buffer failed: %s\n", cb.error.localizedDescription.UTF8String); }
    return cb.GPUEndTime - cb.GPUStartTime;
}
static double chainRun(id<MTLComputePipelineState> p, id<MTLBuffer> out, uint32_t loops)
{
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder]; const float k[2] = { 0.999f, 0.5f };
    [c setComputePipelineState:p]; [c setBuffer:out offset:0 atIndex:0]; [c setBytes:&loops length:4 atIndex:1]; [c setBytes:k length:8 atIndex:2];
    [c dispatchThreads:MTLSizeMake(32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)]; [c endEncoding];
    return finish(cb);
}
static int up(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
static unsigned long disturbed;   // pairs of timed runs that gave no clock
static double clockMHz(id<MTLComputePipelineState> p, id<MTLBuffer> out)
{
    const uint32_t n = 100000;                       // 25.6 million steps, about 75 ms
    // other work on the card can hold up the shorter run until it takes longer than the longer one: no clock follows from that pair
    for (int t = 0; t < 3; t++) {
        const double one = chainRun(p, out, n), two = chainRun(p, out, 2 * n);
        if (two > one) return 6.0 * 256.0 * n / (two - one) / 1e6;
        disturbed++;
    }
    return 0;
}
// 5120 units, 16 threads for each, 256 multiply-adds a loop (16 times V4, which is four steps of four floats)
static double floorMHz(id<MTLComputePipelineState> p, id<MTLBuffer> out)
{
    const uint32_t loops = 20000, threads = 5120 * 16; const float k[2] = { 0.999f, 0.5f };
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
    [c setComputePipelineState:p]; [c setBuffer:out offset:0 atIndex:0]; [c setBytes:&loops length:4 atIndex:1]; [c setBytes:k length:8 atIndex:2];
    [c dispatchThreads:MTLSizeMake(threads, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)]; [c endEncoding];
    const double t = finish(cb);
    return t > 0 ? 256.0 * loops * threads / t / 5120 / 1e6 : 0;
}
static uint32_t mix1(uint32_t x) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x * 2654435761u + 0x9e3779b9u; }

int main(int argc, char **argv) { @autoreleasepool {
    const bool soak = argc == 3 && !strcmp(argv[1], "soak");
    if (!soak && !(argc == 2 && !strcmp(argv[1], "clock"))) { fprintf(stderr, "usage: nvvcompute clock | soak MINUTES\n"); return 2; }
    for (id<MTLDevice> d in MTLCopyAllDevices()) if ([d.name containsString:@"NVIDIA"] || [d.name containsString:@"Tesla"]) dev = d;
    if (!dev) { fprintf(stderr, "nvvcompute: no NVIDIA card in Metal\n"); return 2; }
    MTLCompileOptions *o = [MTLCompileOptions new]; o.mathMode = MTLMathModeSafe; NSError *e = nil;
    lib = [dev newLibraryWithSource:kSource options:o error:&e]; q = [dev newCommandQueue];
    if (!lib) { fprintf(stderr, "nvvcompute: %s\n", e.localizedDescription.UTF8String); return 2; }
    printf("card %s\n", dev.name.UTF8String);
    id<MTLComputePipelineState> chain = kernelNamed(@"chain");
    id<MTLBuffer> small = [dev newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    if (!soak) {
        // the median: while the card is still speeding up, the longer chain runs faster than the shorter one and the difference is too small
        id<MTLComputePipelineState> peak = kernelNamed(@"peak"); double chainOf[11], floorOf[11];
        for (int i = 0; i < 11; i++) { chainOf[i] = clockMHz(chain, small); floorOf[i] = floorMHz(peak, small); printf("chain_mhz %.0f  floor_mhz %.0f\n", chainOf[i], floorOf[i]); }
        qsort(chainOf, 11, sizeof(double), up); qsort(floorOf, 11, sizeof(double), up); const double best = floorOf[5];
        printf("chain %.0f\nfloor %.0f\nfailed %lu\n", chainOf[5], floorOf[5], failed);
        return failed || best <= 0;
    }
    id<MTLComputePipelineState> hash = kernelNamed(@"hash"), mat = kernelNamed(@"matmul"), fill = kernelNamed(@"fill"), check = kernelNamed(@"check");
    enum { kN = 1 << 22, kM = 512 * 512 }; const NSUInteger big = 1ull << 30;
    id<MTLBuffer> h = [dev newBufferWithLength:kN * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> A = [dev newBufferWithLength:kM * 4 options:MTLResourceStorageModeShared], B = [dev newBufferWithLength:kM * 4 options:MTLResourceStorageModeShared],
                  C = [dev newBufferWithLength:kM * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> v1 = [dev newBufferWithLength:big options:MTLResourceStorageModePrivate], v2 = [dev newBufferWithLength:big options:MTLResourceStorageModePrivate];
    if (!h || !A || !B || !C || !v1 || !v2) { fprintf(stderr, "nvvcompute: no memory\n"); return 2; }
    float *a = A.contents, *b = B.contents; for (int i = 0; i < kM; i++) { a[i] = mix1(i) % 64; b[i] = mix1(i + kM) % 64; }
    const uint32_t rounds = 4096; const uint32_t seeds[2] = { 0x13579bdf, 0x2468ace1 };
    uint32_t *want[2]; for (int s = 0; s < 2; s++) { uint32_t *w = want[s] = malloc(kN * 4); const uint32_t sd = seeds[s];
        dispatch_apply(256, dispatch_get_global_queue(0, 0), ^(size_t t) { for (size_t i = t * (kN / 256); i < (t + 1) * (kN / 256); i++) { uint32_t x = (uint32_t)i ^ sd; for (uint32_t n = 0; n < rounds; n++) x = mix1(x); w[i] = x; } }); }
    float *wantC = calloc(kM, 4); dispatch_apply(512, dispatch_get_global_queue(0, 0), ^(size_t y) { for (int k = 0; k < 512; k++) for (int x = 0; x < 512; x++) wantC[y * 512 + x] += a[y * 512 + k] * b[k * 512 + x]; });
    unsigned long wrong = 0, passes = 0; double busy = 0, lo = 1e9, hi = 0; const double t0 = CFAbsoluteTimeGetCurrent(), end = t0 + atof(argv[2]) * 60; double said = t0;
    for (; CFAbsoluteTimeGetCurrent() < end; passes++) @autoreleasepool {
        const uint32_t s = passes & 1, sd = (uint32_t)passes * 2654435761u; uint32_t p[2] = { seeds[s], rounds };
        memset(h.contents, 0, h.length); memset(C.contents, 0, C.length); ((uint32_t *)small.contents)[256] = 0;
        id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
        [c setComputePipelineState:hash]; [c setBuffer:h offset:0 atIndex:0]; [c setBytes:p length:8 atIndex:1]; [c dispatchThreads:MTLSizeMake(kN, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
        [c setComputePipelineState:mat]; [c setBuffer:A offset:0 atIndex:0]; [c setBuffer:B offset:0 atIndex:1]; [c setBuffer:C offset:0 atIndex:2];
        for (int r = 0; r < 16; r++) [c dispatchThreads:MTLSizeMake(512, 512, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
        [c endEncoding]; busy += finish(cb);
        cb = [q commandBuffer]; c = [cb computeCommandEncoder];
        [c setComputePipelineState:fill]; [c setBuffer:v1 offset:0 atIndex:0]; [c setBytes:&sd length:4 atIndex:1]; [c dispatchThreads:MTLSizeMake(big / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)]; [c endEncoding];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder]; [bl copyFromBuffer:v1 sourceOffset:0 toBuffer:v2 destinationOffset:0 size:big]; [bl endEncoding];
        c = [cb computeCommandEncoder]; [c setComputePipelineState:check]; [c setBuffer:v2 offset:0 atIndex:0]; [c setBytes:&sd length:4 atIndex:1]; [c setBuffer:small offset:1024 atIndex:2];
        [c dispatchThreads:MTLSizeMake(big / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)]; [c endEncoding]; busy += finish(cb);
        const uint32_t *got = h.contents, *w = want[s]; const float *gc = C.contents;
        if (memcmp(got, w, kN * 4)) for (int i = 0; i < kN; i++) wrong += got[i] != w[i];
        if (memcmp(gc, wantC, kM * 4)) for (int i = 0; i < kM; i++) wrong += gc[i] != wantC[i];
        wrong += ((uint32_t *)small.contents)[256];
        const double now = CFAbsoluteTimeGetCurrent();
        if (now - said >= 10) { said = now; const double m = clockMHz(chain, small); if (m < lo) lo = m; if (m > hi) hi = m;
            printf("%5.0f s  passes %lu  wrong %lu  failed %lu  clock_mhz %.0f  busy %.0f%%\n", now - t0, passes + 1, wrong, failed, m, 100 * busy / (now - t0)); fflush(stdout); }
    }
    printf("passes %lu  wrong %lu  failed %lu  clock_mhz %.0f to %.0f  disturbed %lu\n", passes, wrong, failed, lo, hi, disturbed);
    return wrong || failed || !passes;
} }
