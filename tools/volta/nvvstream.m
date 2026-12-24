// nvvstream avc1|hvc1 [W H FPS PICTURES]: video pictures the card draws itself, as a screen capture does, through the hardware
// encoder in real time. Apple's software decoder then shows what came out, and both planes are compared with what was drawn.
//   clang -arch x86_64 -mmacosx-version-min=15.0 -O2 -fobjc-arc -framework Foundation -framework Metal -framework VideoToolbox
//     -framework CoreMedia -framework CoreVideo -framework IOSurface tools/volta/nvvstream.m -o nvvstream
// NVVSTREAM_LOCK=1 locks each picture for the CPU before it is encoded, as Sunshine does with every captured frame.
// NVVSTREAM_QOS=1 runs its own thread at the priority of an app's user interface (Sunshine's threads have the default one).
// NVENC_SURFACE_VRAM=0 in front of it takes the older way: read back, then uploaded again. Exit 0: every picture came and is right.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <Metal/Metal.h>
#import <pthread/qos.h>
enum { kMax = 240 };
static int W = 1920, H = 1080, N = 120, FPS = 120, encBad, decBad, decN;
static CVPixelBufferRef src[kMax]; static CFAbsoluteTime began[kMax], ended[kMax]; static double psnr[kMax][2], step[3][kMax];
static NSMutableArray *out;
static NSString *const shader = @"#include <metal_stdlib>\nusing namespace metal;\n"
"struct V { float4 p [[position]]; };\n"
"vertex V v(uint i [[vertex_id]]) { return { float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1) }; }\n"
"fragment float4 y(V in [[stage_in]], constant float &t [[buffer(0)]]) { float2 q = in.p.xy;\n"
"  return (126 + 60 * sin((q.x + t * 4) * .013) * cos((q.y - t * 2) * .017) + 30 * float((int((q.x + t * 3) / 48) + int(q.y / 48)) & 1)) / 255; }\n"
"fragment float4 c(V in [[stage_in]], constant float &t [[buffer(0)]]) { float2 q = in.p.xy;\n"
"  return float4(128 + 60 * sin((q.x + t * 2) * .01), 128 + 60 * cos((q.y + t * 2) * .012), 0, 0) / 255; }\n";
static void encoded(void *a, void *b, OSStatus s, VTEncodeInfoFlags f, CMSampleBufferRef sb) {
    if (s || !sb || !CMSampleBufferDataIsReady(sb)) { encBad++; return; }
    ended[CMSampleBufferGetPresentationTimeStamp(sb).value] = CFAbsoluteTimeGetCurrent();
    @synchronized (out) { [out addObject:(__bridge id)sb]; }
}
static void decoded(void *r, void *x, OSStatus s, VTDecodeInfoFlags f, CVImageBufferRef b, CMTime at, CMTime d) {
    if (s || !b) { decBad++; return; }
    const int i = (int)at.value; CVPixelBufferLockBaseAddress(b, 1); CVPixelBufferLockBaseAddress(src[i], 1);
    for (int p = 0; p < 2; p++) {
        const uint8_t *m = CVPixelBufferGetBaseAddressOfPlane(b, p), *n = CVPixelBufferGetBaseAddressOfPlane(src[i], p); double e = 0;
        const size_t rm = CVPixelBufferGetBytesPerRowOfPlane(b, p), rn = CVPixelBufferGetBytesPerRowOfPlane(src[i], p); const int h = p ? H / 2 : H;
        for (int y = 0; y < h; y++) for (int q = 0; q < W; q++) { const int g = m[y * rm + q] - n[y * rn + q]; e += g * g; }
        e /= (double)W * h; psnr[i][p] = e ? 10 * log10(65025 / e) : 99;
    }
    decN++; CVPixelBufferUnlockBaseAddress(b, 1); CVPixelBufferUnlockBaseAddress(src[i], 1);
}
static int byValue(const void *a, const void *b) { const double x = *(const double *)a, y = *(const double *)b; return (x > y) - (x < y); }
int main(int argc, char **argv) { @autoreleasepool {
    if (argc != 2 && argc != 6) { fprintf(stderr, "usage: nvvstream avc1|hvc1 [W H FPS PICTURES]\n"); return 2; }
    if (argc == 6) { W = atoi(argv[2]); H = atoi(argv[3]); FPS = atoi(argv[4]); N = atoi(argv[5]); }
    if (W < 128 || H < 128 || (W | H) & 1 || FPS < 1 || N < 1 || N > kMax) { fprintf(stderr, "even sizes from 128, up to %d pictures\n", kMax); return 2; }
    { const char *k = getenv("NVVSTREAM_QOS"); pthread_set_qos_class_self_np(k && k[0] == '1' ? QOS_CLASS_USER_INTERACTIVE : QOS_CLASS_DEFAULT, 0); }
    const BOOL hevc = !strcmp(argv[1], "hvc1"); out = [NSMutableArray array]; NSError *err = nil;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue];
    id<MTLLibrary> lib = [dev newLibraryWithSource:shader options:nil error:&err]; id<MTLRenderPipelineState> ps[2]; id<MTLTexture> tex[kMax][2];
    for (int p = 0; p < 2; p++) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new]; d.vertexFunction = [lib newFunctionWithName:@"v"];
        d.fragmentFunction = [lib newFunctionWithName:p ? @"c" : @"y"]; d.colorAttachments[0].pixelFormat = p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm;
        if (!(ps[p] = [dev newRenderPipelineStateWithDescriptor:d error:&err])) { fprintf(stderr, "pipeline: %s\n", err.description.UTF8String); return 1; }
    }
    for (int i = 0; i < N; i++) {
        CVPixelBufferCreate(0, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{},
            (id)kCVPixelBufferMetalCompatibilityKey: @YES }, &src[i]);
        for (int p = 0; p < 2; p++) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm width:p ? W / 2 : W height:p ? H / 2 : H mipmapped:NO];
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeManaged;
            if (!(tex[i][p] = [dev newTextureWithDescriptor:d iosurface:CVPixelBufferGetIOSurface(src[i]) plane:p])) { fprintf(stderr, "no texture for plane %d\n", p); return 1; }
        }
    }
    VTCompressionSessionRef s = 0;
    OSStatus r = VTCompressionSessionCreate(0, W, H, hevc ? 'hvc1' : 'avc1', (__bridge CFDictionaryRef)@{ (id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES }, 0, 0, encoded, 0, &s);
    if (r) { printf("%s: no hardware encoder (%d)\n", argv[1], (int)r); return 1; }
    VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue); VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@(60000000)); VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(FPS));
    const char *k = getenv("NVVSTREAM_LOCK"); const BOOL lock = k && k[0] == '1';
    const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    for (int i = 0; i < N; i++) {
        const double wait = t0 + (double)i / FPS - CFAbsoluteTimeGetCurrent(); if (wait > 0) usleep((useconds_t)(wait * 1e6));
        began[i] = CFAbsoluteTimeGetCurrent(); const float t = i; id<MTLCommandBuffer> cb = [q commandBuffer];
        for (int p = 0; p < 2; p++) {
            MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor new]; d.colorAttachments[0].texture = tex[i][p]; d.colorAttachments[0].loadAction = MTLLoadActionDontCare; d.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d]; [e setRenderPipelineState:ps[p]]; [e setFragmentBytes:&t length:sizeof t atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        }
        [cb commit]; [cb waitUntilCompleted]; if (cb.error) { fprintf(stderr, "drawing failed: %s\n", cb.error.description.UTF8String); return 1; }
        const CFAbsoluteTime drawn = CFAbsoluteTimeGetCurrent();
        if (lock) { CVPixelBufferLockBaseAddress(src[i], kCVPixelBufferLock_ReadOnly); CVPixelBufferUnlockBaseAddress(src[i], kCVPixelBufferLock_ReadOnly); }
        const CFAbsoluteTime locked = CFAbsoluteTimeGetCurrent();
        if (VTCompressionSessionEncodeFrame(s, src[i], CMTimeMake(i, FPS), CMTimeMake(1, FPS), 0, 0, 0)) encBad++;
        step[0][i] = (drawn - began[i]) * 1e3; step[1][i] = (locked - drawn) * 1e3; step[2][i] = (CFAbsoluteTimeGetCurrent() - locked) * 1e3;
    }
    VTCompressionSessionCompleteFrames(s, kCMTimeInvalid); const double took = CFAbsoluteTimeGetCurrent() - t0;
    if (!out.count) { printf("%s: nothing came out, failed %d\n", argv[1], encBad); return 1; }
    VTDecompressionSessionRef d = 0; VTDecompressionOutputCallbackRecord cb = { decoded, 0 };
    r = VTDecompressionSessionCreate(0, CMSampleBufferGetFormatDescription((__bridge CMSampleBufferRef)out[0]), (__bridge CFDictionaryRef)@{ (id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO },
        (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange) }, &cb, &d);
    if (r) { printf("no software decoder (%d)\n", (int)r); return 1; }
    for (id x in out) if (VTDecompressionSessionDecodeFrame(d, (__bridge CMSampleBufferRef)x, 0, 0, 0)) decBad++;
    VTDecompressionSessionWaitForAsynchronousFrames(d);
    double ms[kMax], lo[2] = { 999, 999 }; int n = 0;
    for (int i = 0; i < N; i++) { if (ended[i]) ms[n++] = (ended[i] - began[i]) * 1e3; for (int p = 0; p < 2; p++) lo[p] = MIN(lo[p], psnr[i][p]); }
    qsort(ms, n, sizeof *ms, byValue); const BOOL ok = !encBad && !decBad && decN == N && lo[0] >= 30 && lo[1] >= 30;
    printf("%s %dx%d: %d pictures at %.0f a second, failed %d; drawn to encoded: median %.1f, 95%% %.1f, slowest %.1f ms; decoded %d, failed %d; lowest PSNR %.1f dB, colour %.1f dB: %s\n",
           argv[1], W, H, n, N / took, encBad, ms[n / 2], ms[n * 95 / 100], ms[n - 1], decN, decBad, lo[0], lo[1], ok ? "PASS" : "FAIL");
    static const char *const name[3] = { "drawing", "locking", "encode call" };
    for (int k = 0; k < 3; k++) { qsort(step[k], N, sizeof(double), byValue); printf("  %-11s median %.1f, 95%% %.1f, slowest %.1f ms\n", name[k], step[k][N / 2], step[k][N * 95 / 100], step[k][N - 1]); }
    return !ok;
} }
