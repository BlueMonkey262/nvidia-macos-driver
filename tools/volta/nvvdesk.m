/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvvdesk.m: the desktop test. A plasma and four million particles, both worked out by compute shaders, fill the middle window as fast as the
 * screen takes frames, and sixteen windows
 * with effects of their own circle it on two tilted rings that turn against each other: in front of it on the near side, behind it on the far side. One after the other is
 * also taken by its title bar and dragged with mouse events, as a person would do it. Counts the plasma's frames that reached the screen
 * in every second.
 *
 *   nvvdesk [SECONDS] [MINIMUM FPS] [--move | --still | --paused] [--windows N] [--heavy N]        default 600 s, 55 FPS, 16 circling windows
 *
 * --move leaves the mouse alone and only circles the windows from the program, for a session that may not post mouse events; the result says so.
 * To see what limits the speed: --still leaves the circling windows where they are (they go on drawing), --paused also stops their drawing,
 * --heavy N works the plasma out N times for each frame, which costs the graphics card N times as much and the processor nothing.
 * Exit 0 only when the average of every 10 seconds reached the minimum, the windows moved all the time and no command buffer failed.
 *
 * clang -arch x86_64 -O2 -fobjc-arc -framework AppKit -framework Metal -framework QuartzCore -framework CoreGraphics nvvdesk.m -o nvvdesk
 */
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>

enum { kRing = 64, kEffects = 16, kParticles = 1 << 22, kGlow = 6 };
static atomic_uint gShown, gDone, gUndated, gFailed, gMoves, gRingShown;
static atomic_int gHeld = -1;             // the window the mouse has now; the ring leaves it alone
static atomic_bool gStop;
static bool gStill, gPaused; static int gHeavy = 1;
static int gWindows = 16;                    // how many of them there are, up to kRing; past 16 the effects repeat

