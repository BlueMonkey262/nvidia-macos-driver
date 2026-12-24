// SPDX-License-Identifier: GPL-3.0-only
// Two processes use the same surfaces: the first, named like the window server, rewrites them with the CPU and binds them
// without waiting for the card; the second binds each one right after and checks every pixel of the newest picture.
// Build: clang -fobjc-arc -o WindowServer tools/surface_share.m -framework Metal -framework IOSurface -framework Foundation
//        (the name matters: the plugin treats a process called WindowServer specially)
// Run: ./WindowServer [rounds] [surfaces]
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#include <fcntl.h>
#include <spawn.h>
#include <time.h>
#include <unistd.h>
#include <sys/wait.h>
extern char **environ;
enum { W = 1280, H = 800, MAX = 64 };
static double ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static uint32_t px(uint32_t x, uint32_t y, uint32_t f, uint32_t i) { return (x * 7 + y * 4099 + f * 65537 * 3 + i * 1000003) | 0xff000000u; }
static id<MTLTexture> bind(id<MTLDevice> dev, IOSurfaceRef s, MTLTextureUsage use)
{
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    d.usage = use;
    return [dev newTextureWithDescriptor:d iosurface:s plane:0];
}
static id<MTLCommandBuffer> sample(id<MTLCommandQueue> q, id<MTLTexture> t, id<MTLTexture> target)
{
    id<MTLCommandBuffer> cb = [q commandBuffer];
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target; rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    id<MTLRenderCommandEncoder> re = [cb renderCommandEncoderWithDescriptor:rp];
    [re setFragmentTexture:t atIndex:0]; [re endEncoding];
    return cb;
}
static size_t check(id<MTLDevice> dev, id<MTLCommandQueue> q, id<MTLTexture> t, id<MTLTexture> target, uint32_t f, uint32_t i)
{
    id<MTLBuffer> out = [dev newBufferWithLength:(size_t)W * H * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = sample(q, t, target);
    id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
               toBuffer:out destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:0];
    [be endEncoding]; [cb commit]; [cb waitUntilCompleted];
    const uint32_t *g = out.contents; size_t bad = 0;
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) bad += g[y * W + x] != px(x, y, f, i);
    return bad;
}
int main(int argc, char **argv)
{
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [dev newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [dev newTextureWithDescriptor:td];
        IOSurfaceRef s[MAX]; uint32_t ids[MAX], n;
        if (argc > 1 && !strcmp(argv[1], "reader")) {
            uint32_t f; int wrong = 0;
            if (read(3, &n, 4) != 4 || read(3, ids, n * 4) != (ssize_t)(n * 4)) return 2;
            for (uint32_t i = 0; i < n; i++) if (!(s[i] = IOSurfaceLookup(ids[i]))) { n = 0; }
            while (read(3, &f, 4) == 4) @autoreleasepool {
                int32_t bad = n ? 0 : -1;
                for (uint32_t i = 0; i < n; i++) bad += check(dev, q, bind(dev, s[i], MTLTextureUsageShaderRead), target, f, i) != 0;
                wrong += bad; if (write(4, &bad, 4) != 4) break;
            }
            return wrong != 0;
        }
        const uint32_t rounds = argc > 1 ? (uint32_t)atoi(argv[1]) : 60; n = argc > 2 ? (uint32_t)atoi(argv[2]) : 40; if (n > MAX) n = MAX;
        for (uint32_t i = 0; i < n; i++) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            s[i] = IOSurfaceCreate((__bridge CFDictionaryRef)@{ (id)kIOSurfaceWidth : @(W), (id)kIOSurfaceHeight : @(H), (id)kIOSurfaceBytesPerElement : @4,
                (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'), (id)kIOSurfaceIsGlobal : @YES });
#pragma clang diagnostic pop
            ids[i] = IOSurfaceGetID(s[i]);
        }
        int to[2], from[2]; if (pipe(to) || pipe(from)) return 2;
        posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
        const int hi0 = fcntl(to[0], F_DUPFD, 20), hi1 = fcntl(from[1], F_DUPFD, 20);
        fcntl(to[1], F_SETFD, FD_CLOEXEC); fcntl(from[0], F_SETFD, FD_CLOEXEC);
        posix_spawn_file_actions_adddup2(&fa, hi0, 3); posix_spawn_file_actions_adddup2(&fa, hi1, 4);
        char *av[] = { argv[0], "reader", NULL }; pid_t pid;
        if (posix_spawn(&pid, argv[0], &fa, NULL, av, environ)) return 2;
        close(hi0); close(hi1); close(to[0]); close(from[1]);
        if (write(to[1], &n, 4) != 4 || write(to[1], ids, n * 4) != (ssize_t)(n * 4)) return 2;
        double total = 0, worst = 0; int other = 0, own = 0;
        for (uint32_t f = 1; f <= rounds; f++) @autoreleasepool {
            for (uint32_t i = 0; i < n; i++) {
                IOSurfaceLock(s[i], 0, NULL);
                uint32_t *d = IOSurfaceGetBaseAddress(s[i]); const size_t row = IOSurfaceGetBytesPerRow(s[i]) / 4;
                for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) d[y * row + x] = px(x, y, f, i);
                IOSurfaceUnlock(s[i], 0, NULL);
            }
            const double t0 = ms();
            for (uint32_t i = 0; i < n; i++) [sample(q, bind(dev, s[i], MTLTextureUsageShaderRead), target) commit];
            const double took = ms() - t0; total += took; if (took > worst) worst = took;
            int32_t bad = 0; if (write(to[1], &f, 4) != 4 || read(from[0], &bad, 4) != 4) { printf("the reader is gone\n"); return 2; }
            if (bad < 0) { printf("the reader cannot open the surfaces\n"); return 2; }
            other += bad; own += check(dev, q, bind(dev, s[f % n], MTLTextureUsageShaderRead), target, f, f % n) != 0;
        }
        close(to[1]); waitpid(pid, NULL, 0);
        printf("%u rounds of %u surfaces: %d wrong in the other process, %d wrong here, binding all %.2f ms, worst %.2f ms\n", rounds, n, other, own, total / rounds, worst);
        return other || own;
    }
}
