// stress_capture_kill.m - a window that keeps moving and resizing captures ITSELF in a loop (no screen-recording permission needed for that).
// The window server is still drawing the surface when it is captured, so NVResource::pageoff takes its unlocked wait about 60 times a second
// (debug.nvaccel_pageoff_unlocked_waits). Start several and kill -9 each after 0.4 to 1.8 s: programs then close during that wait.
// Build: clang -fobjc-arc -O1 -w tools/stress_capture_kill.m -o /tmp/stress_capture_kill -framework Cocoa -framework QuartzCore
// Usage: stress_capture_kill [seconds]   without a number it runs until it is killed
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
typedef CGImageRef (*cap_t)(CGRect, uint32_t, uint32_t, uint32_t);
int main(int c, char **v) { @autoreleasepool { srandom(getpid()); NSApplication *a = [NSApplication sharedApplication]; [a setActivationPolicy:NSApplicationActivationPolicyAccessory];
  cap_t cap = (cap_t)dlsym(RTLD_DEFAULT, "CGWindowListCreateImage"); if (!cap) { puts("no capture call"); return 2; }
  NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(random()%1000, 100+random()%500, 700, 450) styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskResizable backing:NSBackingStoreBuffered defer:NO];
  w.contentView.wantsLayer = YES; CALayer *b = [CALayer layer]; b.frame = CGRectMake(20,60,300,300); b.backgroundColor = NSColor.systemPinkColor.CGColor; b.shadowOpacity = .8; b.shadowRadius = 30; [w.contentView.layer addSublayer:b];
  CABasicAnimation *m = [CABasicAnimation animationWithKeyPath:@"position.x"]; m.fromValue=@150; m.toValue=@550; m.duration=.6; m.autoreverses=YES; m.repeatCount=HUGE_VALF; [b addAnimation:m forKey:@"x"];
  [w orderFrontRegardless]; uint32_t id = (uint32_t)w.windowNumber; __block long n = 0, none = 0;
  for (int k = 0; k < 2; k++) [NSThread detachNewThreadWithBlock:^{ for (;;) @autoreleasepool { CGImageRef i = cap(CGRectNull, 8, id, 0); if (i) { n++; CFRelease(i); } else none++; } }];
  [NSTimer scheduledTimerWithTimeInterval:.05 repeats:YES block:^(NSTimer *t){ [w setFrame:NSMakeRect(w.frame.origin.x, w.frame.origin.y, 500+random()%400, 350+random()%250) display:YES]; }];
  if (c > 1) dispatch_after(dispatch_time(0, (int64_t)(atof(v[1])*1e9)), dispatch_get_main_queue(), ^{ printf("captures %ld, refused %ld\n", n, none); exit(0); });
  [a run]; } }