static NSString *const kShader = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; float2 u; };\n"
    "struct P { float t; float aspect; int mode; };\n"
    "vertex V vs(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); V v; v.p = float4(q * 2 - 1, 0, 1); v.u = float2(q.x, 1 - q.y); return v; }\n"
    "static float3 hue(float x) { return 0.5 + 0.5 * cos(6.2832 * (x + float3(0, 0.33, 0.67))); }\n"
    "static float hash(float2 p) { return fract(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }\n"
    // the plasma: a field folded into itself 32 times, a glowing core and rays, all worked out per pixel by the compute shader
    "static float3 field(float2 u, float t) { float l = length(u), a = atan2(u.y, u.x);\n"
    "  float2 c = u * 2.2 + float2(sin(t), cos(t * 0.7)); float f = 0, w = 1, e = 0;\n"
    "  for (int i = 0; i < 48; i++) { float k = (1 + i * 0.13) * 0.6; c += float2(sin(c.y * 1.7 * k + t), cos(c.x * 1.5 * k - t * 1.1)) * 0.55; float d = length(fract(c * 0.35) - 0.5); f += w * d; e += w * exp(-d * 14); w *= 0.93; }\n"
    "  float3 col = hue(f * 0.16 + t * 0.06) * (0.25 + 0.55 * smoothstep(1.9, 0.2, l)) + hue(f * 0.16 + 0.5) * e * 0.22;\n"
    "  col += hue(a / 6.2832 + t * 0.1) * pow(0.5 + 0.5 * sin(a * 9 + t * 2 + f), 6) * exp(-l * 1.8) * 0.5; return col * col; }\n"
    "kernel void plasma(texture2d<float, access::write> o [[texture(0)]], constant P &p [[buffer(0)]], uint2 g [[thread_position_in_grid]]) {\n"
    "  float2 s = float2(o.get_width(), o.get_height()); if (any(float2(g) >= s)) return; float3 c = 0;\n"
    "  for (int i = 0; i < 4; i++) { float2 u = (float2(g) + float2(i & 1, i >> 1) * 0.5 + 0.25) / s * 2 - 1; u.x *= p.aspect; c += field(u, p.t * 0.6); }\n"
    "  o.write(float4(c * 0.25, 1), g); }\n"
    // the particles: drawn in and swung round by two moving wells and the middle; one that falls in or gets lost starts again outside
    "kernel void fly(device float4 *q [[buffer(1)]], constant P &p [[buffer(0)]], uint n [[thread_position_in_grid]]) {\n"
    "  float2 x = q[n].xy, v = q[n].zw; float t = p.t; const float dt = 0.008;\n"
    "  if (dot(x, x) < 0.0016 || dot(x, x) > 9 || t < 0.1) { float a = 6.2832 * hash(float2(n * 0.00137, t)), r = 0.5 + 1.4 * hash(float2(t, n * 0.00071)); x = r * float2(cos(a), sin(a)); v = float2(-x.y, x.x) * 0.9 / r; }\n"
    "  float2 w[3] = { float2(0), float2(cos(t * 0.5), sin(t * 0.7)) * 0.9, float2(sin(t * 0.6), cos(t * 0.4)) * -1.0 }; float m[3] = { 1.0, 0.35, 0.35 };\n"
    "  for (int i = 0; i < 3; i++) { float2 d = w[i] - x; float k = dot(d, d) + 0.02; v += (d + 0.4 * float2(-d.y, d.x)) * m[i] / (k * sqrt(k)) * dt; }\n"
    "  v *= 0.9985; x += v * dt; q[n] = float4(x, v); }\n"
    "struct D { float4 p [[position]]; float s [[point_size]]; float3 c; };\n"
    "vertex D dot_vs(uint n [[vertex_id]], const device float4 *q [[buffer(1)]], constant P &p [[buffer(0)]]) { D d; d.p = float4(q[n].x / p.aspect, q[n].y, 0, 1); d.s = 1;\n"
    "  float v = length(q[n].zw); d.c = mix(float3(0.15, 0.35, 1.0), float3(1.0, 0.55, 0.2), saturate(v * 0.45)) * 0.04; return d; }\n"
    "fragment float4 dot_fs(D d [[stage_in]]) { return float4(d.c, 0); }\n"
    // the smaller copies of the picture, laid over it, are the glow
    "fragment float4 show(V v [[stage_in]], texture2d<float> i [[texture(0)]]) { constexpr sampler s(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
    "  float3 c = i.sample(s, v.u, level(0)).rgb; for (int l = 2; l < 6; l++) c += i.sample(s, v.u, level(l)).rgb * 0.16; return float4(saturate(1 - exp(-c * 1.5)), 1); }\n"
    // the small ones
    "fragment float4 ring(V v [[stage_in]], constant P &p [[buffer(0)]]) {\n"
    "  float2 u = v.u * 2 - 1; u.x *= p.aspect; float t = p.t, l = length(u), a = atan2(u.y, u.x); float3 c = 0; float h = p.mode / 16.0;\n"
    "  switch (p.mode) {\n"
    "  case 0: { float z = 0.4 / max(l, 0.02) + t; c = hue(h + z * 0.1) * (0.5 + 0.5 * sin(z * 6) * sin(a * 8 + t)) * smoothstep(0.0, 0.7, l); break; }\n"                                    // tunnel
    "  case 1: { for (int i = 1; i < 7; i++) { float2 q = u * i * 3 + float2(t * 0.6 * i, i * 7.3); float n = hash(floor(q)); c += step(0.93, n) * smoothstep(0.35, 0.0, length(fract(q) - 0.5)) * (1.2 - i * 0.15); } c += float3(0.02, 0.03, 0.10); break; }\n"   // stars
    "  case 2: { float d = 0; for (int i = 0; i < 6; i++) d += 0.09 / (length(u - float2(sin(t * (0.6 + i * 0.13) + i) * 1.1, cos(t * (0.8 + i * 0.1) + i * 2) * 0.7)) + 0.02); c = hue(h + d * 0.12) * smoothstep(0.7, 1.1, d); break; }\n"   // drops
    "  case 3: { float w = 0; for (int i = 0; i < 5; i++) w += 0.012 / abs(u.y - sin(u.x * (2 + i) + t * (1 + i * 0.3)) * 0.45); c = hue(h + u.x * 0.15) * w; break; }\n"                                      // waves
    "  case 4: { float2 q = u * 5; q.x += t; float2 f = fract(q) - 0.5; float n = hash(floor(q)); c = hue(n + t * 0.1) * smoothstep(0.45, 0.35, max(abs(f.x), abs(f.y))) * (0.4 + 0.6 * sin(t * 3 + n * 20)); break; }\n"      // tiles
    "  case 5: { float s = sin(l * 22 - t * 6) + sin(length(u - float2(0.7, 0.3)) * 22 - t * 5); c = hue(h + s * 0.08) * (0.5 + 0.25 * s); break; }\n"                                             // ripples
    "  case 6: { float2 z = u * 1.3, k = float2(-0.78 + 0.08 * sin(t * 0.4), 0.156 + 0.05 * cos(t * 0.5)); int i = 0; for (; i < 48 && dot(z, z) < 4; i++) z = float2(z.x * z.x - z.y * z.y, 2 * z.x * z.y) + k; c = i == 48 ? float3(0) : hue(h + i / 24.0) * (i / 20.0); break; }\n"   // Julia set
    "  case 7: { float2 q = float2(a / 6.2832 * 12, log(l + 0.01) * 4 - t * 2); float2 f = fract(q) - 0.5; c = hue(h + hash(floor(q)) * 0.3) * smoothstep(0.5, 0.1, length(f)) * smoothstep(0.02, 0.3, l); break; }\n"          // beads
    "  case 8: { float3 d = normalize(float3(u, 1.4)), o = float3(0, 0, -3); float k = 0, m = 0; for (int i = 0; i < 48; i++) { float3 q = o + d * k; q.xz = float2(cos(t) * q.x - sin(t) * q.z, sin(t) * q.x + cos(t) * q.z); q.xy = float2(cos(t * 0.7) * q.x - sin(t * 0.7) * q.y, sin(t * 0.7) * q.x + cos(t * 0.7) * q.y); float e = length(float2(length(q.xz) - 1.0, q.y)) - 0.38; m = q.y; if (e < 0.002 || k > 8) break; k += e; } c = k < 8 ? hue(h + m * 0.6) * (1.6 - k * 0.42) : float3(0.02, 0.02, 0.05); break; }\n"   // ring in space
    "  case 9: { float2 q = u * 3; float n = 0, w = 0.5; for (int i = 0; i < 6; i++) { float2 g = floor(q), f = fract(q); f = f * f * (3 - 2 * f); n += w * mix(mix(hash(g), hash(g + float2(1, 0)), f.x), mix(hash(g + float2(0, 1)), hash(g + 1), f.x), f.y); q = q * 2.03 + float2(0, t * 0.7); w *= 0.5; } float y = 1 - v.u.y; c = float3(1.6, 0.6, 0.15) * pow(saturate(n * 1.9 - y * 1.0), 2) * float3(1.6, 1.4 * n, 0.6 * n); break; }\n"   // fire
    "  case 10: { float m = 9, id = 0; float2 q = u * 3; for (int i = 0; i < 9; i++) { float2 g = floor(q) + float2(i % 3 - 1, i / 3 - 1); float2 x = g + 0.5 + 0.45 * sin(t + 6.28 * float2(hash(g), hash(g + 7.7))); float e = length(q - x); if (e < m) { m = e; id = hash(g); } } c = hue(id * 0.4 + h) * (1 - m * 0.8); break; }\n"   // cells
    "  case 11: { float2 q = float2(v.u.x * 24, v.u.y * 14); float k = hash(float2(floor(q.x), 3)); float y = fract(v.u.y - t * (0.2 + 0.5 * k) - k); c = float3(0.2, 1, 0.4) * pow(1 - y, 0.5) * smoothstep(0.7, 1.0, 1 - y) * step(0.35, hash(floor(q) + floor(t * 6 * k))); c += float3(0, 0.04, 0.01); break; }\n"   // falling signs
    "  case 12: { float2 z = 0, k = (u * (0.012 + 0.6 * (0.5 + 0.5 * cos(t * 0.35)))) + float2(-0.7436, 0.1318); int i = 0; for (; i < 160 && dot(z, z) < 16; i++) z = float2(z.x * z.x - z.y * z.y, 2 * z.x * z.y) + k; c = i == 160 ? float3(0) : hue(h + i * 0.025); break; }\n"   // Mandelbrot set
    "  case 13: { float s = 0; for (int i = 0; i < 24; i++) { float y = i / 24.0, b = v.u.x * 24; float e = 0.5 + 0.35 * sin(t * (2 + hash(float2(floor(b), 1)) * 4) + floor(b)); s += step(1 - v.u.y, e) * step(y, 1 - v.u.y) * step(1 - v.u.y, y + 0.032) * step(0.15, fract(b)); } c = hue(0.33 - v.u.y * 0.0 - (1 - v.u.y) * 0.35) * s; break; }\n"   // level meter
    "  case 14: { float w = 0; for (int i = 0; i < 3; i++) { float k = i * 2.094 + t * 0.2; w += cos(dot(u, float2(cos(k), sin(k))) * 26 + t * 3); } c = hue(h + w * 0.12) * smoothstep(-0.5, 1.5, w); break; }\n"   // crystal
    "  default: c = hue(h + a / 6.2832 * 2 + l - t * 0.4) * (0.5 + 0.5 * sin(a * 5 + log(l + 0.01) * 9 - t * 4)); }\n"                                                                      // spiral
    "  return float4(saturate(c), 1); }\n";

