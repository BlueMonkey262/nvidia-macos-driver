/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvvreuse.m: surfaces that come and go. Each round makes a surface, fills it with the CPU, has the card copy it out, compares, then draws
 * into it with the card and frees it. The system gives a freed surface's number to a later one, and a driver that remembers
 * something by number then takes the new surface for the old one.
 *
 *   nvvreuse [ROUNDS]          default 600, one plane (BGRA) and two planes (420v) in turn; exit 0 when every pixel was right
 *
 * clang -arch x86_64 -O2 -fobjc-arc -framework Foundation -framework Metal -framework IOSurface -framework CoreGraphics nvvreuse.m -o nvvreuse
 */
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
enum { W = 512, H = 512 };
int main(int argc, char **argv)
{
    @autoreleasepool {
        const int rounds = argc > 1 ? atoi(argv[1]) : 600; int wrong[2] = { 0, 0 }, reused = 0, failed = 0;
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q || rounds < 1) { fprintf(stderr, "no Metal device\n"); return 2; }
        id<MTLBuffer> out = [dev newBufferWithLength:W * H * 4 options:MTLResourceStorageModeShared]; NSMutableSet *seen = [NSMutableSet new];
        for (int r = 0; r < rounds; r++) @autoreleasepool {
            const int two = r & 1; const uint8_t want = (uint8_t)(r * 37 + 11); const size_t row = two ? W : W * 4;
            NSDictionary *d = two ? @{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfacePixelFormat: @((uint32_t)'420v'), (id)kIOSurfaceAllocSize: @(W * H * 3 / 2 + 16384),
                    (id)kIOSurfacePlaneInfo: @[ @{ (id)kIOSurfacePlaneWidth: @(W), (id)kIOSurfacePlaneHeight: @(H), (id)kIOSurfacePlaneBytesPerElement: @1, (id)kIOSurfacePlaneBytesPerRow: @(W), (id)kIOSurfacePlaneOffset: @0, (id)kIOSurfacePlaneSize: @(W * H) },
                                                @{ (id)kIOSurfacePlaneWidth: @(W / 2), (id)kIOSurfacePlaneHeight: @(H / 2), (id)kIOSurfacePlaneBytesPerElement: @2, (id)kIOSurfacePlaneBytesPerRow: @(W), (id)kIOSurfacePlaneOffset: @(W * H), (id)kIOSurfacePlaneSize: @(W * H / 2) } ] }
                : @{ (id)kIOSurfaceWidth: @(W), (id)kIOSurfaceHeight: @(H), (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'), (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(W * 4) };
            IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)d); if (!s) { failed++; continue; }
            NSNumber *number = @(IOSurfaceGetID(s)); reused += [seen containsObject:number]; [seen addObject:number];
            // the card's own drawing leaves a higher count of changes than one write by the CPU: only some more writes meet it
            for (int k = 0; k < r / 2 % 5; k++) { IOSurfaceLock(s, 0, NULL); IOSurfaceUnlock(s, 0, NULL); }
            IOSurfaceLock(s, 0, NULL); memset(two ? IOSurfaceGetBaseAddressOfPlane(s, 0) : IOSurfaceGetBaseAddress(s), want, row * H); IOSurfaceUnlock(s, 0, NULL);
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:two ? MTLPixelFormatR8Unorm : MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
            td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModeManaged;
            id<MTLTexture> t = [dev newTextureWithDescriptor:td iosurface:s plane:0]; memset(out.contents, ~want, W * H * 4);
            id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:row * H];
            [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
            if (!t || cb.status != MTLCommandBufferStatusCompleted) failed++;
            else { const uint8_t *p = out.contents; size_t bad = 0; for (size_t i = 0; i < row * H; i++) bad += p[i] != want; wrong[two] += bad != 0; }
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor]; pass.colorAttachments[0].texture = t; pass.colorAttachments[0].loadAction = MTLLoadActionClear; pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            cb = [q commandBuffer]; [[cb renderCommandEncoderWithDescriptor:pass] endEncoding]; [cb commit]; [cb waitUntilCompleted]; CFRelease(s);
        }
        const BOOL ok = !wrong[0] && !wrong[1] && !failed;
        printf("%s: %d surfaces, %d with a number used before; wrong: one plane %d, two planes %d; failed %d\n", ok ? "PASS" : "FAIL", rounds, reused, wrong[0], wrong[1], failed);
        return !ok;
    }
}
