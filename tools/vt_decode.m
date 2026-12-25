// vt_decode.m: decode the start of a movie through VideoToolbox and compare the hardware decoder with Apple's software one.
//   vt_decode movie [pictures] [libnvencvt.dylib]
// With a library its decoders are registered directly; without one the installed Metal driver registers them.
// VT_SERVICE=1 decodes in macOS's separate decode service (VTDecoderXPCService), as the video wallpaper does.
// VT_METAL=1/2 reads the hardware's pictures through Metal textures instead of the CPU; 2 uses the textures of a surface again.
// VT_LIST=1 prints both checksums of every picture.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#include <dlfcn.h>
#include <sys/resource.h>

typedef struct { NSMutableDictionary *sums; int errors; } Run;

static NSString *sum(CVPixelBufferRef pb)
{
    CC_SHA256_CTX c; CC_SHA256_Init(&c);
    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    const OSType f = CVPixelBufferGetPixelFormatType(pb);
    const size_t bytes = f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ? 2 : 1;
    for (size_t p = 0; p < CVPixelBufferGetPlaneCount(pb); p++) {
        const uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(pb, p);
        const size_t w = CVPixelBufferGetWidthOfPlane(pb, p) * bytes * (p ? 2 : 1);
        for (size_t y = 0; y < CVPixelBufferGetHeightOfPlane(pb, p); y++) CC_SHA256_Update(&c, b + y * CVPixelBufferGetBytesPerRowOfPlane(pb, p), (CC_LONG)w);
    }
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
    uint8_t d[32]; CC_SHA256_Final(d, &c);
    return [NSString stringWithFormat:@"%02x%02x%02x%02x%02x%02x", d[0], d[1], d[2], d[3], d[4], d[5]];
}

static id<MTLDevice> gDev; static id<MTLCommandQueue> gQ; static NSMutableDictionary *gKept; static int gMetal, gReused;
// VT_METAL=1/2: the checksum is made of what the card reads through Metal textures; 2 = one set of textures per surface, used again
static NSString *msum(CVPixelBufferRef pb)
{
    if (!gDev) { gDev = MTLCreateSystemDefaultDevice(); gQ = [gDev newCommandQueue]; gKept = [[NSMutableDictionary alloc] init]; }
    IOSurfaceRef s = CVPixelBufferGetIOSurface(pb); const OSType f = CVPixelBufferGetPixelFormatType(pb);
    const size_t bytes = f == kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange || f == kCVPixelFormatType_420YpCbCr10BiPlanarFullRange ? 2 : 1;
    NSArray *t = gMetal == 2 ? gKept[@(IOSurfaceGetID(s))] : nil; if (t) gReused++;
    if (!t) {
        NSMutableArray *m = [NSMutableArray array];
        for (int p = 0; p < 2; p++) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:bytes == 2 ? (p ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm) : (p ? MTLPixelFormatRG8Unorm : MTLPixelFormatR8Unorm)
                                                     width:CVPixelBufferGetWidthOfPlane(pb, p) height:CVPixelBufferGetHeightOfPlane(pb, p) mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead; [m addObject:[[gDev newTextureWithDescriptor:d iosurface:s plane:p] autorelease]];
        }
        t = m; if (gMetal == 2) gKept[@(IOSurfaceGetID(s))] = m;
    }
    CC_SHA256_CTX c; CC_SHA256_Init(&c); id<MTLBuffer> b[2]; id<MTLCommandBuffer> cb = [gQ commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    for (int p = 0; p < 2; p++) {
        const size_t w = CVPixelBufferGetWidthOfPlane(pb, p), h = CVPixelBufferGetHeightOfPlane(pb, p), row = w * bytes * (p + 1);
        b[p] = [[gDev newBufferWithLength:row * h options:MTLResourceStorageModeShared] autorelease];
        [e copyFromTexture:t[p] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1) toBuffer:b[p] destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * h];
    }
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) return @"failed";
    for (int p = 0; p < 2; p++) CC_SHA256_Update(&c, b[p].contents, (CC_LONG)b[p].length);
    uint8_t d[32]; CC_SHA256_Final(d, &c);
    return [NSString stringWithFormat:@"%02x%02x%02x%02x%02x%02x", d[0], d[1], d[2], d[3], d[4], d[5]];
}

static void out(void *ref, void *frame, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef pb, CMTime pts, CMTime dur)
{
    Run *r = ref;
    @autoreleasepool { @synchronized (r->sums) { if (st || !pb) r->errors++; else r->sums[@(CMTimeGetSeconds(pts))] = !frame ? @"" : (uintptr_t)frame == 2 && gMetal ? msum(pb) : sum(pb); } }
}

