// cc -fobjc-arc -framework Foundation -framework Metal test_compute_scratch.m -o scratch
// Compare two traversals of a dynamically indexed 7216-byte per-thread array.
// 37 and 1804 are coprime. Every slot is read once in a different order.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void indexed(device uint *out [[buffer(0)]], constant uint &seed [[buffer(1)]],"
            " uint id [[thread_position_in_grid]]) {"
            " uint a[1804]; uint x = seed + id;"
            " for (uint i=0; i<1804; ++i) { x=x*1664525u+1013904223u; a[i]=x; }"
            " uint j=id%1804u;"
            " for (uint i=0; i<1804; ++i) { x=(x^a[j])*16777619u; j=(j+37u)%1804u; }"
            " out[id]=x; }";
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:src options:nil error:&err];
        if (!lib) { NSLog(@"%@",err); return 1; }
        id<MTLComputePipelineState> ps =
            [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"indexed"] error:&err];
        if (!ps || !queue) { NSLog(@"%@",err); return 1; }
        enum { count = 131072, seed = 0x176932ab };
        id<MTLBuffer> buf = [device newBufferWithLength:count*4 options:MTLResourceStorageModeShared];
        if (!buf) return 1;
        for (unsigned tg = 64; tg <= 128; tg *= 2) {
            uint32_t *out = buf.contents, start = seed + tg;
            memset(out, 0, count*4);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:ps];
            [enc setBuffer:buf offset:0 atIndex:0];
            [enc setBytes:&start length:4 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake(count/tg,1,1) threadsPerThreadgroup:MTLSizeMake(tg,1,1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) { NSLog(@"%@",cb.error); return 1; }
            unsigned errors = 0;
            for (unsigned k = 0; k < count; k++) {
                uint32_t a[1804], x = start+k;
                for (unsigned i=0; i<1804; ++i) { x=x*1664525u+1013904223u; a[i]=x; }
                unsigned j=k%1804;
                for (unsigned i=0; i<1804; ++i) { x=(x^a[j])*16777619u; j=(j+37)%1804; }
                if (out[k] != x && errors++ < 3)
                    fprintf(stderr,"thread %u got %x expected %x\n", k, out[k], x);
            }
            printf("%s tg=%u threads=%u errors=%u\n",device.name.UTF8String,tg,count,errors);
            if (errors) return 1;
        }
    }
}
