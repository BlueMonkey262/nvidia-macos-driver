// vt_h264_encode IN.nv12 WIDTH HEIGHT OUT.264 [KBITS [FPS [LOOPS]]]: encodes raw pictures through VideoToolbox the way a streaming
// host does (real time, no reordering, low latency asked for) and says which encoder macOS picked and how long pictures took.
// Metal is touched first, as in every app with a window: that is what loads the driver's plugin and registers its encoder.
// VT_HEVC=1: HEVC Main. VT_TEN=1: HEVC Main 10, the 8-bit pictures as 10-bit ones. VT_SOFTWARE=1: Apple's software encoder, for comparison. VT_FULL=1: the pictures are full range (420f), as Sunshine sends them. clang -fobjc-arc ... -framework Foundation -framework Metal
// -framework VideoToolbox -framework CoreMedia -framework CoreVideo
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>

static FILE *out; static double started[4096], sum, worst; static int done, failed; static dispatch_semaphore_t room;
static bool ten(void) { return getenv("VT_TEN") != NULL; }
static bool hevc(void) { return getenv("VT_HEVC") != NULL || ten(); }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static void put(void *ctx, void *ref, OSStatus st, VTEncodeInfoFlags f, CMSampleBufferRef sb)
{
    const double ms = now() - started[(intptr_t)ref & 4095]; sum += ms; if (ms > worst) worst = ms;
    done++;
    if (st || !sb) { failed++; dispatch_semaphore_signal(room); return; }
    static const uint8_t code[4] = { 0, 0, 0, 1 };
    CFArrayRef at = CMSampleBufferGetSampleAttachmentsArray(sb, false);
    if (!at || !CFDictionaryContainsKey(CFArrayGetValueAtIndex(at, 0), kCMSampleAttachmentKey_NotSync))
        for (size_t i = 0; i < (hevc() ? 3 : 2); i++) {
            const uint8_t *p; size_t n; CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sb);
            if (!(hevc() ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex)(fd, i, &p, &n, NULL, NULL)) { fwrite(code, 1, 4, out); fwrite(p, 1, n, out); }
        }
    CMBlockBufferRef b = CMSampleBufferGetDataBuffer(sb); const size_t len = CMBlockBufferGetDataLength(b);
    NSMutableData *d = [NSMutableData dataWithLength:len]; CMBlockBufferCopyDataBytes(b, 0, len, d.mutableBytes);
    const uint8_t *p = d.bytes;
    for (size_t o = 0; o + 4 <= len;) { const uint32_t n = CFSwapInt32BigToHost(*(const uint32_t *)(p + o)); if (o + 4 + n > len) break; fwrite(code, 1, 4, out); fwrite(p + o + 4, 1, n, out); o += 4 + n; }
    dispatch_semaphore_signal(room);
}

int main(int argc, char **argv)
{ @autoreleasepool {
    if (argc < 5) { fprintf(stderr, "usage: %s IN.nv12 WIDTH HEIGHT OUT.264 [KBITS [FPS [LOOPS]]]\n", argv[0]); return 2; }
    const int W = atoi(argv[2]), H = atoi(argv[3]), kbits = argc > 5 ? atoi(argv[5]) : 15000, fps = argc > 6 ? atoi(argv[6]) : 60, loops = argc > 7 ? atoi(argv[7]) : 1;
    NSData *in = [NSData dataWithContentsOfFile:@(argv[1]) options:NSDataReadingMappedIfSafe error:nil];
    const size_t frame = (size_t)W * H * 3 / 2; const int have = (int)(in.length / frame);
    if (!have || !(out = fopen(argv[4], "wb"))) { fprintf(stderr, "no pictures, or no output\n"); return 1; }
    room = dispatch_semaphore_create(getenv("VT_SOFTWARE") ? 64 : 3);   // Apple's software encoder holds pictures back
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); if (!dev) dev = MTLCopyAllDevices().firstObject;
    NSDictionary *spec = getenv("VT_SOFTWARE") ? @{ (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @NO }
                                               : @{ (id)kVTVideoEncoderSpecification_EnableHardwareAcceleratedVideoEncoder: @YES };
    VTCompressionSessionRef s = NULL;
    OSStatus st = VTCompressionSessionCreate(NULL, W, H, hevc() ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264, (__bridge CFDictionaryRef)spec,
        (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferPixelFormatTypeKey: @(ten() ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : getenv("VT_FULL") ? kCVPixelFormatType_420YpCbCr8BiPlanarFullRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange), (id)kCVPixelBufferIOSurfacePropertiesKey: @{} }, NULL, put, NULL, &s);
    if (st) { fprintf(stderr, "no session: %d\n", (int)st); return 1; }
    VTSessionSetProperty(s, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    VTSessionSetProperty(s, kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFNumberRef)@(fps));
    VTSessionSetProperty(s, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)@(kbits * 1000));
    VTSessionSetProperty(s, kVTCompressionPropertyKey_ProfileLevel, ten() ? kVTProfileLevel_HEVC_Main10_AutoLevel : hevc() ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
    CFStringRef ident = NULL; VTSessionCopyProperty(s, kVTCompressionPropertyKey_EncoderID, NULL, &ident);
    CFBooleanRef hw = NULL; VTSessionCopyProperty(s, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
    printf("Metal %s; encoder %s, hardware %s\n", dev.name.UTF8String ?: "none", ident ? [(__bridge NSString *)ident UTF8String] : "?", hw == kCFBooleanTrue ? "yes" : "no");
    const double t0 = now(); const int total = have * loops;
    for (int i = 0; i < total; i++) {
        CVPixelBufferRef pb = NULL;
        if (CVPixelBufferPoolCreatePixelBuffer(NULL, VTCompressionSessionGetPixelBufferPool(s), &pb)) { fprintf(stderr, "no picture buffer\n"); break; }
        CVPixelBufferLockBaseAddress(pb, 0);
        const uint8_t *src = (const uint8_t *)in.bytes + frame * (size_t)(i % have);
        for (int pl = 0; pl < 2; pl++) {
            uint8_t *dst = CVPixelBufferGetBaseAddressOfPlane(pb, (size_t)pl); const size_t bpr = CVPixelBufferGetBytesPerRowOfPlane(pb, (size_t)pl);
            for (int y = 0; y < H >> pl; y++, src += W) {
                if (ten()) { uint16_t *d = (uint16_t *)(dst + (size_t)y * bpr); for (int x = 0; x < W; x++) d[x] = (uint16_t)(src[x] << 8); }
                else memcpy(dst + (size_t)y * bpr, src, (size_t)W);
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
        dispatch_semaphore_wait(room, DISPATCH_TIME_FOREVER);
        started[i & 4095] = now();
        st = VTCompressionSessionEncodeFrame(s, pb, CMTimeMake(i, fps), kCMTimeInvalid, NULL, (void *)(intptr_t)i, NULL);
        CVPixelBufferRelease(pb);
        if (st) { fprintf(stderr, "picture %d refused: %d\n", i, (int)st); failed++; dispatch_semaphore_signal(room); }
    }
    VTCompressionSessionCompleteFrames(s, kCMTimeInvalid);
    const double t = now() - t0; fclose(out);
    printf("%d of %d pictures, %d failed, %.0f per second, %.2f ms from hand-over to stream, longest %.1f ms\n", done, total, failed, done * 1000 / t, done ? sum / done : 0, worst);
    VTCompressionSessionInvalidate(s); return failed || done != total;
} }
