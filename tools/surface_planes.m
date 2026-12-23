// SPDX-License-Identifier: GPL-3.0-only
// Uploads two-plane 4K video surfaces the way the window server does (a new texture for each plane of each picture) and
// checks that every byte reaches the card. Prints the time the binding thread spends per picture.
// Build: clang -fobjc-arc -o WindowServer tools/surface_planes.m -framework Metal -framework CoreVideo -framework IOSurface
//        -framework Foundation   (the name matters: the plugin treats a process called WindowServer specially)
// Run: ./WindowServer [pictures]
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurface.h>
#include <time.h>
enum { W = 3840, H = 2160, SURFACES = 6 };
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
int main(int argc, char **argv)
{
    @autoreleasepool {
        const int n = argc > 1 ? atoi(argv[1]) : 60;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue];
        CVPixelBufferRef pic[SURFACES];
        for (int i = 0; i < SURFACES; i++)
            CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange,
                                (__bridge CFDictionaryRef)@{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{} }, &pic[i]);
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td];
        double total = 0, worst = 0; int wrong = 0;
        for (int f = 0; f < n; f++) @autoreleasepool {
            IOSurfaceRef s = CVPixelBufferGetIOSurface(pic[f % SURFACES]);
            IOSurfaceLock(s, 0, NULL);
            for (int p = 0; p < 2; p++) {
                uint16_t *d = IOSurfaceGetBaseAddressOfPlane(s, p); const size_t row = IOSurfaceGetBytesPerRowOfPlane(s, p) / 2;
                for (size_t y = 0; y < (size_t)H >> p; y++) for (size_t x = 0; x < W; x++) d[y * row + x] = (uint16_t)(x * 7 + y * 13 + f * 977 + p * 5);
            }
            IOSurfaceUnlock(s, 0, NULL);
            id<MTLTexture> t[2];
            const double t0 = ms();
            for (int p = 0; p < 2; p++) {
                MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:p ? MTLPixelFormatRG16Unorm : MTLPixelFormatR16Unorm
                                                                                             width:W >> p height:H >> p mipmapped:NO];
                t[p] = [dev newTextureWithDescriptor:d iosurface:s plane:p];
            }
            id<MTLCommandBuffer> cb = [q commandBuffer];
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
            [re setFragmentTexture:t[0] atIndex:0]; [re setFragmentTexture:t[1] atIndex:1];
            [re endEncoding];
            const double took = ms() - t0; total += took; if (took > worst) worst = took;
            id<MTLBuffer> out = [dev newBufferWithLength:(size_t)W * 2 * H * 3 / 2 options:MTLResourceStorageModeShared];
            id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
            [be copyFromTexture:t[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                       toBuffer:out destinationOffset:0 destinationBytesPerRow:W * 2 destinationBytesPerImage:0];
            [be copyFromTexture:t[1] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W / 2, H / 2, 1)
                       toBuffer:out destinationOffset:(size_t)W * 2 * H destinationBytesPerRow:W * 2 destinationBytesPerImage:0];
            [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
            const uint16_t *g = out.contents; size_t bad = 0;
            for (int p = 0; p < 2; p++) for (size_t y = 0; y < (size_t)H >> p; y++) for (size_t x = 0; x < W; x++)
                bad += g[(p ? (size_t)W * H : 0) + y * W + x] != (uint16_t)(x * 7 + y * 13 + f * 977 + p * 5);
            if (bad) { wrong++; if (wrong < 4) printf("picture %d: %zu wrong samples\n", f, bad); }
        }
        printf("%d pictures, %d wrong, binding %.2f ms each, worst %.2f ms\n", n, wrong, total / n, worst);
        return wrong ? 1 : 0;
    }
}
