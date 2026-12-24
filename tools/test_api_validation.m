// test_api_validation: work of every encoder kind with Metal's API validation on, which Xcode switches on for each app it starts.
// Validation asks a driver's objects things that no app asks; a wrong answer stops the app ("Slice is 0, but the texture at
// attachment 0 has only 0 slices", "encoding in progress"). Starts itself again with MTL_DEBUG_LAYER=1.
// clang -fobjc-arc test_api_validation.m -framework Foundation -framework Metal
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <unistd.h>
static int fails;
static void check(const char *name, BOOL ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", name); fflush(stdout); fails += !ok; }
static id<MTLTexture> target(id<MTLDevice> d, MTLTextureType type, NSUInteger samples, NSUInteger layers)
{
    MTLTextureDescriptor *t = [MTLTextureDescriptor new]; t.textureType = type; t.pixelFormat = MTLPixelFormatBGRA8Unorm; t.width = t.height = 64;
    t.sampleCount = samples; t.arrayLength = layers; t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; t.storageMode = MTLStorageModePrivate;
    return [d newTextureWithDescriptor:t];
}
int main(int argc, char **argv)
{
    if (!getenv("MTL_DEBUG_LAYER")) { setenv("MTL_DEBUG_LAYER", "1", 1); execv(argv[0], argv); return 2; }
    @autoreleasepool {
        id<MTLDevice> d = MTLCreateSystemDefaultDevice(); id<MTLCommandQueue> q = [d newCommandQueue];
        check("validation is on", [NSStringFromClass([d class]) containsString:@"Debug"]);
        NSError *e = nil;
        id<MTLLibrary> lib = [d newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 v(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
            "fragment float4 f() { return float4(0, 1, 0, 1); }\n"
            "kernel void k(device uint *o [[buffer(0)]], uint i [[thread_position_in_grid]]) { o[i] = i * 3; }\n" options:nil error:&e];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new]; pd.vertexFunction = [lib newFunctionWithName:@"v"]; pd.fragmentFunction = [lib newFunctionWithName:@"f"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> one = [d newRenderPipelineStateWithDescriptor:pd error:&e]; pd.rasterSampleCount = 4;
        id<MTLRenderPipelineState> four = [d newRenderPipelineStateWithDescriptor:pd error:&e];
        id<MTLComputePipelineState> k = [d newComputePipelineStateWithFunction:[lib newFunctionWithName:@"k"] error:&e];
        check("pipelines", one && four && k); if (!one || !four || !k) { NSLog(@"%@", e); return 1; }
        id<MTLBuffer> out = [d newBufferWithLength:64 * 64 * 4 options:MTLResourceStorageModeShared];
        struct { const char *name; MTLTextureType type; NSUInteger samples, layers, slice; } t[] = {
            { "plain target", MTLTextureType2D, 1, 1, 0 }, { "layer 2 of 3", MTLTextureType2DArray, 1, 3, 2 }, { "face 5 of a cube", MTLTextureTypeCube, 1, 1, 5 },
            { "4 samples, resolved", MTLTextureType2DMultisample, 4, 1, 0 } };
        for (int i = 0; i < 4; i++) for (int parallel = 0; parallel < 2; parallel++) {
            id<MTLTexture> c = target(d, t[i].type, t[i].samples, t[i].layers), r = t[i].samples > 1 ? target(d, MTLTextureType2D, 1, 1) : nil;
            MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor]; p.colorAttachments[0].texture = c; p.colorAttachments[0].slice = t[i].slice;
            p.colorAttachments[0].loadAction = MTLLoadActionClear; p.colorAttachments[0].resolveTexture = r; p.colorAttachments[0].storeAction = r ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
            memset(out.contents, 0, out.length); id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLParallelRenderCommandEncoder> all = parallel ? [cb parallelRenderCommandEncoderWithDescriptor:p] : nil;
            id<MTLRenderCommandEncoder> x = parallel ? [all renderCommandEncoder] : [cb renderCommandEncoderWithDescriptor:p];
            [x setRenderPipelineState:r ? four : one]; [x drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [x endEncoding]; [all endEncoding];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:r ?: c sourceSlice:r ? 0 : t[i].slice sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(64, 64, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:256 * 64];
            [b endEncoding]; [cb commit]; [cb waitUntilCompleted];
            const uint32_t *v = out.contents; int right = 0; for (int n = 0; n < 4096; n++) right += v[n] == 0xff00ff00u;
            check([NSString stringWithFormat:@"%s%s", t[i].name, parallel ? ", parallel" : ""].UTF8String, cb.status == MTLCommandBufferStatusCompleted && right == 4096);
        }
        for (int concurrent = 0; concurrent < 2; concurrent++) {
            memset(out.contents, 0, out.length); id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> c = concurrent ? [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent] : [cb computeCommandEncoder];
            [c setComputePipelineState:k]; [c setBuffer:out offset:0 atIndex:0]; [c dispatchThreads:MTLSizeMake(4096, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [c endEncoding];
            [cb commit]; [cb waitUntilCompleted]; const uint32_t *v = out.contents; int right = 0; for (uint32_t n = 0; n < 4096; n++) right += v[n] == n * 3;
            check(concurrent ? "compute, concurrent" : "compute", right == 4096);
        }
    }
    printf("%d failed\n", fails); return fails != 0;
}