static NSMutableDictionary *run(NSArray *samples, CMVideoFormatDescriptionRef fmt, bool hw, bool sums)
{
    static Run r; r = (Run){ [NSMutableDictionary dictionary], 0 };
    VTDecompressionOutputCallbackRecord cb = { out, &r };
    NSMutableDictionary *spec = [@{ (__bridge id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder : @(hw) } mutableCopy];
    CFStringRef *service = getenv("VT_SERVICE") ? dlsym(RTLD_DEFAULT, "kVTVideoDecoderSpecification_EnableSandboxedVideoDecoder") : NULL;
    if (service) spec[(__bridge id)*service] = @YES;
    FourCharCode sub = CMFormatDescriptionGetMediaSubType(fmt);
    NSDictionary *ext = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(fmt);
    const bool ten = sub != kCMVideoCodecType_H264 && [ext[@"BitsPerComponent"] intValue] == 10;
    NSDictionary *dst = @{ (id)kCVPixelBufferPixelFormatTypeKey : @(ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                           (id)kCVPixelBufferIOSurfacePropertiesKey : @{} };
    VTDecompressionSessionRef s = NULL;
    OSStatus st = VTDecompressionSessionCreate(NULL, fmt, (__bridge CFDictionaryRef)spec, (__bridge CFDictionaryRef)dst, &cb, &s);
    if (st) { printf("%s: no session (%d)\n", hw ? "hardware" : "software", (int)st); return nil; }
    CFTypeRef used = NULL; VTSessionCopyProperty(s, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder, NULL, &used);
    CFStringRef *inService = dlsym(RTLD_DEFAULT, "kVTDecompressionPropertyKey_UsingSandboxedVideoDecoder"); CFTypeRef sb = NULL;
    if (inService) VTSessionCopyProperty(s, *inService, NULL, &sb);
    struct rusage a, b; getrusage(RUSAGE_SELF, &a);
    const CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent(); double worst = 0;
    for (id x in samples) {
        const CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
        st = VTDecompressionSessionDecodeFrame(s, (__bridge CMSampleBufferRef)x, sums ? 0 : kVTDecodeFrame_EnableAsynchronousDecompression, sums ? (void *)(uintptr_t)(hw ? 2 : 1) : NULL, NULL);
        if (st) r.errors++;
        const double d = (CFAbsoluteTimeGetCurrent() - t) * 1000; if (d > worst) worst = d;
    }
    VTDecompressionSessionWaitForAsynchronousFrames(s);
    const double t = CFAbsoluteTimeGetCurrent() - t0; getrusage(RUSAGE_SELF, &b);
    const double cpu = (double)(b.ru_utime.tv_sec - a.ru_utime.tv_sec + b.ru_stime.tv_sec - a.ru_stime.tv_sec) + (b.ru_utime.tv_usec - a.ru_utime.tv_usec + b.ru_stime.tv_usec - a.ru_stime.tv_usec) / 1e6;
    printf("%s asked, %s used%s%s: %lu pictures, %d errors, %.2f ms each, worst %.1f ms, %.2f ms CPU each\n", hw ? "hardware" : "software", used == kCFBooleanTrue ? "hardware" : "software",
           sb == kCFBooleanTrue ? " in the service" : "", sums ? " (with checksums)" : "", (unsigned long)r.sums.count, r.errors, t * 1000 / samples.count, worst, cpu * 1000 / samples.count);
    if (used) CFRelease(used);
    if (sb) CFRelease(sb);
    VTDecompressionSessionInvalidate(s); CFRelease(s);
    return r.sums;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        if (argc < 2) return 2;
        const int want = argc > 2 ? atoi(argv[2]) : 60;
        if (argc > 3) {
            void *h = dlopen(argv[3], RTLD_NOW); int (*reg)(int) = h ? dlsym(h, "NVEncVT_RegisterDecoders") : NULL;
            printf("registered: %d\n", reg ? reg(1100) : -1);
        } else MTLCreateSystemDefaultDevice();
        gMetal = getenv("VT_METAL") ? atoi(getenv("VT_METAL")) : 0;
        AVURLAsset *a = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:@(argv[1])]];
        AVAssetTrack *t = [a tracksWithMediaType:AVMediaTypeVideo].firstObject;
        CMVideoFormatDescriptionRef fmt = (__bridge CMVideoFormatDescriptionRef)t.formatDescriptions[0];
        AVAssetReader *r = [AVAssetReader assetReaderWithAsset:a error:nil];
        AVAssetReaderTrackOutput *o = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:t outputSettings:nil];
        [r addOutput:o]; [r startReading];
        NSMutableArray *samples = [NSMutableArray array]; CMSampleBufferRef sb;
        while ((int)samples.count < want && (sb = [o copyNextSampleBuffer])) { if (CMSampleBufferGetNumSamples(sb)) [samples addObject:(__bridge id)sb]; CFRelease(sb); }
        [r cancelReading];
        run(samples, fmt, true, false);
        NSDictionary *h = run(samples, fmt, true, true), *s = run(samples, fmt, false, true);
        int same = 0; for (id k in s) same += [h[k] isEqual:s[k]];
        if (getenv("VT_LIST"))   // one line a picture: time, hardware's checksum, software's
            for (id k in [s.allKeys sortedArrayUsingSelector:@selector(compare:)]) printf("%.4f %s %s\n", [k doubleValue], [h[k] UTF8String] ?: "-", [s[k] UTF8String]);
        if (gMetal) printf("read through Metal, textures used again for %d pictures\n", gReused);
        printf("%d of %lu pictures identical to Apple's software decoder\n", same, (unsigned long)s.count);
        return same != (int)s.count;
    }
}
