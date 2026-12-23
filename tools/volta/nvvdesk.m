/*
 * NullMoth NVIDIA driver for macOS
 * SPDX-License-Identifier: GPL-3.0-only
 *
 * nvvdesk.m: the desktop test. A Metal window draws as fast as the screen takes frames while two other windows are dragged across it with
 * mouse events, as a person would do it. Counts the frames that reached the screen in every second.
 *
 *   nvvdesk [SECONDS] [MINIMUM FPS] [--move]        default 600 s, 55 FPS
 *
 * --move moves the windows from the program instead of with the mouse, for a session that may not post mouse events; the result says so.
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

static atomic_uint gShown, gDone, gUndated, gFailed, gMoves;
static atomic_bool gStop;

static NSString *const kShader = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; float2 u; };\n"
    "vertex V vs(uint i [[vertex_id]]) { float2 q = float2((i << 1) & 2, i & 2); V v; v.p = float4(q * 2 - 1, 0, 1); v.u = q; return v; }\n"
    "fragment float4 fs(V v [[stage_in]], constant float &t [[buffer(0)]]) {\n"
    "  float2 c = v.u * 12 + float2(sin(t), cos(t * 0.7)) * 3; float a = 0;\n"
    "  for (int i = 0; i < 24; i++) { c = float2(sin(c.y * 1.3 + t), cos(c.x * 1.1 - t)) * 2 + v.u * 3; a += length(c); }\n"
    "  return float4(0.5 + 0.5 * cos(a * 0.2 + float3(0, 2, 4)), 1); }\n";

static NSWindow *window(NSRect r, NSString *title, NSColor *color)
{
    NSWindow *w = [[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
    w.releasedWhenClosed = NO; w.title = title; w.level = NSFloatingWindowLevel; w.backgroundColor = color;
    [w makeKeyAndOrderFront:nil];
    return w;
}

static void draw(CAMetalLayer *layer, id<MTLCommandQueue> queue, id<MTLRenderPipelineState> pipe)
{
    const double t0 = CACurrentMediaTime();
    while (!atomic_load(&gStop)) @autoreleasepool {
        id<CAMetalDrawable> d = [layer nextDrawable];
        if (!d) { usleep(2000); continue; }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = d.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare; pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        const float t = (float)(CACurrentMediaTime() - t0);
        [e setRenderPipelineState:pipe]; [e setFragmentBytes:&t length:sizeof t atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [e endEncoding];
        // A dropped frame has no time; a driver that never gives one is told apart by the count of undated frames.
        [d addPresentedHandler:^(id<MTLDrawable> p) { atomic_fetch_add(p.presentedTime > 0 ? &gShown : &gUndated, 1); }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
            if (b.status == MTLCommandBufferStatusCompleted) atomic_fetch_add(&gDone, 1);
            else if (atomic_fetch_add(&gFailed, 1) < 5) printf("command buffer failed: %s\n", b.error.description.UTF8String);
        }];
        [cb presentDrawable:d]; [cb commit];
    }
}

static void mouse(CGEventType type, CGPoint p)
{
    CGEventRef e = CGEventCreateMouseEvent(NULL, type, p, kCGMouseButtonLeft);
    if (e) { CGEventPost(kCGHIDEventTap, e); CFRelease(e); }
}

static NSRect frameOf(NSWindow *w)
{
    __block NSRect f; dispatch_sync(dispatch_get_main_queue(), ^{ f = w.frame; }); return f;
}

// Takes one window after the other by its title bar and leads it around an ellipse for 4 seconds.
static void drag(NSArray<NSWindow *> *windows, NSSize screen, bool byProgram)
{
    for (unsigned n = 0; !atomic_load(&gStop); n++) @autoreleasepool {
        NSWindow *w = windows[n % windows.count];
        dispatch_sync(dispatch_get_main_queue(), ^{ [w orderFrontRegardless]; });
        NSRect f = frameOf(w);
        const CGPoint grip = CGPointMake(NSMidX(f), screen.height - NSMaxY(f) + 12);      // events count from the top
        const double rx = screen.width * 0.22, ry = screen.height * 0.18;
        if (!byProgram) { mouse(kCGEventMouseMoved, grip); usleep(30000); mouse(kCGEventLeftMouseDown, grip); usleep(30000); }
        NSPoint last = f.origin;
        for (int i = 1; i <= 480 && !atomic_load(&gStop); i++) {
            const double a = i / 480.0 * 2 * M_PI, dx = sin(a) * rx, dy = (1 - cos(a)) * ry / 2;
            if (byProgram) dispatch_async(dispatch_get_main_queue(), ^{ [w setFrameOrigin:NSMakePoint(f.origin.x + dx, f.origin.y - dy)]; });
            else mouse(kCGEventLeftMouseDragged, CGPointMake(grip.x + dx, grip.y + dy));
            usleep(8333);
            if (i % 12 == 0) { const NSPoint at = frameOf(w).origin; if (hypot(at.x - last.x, at.y - last.y) >= 1) atomic_fetch_add(&gMoves, 1); last = at; }
        }
        if (!byProgram) { mouse(kCGEventLeftMouseUp, grip); usleep(30000); }
        dispatch_sync(dispatch_get_main_queue(), ^{ [w setFrameOrigin:f.origin]; });
    }
}

static int measure(int seconds, double minimum, bool byProgram)
{
    sleep(3);                                     // the first frames compile shaders
    unsigned shown0 = atomic_load(&gShown), done0 = atomic_load(&gDone), moves0 = atomic_load(&gMoves), still = 0, slow = 0, low = ~0u;
    const unsigned firstShown = shown0, firstDone = done0;
    const double start = CACurrentMediaTime(); double at = start;
    for (int s = 10; s <= seconds; s += 10) {
        for (int i = 0; i < 10; i++) {
            const unsigned b = atomic_load(&gShown); sleep(1);
            const unsigned one = atomic_load(&gShown) - b; if (one < low) low = one;
        }
        const double now = CACurrentMediaTime(); const unsigned sh = atomic_load(&gShown), dn = atomic_load(&gDone), mv = atomic_load(&gMoves);
        const double fps = (sh - shown0) / (now - at);
        if (fps < minimum) slow++;
        if (mv - moves0 < 20) still++;            // about 90 of 100 looks see a new place while a drag works
        printf("%4d s  shown %.1f FPS  drawn %.1f  moved in checks %u%s\n", s, fps, (dn - done0) / (now - at), mv - moves0, fps < minimum ? "  SLOW" : "");
        fflush(stdout); at = now; shown0 = sh; done0 = dn; moves0 = mv;
    }
    const double all = CACurrentMediaTime() - start; const unsigned shown = atomic_load(&gShown) - firstShown;
    printf("average shown %.1f FPS, drawn %.1f, slowest second %u, frames without a time %u, failed %u\n", shown / all,
           (atomic_load(&gDone) - firstDone) / all, low, atomic_load(&gUndated), atomic_load(&gFailed));
    if (!shown) printf("no frame reported a time on the screen: the FPS that was shown is unknown\n");
    if (still) printf("windows stood still in %u of %d parts%s\n", still, seconds / 10, byProgram ? "" : " (may this program post mouse events?)");
    const bool ok = shown && !slow && !still && !atomic_load(&gFailed);
    printf("%s: %d s, at least %.0f FPS, windows moved by %s\n", ok ? "PASS" : "FAIL", seconds, minimum, byProgram ? "the program" : "mouse events");
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    @autoreleasepool {
        int seconds = 600; double minimum = 55; bool byProgram = false; int n = 0;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--move")) byProgram = true;
            else if (n++ == 0) seconds = atoi(argv[i]);
            else minimum = atof(argv[i]);
        }
        if (seconds < 10) { fprintf(stderr, "at least 10 seconds\n"); return 2; }
        NSApplication *app = [NSApplication sharedApplication]; app.activationPolicy = NSApplicationActivationPolicyRegular;
        NSScreen *screen = NSScreen.screens.firstObject;
        if (!screen) { fprintf(stderr, "no screen: run it inside the logged-in session\n"); return 2; }
        id<MTLDevice> dev = CGDirectDisplayCopyCurrentMetalDevice(CGMainDisplayID());
        if (!dev) { fprintf(stderr, "the main screen has no Metal device\n"); return 2; }
        const NSSize size = screen.frame.size;
        printf("screen %.0f x %.0f points, scale %.0f, %ld Hz, drawn by %s\n", size.width, size.height, screen.backingScaleFactor,
               (long)screen.maximumFramesPerSecond, dev.name.UTF8String);

        NSError *err = nil; id<MTLLibrary> lib = [dev newLibraryWithSource:kShader options:nil error:&err];
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"]; pd.fragmentFunction = [lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> pipe = lib ? [dev newRenderPipelineStateWithDescriptor:pd error:&err] : nil;
        if (!pipe) { fprintf(stderr, "no pipeline: %s\n", err.description.UTF8String); return 2; }

        NSWindow *test = window(NSMakeRect(size.width * 0.2, size.height * 0.2, size.width * 0.6, size.height * 0.6), @"Frame test", NSColor.blackColor);
        test.level = NSNormalWindowLevel;
        CAMetalLayer *layer = [CAMetalLayer layer]; layer.device = dev; layer.pixelFormat = MTLPixelFormatBGRA8Unorm; layer.displaySyncEnabled = YES;
        layer.drawableSize = NSMakeSize(size.width * 0.6 * screen.backingScaleFactor, size.height * 0.6 * screen.backingScaleFactor);
        test.contentView.layer = layer; test.contentView.wantsLayer = YES;
        NSArray<NSWindow *> *movers = @[ window(NSMakeRect(size.width * 0.35, size.height * 0.5, 420, 280), @"Drag 1", NSColor.systemTealColor),
                                         window(NSMakeRect(size.width * 0.45, size.height * 0.4, 420, 280), @"Drag 2", NSColor.systemOrangeColor) ];
        [app activateIgnoringOtherApps:YES];

        id<MTLCommandQueue> queue = [dev newCommandQueue];
        [NSThread detachNewThreadWithBlock:^{ draw(layer, queue, pipe); }];
        [NSThread detachNewThreadWithBlock:^{ sleep(1); drag(movers, size, byProgram); }];
        [NSThread detachNewThreadWithBlock:^{
            const int rc = measure(seconds, minimum, byProgram);
            atomic_store(&gStop, true); usleep(200000);
            if (!byProgram) mouse(kCGEventLeftMouseUp, CGPointMake(size.width / 2, size.height / 2));    // never leave the button down
            fflush(stdout); _exit(rc);
        }];
        [app run];
    }
    return 0;
}
