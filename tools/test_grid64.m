// cc -fobjc-arc -framework Foundation -framework Metal test_grid64.m -o test_grid64
// Run with the trial Metal device and check for the guarded pipeline in its log.\n// Run again with "local" to check the fallback when the local ID matters.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(int argc, const char **argv) {
    @autoreleasepool {
        BOOL local = argc == 2 && !strcmp(argv[1], "local");
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSMutableString *src = [NSMutableString stringWithString:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void grid(device uint *out [[buffer(0)]], constant uint *a [[buffer(1)]],"
             " uint i [[thread_position_in_grid]], uint n [[threads_per_grid]]) { uint x=i+n;\n"];
        if (!local) {
            [src replaceOccurrencesOfString:@"i+n" withString:@"i+7"
                                    options:0 range:NSMakeRange(0,src.length)];
        }
        [src replaceOccurrencesOfString:@"threads_per_grid" withString:@"thread_position_in_threadgroup"
                                options:0 range:NSMakeRange(0,src.length)];
        // Keep enough independent loads to exercise large-module compilation.
        for (unsigned j = 0; j < 1200; j++)
            [src appendFormat:@"x=(x ^ a[%u])*16777619u;\n", j];
        [src appendString:@"out[i]=x;}"];
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
        if (!lib) { NSLog(@"%@",err); return 1; }
        id<MTLComputePipelineState> ps =
            [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"grid"] error:&err];
        if (!ps) { NSLog(@"%@",err); return 1; }
        id<MTLBuffer> out = [device newBufferWithLength:512*4 options:MTLResourceStorageModeShared];
        id<MTLBuffer> a = [device newBufferWithLength:1200*4 options:MTLResourceStorageModeShared];
        uint32_t *data = a.contents, *got = out.contents;
        for (unsigned j = 0; j < 1200; j++) data[j] = j*13u;
        const unsigned widths[] = {1, 31, 32, 63, 64, 65, 127, 128, 129, 257};
        for (unsigned t = 0; t < sizeof widths / sizeof *widths; t++) {
            unsigned n = widths[t];
            memset(got, 0xa5, 512*4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:ps];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc setBuffer:a offset:0 atIndex:1];
            [enc dispatchThreads:MTLSizeMake(n,1,1) threadsPerThreadgroup:MTLSizeMake(128,1,1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@",cb.error); return 1; }
            for (unsigned i = 0; i < 512; i++) {
                uint32_t x = i + (local ? i % 128 : 7);
                for (unsigned j = 0; j < 1200; j++) x = (x ^ data[j])*16777619u;
                if (i >= n) x = 0xa5a5a5a5;
                if (got[i] != x) {
                    fprintf(stderr,"width %u index %u got %x expected %x\n",n,i,got[i],x);
                    return 1;
                }
            }
        }
        puts(local ? "PASS local IDs and untouched padding" : "PASS global IDs and untouched padding");
    }
}