typedef struct { float t, aspect; int mode; } Params;

@interface Pane : NSObject {
@public
    NSWindow *window; CAMetalLayer *layer; int mode;      // mode -1: the plasma
}
@end
@implementation Pane
@end

static id<MTLDevice> gDev;
static id<MTLRenderPipelineState> gShow, gRing, gDots;
static id<MTLComputePipelineState> gPlasma, gFly;

static Pane *pane(NSRect r, NSString *title, int mode, CGFloat scale)
{
    Pane *p = [Pane new]; p->mode = mode;
    NSWindow *w = p->window = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskFullSizeContentView
                                                            backing:NSBackingStoreBuffered defer:NO];
    w.releasedWhenClosed = NO; w.title = title; w.titlebarAppearsTransparent = YES; w.backgroundColor = NSColor.blackColor;
    w.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua]; w.animationBehavior = NSWindowAnimationBehaviorNone;
    // Without this macOS's window manager (Stage Manager, Mission Control) follows every step of every window, a third of a core
    if (mode >= 0) w.collectionBehavior = NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle;
    CAMetalLayer *l = p->layer = [CAMetalLayer layer]; l.device = gDev; l.pixelFormat = MTLPixelFormatBGRA8Unorm; l.displaySyncEnabled = YES;
    const NSSize size = w.contentView.frame.size; l.drawableSize = CGSizeMake(size.width * scale, size.height * scale);
    w.contentView.layer = l; w.contentView.wantsLayer = YES;
    [w orderFrontRegardless];
    return p;
}

static void draw(Pane *p)
{
    const double t0 = CACurrentMediaTime(); const int mode = p->mode;
    id<MTLCommandQueue> queue = [gDev newCommandQueue]; id<MTLTexture> field = nil; id<MTLBuffer> dots = nil;
    const NSUInteger w = (NSUInteger)p->layer.drawableSize.width, h = (NSUInteger)p->layer.drawableSize.height;
    if (mode < 0) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:YES];
        td.mipmapLevelCount = kGlow; td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget; td.storageMode = MTLStorageModePrivate;
        field = [gDev newTextureWithDescriptor:td]; dots = [gDev newBufferWithLength:kParticles * 16 options:MTLResourceStorageModePrivate];
    }
    while (!atomic_load(&gStop)) @autoreleasepool {
        if (gPaused && mode >= 0 && CACurrentMediaTime() - t0 > 2) { usleep(100000); continue; }
        id<CAMetalDrawable> d = [p->layer nextDrawable];
        if (!d) { usleep(2000); continue; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        const Params a = { (float)(CACurrentMediaTime() - t0), (float)w / h, mode };
        if (mode < 0) {
            id<MTLComputeCommandEncoder> c = [cb computeCommandEncoder];
            [c setComputePipelineState:gPlasma]; [c setTexture:field atIndex:0]; [c setBytes:&a length:sizeof a atIndex:0];
            for (int k = 0; k < gHeavy; k++) [c dispatchThreadgroups:MTLSizeMake((w + 7) / 8, (h + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [c setComputePipelineState:gFly]; [c setBuffer:dots offset:0 atIndex:1];
            [c dispatchThreadgroups:MTLSizeMake(kParticles / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [c endEncoding];
            MTLRenderPassDescriptor *over = [MTLRenderPassDescriptor renderPassDescriptor];
            over.colorAttachments[0].texture = field; over.colorAttachments[0].loadAction = MTLLoadActionLoad; over.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> o = [cb renderCommandEncoderWithDescriptor:over];
            [o setRenderPipelineState:gDots]; [o setVertexBytes:&a length:sizeof a atIndex:0]; [o setVertexBuffer:dots offset:0 atIndex:1];
            [o drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:kParticles]; [o endEncoding];
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder]; [b generateMipmapsForTexture:field]; [b endEncoding];
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = d.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare; pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:mode < 0 ? gShow : gRing];
        if (mode < 0) [e setFragmentTexture:field atIndex:0]; else [e setFragmentBytes:&a length:sizeof a atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        // A dropped frame has no time; a driver that never gives one is told apart by the count of undated frames.
        [d addPresentedHandler:^(id<MTLDrawable> x) {
            if (mode < 0) atomic_fetch_add(x.presentedTime > 0 ? &gShown : &gUndated, 1);
            else if (x.presentedTime > 0) atomic_fetch_add(&gRingShown, 1);
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
            if (b.status == MTLCommandBufferStatusCompleted) { if (mode < 0) atomic_fetch_add(&gDone, 1); }
            else if (atomic_fetch_add(&gFailed, 1) < 5) printf("command buffer failed: %s\n", b.error.description.UTF8String);
        }];
        [cb presentDrawable:d]; [cb commit];
    }
}

// Moves the windows once per refresh of the screen, and puts each before or behind the plasma as it passes the ring's ends.
@interface Ring : NSObject {
@public
    NSArray<Pane *> *panes; NSWindow *middle; NSSize screen; double start; NSPoint seen[kRing]; int side[kRing]; unsigned ticks;
}
- (void)tick:(CADisplayLink *)link;
@end
@implementation Ring
- (void)tick:(CADisplayLink *)link
{
    const double t = gStill ? 1 : CACurrentMediaTime() - start; const int held = atomic_load(&gHeld);
    const bool look = ++ticks % 12 == 0; unsigned moved = 0;
    for (int i = 0; i < gWindows; i++) {
        NSWindow *w = panes[i]->window; const NSPoint now = w.frame.origin;
        if (look) { moved += hypot(now.x - seen[i].x, now.y - seen[i].y) >= 1; seen[i] = now; }
        if (i == held || (gStill && ticks > 2)) continue;
        const int inner = gWindows / 2, outerOnes = gWindows - inner; const bool outer = i < outerOnes;
        const double a = (outer ? t * 0.45 : -t * 0.6) + (outer ? i * 2 * M_PI / outerOnes : (i - outerOnes) * 2 * M_PI / inner), tilt = outer ? 0.09 : -0.12, wide = outer ? 0.40 : 0.30, high = outer ? 0.33 : 0.24;
        const double x = cos(a) * screen.width * wide, y = sin(a) * screen.height * high + cos(a) * screen.height * tilt;
        [w setFrameOrigin:NSMakePoint(screen.width / 2 + x - w.frame.size.width / 2, screen.height / 2 + y - w.frame.size.height / 2)];
        const int s = sin(a) > 0 ? -1 : 1;                 // the upper half of a ring is the far one
        if (s != side[i]) { side[i] = s; w.level = s > 0 ? NSFloatingWindowLevel : NSNormalWindowLevel - 1; }      // the plasma stays at the level between
    }
    if (look && moved == (unsigned)gWindows) atomic_fetch_add(&gMoves, 1);
}
@end

static void mouse(CGEventType type, CGPoint p)
{
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, kCGMouseButtonLeft);
    if (e) { CGEventPost(kCGHIDEventTap, e); CFRelease(e); }
}

static NSRect frameOf(NSWindow *w)
{
    __block NSRect f; dispatch_sync(dispatch_get_main_queue(), ^{ f = w.frame; }); return f;
}

// Takes one window after the other out of the ring by its title bar and leads it around an ellipse for 4 seconds.
static void drag(NSArray<Pane *> *panes, NSSize screen)
{
    for (int n = 0; !atomic_load(&gStop); n = (n + 1) % gWindows) @autoreleasepool {
        NSWindow *w = panes[n]->window;
        atomic_store(&gHeld, n); dispatch_sync(dispatch_get_main_queue(), ^{ [w orderFrontRegardless]; });
        const NSRect f = frameOf(w);
        const CGPoint grip = CGPointMake(NSMidX(f), screen.height - NSMaxY(f) + 12);      // events count from the top
        const double rx = screen.width * 0.12, ry = screen.height * 0.16, sx = NSMidX(f) > screen.width / 2 ? -1 : 1, sy = NSMidY(f) > screen.height / 2 ? 1 : -1;
        mouse(kCGEventMouseMoved, grip); usleep(30000); mouse(kCGEventLeftMouseDown, grip); usleep(30000);
        for (int i = 1; i <= 480 && !atomic_load(&gStop); i++) {
            const double a = i / 480.0 * 2 * M_PI;
            mouse(kCGEventLeftMouseDragged, CGPointMake(grip.x + sx * (1 - cos(a)) * rx, grip.y + sy * (1 - cos(a)) * ry + sin(a) * 40)); usleep(8333);
        }
        mouse(kCGEventLeftMouseUp, grip); usleep(30000);
        atomic_store(&gHeld, -1);
    }
}

static int measure(int seconds, double minimum, bool byProgram, NSWindow *middle)
{
    sleep(3);                                     // the first frames compile shaders
    unsigned shown0 = atomic_load(&gShown), done0 = atomic_load(&gDone), moves0 = atomic_load(&gMoves), still = 0, slow = 0, low = ~0u;
    const unsigned firstShown = shown0, firstDone = done0, firstRing = atomic_load(&gRingShown);
    const double start = CACurrentMediaTime(); double at = start;
    for (int s = 10; s <= seconds; s += 10) {
        for (int i = 0; i < 10; i++) {
            const unsigned b = atomic_load(&gShown); sleep(1);
            const unsigned one = atomic_load(&gShown) - b; if (one < low) low = one;
            NSString *title = [NSString stringWithFormat:@"Plasma  %u FPS", one]; dispatch_async(dispatch_get_main_queue(), ^{ middle.title = title; });
        }
        const double now = CACurrentMediaTime(); const unsigned sh = atomic_load(&gShown), dn = atomic_load(&gDone), mv = atomic_load(&gMoves);
        const double fps = (sh - shown0) / (now - at);
        if (fps < minimum) slow++;
        if (!gStill && mv - moves0 < 20) still++;            // the ring looks up to 100 times (at 120 Hz) whether all are at a new place
        printf("%4d s  shown %.1f FPS  drawn %.1f  moved in checks %u%s\n", s, fps, (dn - done0) / (now - at), mv - moves0, fps < minimum ? "  SLOW" : "");
        fflush(stdout); at = now; shown0 = sh; done0 = dn; moves0 = mv;
    }
    const double all = CACurrentMediaTime() - start; const unsigned shown = atomic_load(&gShown) - firstShown;
    printf("average shown %.1f FPS, drawn %.1f, slowest second %u, frames without a time %u, failed %u\n", shown / all,
           (atomic_load(&gDone) - firstDone) / all, low, atomic_load(&gUndated), atomic_load(&gFailed));
    printf("the %d others together %.1f FPS\n", gWindows, (atomic_load(&gRingShown) - firstRing) / all);
    if (!shown) printf("no frame reported a time on the screen: the FPS that was shown is unknown\n");
    if (still) printf("windows stood still in %u of %d parts%s\n", still, seconds / 10, byProgram ? "" : " (may this program post mouse events?)");
    const bool ok = shown && !slow && !still && !atomic_load(&gFailed);
    printf("%s: %d s, at least %.0f FPS, windows moved by %s\n", ok ? "PASS" : "FAIL", seconds, minimum, gStill ? "nobody (--still)" : byProgram ? "the program" : "the program and mouse events");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        int seconds = 600; double minimum = 55; bool byProgram = false; int n = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--move")) byProgram = true;
            else if (!strcmp(argv[i], "--still")) byProgram = gStill = true;
            else if (!strcmp(argv[i], "--paused")) byProgram = gStill = gPaused = true;
            else if (!strcmp(argv[i], "--heavy") && i + 1 < argc) gHeavy = MAX(1, atoi(argv[++i]));
            else if (!strcmp(argv[i], "--windows") && i + 1 < argc) gWindows = atoi(argv[++i]);
            else if (n++ == 0) seconds = atoi(argv[i]);
            else minimum = atof(argv[i]);
        }
        if (gWindows < 1 || gWindows > kRing) { fprintf(stderr, "1 to %d windows\n", kRing); return 2; }
        if (!byProgram && !CGPreflightPostEventAccess()) { byProgram = true; printf("this program may not post mouse events (over ssh it never may): the windows only circle\n"); }
        if (seconds < 10) { fprintf(stderr, "at least 10 seconds\n"); return 2; }
        NSApplication *app = [NSApplication sharedApplication]; app.activationPolicy = NSApplicationActivationPolicyRegular;
        NSScreen *screen = NSScreen.screens.firstObject;
        if (!screen) { fprintf(stderr, "no screen: run it inside the logged-in session\n"); return 2; }
        id<MTLDevice> dev = CGDirectDisplayCopyCurrentMetalDevice(CGMainDisplayID());
        if (!dev) { fprintf(stderr, "the main screen has no Metal device\n"); return 2; }
        const NSSize size = screen.frame.size;
        printf("screen %.0f x %.0f points, scale %.0f, %ld Hz, drawn by %s\n", size.width, size.height, screen.backingScaleFactor,
               (long)screen.maximumFramesPerSecond, dev.name.UTF8String);

        gDev = dev;
        NSError *err = nil; id<MTLLibrary> lib = [dev newLibraryWithSource:kShader options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"show"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        if (lib) gShow = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        pd.fragmentFunction = [lib newFunctionWithName:@"ring"];
        if (gShow) gRing = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (gRing) gPlasma = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"plasma"] error:&err];
        if (gPlasma) gFly = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fly"] error:&err];
        pd.vertexFunction = [lib newFunctionWithName:@"dot_vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"dot_fs"];
        MTLRenderPipelineColorAttachmentDescriptor *add = pd.colorAttachments[0];
        add.pixelFormat = MTLPixelFormatRGBA16Float; add.blendingEnabled = YES; add.destinationRGBBlendFactor = MTLBlendFactorOne; add.destinationAlphaBlendFactor = MTLBlendFactorOne;
        if (gFly) gDots = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
        if (!gDots) { fprintf(stderr, "no pipeline: %s\n", err.description.UTF8String); return 2; }

        const CGFloat scale = screen.backingScaleFactor;
        Pane *middle = pane(NSMakeRect(size.width * 0.29, size.height * 0.27, size.width * 0.42, size.height * 0.46), @"Plasma", -1, scale);
        static const char *const names[kEffects] = { "Tunnel", "Stars", "Drops", "Waves", "Tiles", "Ripples", "Julia",
                                                  "Beads", "Torus", "Fire", "Cells", "Signs", "Mandelbrot", "Levels", "Crystal", "Spiral" };
        NSMutableArray<Pane *> *panes = [NSMutableArray new];
        for (int i = 0; i < gWindows; i++) [panes addObject:pane(NSMakeRect(size.width / 2, size.height / 2, 240, 160), @(names[i % kEffects]), i % kEffects, scale)];
        Ring *ring = [Ring new]; ring->panes = panes; ring->middle = middle->window; ring->screen = size; ring->start = CACurrentMediaTime();
        [[screen displayLinkWithTarget:ring selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        [app activateIgnoringOtherApps:YES];

        [NSThread detachNewThreadWithBlock:^{ draw(middle); }];
        for (Pane *p in panes) [NSThread detachNewThreadWithBlock:^{ draw(p); }];
        if (!byProgram) [NSThread detachNewThreadWithBlock:^{ sleep(1); drag(panes, size); }];
        [NSThread detachNewThreadWithBlock:^{
            const int rc = measure(seconds, minimum, byProgram, middle->window);
            atomic_store(&gStop, true); usleep(200000);
            if (!byProgram) mouse(kCGEventLeftMouseUp, CGPointMake(size.width / 2, size.height / 2));    // never leave the button down
            fflush(stdout); _exit(rc);
        }];
        [app run];
    }
    return 0;
}
