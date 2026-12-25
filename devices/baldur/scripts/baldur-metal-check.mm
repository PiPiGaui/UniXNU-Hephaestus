// SPDX-License-Identifier: MIT
// On-device diagnostic. Build with clang++ -O2 -fobjc-arc -std=c++17
// -I<tree>/drivers/Adreno740 -framework Foundation -framework CoreImage
// -framework Metal -framework IOSurface -framework CoreGraphics -framework IOKit -framework AppKit -framework QuartzCore -framework WebKit.
#import <Foundation/Foundation.h>
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/pwr_mgt/IOPMLib.h>
#import <CoreGraphics/CGSession.h>
#include <unistd.h>
#include "NativeAdrenoABI.h"
#include "BaldurRotationStats.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <thread>
#include <cstring>
#include <vector>
#include <string>
#include <cstdio>
#include <climits>
#include <cerrno>
#include <cstdlib>
#include <time.h>
#include <sys/sysctl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <pthread/qos.h>

#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#include <cmath>

// Exercise the live WindowServer with a small draggable-window-like surface.
// A display-link callback is a scheduling sample, not proof of panel scanout.
static int requestPlane(unsigned mode);
@interface DesktopProbe : NSObject
@property unsigned control;
@property CGDirectDisplayID panelID;
@property(strong) NSWindow *window;
@property(strong) CALayer *card;
@end
@implementation DesktopProbe {
    double start, prev, delta[2500];
    unsigned count;
}
- (void)tick:(CADisplayLink *)link {
    double t = CACurrentMediaTime();
    if (!start) start = t;
    double elapsed = t - start;
    if (elapsed >= 1.0 && self.control) {
        // The display may have changed during warm-up. Never send a panel
        // request based on the display link of an unrelated external screen.
        const CGDirectDisplayID did =
            [self.window.screen.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        if (!self.panelID || did != self.panelID || !CGDisplayIsOnline(did) ||
            !CGDisplayIsBuiltin(did) || CGDisplayIsAsleep(did)) {
            fprintf(stderr,"panel target changed before control=%u\n",self.control);
            [link invalidate];
            std::exit(3);
        }
        const unsigned action = self.control;
        self.control = 0;
        if (requestPlane(action)) { [link invalidate]; std::exit(3); }
    }
    if (elapsed > 1.0 && prev && count < 2500) delta[count++] = (t-prev)*1000;
    prev = t;
    if (elapsed >= 8.0 || count == 2500) {
        [link invalidate];
        [self.window orderOut:nil];
        std::sort(delta,delta+count);
        double sum=0;
        unsigned slow=0;
        for(unsigned i=0;i<count;i++) { sum+=delta[i]; slow+=delta[i]>16.9; }
        if (count) printf("display-link callbacks=%u rate=%.2f p50=%.2fms p95=%.2fms max=%.2fms over16.9ms=%u\n",
            count,count*1e3/sum,delta[(count-1)/2],delta[(count*95-1)/100],delta[count-1],slow);
        [NSApp terminate:nil];
        return;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.card.position = CGPointMake(380+180*sin(elapsed*4),210+68*cos(elapsed*3));
    [CATransaction commit];
}
- (int)run {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    NSScreen *screen = NSScreen.mainScreen;
    // Only primary-panel swaps can consume the short-lived plane/IRQ
    // request. The key window can live on DP in an extended desktop.
    if (self.control) {
        screen = nil;
        for (NSScreen *candidate in NSScreen.screens) {
            const CGDirectDisplayID did =
                [candidate.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
            if (did && CGDisplayIsBuiltin(did) && CGDisplayIsOnline(did) &&
                !CGDisplayIsAsleep(did)) {
                screen = candidate;
                self.panelID = did;
                break;
            }
        }
        if (!screen) { fprintf(stderr,"no active built-in panel\n"); return 1; }
        printf("panel target=%u builtin=1 control=%u\n",self.panelID,self.control);
    }
    if (!screen) return 1;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,760,420)
        styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    self.window.opaque = NO;
    self.window.hasShadow = NO;
    self.window.ignoresMouseEvents = YES;
    self.window.backgroundColor = NSColor.clearColor;
    self.window.level = NSFloatingWindowLevel;
    self.window.contentView.wantsLayer = YES;
    if (self.control) {
        NSRect bounds = screen.visibleFrame;
        [self.window setFrameOrigin:NSMakePoint(NSMidX(bounds)-380,NSMidY(bounds)-210)];
    } else {
        [self.window center];
    }
    self.card = [CALayer layer];
    self.card.frame = CGRectMake(0,0,360,228);
    self.card.backgroundColor = [NSColor colorWithSRGBRed:0.06 green:0.16 blue:0.30 alpha:0.95].CGColor;
    self.card.cornerRadius = 18;
    CATextLayer *label=[CATextLayer layer];
    label.contentsScale=screen.backingScaleFactor;
    label.frame=CGRectMake(0,74,360,66);
    label.string=@"Y700   /   Adreno 840\nDisplay timing test";
    label.alignmentMode=kCAAlignmentCenter;
    label.fontSize=21;
    [self.card addSublayer:label];
    [self.window.contentView.layer addSublayer:self.card];
    [self.window orderFrontRegardless];
    CADisplayLink *link = [screen displayLinkWithTarget:self selector:@selector(tick:)];
    if (!link) return 2;
    if (getenv("BALDUR_MAX_RATE")) {
        float hz=screen.maximumFramesPerSecond;
        if (hz>0) link.preferredFrameRateRange=CAFrameRateRangeMake(hz,hz,hz);
    }
    printf("screen maxHz=%ld scale=%.1f\n", long(screen.maximumFramesPerSecond),screen.backingScaleFactor);
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 11*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (self.panelID) {
            fprintf(stderr,"panel probe timed out\n");
            std::exit(3);
        }
        [NSApp terminate:nil];
    });
    [NSApp run];
    return count ? 0 : 3;
}
@end

static double ms() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-6; }

// One completion per submitted buffer. Callbacks can outlive the timed run,
// including the last base-only frame. Keep this in __block storage, even on
// timeout. Only the submitting thread touches sent and missed.
struct DrawCounts {
    unsigned sent[4][2], done[4][2], missed[2], failed;

    void finish(unsigned phase, unsigned slot, bool ok) {
        unsigned *counter = ok ? &done[phase][slot] : &failed;
        __atomic_fetch_add(counter,1u,__ATOMIC_RELAXED);
    }
    unsigned successes(unsigned p, unsigned slot) const {
        return __atomic_load_n(&done[p][slot],__ATOMIC_RELAXED);
    }
    unsigned errors() const { return __atomic_load_n(&failed,__ATOMIC_RELAXED); }
    unsigned pending() const {
        unsigned n = 0;
        for (unsigned p=0;p<4;++p)
            for (unsigned slot=0;slot<2;++slot)
                n += sent[p][slot] - successes(p,slot);
        return n - errors();
    }
    // Freeze pacing and display snapshots BEFORE draining. A completed
    // command buffer does not prove that its drawable reached scanout.
    bool drain(const char *test, double budgetMs=500.) const {
        const double start = ms(), deadline = start+budgetMs;
        const unsigned initial = pending();
        unsigned left = initial;
        while (left) @autoreleasepool {
            const double available = deadline-ms();
            if (available <= 0) break;
            CFRunLoopRunInMode(kCFRunLoopDefaultMode,std::min(available,2.)/1000.,true);
            left = pending();
        }
        printf("%s completion_drain_ms=%.2f inflight_at_end=%u pending=%u\n",
               test,ms()-start,initial,left);
        return left==0;
    }
};

// Presentation setup informed by breezeczz/UniXNU-caihong, tools/PadDisplayBench.m
// (fef30ed58e, UniXNU contributors, BSD-2-Clause-Patent). The pattern, geometry
// and timing below exercise the Y700's rotated, split panel. WindowServer can
// still composite these surfaces. Confirm actual planes separately at DPU latch.
static int layers(id<MTLDevice> gpu) {
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSScreen *screen = NSScreen.mainScreen;
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    if (!screen || !queue) return 1;
    NSWindow *window = [[NSWindow alloc] initWithContentRect:screen.frame
        styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    window.level = NSScreenSaverWindowLevel;
    window.hasShadow = NO;
    window.opaque = YES;
    window.backgroundColor = NSColor.blackColor;
    NSView *view = window.contentView;
    view.wantsLayer = YES;
    NSSize px = [view convertRectToBacking:view.bounds].size;
    constexpr int w = 1280, h = 720;
    const int W = int(lround(px.width)), H = int(lround(px.height));
    if (W < w+128 || H < h+128) {
        printf("layers insufficient backing size %dx%d\n",W,H);
        return 2;
    }
    printf("layers backing=%dx%d scale=%.2f foreground=%dx%d 1:1\n",
           W,H,window.backingScaleFactor,w,h);

    // All rectangles are in backing pixels. The two axes also identify which
    // side of the physical split is being scanned after a 90-degree rotation.
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    auto stripe = [&](int x, int y, int width, int height, NSColor *color) {
        CALayer *band = [CALayer layer];
        band.frame = [view convertRectFromBacking:NSMakeRect(x,y,width,height)];
        band.backgroundColor = color.CGColor;
        [view.layer addSublayer:band];
    };
    NSColor *navy = [NSColor colorWithSRGBRed:0.05 green:0.12 blue:0.23 alpha:1];
    NSColor *blue = [NSColor colorWithSRGBRed:0.18 green:0.38 blue:0.64 alpha:1];
    stripe(0,0,W,H,navy);
    stripe(0,0,W/2,H/2,blue);
    stripe(W/2,H/2,W-W/2,H-H/2,blue);
    stripe(W/2-3,0,6,H,NSColor.whiteColor);
    stripe(0,H/2-3,W,6,NSColor.whiteColor);
    CAMetalLayer *panel = [CAMetalLayer layer];
    panel.device = gpu;
    panel.pixelFormat = MTLPixelFormatBGRA8Unorm;
    panel.framebufferOnly = NO;
    panel.displaySyncEnabled = NO;
    panel.allowsNextDrawableTimeout = YES;
    panel.contentsScale = window.backingScaleFactor;
    panel.opaque = YES;
    panel.frame = [view convertRectFromBacking:NSMakeRect((W-w)/2,(H-h)/2,w,h)];
    panel.drawableSize = CGSizeMake(w,h);
    [view.layer addSublayer:panel];
    [CATransaction commit];
    [window orderFrontRegardless];

    __block DrawCounts counts = {};
    int previous = -1;
    const double start = ms(), end = start+8000;
    double next = start;
    while (ms() < end) @autoreleasepool {
        // A bounded event wait also works on boots without display-link callbacks.
        const double delay = std::max(0.,std::min(next,end)-ms());
        NSEvent *event = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:[NSDate dateWithTimeIntervalSinceNow:delay/1000.]
            inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) [NSApp sendEvent:event];
        const double now = ms();
        if (now < next || now >= end) continue;
        next = now + 1000./60;
        const double t = (now-start)/1000.;
        const int phase = std::min(3,int(t/2));
        const bool alpha = phase >= 2, moving = (phase & 1) != 0;
        const double offset = moving ? sin((t-phase*2)*M_PI) : 0.;
        const int x = (W-w)/2 + 2*int(lround(offset*((W-w)/2-64)/2));
        const int y = (H-h)/2 + 2*int(lround(offset*((H-h)/2-64)/2));
        if (phase != previous) {
            printf("layers t=%.3f phase=%d %s %s\n", t,phase,
                   alpha?"teal-alpha50":"orange-opaque",moving?"moving":"center");
            fflush(stdout);
            previous = phase;
        }
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        panel.opaque = !alpha;
        panel.frame = [view convertRectFromBacking:NSMakeRect(x,y,w,h)];
        [CATransaction commit];
        [CATransaction flush];

        id<CAMetalDrawable> drawable = [panel nextDrawable];
        if (!drawable) { ++counts.missed[0]; continue; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto target = pass.colorAttachments[0];
        target.texture = drawable.texture;
        target.loadAction = MTLLoadActionClear;
        target.storeAction = MTLStoreActionStore;
        // Premultiplied BGRA. The white cross is hidden in orange and visible
        // through teal. Modulate one channel so even stationary frames change.
        const double v = 0.33 + 0.08*sin(t*6);
        target.clearColor = alpha ? MTLClearColorMake(0.01,0.47,v,0.5)
                                  : MTLClearColorMake(1,v,0.04,1);
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) { ++counts.missed[0]; continue; }
        [enc endEncoding];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> result) {
            counts.finish(phase,0,result.status == MTLCommandBufferStatusCompleted);
        }];
        [cb presentDrawable:drawable];
        [cb commit];
        ++counts.sent[phase][0];
    }
    const double elapsed = ms()-start;
    bool all = counts.drain("layers");
    [window orderOut:nil];
    [CATransaction flush];
    for (int i=0; i<4; ++i) {
        const unsigned done = counts.successes(i,0);
        printf("layers phase=%d submitted=%u gpu_done=%u\n",i,counts.sent[i][0],done);
        all &= done && done == counts.sent[i][0];
    }
    const unsigned failed = counts.errors();
    printf("layers elapsed_ms=%.1f missed=%u gpu_errors=%u\n",elapsed,counts.missed[0],failed);
    return all && !failed ? 0 : 3;
}

// Follow Apple's "Managing your game window for Metal in macOS" for the
// primary. A real AppKit fullscreen Space and two independent Metal windows
// give WindowServer a choice. Only the driver can confirm hardware planes.
@interface FullscreenState : NSObject <NSWindowDelegate>
@property BOOL entered;
@property BOOL failed;
@property BOOL leaving;
@property BOOL closed;
@end
@implementation FullscreenState
- (NSApplicationPresentationOptions)window:(NSWindow *)window
      willUseFullScreenPresentationOptions:(NSApplicationPresentationOptions)proposed {
    return NSApplicationPresentationFullScreen | NSApplicationPresentationAutoHideDock |
           NSApplicationPresentationAutoHideMenuBar | NSApplicationPresentationAutoHideToolbar;
}
- (void)windowDidEnterFullScreen:(NSNotification *)note { self.entered = YES; }
- (void)windowDidFailToEnterFullScreen:(NSWindow *)window { self.failed = YES; }
- (void)windowWillExitFullScreen:(NSNotification *)note { self.leaving = YES; }
- (void)windowDidExitFullScreen:(NSNotification *)note { self.entered = NO; }
- (void)windowWillClose:(NSNotification *)note { self.closed = YES; }
@end

// Read the existing R61 counters only at measurement boundaries. A missing
// sysctl leaves the app timing usable on earlier builds.
static NSDictionary *readPerf();
// R75 IRQ counters span all GPU clients. Samples can straddle an ISR or
// another command, so report monotonic deltas without implying a frame ID.
static NSDictionary *readCounters(const char *name, bool keepBusy=false);

// R90 whole-device pool allocations. The measured commands may also run
// alongside unrelated clients. Never infer a per-frame cache hit from these.
static NSDictionary *readPool() {
    return readCounters("hw.baldur_gpu_pool",true);
}

// Sysctl fields are decimal strings. Never turn a missing or malformed
// counter into a measured zero, or lose low bits before subtraction.
static long long counterValue(NSString *s) {
    if (!s.length || s.length > 19) return -1;
    const char *p = s.UTF8String;
    long long v = 0;
    for (NSUInteger i=0; i<s.length; ++i) {
        const int digit = p[i]-'0';
        if (digit<0 || digit>9 || v>(LLONG_MAX-digit)/10) return -1;
        v = v*10+digit;
    }
    return v;
}

static NSString *poolSummary(NSDictionary *a, NSDictionary *b, bool detail) {
    if (!a && !b) return nil;
    NSString *invalid = detail ? @"valid=0" : @"BO pool --";
    if (!a || !b || ![a[@"carved"] isEqual:b[@"carved"]] ||
        ![a[@"pool_bytes"] isEqual:b[@"pool_bytes"]]) return invalid;
    const long long carved = counterValue(a[@"carved"]), capacity = counterValue(a[@"pool_bytes"]);
    if (carved<0 || carved>1 || capacity<=0) return invalid;
    NSMutableString *line = detail ? [NSMutableString stringWithFormat:
        @"valid=1 carved=%lld pool_bytes=%lld",carved,capacity] : nil;
    auto delta = [&](NSString *key) {
        const long long x=counterValue(a[key]), y=counterValue(b[key]);
        if (x<0 || y<x) return -1LL;
        if (detail) [line appendFormat:@" %@=%lld",key,y-x];
        return y-x;
    };
    const long long failed=delta(@"failed"), cancelled=delta(@"cancelled");
    if (failed<0 || cancelled<0) return invalid;
    double bytes=0, zero=0, relock=0;
    for (unsigned i=0; i<4; ++i) {
        const long long n=delta([NSString stringWithFormat:@"n%u",i]);
        const long long size=delta([NSString stringWithFormat:@"bytes%u",i]);
        const long long ns=delta([NSString stringWithFormat:@"zero_ns%u",i]);
        const long long wait=delta([NSString stringWithFormat:@"relock_ns%u",i]);
        const long long overlap=delta([NSString stringWithFormat:@"overlap%u",i]);
        if (n<0 || size<0 || ns<0 || wait<0 || overlap<0 || overlap>n ||
            (!n && (size || ns || wait)) || (n && !size) ||
            ((!i || carved) && (wait || overlap))) return invalid;
        bytes+=size; zero+=ns; relock+=wait;
    }
    if (detail) return line;
    if (failed || cancelled) return [NSString stringWithFormat:
        @"BO failed +%lld  cancelled +%lld", failed,cancelled];
    return [NSString stringWithFormat:@"BO +%.1f MiB  zero %.2f  relock %.2f ms",
        bytes/(1024.*1024.),zero/1e6,relock/1e6];
}

static NSString *fenceSummary(NSDictionary *first, NSDictionary *last, bool detail) {
    if (!first && !last) return nil;
    NSString *invalid = detail ? @"window-fence valid=0" : @"Fence --";
    if (!first || !last || ![first[@"mode"] isEqual:last[@"mode"]] ||
        ![first[@"stop"] isEqual:last[@"stop"]]) return invalid;
    NSArray<NSString *> *names = @[@"Poll", @"Observe", @"IRQ"];
    NSInteger mode = [last[@"mode"] integerValue];
    if (mode < 0 || mode >= (NSInteger)names.count) return invalid;
    auto delta = [&](NSString *key) {
        return [last[key] longLongValue] - [first[key] longLongValue];
    };
    NSArray *keys = @[@"fences", @"empty", @"poll", @"wait", @"early", @"timer_pending",
                      @"timer_done", @"fallbacks", @"wake_n", @"wake_ns", @"wake_ge200us",
                      @"switches", @"switch_pending"];
    for (NSString *key in keys)
        if (!first[key] || !last[key] || delta(key)<0) return invalid;
    const long long n=delta(@"wake_n");
    NSString *label = [last[@"stop"] intValue] ? @"Stopped" : names[mode];
    NSString *wake = n ? [NSString stringWithFormat:@"%.1f",delta(@"wake_ns")/(1000.*n)] : @"--";
    if (!detail) {
        if (mode==0) return [NSString stringWithFormat:@"Fence %@    waits +%lld",label,delta(@"poll")];
        return [NSString stringWithFormat:@"Fence %@ +%lld    wake %@ µs",label,delta(@"fences"),wake];
    }
    NSMutableString *result=[NSMutableString stringWithFormat:
        @"window-fence valid=1 mode=%ld stop=%d wake_avg_us=%@",long(mode),[last[@"stop"] intValue],wake];
    for (NSString *key in keys) [result appendFormat:@" %@=%lld",key,delta(key)];
    return result;
}

struct DisplayCounts {
    long long us, panel, dp, under;
    long long dsiUs;
    uint32_t left, right, epoch;
};
static DisplayCounts displayCounts(NSDictionary *v = readPerf()) {
    DisplayCounts d = { [v[@"display_us"] longLongValue], [v[@"panel_swaps"] longLongValue],
                        [v[@"dp_latches"] longLongValue], [v[@"dp_under"] longLongValue], 0, 0, 0, 0 };
    NSArray *pair = [v[@"dsi_frames"] componentsSeparatedByString:@"/"];
    if (pair.count == 2) {
        d.dsiUs = [v[@"dsi_us"] longLongValue];
        d.epoch = uint32_t([v[@"dsi_epoch"] longLongValue]);
        d.left = uint32_t([pair[0] longLongValue]);
        d.right = uint32_t([pair[1] longLongValue]);
    }
    return d;
}

// Counters are sampled before rotation, on an existing scanout check.
// Use their timestamps, not the reader's polling interval or the advertised
// display mode. Reject stale snapshots and any sleep/wake discontinuity.
struct ScanRates {
    double left, right;
    bool valid;
};
static ScanRates scanRates(DisplayCounts a, DisplayCounts b) {
    auto fresh = [](DisplayCounts d) {
        return d.epoch && d.dsiUs > 0 && d.us >= d.dsiUs && d.us-d.dsiUs <= 50000;
    };
    if (!fresh(a) || !fresh(b) || a.epoch != b.epoch || b.panel <= a.panel ||
        b.dsiUs <= a.dsiUs) return {};
    const long long dt = b.dsiUs-a.dsiUs;
    if (dt < 750000 || dt > 30000000) return {};
    const uint32_t dl = b.left-a.left, dr = b.right-a.right;
    if (std::max(dl,dr)-std::min(dl,dr) > 2u) return {};
    const double left = dl*1e6/dt, right = dr*1e6/dt;
    if (left<20 || left>200 || right<20 || right>200) return {};
    return {left,right,true};
}

// The R75 internal swap callback records continuous ticks (event 0x40).
// Bound the conversion to the uptime clock used by window-step on both sides
// of the trial. Do not sample a second clock in the animation loop.
struct WindowClock {
    uint64_t before, ticks, after;
};
static WindowClock windowClock() {
    WindowClock c;
    c.before = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    c.ticks = mach_continuous_time();
    c.after = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    return c;
}

static void reportWindowClocks(WindowClock first, WindowClock last) {
    mach_timebase_info_data_t tb{};
    if (mach_timebase_info(&tb) != KERN_SUCCESS || !tb.numer || !tb.denom) return;
    printf("window-clock numer=%u denom=%u first=%llu/%llu/%llu last=%llu/%llu/%llu\n",
           tb.numer,tb.denom,first.before,first.ticks,first.after,
           last.before,last.ticks,last.after);
}

// The A840 worker samples the global GMU busy counter asynchronously. Use
// the exact same two snapshots as display-delta and expose the edge skew.
// No extra polling or GPU synchronization in the window animation loop.
static long long reportWindowGPU(NSDictionary *a, NSDictionary *b) {
    NSArray *keys = @[@"stamp_us",@"elapsed_us",@"busy_us",@"samples",@"backlog",
                      @"issued",@"retired",@"head16",@"head48",@"gpu_clip_us"];
    auto delta = [&](NSString *k) {
        const long long x=counterValue(a[k]), y=counterValue(b[k]);
        return x<0 || y<x ? -1LL : y-x;
    };
    for (NSString *k in keys) {
        if (!a[k] || !b[k] || delta(k)<0) {
            printf("window-gpu valid=0 counter=%s\n",k.UTF8String);
            return -1;
        }
    }
    const long long start = counterValue(a[@"display_us"])-counterValue(a[@"stamp_us"]);
    const long long stop = counterValue(b[@"display_us"])-counterValue(b[@"stamp_us"]);
    const long long elapsed = delta(@"elapsed_us"), busy = delta(@"busy_us");
    const long long samples = delta(@"samples"), queued = delta(@"backlog");
    // Reject stalled sampling, counter resets and discontinuities (e.g. sleep).
    // Active polling is typically 8–24 ms. Bound both age and missing time.
    const bool valid = start>=0 && stop>=0 && start<=50000 && stop<=50000 &&
        elapsed>0 && busy<=elapsed && samples>0 && queued<=samples &&
        delta(@"display_us")>0 && std::abs(delta(@"stamp_us")-elapsed)<=50000;
    printf("window-gpu valid=%d edge_us=%lld/%lld elapsed_us=%lld",int(valid),start,stop,elapsed);
    if (valid) {
        printf(" busy_us=%lld busy_pct=%.2f issued=%lld retired=%lld samples=%lld"
               " backlog=%lld head16=%lld head48=%lld gpu_clip_us=%lld",
               busy,100.*busy/elapsed,delta(@"issued"),delta(@"retired"),samples,queued,
               delta(@"head16"),delta(@"head48"),delta(@"gpu_clip_us"));
        // Both residency counters use the same worker intervals as busy_us.
        // A nonzero thermal tier need not reduce the requested frequency.
        for (NSString *key in @[@"cpu_limit_us", @"gpu_limit_us"]) {
            if (a[key] && b[key] && delta(key)>=0 && delta(key)-elapsed<=1)
                printf(" %s=%lld",key.UTF8String,delta(key));
        }
    }
    putchar('\n');
    return valid ? elapsed : -1;
}

// GPU votes are acknowledged requests, not measured clocks. Keep the
// kernel's ordered MHz:microseconds table, including 0 (unconfirmed).
static NSString *windowVotes(NSString *first, NSString *last, long long elapsed) {
    NSArray *a=[first componentsSeparatedByString:@","], *b=[last componentsSeparatedByString:@","];
    if (elapsed<=0 || !a.count || a.count!=b.count || ![first hasPrefix:@"0:"]) return @"--";
    NSMutableArray *votes=[NSMutableArray array];
    long long total=0, prev=-1;
    for (NSUInteger i=0; i<a.count; ++i) {
        NSArray *x=[a[i] componentsSeparatedByString:@":"], *y=[b[i] componentsSeparatedByString:@":"];
        if (x.count!=2 || y.count!=2 || ![x[0] isEqual:y[0]]) return @"--";
        const long long mhz=counterValue(x[0]), lo=counterValue(x[1]), hi=counterValue(y[1]);
        if (mhz<=prev || lo<0 || hi<lo || hi-lo>LLONG_MAX-total) return @"--";
        prev=mhz;
        total+=hi-lo;
        [votes addObject:[NSString stringWithFormat:@"%lld:%lld",mhz,hi-lo]];
    }
    // Each cumulative bucket was independently truncated from ns to us.
    if (std::abs(total-elapsed)>static_cast<long long>(a.count)) return @"--";
    return [votes componentsJoinedByString:@","];
}

// Report from the exact same two readPerf snapshots as window-gpu.
// The CPU governor samples independently. Weight FC_GET by accepted
// read time and show its coverage of the CPU sample interval (6C/2P).
static void reportWindowDVFS(NSDictionary *a, NSDictionary *b, long long gpuUs) {
    auto number=[](long long v) -> NSString * {
        return v<0 ? @"--" : [NSString stringWithFormat:@"%lld",v];
    };
    auto pct=[](long long us, long long dt) -> NSString * {
        return dt<=0 || us<0 || us-dt>1 ? @"--" :
            [NSString stringWithFormat:@"%.2f",100.*std::min(us,dt)/dt];
    };
    const long long bw0=counterValue(a[@"extra_bw_us"]), bw1=counterValue(b[@"extra_bw_us"]);
    const long long extra=(gpuUs>0 && bw0>=0 && bw1>=bw0 && bw1-bw0-gpuUs<=1) ? bw1-bw0 : -1;
    const long long da=counterValue(a[@"display_us"]), db=counterValue(b[@"display_us"]);
    const long long age0=counterValue(a[@"cpu_age_us"]), age1=counterValue(b[@"cpu_age_us"]);
    auto sample=[](NSDictionary *s,long long now,long long age) -> long long {
        if (age<0 || age>50000 || now<=age) return -1;
        // R66 publishes the same FC_GET generation. Older builds only
        // expose age, whose subtraction may round up by one microsecond.
        const long long stamp=counterValue(s[@"cpu_tsens_us"]);
        if (!s[@"cpu_tsens_us"] || stamp==0) return now-age;
        if (stamp<0) return -1;
        return stamp<=now-age && now-age-stamp<=1 ? stamp : -1;
    };
    const long long ta=sample(a,da,age0), tb=sample(b,db,age1);
    const long long span=db>da && ta>0 && tb>ta ? tb-ta : -1;
    NSArray *ra=[a[@"cpu_read_us"] componentsSeparatedByString:@"/"];
    NSArray *rb=[b[@"cpu_read_us"] componentsSeparatedByString:@"/"];
    NSArray *ma=[a[@"cpu_mhz_us"] componentsSeparatedByString:@"/"];
    NSArray *mb=[b[@"cpu_mhz_us"] componentsSeparatedByString:@"/"];
    NSString *read[2]={@"--",@"--"}, *mean[2]={@"--",@"--"}, *coverage[2]={@"--",@"--"};
    if (span>0 && ra.count==2 && rb.count==2 && ma.count==2 && mb.count==2) {
        for (unsigned d=0; d<2; ++d) {
            const long long r0=counterValue(ra[d]), r1=counterValue(rb[d]);
            const long long m0=counterValue(ma[d]), m1=counterValue(mb[d]);
            if (r0<0 || r1<r0 || m0<0 || m1<m0 || ((r1==r0)!=(m1==m0))) continue;
            const long long us=r1-r0;
            if (us-span>1) continue;
            read[d]=number(us);
            coverage[d]=pct(us,span);
            if (us) mean[d]=[NSString stringWithFormat:@"%.2f",double(m1-m0)/us];
        }
    }
    // Both endpoints must refer to a complete frequency publication.
    // The accepted target precedes the matched FC_GET, not the new FC_SET.
    NSString *compare[2]={@"--",@"--"}, *target[2]={@"--",@"--"}, *below[2]={@"--",@"--"};
    const bool hasCompare=counterValue(a[@"cpu_cmp_ok"])==1 && counterValue(b[@"cpu_cmp_ok"])==1;
    if (hasCompare && span>0) {
        for (unsigned d=0; d<2; ++d) {
            auto diff=[&](NSString *key) -> long long {
                NSArray *lo=[a[key] componentsSeparatedByString:@"/"], *hi=[b[key] componentsSeparatedByString:@"/"];
                if (lo.count!=2 || hi.count!=2) return -1;
                const long long first=counterValue(lo[d]), last=counterValue(hi[d]);
                return first>=0 && last>=first ? last-first : -1;
            };
            const long long us=diff(@"cpu_cmp_us"), weighted=diff(@"cpu_target_mhz_us"), low=diff(@"cpu_below_us");
            if (us<=0 || us>counterValue(read[d]) || weighted<=0 || low<0 || low>us) continue;
            compare[d]=number(us);
            target[d]=[NSString stringWithFormat:@"%.2f",double(weighted)/us];
            below[d]=number(low);
        }
    }
    NSString *line=[NSString stringWithFormat:
        @"window-dvfs gpu_elapsed_us=%@ gpu_vote_us=%@ extra_bw_us=%@ extra_bw_pct=%@ "
         "cpu_elapsed_us=%@ cpu_edge_us=%@/%@ cpu_read_us=%@/%@ cpu_mean_mhz=%@/%@ cpu_coverage_pct=%@/%@",
        number(gpuUs),windowVotes(a[@"gpu_vote_us"],b[@"gpu_vote_us"],gpuUs),number(extra),pct(extra,gpuUs),
        number(span),number(age0),number(age1),read[0],read[1],mean[0],mean[1],coverage[0],coverage[1]];
    if (hasCompare) line=[line stringByAppendingFormat:
        @" cpu_cmp_us=%@/%@ cpu_target_mhz=%@/%@ cpu_below_us=%@/%@",
        compare[0],compare[1],target[0],target[1],below[0],below[1]];
    puts(line.UTF8String);
}
static void reportCounts(const char *phase, DisplayCounts a, DisplayCounts b) {
    if (!a.us || b.us<=a.us || b.panel<a.panel || b.dp<a.dp || b.under<a.under) {
        printf("display-delta phase=%s valid=0\n",phase);
        return;
    }
    const double sec=(b.us-a.us)*1e-6;
    printf("display-delta phase=%s valid=1 elapsed_us=%lld panel_swaps=%lld panel_per_s=%.2f "
           "dp_latches=%lld dp_per_s=%.2f dp_under=%lld\n",
           phase,b.us-a.us,b.panel-a.panel,(b.panel-a.panel)/sec,b.dp-a.dp,(b.dp-a.dp)/sec,b.under-a.under);
    const ScanRates rates = scanRates(a,b);
    if (rates.valid) {
        printf("panel-scan phase=%s valid=1 elapsed_us=%lld frames=%u/%u left_hz=%.3f right_hz=%.3f edge_us=%lld/%lld\n",
               phase,b.dsiUs-a.dsiUs,b.left-a.left,b.right-a.right,rates.left,rates.right,
               a.us-a.dsiUs,b.us-b.dsiUs);
    } else if (a.dsiUs || b.dsiUs) {
        printf("panel-scan phase=%s valid=0\n",phase);
    }
}

// Loop intervals only. Cumulative display counters do not carry individual timestamps.
static void reportAppTail(const std::vector<double> &sorted) {
    const size_t n=sorted.size(), tail=(n+99)/100;
    double worst=0;
    for (size_t i=n-tail; i<n; ++i) worst+=sorted[i];
    const auto over = [&](double ms) { return size_t(sorted.end()-std::upper_bound(sorted.begin(),sorted.end(),ms)); };
    if (worst>0) printf(" low1=%.2f low1_n=%zu",tail*1000./worst,tail);
    printf(" over16_7ms=%zu over33_3ms=%zu\n",over(16.7),over(33.3));
}

// Keep the historical 60 Hz workload for comparisons. The *-rate modes
// follow the active display without changing its resolution or refresh rate.
static int fullscreen(id<MTLDevice> gpu, bool panel, bool paced=false, bool external=false) {
    const double start = ms();
    // A stuck AppKit transition or drawable must not leave a full-screen test
    // covering the desktop. Normal exit below closes both windows first.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,16*NSEC_PER_SEC),
                   dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{
        fprintf(stderr,"fullscreen timeout=16s\n");
        std::_Exit(5);
    });
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    [NSApp finishLaunching];
    NSScreen *screen = NSScreen.mainScreen;
    double hz = 60;
    std::vector<double> intervals[4];
    if (paced) {
        screen = nil;
        for (NSScreen *candidate in NSScreen.screens) {
            const CGDirectDisplayID did = [candidate.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
            if (!did || bool(CGDisplayIsBuiltin(did)) == external) continue;
            CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
            if (!mode) continue;
            hz = CGDisplayModeGetRefreshRate(mode);
            const bool nominal = !std::isfinite(hz) || hz <= 0;
            if (nominal) hz = candidate.maximumFramesPerSecond;
            printf("pace display=%u builtin=%d pixels=%zux%zu target_hz=%.3f source=%s\n",
                   did,int(!external),CGDisplayModeGetPixelWidth(mode),CGDisplayModeGetPixelHeight(mode),
                   hz,nominal ? "screen-maximum" : "active-mode");
            CGDisplayModeRelease(mode);
            if (!std::isfinite(hz) || hz <= 0 || hz > 1000) return 2;
            screen = candidate;
            break;
        }
        if (!screen) { fprintf(stderr,"pace: requested display not found\n"); return 2; }
        for (auto &samples : intervals) samples.reserve(size_t(5*hz)+1);
    }
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    if (!screen || !queue) return 1;
    FullscreenState *state = [FullscreenState new];
    const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable | NSWindowStyleMaskFullSizeContentView;
    NSWindow *base = [[NSWindow alloc] initWithContentRect:panel ? screen.frame : NSMakeRect(0,0,800,480)
        styleMask:panel ? NSWindowStyleMaskBorderless : style
        backing:NSBackingStoreBuffered defer:NO screen:screen];
    base.title = @"Y700 Metal display test   ·   Esc to exit";
    base.titlebarAppearsTransparent = YES;
    base.titleVisibility = NSWindowTitleHidden;
    base.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    base.delegate = state;
    if (panel) {
        base.level = NSMainMenuWindowLevel + 1;
        [base setFrame:screen.frame display:NO];
    } else [base center];
    const CGFloat scale = screen.backingScaleFactor;
    NSWindow *card = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,1280/scale,720/scale)
        styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO screen:screen];
    card.collectionBehavior = NSWindowCollectionBehaviorFullScreenAuxiliary;
    card.animationBehavior = NSWindowAnimationBehaviorNone;
    card.hasShadow = NO;
    card.ignoresMouseEvents = YES;
    auto attach = [&](NSWindow *window, NSColor *color) {
        window.releasedWhenClosed = NO;
        window.opaque = YES;
        window.backgroundColor = color;
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = gpu;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.framebufferOnly = YES;
        layer.allowsNextDrawableTimeout = YES;
        layer.opaque = YES;
        layer.frame = window.contentView.bounds;
        window.contentView.layer = layer;
        window.contentView.wantsLayer = YES;
        return layer;
    };
    CAMetalLayer *ocean = attach(base,[NSColor colorWithSRGBRed:0.09 green:0.24 blue:0.33 alpha:1]);
    CAMetalLayer *amber = attach(card,[NSColor colorWithSRGBRed:0.88 green:0.66 blue:0.36 alpha:1]);
    auto resize = [](NSWindow *window, CAMetalLayer *layer) {
        NSView *v = window.contentView;
        const NSSize px = [v convertRectToBacking:v.bounds].size;
        layer.frame = v.bounds;
        layer.contentsScale = window.backingScaleFactor;
        layer.drawableSize = px;
        return px;
    };
    auto pump = [](double waitMs) {
        NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:[NSDate dateWithTimeIntervalSinceNow:std::max(0.,waitMs)/1000.]
            inMode:NSDefaultRunLoopMode dequeue:YES];
        if (e.type == NSEventTypeKeyDown && e.keyCode == 53) return true;
        if (e) [NSApp sendEvent:e];
        return false;
    };
    [base makeKeyAndOrderFront:nil];
    if (@available(macOS 14.0,*)) [NSApp activate];
    else [NSApp activateIgnoringOtherApps:YES];
    if (!panel) [base toggleFullScreen:nil];
    else [base orderFrontRegardless];
    bool escaped = false;
    while (!panel && !state.entered && !state.failed && !state.closed && !state.leaving && ms()-start < 3000)
        @autoreleasepool { if ((escaped = pump(10))) break; }
    const bool entered = state.entered && (base.styleMask & NSWindowStyleMaskFullScreen);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    const NSSize bg = resize(base,ocean), fg = resize(card,amber);
    [CATransaction commit];
    const NSEdgeInsets safe = screen.safeAreaInsets;
    printf("fullscreen screen=%.0fx%.0f frame=%.0fx%.0f safe=%.0f/%.0f/%.0f/%.0f\n",
           screen.frame.size.width*scale,screen.frame.size.height*scale,
           base.frame.size.width*scale,base.frame.size.height*scale,
           safe.top*scale,safe.bottom*scale,safe.left*scale,safe.right*scale);
    printf("fullscreen entered=%d notified=%d failed=%d wait_ms=%.1f backing=%.0fx%.0f scale=%.2f card=%.0fx%.0f\n",
           int(entered),int(state.entered),int(state.failed),ms()-start,bg.width,bg.height,
           base.backingScaleFactor,fg.width,fg.height);

    __block DrawCounts counts = {};
    auto draw = ^(CAMetalLayer *layer, unsigned phase, unsigned slot, MTLClearColor color) {
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) { ++counts.missed[slot]; return; }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        auto target = pass.colorAttachments[0];
        target.texture = drawable.texture;
        target.loadAction = MTLLoadActionClear;
        target.storeAction = MTLStoreActionStore;
        target.clearColor = color;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) { ++counts.missed[slot]; return; }
        [enc endEncoding];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> result) {
            counts.finish(phase,slot,result.status == MTLCommandBufferStatusCompleted);
        }];
        [cb presentDrawable:drawable];
        [cb commit];
        ++counts.sent[phase][slot];
    };
    auto hideCard = [&]() {
        if (card.parentWindow) [base removeChildWindow:card];
        [card orderOut:nil];
    };
    const char *names[] = {"base","two-fixed","two-moving","base-restored"};
    const double begin = ms(), end = std::min(begin+12000.,start+14900.);
    const double period = 1000. / hz;
    DisplayCounts snapshots[5] = {};
    double next = begin, lastTick = 0;
    int previous = -1;
    const bool sized = panel && NSEqualSizes(base.frame.size, screen.frame.size);
    printf("fullscreen borderless=%d covers_screen=%d\n", int(panel),int(sized));
    while ((entered || sized) && !escaped && !state.closed && !state.leaving && ms() < end) @autoreleasepool {
        if ((escaped = pump(std::min(next,end)-ms())) || state.closed || state.leaving) break;
        const double now = ms();
        if (now < next || now >= end) continue;
        // Keep an absolute cadence and skip expired deadlines. Re-basing on
        // every late wake-up would accumulate drift even on an idle desktop.
        next = paced ? begin + (std::floor((now-begin)/period)+1)*period : now+period;
        const double t = (now-begin)/1000.;
        const int phase = t < 3 ? 0 : t < 6 ? 1 : t < 10 ? 2 : 3;
        if (paced && phase != previous) snapshots[phase] = displayCounts();
        if (paced && phase == previous) intervals[phase].push_back(now-lastTick);
        lastTick = now;
        const bool two = phase == 1 || phase == 2;
        if (two && (phase == 2 || previous != phase)) {
            // Travel across both center lines and return to center with zero
            // endpoint velocity. Keep the window origin on whole points.
            const double u = phase == 2 ? (t-6)/4 : 0;
            const double offset = sin(2*M_PI*u)*sin(M_PI*u);
            const NSRect area = [base.contentView convertRect:base.contentView.bounds toView:nil];
            const NSRect bounds = [base convertRectToScreen:area];
            const double dx = (bounds.size.width-card.frame.size.width)*0.5;
            const double dy = (bounds.size.height-card.frame.size.height)*0.5;
            [card setFrameOrigin:NSMakePoint(round(bounds.origin.x+dx*(1+offset)),
                                             round(bounds.origin.y+dy*(1+offset)))];
            if (!card.parentWindow) {
                [base addChildWindow:card ordered:NSWindowAbove];
                [card orderFront:nil];
            }
        } else if (phase == 3 && previous != phase) hideCard();
        if (phase != previous) {
            printf("fullscreen t=%.3f phase=%s style_full=%d card_visible=%d\n",t,names[phase],
                   int((base.styleMask & NSWindowStyleMaskFullScreen)!=0),int([card isVisible]));
            previous = phase;
        }
        // Independent opaque drawable streams, no text, masks or sublayers.
        const double tint = 0.016*sin(1.2*t);
        draw(ocean,phase,0,MTLClearColorMake(0.09,0.24+tint,0.33,1));
        if (two) draw(amber,phase,1,MTLClearColorMake(0.88,0.66-tint,0.36,1));
        [CATransaction flush];
    }
    if (paced) snapshots[4] = displayCounts();
    const double elapsed = ms()-start;
    const bool drained = counts.drain("fullscreen");
    hideCard();
    if (state.entered && !state.leaving && !state.closed) [base toggleFullScreen:nil];
    const double until = std::min(ms()+700.,start+15600.);
    while (state.entered && !state.closed && ms()<until) @autoreleasepool { pump(10); }
    base.delegate = nil;
    [card close];
    if (!state.closed) [base close];
    [CATransaction flush];
    bool complete = drained && (entered || sized);
    for (int p=0;p<4;++p) {
        const unsigned a = counts.successes(p,0);
        const unsigned b = counts.successes(p,1);
        printf("fullscreen phase=%s base_submitted=%u base_done=%u card_submitted=%u card_done=%u\n",
               names[p],counts.sent[p][0],a,counts.sent[p][1],b);
        complete &= a && a==counts.sent[p][0] && b==counts.sent[p][1] && (p==0 || p==3 || b);
        auto &dt = intervals[p];
        if (paced && !dt.empty()) {
            double sum = 0;
            unsigned late = 0, over48 = 0;
            for (double t : dt) { sum += t; late += t > period*1.5; over48 += t >= 48.; }
            std::sort(dt.begin(),dt.end());
            const size_t n = dt.size();
            printf("app-pacing phase=%s intervals=%zu rate=%.2f p50_ms=%.2f p95_ms=%.2f p99_ms=%.2f max_ms=%.2f late=%u over48ms=%u",
                   names[p],n,n*1000./sum,dt[(n-1)/2],dt[(n*95-1)/100],dt[(n*99-1)/100],dt.back(),late,over48);
            reportAppTail(dt);
            reportCounts(names[p],snapshots[p],snapshots[p+1]);
        }
    }
    const unsigned errors = counts.errors();
    printf("fullscreen elapsed_ms=%.1f esc=%d missed=%u/%u gpu_errors=%u\n",
           elapsed,int(escaped),counts.missed[0],counts.missed[1],errors);
    return complete && !errors && !escaped ? 0 : 3;
}


// Use the ordinary AppKit window geometry path. Only our window moves, the
// pointer and user windows stay put. This isolates compositing from HID input.
static void distribution(const char *kind, std::vector<double> &v, double period) {
    if (v.empty()) return;
    std::sort(v.begin(),v.end());
    const size_t n = v.size();
    double sum = 0;
    unsigned late = 0, over48 = 0;
    for (size_t i=0; i<n; ++i) {
        sum += v[i];
        late += v[i] > period*1.5;
        over48 += v[i] >= 48.;
    }
    printf("%s n=%zu mean_ms=%.3f p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f late=%u over48ms=%u",
           kind,n,sum/n,v[(n-1)/2],v[(n*95-1)/100],v[(n*99-1)/100],v.back(),late,over48);
    if (!strcmp(kind,"window-loop")) {
        printf(" rate=%.2f",n*1000./sum);
        reportAppTail(v);
    } else puts("");
}

// Integer points from the target display's top left. This also works for
// external displays whose AppKit origins are negative or vertically offset.
static bool parseWindowRect(const char *arg, NSRect &rect) {
    long v[4];
    for (unsigned i=0; i<4; ++i) {
        if (*arg<'0' || *arg>'9') return false;
        char *end = nullptr;
        v[i] = strtol(arg,&end,10);
        if (v[i]>65535 || *end!=(i==3 ? '\0' : ',')) return false;
        arg = end+1;
    }
    if (!v[2] || !v[3]) return false;
    rect = NSMakeRect(v[0],v[1],v[2],v[3]);
    return true;
}

// Fixed geometry for comparing the cost of stationary AppKit effects.
// A single window holds eight strips over an opaque patterned backdrop.
// No user preference changes, activation or actual Settings content.
static void addMaterial(NSWindow *window, const char *material) {
    NSView *host = window.contentView;
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
    if (@available(macOS 26.0, *)) {
        if (!strcmp(material,"grouped")) {
            NSGlassEffectContainerView *container = [[NSGlassEffectContainerView alloc] initWithFrame:host.bounds];
            NSView *group = [[NSView alloc] initWithFrame:host.bounds];
            container.spacing = 0;
            container.contentView = group;
            [host addSubview:container];
            host = group;
        }
    }
#endif
    for (unsigned i=0;i<8;++i) {
        const double row = NSHeight(host.bounds)/8;
        NSRect r = NSInsetRect(NSMakeRect(0,round(row*i),NSWidth(host.bounds),floor(row)),6,6);
        NSView *strip = nil;
        if (!strcmp(material,"plain")) {
            strip = [[NSView alloc] initWithFrame:r];
            strip.wantsLayer = YES;
            strip.layer.backgroundColor = [NSColor colorWithWhite:.82 alpha:.7].CGColor;
        } else if (!strcmp(material,"active") || !strcmp(material,"inactive")) {
            NSVisualEffectView *side = [[NSVisualEffectView alloc] initWithFrame:r];
            side.material = NSVisualEffectMaterialSidebar;
            side.blendingMode = NSVisualEffectBlendingModeBehindWindow;
            side.state = !strcmp(material,"active") ? NSVisualEffectStateActive : NSVisualEffectStateInactive;
            strip = side;
        }
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
        else if (@available(macOS 26.0, *)) {
            NSGlassEffectView *glass = [[NSGlassEffectView alloc] initWithFrame:r];
            glass.cornerRadius = 12;
            glass.contentView = [[NSView alloc] initWithFrame:glass.bounds];
            strip = glass;
        }
#endif
        strip.wantsLayer = YES;
        strip.layer.cornerRadius = 12;
        strip.layer.masksToBounds = YES;
        [host addSubview:strip];
    }
}

// Static local content isolates WebKit compositing from page activity.
// Never inspect or move other applications' windows or reuse browser data.
@interface LocalPage : NSObject <WKNavigationDelegate>
@property(nonatomic) int status;
@end
@implementation LocalPage
- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)nav { self.status = 1; }
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)nav withError:(NSError *)error { self.status = -1; }
- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)nav withError:(NSError *)error { self.status = -2; }
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view { self.status = -3; }
@end

static LocalPage *showLocalPage(NSWindow *window) {
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    config.websiteDataStore = WKWebsiteDataStore.nonPersistentDataStore;
    WKWebView *web = [[WKWebView alloc] initWithFrame:window.contentView.bounds configuration:config];
    [window.contentView addSubview:web];
    LocalPage *page = [LocalPage new];
    web.navigationDelegate = page;
    NSMutableString *html = [NSMutableString stringWithString:
        @"<!doctype html><meta charset=utf-8><style>"
         "body{margin:0;color:#172936;background:#f2f3f5;font:18px system-ui}"
         "header{padding:18px 34px;background:#163b53;color:white}"
         "main{margin:22px auto;width:88%}p{border-top:1px solid #bcc9d0;padding:10px 0}"
         "b{display:inline-block;width:68px;color:#086e7d}</style>"
         "<header>Y700 &nbsp; / &nbsp; WebKit</header><main><h1>Display timing</h1>"];
    for (int i=1;i<=24;++i)
        [html appendFormat:@"<p><b>%02d</b> Window position, compositing and scanout</p>",i];
    [html appendString:@"</main>"];
    if (![web loadHTMLString:html baseURL:nil]) return nil;
    double until=ms()+10000.;
    while (page.status==0 && ms()<until) @autoreleasepool {
        NSEvent *e=[NSApp nextEventMatchingMask:NSEventMaskAny
           untilDate:[NSDate dateWithTimeIntervalSinceNow:.02] inMode:NSDefaultRunLoopMode dequeue:YES];
        if (e) [NSApp sendEvent:e];
    }
    printf("window webkit=%d\n",page.status);
    return page.status==1 ? page : nil;
}

static int desktopSession(unsigned seconds);

// Bound the publication of confirmed external flips with two successful
// counter reads. Never assume the display updated at the polling instant.
// This diagnostic process runs one window test, then exits.
static std::atomic<bool> windowReconfigured{false};
static void watchWindowDisplay(CGDirectDisplayID, CGDisplayChangeSummaryFlags, void *) {
    windowReconfigured.store(true);
}

struct LatchTrace {
    struct Edge { uint64_t before, after, lo, hi; };
    // A snapshot from the last read that still showed the OLD DP count.
    // The governor is sampled separately and may be many milliseconds old.
    struct Load { uint64_t readEnd, stampUs, demand, cap, panel, changed; };
    std::vector<Edge> edges;
    std::vector<Load> loads;
    Load previous{};
    bool trackLoad = false;
    uint64_t firstReadEnd = 0;
    static bool number(const char *text, const char *name, uint64_t &value) {
        const char *key = strstr(text,name);
        if (!key) return false;
        key += strlen(name);
        if (*key<'0' || *key>'9') return false;
        errno = 0;
        char *end = nullptr;
        value = strtoull(key,&end,10);
        return !errno && (!*end || *end==' ');
    }
    std::atomic<bool> stop{false};
    std::thread worker;
    uint64_t first = 0, last = 0, prior = 0, widest = 0;
    unsigned reads = 0, failed = 0;
    bool valid = true;
    void sample() {
        char text[2048];
        size_t size = sizeof(text);
        const uint64_t a = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        int rc = sysctlbyname("hw.baldur_dvfs",text,&size,nullptr,0);
        const uint64_t b = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (rc || !size || size > sizeof(text) || text[size-1] || strncmp(text,"ready=1 ",8)) {
            ++failed;
            return;
        }
        uint64_t count = 0;
        Load current{};
        if (!number(text," dp_latches=",count) ||
            (trackLoad && (!number(text," stamp_us=",current.stampUs) ||
             !number(text," gpu_demand_mhz=",current.demand) ||
             !number(text," gpu_cap_mhz=",current.cap) ||
             !number(text," panel_swaps=",current.panel)))) {
            ++failed;
            return;
        }
        if (!a || b<a || (reads && (a<prior || count<last ||
            (trackLoad && (a<previous.readEnd || current.panel<previous.panel ||
                           current.stampUs<previous.stampUs))))) { valid=false; return; }
        if (!reads) { first=count; firstReadEnd=b; }
        else {
            widest=std::max(widest,b-prior);
            if (count>last) {
                edges.push_back({last,count,prior,b});
                if (trackLoad) loads.push_back(previous);
            }
        }
        if (trackLoad) {
            current.readEnd=b;
            current.changed=(reads && current.panel!=previous.panel) ? b : previous.changed;
            previous=current;
        }
        last=count;
        prior=a;
        ++reads;
    }
    bool start(unsigned seconds, bool load) {
        if (CGDisplayRegisterReconfigurationCallback(watchWindowDisplay,nullptr)!=kCGErrorSuccess)
            return false;
        edges.reserve((seconds+2)*256);
        trackLoad=load;
        if (trackLoad) loads.reserve(edges.capacity());
        worker=std::thread([this] {
            while (!stop.load()) {
                sample();
                usleep(1000);
            }
            sample(); // Entirely after the final main-thread snapshot.
        });
        return true;
    }
    bool finish() {
        stop.store(true);
        worker.join();
        CGDisplayRemoveReconfigurationCallback(watchWindowDisplay,nullptr);
        return valid && reads && !windowReconfigured.load();
    }
    void emit() const {
        printf("latch-trace first=%llu last=%llu reads=%u failed=%u widest_ns=%llu edges=%zu\n",
               first,last,reads,failed,widest,edges.size());
        if (trackLoad) printf("latch-load first_read_end=%llu\n",firstReadEnd);
        for (size_t i=0; i<edges.size(); ++i) {
            const auto &q=edges[i];
            printf("latch-edge before=%llu after=%llu lo=%llu hi=%llu",q.before,q.after,q.lo,q.hi);
            if (trackLoad) {
                const auto &v=loads[i];
                printf(" read_end=%llu stamp_us=%llu demand=%llu cap=%llu panel=%llu changed=%llu",
                       v.readEnd,v.stampUs,v.demand,v.cap,v.panel,v.changed);
            }
            printf("\n");
        }
    }
};

static int64_t eventThreadNs() {
    timespec t{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t) != 0) return -1;
    return int64_t(t.tv_sec) * 1000000000LL + t.tv_nsec;
}

static int moveWindow(bool external, bool shadow, unsigned seconds, bool backdrop, unsigned pace,
                      NSRect cover, NSRect region, const char *material, bool over, bool steps,
                      bool checkSession, NSSize size, bool webkit, bool eventCPU, bool latchTiming, bool latchLoad) {
    if (checkSession && desktopSession(0)) return 75;
    // One warm-up second and five seconds for launch and cleanup.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(seconds+6+(webkit ? 10 : 0))*NSEC_PER_SEC),
        dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{ std::_Exit(5); });
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    NSScreen *target = nil;
    double hz = 0;
    CGDirectDisplayID display = 0;
    for (NSScreen *s in NSScreen.screens) {
        const CGDirectDisplayID did = [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
        if (!did || bool(CGDisplayIsBuiltin(did)) == external) continue;
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(did);
        if (!mode) continue;
        hz = CGDisplayModeGetRefreshRate(mode);
        const bool nominal = !std::isfinite(hz) || hz<=0;
        if (nominal) hz = s.maximumFramesPerSecond;
        printf("window id=%u builtin=%d pixels=%zux%zu hz=%.3f source=%s shadow=%d scale=%.1f\n",
               did,int(!external),CGDisplayModeGetPixelWidth(mode),CGDisplayModeGetPixelHeight(mode),
               hz,nominal?"screen-maximum":"active-mode",int(shadow),s.backingScaleFactor);
        CGDisplayModeRelease(mode);
        target = s;
        display = did;
        break;
    }
    if (!target || !std::isfinite(hz) || hz<=0 || hz>1000) return 2;
    // --pace controls AppKit position requests only. A mouse can produce
    // more events than display refreshes. Measure coalescing without changing
    // the active mode, or counting these requests as displayed frames.
    if (pace && pace > hz + .5)
        printf("window oversubscribed=1 mode_hz=%.3f request_hz=%u\n",hz,pace);
    if (pace) hz = pace;
    const NSRect frame = target.frame;
    auto convert = [&](NSRect r) {
        return NSMakeRect(NSMinX(frame)+r.origin.x, NSMaxY(frame)-NSMaxY(r),
                          r.size.width, r.size.height);
    };
    const bool partial = !NSIsEmptyRect(cover);
    const NSRect mask = partial ? convert(cover) : frame;
    const NSRect area = NSIsEmptyRect(region) ? target.visibleFrame : convert(region);
    if (!NSContainsRect(frame,mask) || !NSContainsRect(frame,area) ||
        area.size.width<200 || area.size.height<200) return 2;
    const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    printf("window producer_hz=%.3f backdrop=%d cover=%.0f,%.0f,%.0f,%.0f region=%.0f,%.0f,%.0f,%.0f\n",
           hz,int(backdrop),cover.origin.x,cover.origin.y,cover.size.width,cover.size.height,
           NSMinX(area)-NSMinX(frame),NSMaxY(frame)-NSMaxY(area),area.size.width,area.size.height);
    if (material) {
        if (!partial || NSWidth(mask)<64 || NSHeight(mask)<256) return 2;
        if (!strcmp(material,"glass") || !strcmp(material,"grouped")) {
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
            if (@available(macOS 26.0, *)) {} else return 2;
#else
            return 2;
#endif
        }
        printf("material kind=%s over=%d reduced=%d\n",material,int(over),
               int(NSWorkspace.sharedWorkspace.accessibilityDisplayShouldReduceTransparency));
    }
    // Occlude existing windows without touching their layout or display mode.
    // Both trial windows leave the mouse and foreground application alone.
    NSWindow *under = nil, *effect = nil;
    if (backdrop || partial) {
        under = [[NSWindow alloc] initWithContentRect:(material ? frame : mask)
            styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        under.releasedWhenClosed = NO;
        under.level = NSFloatingWindowLevel-1;
        under.opaque = YES;
        under.ignoresMouseEvents = YES;
        under.hasShadow = NO;
        under.backgroundColor = [NSColor colorWithSRGBRed:.31 green:.41 blue:.45 alpha:1.];
        if (material) {
            under.level = NSFloatingWindowLevel-2;
            const NSRect bounds = under.contentView.bounds;
            for (int i=0; i<16; i+=2) {
                NSView *band = [[NSView alloc] initWithFrame:
                    NSMakeRect(i*NSWidth(bounds)/16,0,NSWidth(bounds)/16,NSHeight(bounds))];
                band.wantsLayer = YES;
                band.layer.backgroundColor = [NSColor colorWithSRGBRed:.81 green:.59 blue:.36 alpha:1].CGColor;
                [under.contentView addSubview:band];
            }
            effect = [[NSWindow alloc] initWithContentRect:mask
                styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
            effect.releasedWhenClosed = NO;
            effect.level = NSFloatingWindowLevel+(over ? 1 : -1);
            effect.opaque = NO;
            effect.ignoresMouseEvents = YES;
            effect.hasShadow = NO;
            effect.backgroundColor = NSColor.clearColor;
            [effect.contentView setWantsLayer:YES];
            addMaterial(effect, material);
            [effect orderFrontRegardless];
            [effect displayIfNeeded];
        }
        [under orderFrontRegardless];
        [under displayIfNeeded];
    }
    const double width = std::min(840.,area.size.width*.55);
    const double height = std::min(500.,area.size.height*.55);
    NSWindow *w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,width,height)
        styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO screen:target];
    w.releasedWhenClosed = NO;
    w.animationBehavior = NSWindowAnimationBehaviorNone;
    w.ignoresMouseEvents = YES;
    w.hasShadow = shadow;
    if (size.width>0) {
        if (size.width<240 || size.height<180 || size.width>NSWidth(area) || size.height>NSHeight(area))
            return 2;
        NSRect sized=w.frame;
        sized.size=size;
        [w setFrame:sized display:NO];
        if (!NSEqualSizes(w.frame.size,size)) return 2;
    }
    printf("window outer=%.0fx%.0f content=%s\n",NSWidth(w.frame),NSHeight(w.frame),webkit?"webkit":"plain");
    w.title = webkit ? @"Y700   ·   WebKit" : @"Y700   ·   WindowServer";
    w.level = NSFloatingWindowLevel;
    w.backgroundColor = [NSColor colorWithSRGBRed:.07 green:.17 blue:.24 alpha:1.];
    NSTextField *label = [NSTextField labelWithString:external ? @"External display" : @"Built-in display"];
    label.font = [NSFont systemFontOfSize:34 weight:NSFontWeightMedium];
    label.textColor = NSColor.whiteColor;
    label.alignment = NSTextAlignmentCenter;
    label.frame = NSMakeRect(0,NSMidY(w.contentView.bounds)-22,NSWidth(w.contentView.bounds),48);
    if (!webkit) [w.contentView addSubview:label];
    const double dx = (area.size.width-w.frame.size.width)*.48;
    const double dy = (area.size.height-w.frame.size.height)*.44;
    const double cx = NSMidX(area)-w.frame.size.width*.5;
    const double cy = NSMidY(area)-w.frame.size.height*.5;
    const double period = 1000./hz;
    [w setFrameOrigin:NSMakePoint(round(cx),round(cy+dy))];
    [w orderFrontRegardless];
    [w displayIfNeeded];
    LocalPage *page = webkit ? showLocalPage(w) : nil;
    if (webkit && (!page || (checkSession && desktopSession(0)))) return 4;
    [CATransaction flush];
    NSDictionary *first = nil, *firstFence = nil, *firstPool = nil;
    // Retain only timestamps, and print after collecting counters. The
    // next loop includes event delivery and pacing outside both API calls.
    struct Step {
        double start, move, flush, done, due;
        double pump = 0, send = 0, peak = 0, peakBegin = 0, peakEnd = 0;
        unsigned calls = 0;
        int type = -1, subtype = -1;
        int cardX = 0, cardBottom = 0;
        int64_t peakCpuNs = -1;
    };
    std::vector<Step> track;
    if (steps) track.reserve(size_t((seconds+1)*hz)+1);
    std::vector<double> ticks,moves,flushes;
    for (auto *a : {&ticks,&moves,&flushes}) a->reserve(size_t((seconds+1)*hz)+1);
    LatchTrace trace;
    if (latchTiming && !trace.start(seconds,latchLoad)) return 4;
    const WindowClock startClock = steps ? windowClock() : WindowClock{};
    const double begin=ms(),end=begin+(seconds+1)*1000.;
    double next=begin,last=0;
    unsigned moved=0,skips=0;
    bool valid=true;
    while (ms()<end) @autoreleasepool {
        const double asking = steps ? ms() : 0;
        NSEvent *e = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:[NSDate dateWithTimeIntervalSinceNow:std::max(0.,next-ms())/1000.]
            inMode:NSDefaultRunLoopMode dequeue:YES];
        const double received = steps ? ms() : 0;
        const bool measure = eventCPU && e && !track.empty();
        const int64_t cpuBefore = measure ? eventThreadNs() : -1;
        if (e) [NSApp sendEvent:e];
        const int64_t cpuAfter = measure ? eventThreadNs() : -1;
        const double now = ms();
        // Attribute every event-loop iteration to the preceding move.
        // Pump includes the requested sleep and any run-loop callbacks.
        if (!track.empty()) {
            track.back().pump += received-asking;
            track.back().send += now-received;
            ++track.back().calls;
            // Only the slowest event class, no key, pointer or text data.
            if (e && now-received > track.back().peak) {
                auto &q = track.back();
                q.peak = now-received;
                q.peakBegin = received;
                q.peakEnd = now;
                // Pair only the CPU interval for this same event with its wall time.
                q.peakCpuNs = cpuBefore >= 0 && cpuAfter >= cpuBefore ? cpuAfter-cpuBefore : -1;
                q.type = int(e.type);
                q.subtype = e.type == NSEventTypeAppKitDefined ? int(e.subtype) : -1;
            }
        }
        if (now<next || now>=end) continue;
        if ((webkit && page.status!=1) || ((moved & 31)==0 && (!CGDisplayIsOnline(display) || w.screen!=target))) { valid=false; break; }
        const double t=(now-begin)/1000.;
        if (t>=1 && !last) {
            firstPool = readPool();
            firstFence = readCounters("hw.baldur_gpu_irq");
            first = readPerf();
        }
        const double following=begin+(std::floor((now-begin)/period)+1)*period;
        const double a=ms();
        const NSPoint origin = NSMakePoint(round(cx+dx*sin(2*M_PI*.85*t)),round(cy+dy*cos(2*M_PI*.55*t)));
        [w setFrameOrigin:origin];
        const double b=ms();
        [CATransaction flush];
        const double c=ms();
        if (t>=1) {
            if (last>0) {
                ticks.push_back(now-last);
                skips+=unsigned(std::max(0.,round((following-next)/period)-1.));
            }
            last=now;
            moves.push_back(b-a);
            flushes.push_back(c-b);
            if (steps) {
                // Requested position of our own test window, in logical points.
                track.push_back({now,a,b,c,following});
                track.back().cardX = int(origin.x - NSMinX(frame));
                track.back().cardBottom = int(NSMaxY(frame) - origin.y);
            }
        }
        next=following;
        ++moved;
    }
    NSDictionary *finalCounts = readPerf();
    const WindowClock stopClock = steps ? windowClock() : WindowClock{};
    NSDictionary *lastFence = readCounters("hw.baldur_gpu_irq");
    NSDictionary *lastPool = readPool();
    if (latchTiming && !trace.finish()) valid=false;
    const pid_t after = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
    printf("window focus_same=%d\n",front>0 && after>0 ? int(front==after) : -1);
    [w orderOut:nil];
    [w close];
    [effect orderOut:nil];
    [effect close];
    [under orderOut:nil];
    [under close];
    // Keep registry queries out of the timed event loop. Reject data if
    // the login or display disappeared while we were moving the window.
    if (checkSession && desktopSession(0)) {
        printf("window calls=%u missed_deadlines=%u valid=0\n",moved,skips);
        return 75;
    }
    printf("window calls=%u missed_deadlines=%u valid=%d\n",moved,skips,int(valid));
    distribution("window-loop",ticks,period);
    if (valid && !ticks.empty()) {
        const DisplayCounts from = displayCounts(first), to = displayCounts(finalCounts);
        reportCounts("window-loop",from,to);
        if (latchTiming) trace.emit();
        // Cumulative confirmed flips. A modeset can reset stream-local batch IDs.
        if (steps && from.us && to.us > from.us && to.dp >= from.dp)
            printf("window-dp begin=%lld end=%lld\n",from.dp,to.dp);
        const long long gpuUs=reportWindowGPU(first,finalCounts);
        if (steps) reportWindowClocks(startClock,stopClock);
        NSString *line = fenceSummary(firstFence,lastFence,true);
        if (line) puts(line.UTF8String);
        NSString *pool = poolSummary(firstPool,lastPool,true);
        if (pool) printf("window-pool %s\n",pool.UTF8String);
        reportWindowDVFS(first,finalCounts,gpuUs);
    }
    distribution("setFrameOrigin",moves,period);
    distribution("CATransaction",flushes,period);
    for (const auto &q : track) {
        printf("window-step start=%.0f move=%.0f flush=%.0f done=%.0f due=%.0f "
               "pump=%.0f send=%.0f calls=%u peak=%.0f type=%d subtype=%d "
               "peak_begin=%.0f peak_end=%.0f card_x=%d card_bottom=%d",
               q.start*1e6,q.move*1e6,q.flush*1e6,q.done*1e6,q.due*1e6,
               q.pump*1e6,q.send*1e6,q.calls,q.peak*1e6,q.type,q.subtype,q.peakBegin*1e6,q.peakEnd*1e6,q.cardX,q.cardBottom);
        if (eventCPU) printf(" peak_cpu_ns=%lld",static_cast<long long>(q.peakCpuNs));
        putchar('\n');
    }
    return valid && !ticks.empty() ? 0 : 3;
}

// BaldurAw99706Backlight exposes the Apple class when impersonation succeeds.
// Send one numeric request. A successful registry write alone does not prove
// the DPU latched an overlay. Compare with the unmodified "layers" run.
static constexpr const char *dpOps[] = {nullptr, "dp-pattern", "dp-scanout", "dp-mirror",
                                         "dp-pattern-120", "dp-pattern-1440", "dp-pattern-4k120",
                                         "dp-pattern-4k60", "dp-pattern-4k30", "dp-pattern-4k120-cta",
                                         "dp-pattern-4k120-half", "dp-extend", "dp-stop"};
static int requestDisplay(CFStringRef key, unsigned mode) {
    for (const char *name : {"AppleARMBacklight", "BaldurBacklight"}) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
        if (!service) continue;
        const IOReturn rc = IORegistryEntrySetCFProperty(service, key,
                                                         (__bridge CFNumberRef)@(mode));
        IOObjectRelease(service);
        fprintf(stderr, "%s service=%s action=%u IOReturn=0x%08x\n",
                CFEqual(key,CFSTR("BaldurDpPattern")) ? dpOps[mode] :
                    CFEqual(key,CFSTR("BaldurExtPacing")) ? "ext-pacing" :
                    CFEqual(key,CFSTR("BaldurExtFlush")) ? "ext-flush" : "plane", name, mode, unsigned(rc));
        return rc != kIOReturnSuccess;
    }
    fprintf(stderr, "display control unavailable IOReturn=0x%08x\n", unsigned(kIOReturnNotFound));
    return 1;
}

static int requestPlane(unsigned mode) {
    return requestDisplay(CFSTR("BaldurOverlayTest"), mode);
}

// Force distinct L3 tables without allocating gigabytes of textures. One
// normal 4 KiB BO at a time, only inside each client's reported address range.
static int tables() {
    io_service_t svc=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("BaldurAdrenoGpu"));
    if (!svc) return 1;
    io_connect_t ports[4]={};
    unsigned total=0;
    kern_return_t rc=0;
    for (io_connect_t &port : ports) {
        rc=IOServiceOpen(svc,mach_task_self(),0x4147,&port);
        if (rc) break;
        NativeAdrenoAbiDeviceInfo d={};
        size_t n=sizeof(d);
        rc=IOConnectCallStructMethod(port,NativeAdrenoMethodGetDeviceInfo,nullptr,0,&d,&n);
        if (rc || n!=sizeof(d) || d.va_size<(1ull<<30)) break;
        printf("window=0x%llx size=%lluMiB GMEM=%uKiB UBWC=%u\n", d.va_start,d.va_size>>20,d.gmem_bytes>>10,d.ubwc_version);
        for(unsigned i=0;i<512;++i) {
            NativeAdrenoAbiBoAlloc req={4096,12,0};
            NativeAdrenoAbiBoAllocReply a={};
            n=sizeof(a);
            rc=IOConnectCallStructMethod(port,NativeAdrenoMethodBoAlloc,&req,sizeof(req),&a,&n);
            if(rc || !a.handle) break;
            NativeAdrenoAbiBoMap m={a.handle,d.va_start+(uint64_t(i)<<21),3,0,2,0};
            NativeAdrenoAbiBoMapReply reply={};
            n=sizeof(reply);
            rc=IOConnectCallStructMethod(port,NativeAdrenoMethodBoMap,&m,sizeof(m),&reply,&n);
            NativeAdrenoAbiBoFree f={a.handle};
            kern_return_t fr=IOConnectCallStructMethod(port,NativeAdrenoMethodBoFree,&f,sizeof(f),nullptr,nullptr);
            if (!rc) rc=fr;
            if (rc || reply.iova!=m.iova) break;
            ++total;
        }
        if (rc || total%512) break;
    }
    for(auto p:ports) if(p) IOServiceClose(p);
    IOObjectRelease(svc);
    printf("sparse map/free=%u expected=2048 rc=0x%x\n",total,rc);
    return (rc || total!=2048) ? 1 : 0;
}

// A fixed integer workload with no memory or I/O contention. Check the result
// across runs. The absolute score is specific to this build and instruction mix.
// Per-CPU system load, not per-thread attribution. Read only at the two
// measurement boundaries so the probe does not poll during the workload.
using CpuTicks = std::vector<processor_cpu_load_info_data_t>;
static CpuTicks readCpuTicks() {
    natural_t count=0;
    processor_info_array_t data=nullptr;
    mach_msg_type_number_t words=0;
    const mach_port_t h=mach_host_self();
    const auto rc=host_processor_info(h,PROCESSOR_CPU_LOAD_INFO,&count,&data,&words);
    mach_port_deallocate(mach_task_self(),h);
    if (rc!=KERN_SUCCESS || !data) return {};
    auto *ticks=reinterpret_cast<processor_cpu_load_info_t>(data);
    CpuTicks out;
    if (count && count<=words/PROCESSOR_CPU_LOAD_INFO_COUNT) out.assign(ticks,ticks+count);
    vm_deallocate(mach_task_self(),reinterpret_cast<vm_address_t>(data),words*sizeof(*data));
    return out;
}

static void printCpuLoads(const CpuTicks &a, const CpuTicks &b) {
    if (a.empty() || a.size()!=b.size()) { printf(" cpu_busy_pct=unavailable"); return; }
    printf(" cpu_busy_pct=");
    for (size_t i=0;i<a.size();++i) {
        uint64_t total=0, idle=0;
        for (int j=0;j<CPU_STATE_MAX;++j) {
            uint32_t dt=b[i].cpu_ticks[j]-a[i].cpu_ticks[j];
            total+=dt;
            if(j==CPU_STATE_IDLE) idle=dt;
        }
        if (i) putchar('/');
        if (total) printf("%.0f",100.*(total-idle)/total);
        else printf("-");
    }
}

static void cpu(unsigned count, unsigned loops=1) {
    constexpr unsigned rounds = 50000000;
    alignas(64) uint32_t result[8] = {};
    auto dst = result;
    auto before=readCpuTicks();
    double t = ms();
    dispatch_apply(count, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
        uint32_t v = 17 + i;
        for (unsigned j = 0; j < rounds*loops; ++j) {
            v ^= v << 13;
            v ^= v >> 17;
            v ^= v << 5;
        }
        dst[i] = v;
    });
    double elapsed = ms() - t;
    uint32_t sum = 0;
    for (unsigned i=0; i<count; ++i) sum ^= result[i];
    auto after=readCpuTicks();
    printf("cpu threads=%u ms=%.2f Msteps/s=%.1f checksum=%08x loops=%u", count, elapsed,
           rounds * 0.001 * loops * count / elapsed, sum, loops);
    printCpuLoads(before,after);
    putchar('\n');
}

// Sample the executing thread, not other processes. These counts are per
// fixed amount of work, not a time-weighted CPU residency or thread affinity.
struct alignas(128) Placement {
    std::array<unsigned,8> samples{};
    unsigned missed = 0, changes = 0;
    qos_class_t actual = QOS_CLASS_UNSPECIFIED;
    uint32_t checksum = 0;
    double elapsed = 0, finish = 0;
    dispatch_semaphore_t done, ready;
    dispatch_group_t gate;
};

static void *samplePlacement(void *arg) {
    auto &p=*static_cast<Placement *>(arg);
    if (p.gate) {
        dispatch_semaphore_signal(p.ready);
        dispatch_group_wait(p.gate,DISPATCH_TIME_FOREVER);
    }
    p.actual=qos_class_self();
    size_t last=p.samples.size();
    uint32_t v=17;
    const double begin=ms();
    for (unsigned block=0; block<300; ++block) {
        for (unsigned j=0; j<2000000; ++j) {
            v^=v<<13;
            v^=v>>17;
            v^=v<<5;
        }
        size_t index;
        if (pthread_cpu_number_np(&index) || index>=p.samples.size()) {
            ++p.missed;
            continue;
        }
        ++p.samples[index];
        if (last!=p.samples.size() && index!=last) ++p.changes;
        last=index;
    }
    p.finish=ms();
    p.elapsed=p.finish-begin;
    p.checksum=v;
    dispatch_semaphore_signal(p.done);
    return nullptr;
}

static void printPlacement(const Placement &p) {
    for (size_t i=0; i<p.samples.size(); ++i) printf("%s%u",i?"/":"",p.samples[i]);
    printf(" missed=%u changes=%u\n",p.missed,p.changes);
}

static int cpuQos() {
    const struct { qos_class_t qos; const char *name; } jobs[] = {
        {QOS_CLASS_USER_INTERACTIVE,"interactive"}, {QOS_CLASS_USER_INITIATED,"initiated"},
        {QOS_CLASS_DEFAULT,"default"}, {QOS_CLASS_UTILITY,"utility"}, {QOS_CLASS_BACKGROUND,"background"}
    };
    for (const auto &job : jobs) @autoreleasepool {
        Placement p{};
        p.done=dispatch_semaphore_create(0);
        pthread_t thread;
        pthread_attr_t attr;
        if (pthread_attr_init(&attr)) return 2;
        int rc=pthread_attr_set_qos_class_np(&attr,job.qos,0);
        if (!rc) rc=pthread_create(&thread,&attr,samplePlacement,&p);
        pthread_attr_destroy(&attr);
        if (rc) { fprintf(stderr,"pthread QoS error %d\n",rc); return 3; }
        // Do not donate the waiting thread's priority via an early join.
        dispatch_semaphore_wait(p.done,DISPATCH_TIME_FOREVER);
        if (pthread_join(thread,nullptr)) return 4;
        printf("qos=%s requested=%u actual=%u ms=%.2f Msteps/s=%.1f checksum=%08x samples=",
            job.name,unsigned(job.qos),unsigned(p.actual),p.elapsed,600000./p.elapsed,p.checksum);
        printPlacement(p);
        if (p.checksum!=0x6e0b532fu || p.missed || p.elapsed<=0) return 5;
    }
    return 0;
}

// Release all eight pthreads together. Measure through the final work block,
// excluding thread creation, wakeup of the coordinator and thread teardown.
static int cpuQos8() {
    constexpr unsigned count=8;
    const struct { qos_class_t qos; const char *name; } jobs[] = {
        {QOS_CLASS_DEFAULT,"default"}, {QOS_CLASS_USER_INITIATED,"initiated"}
    };
    int status=0;
    for (const auto &job : jobs) @autoreleasepool {
        Placement workers[count]{}, total{};
        pthread_t threads[count];
        pthread_attr_t attr;
        if (pthread_attr_init(&attr)) return 2;
        int rc=pthread_attr_set_qos_class_np(&attr,job.qos,0);
        auto ready=dispatch_semaphore_create(0), done=dispatch_semaphore_create(0);
        auto gate=dispatch_group_create();
        dispatch_group_enter(gate);
        unsigned n=0;
        while (!rc && n<count) {
            auto &p=workers[n];
            p.ready=ready;
            p.gate=gate;
            p.done=done;
            rc=pthread_create(&threads[n],&attr,samplePlacement,&p);
            if (!rc) ++n;
        }
        pthread_attr_destroy(&attr);
        // Drain even a partial launch. Join only once all work is complete
        // so a waiting caller cannot donate priority to a measured worker.
        for (unsigned i=0; i<n; ++i) dispatch_semaphore_wait(ready,DISPATCH_TIME_FOREVER);
        const double start=ms();
        dispatch_group_leave(gate);
        for (unsigned i=0; i<n; ++i) dispatch_semaphore_wait(done,DISPATCH_TIME_FOREVER);
        for (unsigned i=0; i<n; ++i) {
            int err=pthread_join(threads[i],nullptr);
            if (!rc) rc=err;
        }
        if (rc) { fprintf(stderr,"cpu-qos8 %s pthread error %d\n",job.name,rc); return 3; }

        unsigned verified=0;
        double end=start;
        for (unsigned i=0; i<count; ++i) {
            const auto &p=workers[i];
            end=std::max(end,p.finish);
            for (size_t j=0; j<p.samples.size(); ++j) total.samples[j]+=p.samples[j];
            total.missed+=p.missed;
            total.changes+=p.changes;
            if (p.actual==job.qos && p.checksum==0x6e0b532fu && !p.missed && p.elapsed>0) ++verified;
            printf("worker=%u job=%s actual=%u start_ms=%.3f ms=%.2f checksum=%08x samples=",
                i,job.name,unsigned(p.actual),p.finish-p.elapsed-start,p.elapsed,p.checksum);
            printPlacement(p);
        }
        const double elapsed=end-start;
        const bool ok=verified==count && elapsed>0;
        printf("qos8=%s threads=%u requested=%u verified=%u ms=%.2f Msteps/s=%.1f samples=",
            job.name,count,unsigned(job.qos),verified,elapsed,ok ? 600000.*count/elapsed : 0.);
        printPlacement(total);
        if (!ok) status=5;
    }
    return status;
}

// Measure completion-handler API behavior independently of the source compiler.
static int pipelines(id<MTLDevice> gpu) {
    const unsigned jobs = 12;
    NSMutableString *source = [NSMutableString stringWithString:@"#include <metal_stdlib>\nusing namespace metal;\n"];
    for (unsigned i=0; i<jobs; ++i)
        [source appendFormat:@"kernel void baldur%u(device uint *v [[buffer(0)]], uint x [[thread_position_in_grid]]) {v[x] = v[x] * %uu + x;}\n", i,i+1];
    NSError *err=nil;
    id<MTLLibrary> lib=[gpu newLibraryWithSource:source options:nil error:&err];
    if (!lib) {printf("library %.200s\n",err.localizedDescription.UTF8String?:"");return 1;}
    dispatch_group_t group=dispatch_group_create();
    NSObject *lock=[NSObject new];
    __block unsigned completed=0, failed=0, other=0;
    NSThread *caller=NSThread.currentThread;
    double t=ms();
    for (unsigned i=0; i<jobs; ++i) {
        id<MTLFunction> f=[lib newFunctionWithName:[NSString stringWithFormat:@"baldur%u",i]];
        if (!f) return 2;
        dispatch_group_enter(group);
        [gpu newComputePipelineStateWithFunction:f completionHandler:^(id<MTLComputePipelineState> p, NSError *e){
            @synchronized(lock) {
                if (!p || e) ++failed;
                if (NSThread.currentThread!=caller) ++other;
                ++completed;
            }
            dispatch_group_leave(group);
        }];
    }
    double issued=ms()-t;
    if (dispatch_group_wait(group,dispatch_time(DISPATCH_TIME_NOW,15*NSEC_PER_SEC))) return 3;
    printf("pipelines=%u failed=%u off_caller=%u issue_ms=%.2f done_ms=%.2f\n",completed,failed,other,issued,ms()-t);
    return failed || completed!=jobs ? 4 : 0;
}

static bool probe(id<MTLDevice> gpu, bool expand) {
    NSString *include = @"#include \"CIKernelMetalLib.h\"";
    NSString *s = [include stringByAppendingString:
        @"\nusing namespace metal;\nkernel void baldurCI(device float4 *out [[buffer(0)]],"
         " uint i [[thread_position_in_grid]]) { ci::sample_t a=out[i]; out[i]=clamp(a,0.f,1.f); }\n"];
    if (expand) {
        NSString *h = [NSString stringWithContentsOfFile:
            @"/System/Library/Frameworks/CoreImage.framework/Headers/CIKernelMetalLib.h"
            encoding:NSUTF8StringEncoding error:nullptr];
        if (!h) return false;
        s = [s stringByReplacingOccurrencesOfString:include withString:h];
    }
    NSError *e = nil;
    double t = ms();
    id<MTLLibrary> lib = [gpu newLibraryWithSource:s options:nil error:&e];
    double t1 = ms();
    id<MTLFunction> fn = [lib newFunctionWithName:@"baldurCI"];
    id<MTLComputePipelineState> cs = fn ? [gpu newComputePipelineStateWithFunction:fn error:&e] : nil;
    printf("include=%s source=%.2fms pipeline=%.2fms status=%s %.320s\n",
        expand?"expanded":"system", t1-t, ms()-t1, cs?"ok":"failed", e.localizedDescription.UTF8String?:"");
    if (!cs) return false;
    id<MTLCommandQueue> q = [gpu newCommandQueue];
    const unsigned n = 65536;
    id<MTLBuffer> b = [gpu newBufferWithLength:4*n*sizeof(float) options:MTLResourceStorageModeShared];
    if (!q || !b || !b.contents) return false;
    float *v = (float *)b.contents;
    for (unsigned i=0;i<4*n;++i) v[i] = float(int(i%9)-2)*.25f;
    id<MTLCommandBuffer> c = [q commandBuffer];
    id<MTLComputeCommandEncoder> enc = [c computeCommandEncoder];
    [enc setComputePipelineState:cs];
    [enc setBuffer:b offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(n/64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
    [enc endEncoding];
    [c commit];
    [c waitUntilCompleted];
    unsigned mismatches = 0;
    for (unsigned i=0;i<4*n;++i)
        mismatches += v[i] != std::clamp(float(int(i%9)-2)*.25f,0.f,1.f);
    printf("float_values=%u mismatches=%u command=%ld\n",4*n,mismatches,long(c.status));
    return !mismatches && c.status == MTLCommandBufferStatusCompleted;
}


// Display rates come from the framebuffer and DP worker, never from this
// window's own refresh callback. The text path works over SSH without AppKit.
static NSDictionary *readCounters(const char *name, bool keepBusy) {
    char text[2048] = {};
    size_t n = sizeof(text);
    if (sysctlbyname(name,text,&n,nullptr,0)) return keepBusy && errno==EBUSY ? @{} : nil;
    if (!n || n>sizeof(text) || text[n-1]) return nil;
    NSMutableDictionary *d = [NSMutableDictionary dictionary];
    for (NSString *field in [[NSString stringWithUTF8String:text] componentsSeparatedByString:@" "]) {
        NSArray *pair = [field componentsSeparatedByString:@"="];
        if (pair.count==2) d[pair[0]] = pair[1];
    }
    return d;
}

static NSDictionary *readPerf() {
    NSDictionary *d=readCounters("hw.baldur_dvfs");
    return [d[@"ready"] intValue]==1 && d[@"display_us"] && d[@"panel_swaps"] && d[@"dp_latches"] ? d : nil;
}

static NSString *perfText(NSDictionary *prev, NSDictionary *now) {
    auto delta = [&](NSString *key) { return [now[key] doubleValue]-[prev[key] doubleValue]; };
    double dt=delta(@"display_us")*1e-6;
    if (!prev || !now || dt<=0) return @"Waiting for display counters";
    double elapsed=delta(@"elapsed_us");
    const bool fresh=elapsed>0 && [now[@"gpu_age_us"] doubleValue]<500000;
    NSString *busy = fresh ? [NSString stringWithFormat:@"%.1f%%",100.*delta(@"busy_us")/elapsed] : @"--";
    NSString *vote = fresh ? now[@"gpu_vote_mhz"] : @"--";
    NSString *q = fresh ? now[@"depth"] : @"--";
    auto share = [&](NSString *key) -> NSString * {
        const double us = delta(key);
        if (!fresh || !now[key] || !prev[key] || us < 0 || us > elapsed + 1.) return @"--";
        return [NSString stringWithFormat:@"%.1f%%",100.*us/elapsed];
    };
    auto thermal = [&](NSString *temperature, NSString *tier) -> NSString * {
        if (!fresh || !now[temperature] || !now[tier] ||
            [now[temperature] intValue]==-1000 || (unsigned)[now[tier] intValue]>3) return @"--";
        return [NSString stringWithFormat:@"%.1f°C T%@",[now[temperature] doubleValue]/10.,now[tier]];
    };
    const bool cpuFresh = now[@"cpu_age_us"] && [now[@"cpu_age_us"] doubleValue]>=0 &&
        [now[@"cpu_age_us"] doubleValue]<500000;
    NSString *source = fresh ? now[@"gpu_src"] : nil;
    NSString *sensor = [source isEqual:@"gpuss"] ? @"GPUSS" :
        [source isEqual:@"cpu"] && cpuFresh ? @"CPU proxy" : @"--";
    NSString *gpuThermal = [sensor isEqual:@"--"] ? @"--" : thermal(@"gpu_dC",@"gpu_tier");
    auto cpu = [&](unsigned domain) -> NSString * {
        auto change = [&](NSString *key) -> double {
            NSArray *a=[prev[key] componentsSeparatedByString:@"/"], *b=[now[key] componentsSeparatedByString:@"/"];
            return a.count==2 && b.count==2 ? [b[domain] doubleValue]-[a[domain] doubleValue] : 0;
        };
        const double read=change(@"cpu_read_us"), age=[now[@"cpu_age_us"] doubleValue];
        return read>0 && age>=0 && age<500000 ?
            [NSString stringWithFormat:@"%.0f",change(@"cpu_mhz_us")/read] : @"--";
    };
    const ScanRates rates = scanRates(displayCounts(prev),displayCounts(now));
    NSString *scan = rates.valid ?
        [NSString stringWithFormat:@"DSI scan L/R %.1f / %.1f Hz\n",rates.left,rates.right] :
        @"DSI scan L/R --\n";
    return [NSString stringWithFormat:
        @"%@Panel swaps/s %5.1f    DP latches/s %5.1f\n"
         "GPU busy %@    vote %@ MHz    Q %@\n"
         "CPU avg 6C %@ / 2P %@ MHz\n"
         "CPU hot %@    tier time %@\n"
         "GPU %@ %@    cap %@ MHz\n"
         "GPU tier time %@    demand > cap %@\n"
         "DP under +%.0f    GPU head ≥48 ms +%.0f",
        scan,delta(@"panel_swaps")/dt,delta(@"dp_latches")/dt,busy,vote,q,cpu(0),cpu(1),
        cpuFresh ? thermal(@"cpu_dC",@"cpu_tier") : @"--",share(@"cpu_limit_us"),
        sensor,gpuThermal,(fresh && now[@"gpu_cap_mhz"]) ? now[@"gpu_cap_mhz"] : @"--",
        share(@"gpu_limit_us"),share(@"gpu_clip_us"),
        delta(@"dp_under"),delta(@"head48")];
}

// Observe existing governor samples without making additional firmware calls.
// display_us is the read time, stamp_us the GPU sample, cpu_tsens_us the CPU
// sample. Keep repeats. Missing keys are blank on older kernels. A zero CPU
// timestamp means no matching snapshot. Pairs are TSENS1 (six cores) / TSENS3 (Prime).
// A channel is local and zero-based. Check its bit in the decimal cpu_valid
// mask. Preserve -1 (no channel) and raw tenths of a degree C, including -1000.
// With --live, also sample the existing DSI and GPU IRQ snapshots. The GPU,
// display and IRQ reads are not atomic together. Capture time is for log
// alignment only. Use the individual hardware timestamps for rate estimates.
static int traceThermal(unsigned seconds, bool live) {
    if (!readPerf()) return 2;
    NSArray<NSString *> *baseKeys=@[@"display_us",@"stamp_us",@"cpu_age_us",@"cpu_dC",@"cpu_tier",
        @"cpu_req_mhz",@"cpu_get_mhz",@"cpu_limit_us",@"gpu_src",@"gpu_dC",@"gpu_tier",
        @"gpu_vote_mhz",@"gpu_cap_mhz",@"gpu_clip_us",@"gpu_limit_us",@"gpu_demand_mhz",@"elapsed_us"];
    NSArray<NSString *> *keys=[baseKeys arrayByAddingObjectsFromArray:
        @[@"cpu_tsens_us",@"cpu_hot_dC",@"cpu_hot_ch",@"cpu_valid"]];
    // The optional probe publishes separately at 100 ms. Its timestamp,
    // not the polling rate or the preceding DVFS sample, identifies repeats.
    NSArray<NSString *> *gpuss=@[@"mode",@"sample_us",@"age_us",@"hot_dC",@"channel",@"valid",@"full"];
    NSArray<NSString *> *queue=@[@"busy_us",@"gpu_age_us",@"samples",@"issued",@"retired",
                                @"depth",@"backlog",@"head16",@"head48",@"panel_swaps",
                                @"dp_latches",@"dp_under",@"bw_vote_kBps"];
    if (live) queue=[queue arrayByAddingObjectsFromArray:
        @[@"dsi_us",@"dsi_epoch",@"dsi_frames",@"vote_errors"]];
    NSArray<NSString *> *irq=live ? @[@"mode",@"calls",@"fences",@"empty",@"poll",@"wait",
        @"fallbacks",@"switches",@"switch_pending",@"switch_depth"] : nil;
    printf("wall_ms,%s",[keys componentsJoinedByString:@","].UTF8String);
    for (NSString *k in gpuss) printf(",gpuss_%s",k.UTF8String);
    for (NSString *k in queue) printf(",%s",k.UTF8String);
    for (NSString *k in irq) printf(",irq_%s",k.UTF8String);
    if (live) printf(",capture_unix_us");
    putchar('\n');
    if (ferror(stdout)) return 1;
    const double start=ms(), stop=start + seconds*1000.;
    for (double next=start; next<stop; next+=20.) @autoreleasepool {
        const double wait=next-ms();
        if (wait>0.) [NSThread sleepForTimeInterval:wait/1000.];
        if (ms()>=stop) break;
        NSDictionary *d=readPerf();
        if (!d) return 2;
        for (NSString *key in baseKeys) if (!d[key]) return 2;
        printf("%.3f",ms()-start);
        for (NSString *key in keys) {
            NSString *value=d[key] ?: @"";
            printf(",%s",value.UTF8String);
        }
        NSDictionary *g=readCounters("hw.baldur_gpuss");
        for (NSString *k in gpuss) printf(",%s",[(g[k] ?: @"") UTF8String]);
        for (NSString *k in queue) printf(",%s",[(d[k] ?: @"") UTF8String]);
        if (live) {
            NSDictionary *q=readCounters("hw.baldur_gpu_irq");
            for (NSString *k in irq) printf(",%s",[(q[k] ?: @"") UTF8String]);
            printf(",%llu",static_cast<unsigned long long>(clock_gettime_nsec_np(CLOCK_REALTIME)/1000));
        }
        putchar('\n');
        const double lag=ms()-next;
        if (lag>=20.) next+=floor(lag/20.)*20.;
    }
    return ferror(stdout) ? 1 : 0;
}

static int monitor(bool show, unsigned seconds) {
    NSDictionary *prev=readPerf();
    if (!prev) { fputs("hw.baldur_dvfs unavailable or not ready (requires R61)\n",stderr); return 2; }
    NSDictionary *prevFence=readCounters("hw.baldur_gpu_irq");
    NSDictionary *prevPool=readPool();
    const bool showPool=prevPool!=nil;
    BaldurRotationStats rotation(false);
    NSPanel *hud=nil;
    NSTextField *label=nil;
    if (show) {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSScreen *screen=NSScreen.mainScreen;
        if (!screen) return 2;
        const NSRect f=screen.visibleFrame;
        const CGFloat height=(prevFence ? 235 : 213) + (showPool ? 22 : 0);
        hud=[[NSPanel alloc] initWithContentRect:NSMakeRect(NSMaxX(f)-436,NSMaxY(f)-height-16,420,height)
            styleMask:NSWindowStyleMaskBorderless|NSWindowStyleMaskNonactivatingPanel
            backing:NSBackingStoreBuffered defer:NO];
        hud.releasedWhenClosed=NO;
        hud.ignoresMouseEvents=YES;
        hud.hidesOnDeactivate=NO;
        hud.hasShadow=NO;
        hud.backgroundColor=[NSColor colorWithSRGBRed:.04 green:.10 blue:.14 alpha:1.];
        // Stay above the floating window used by the motion benchmark.
        hud.level=NSFloatingWindowLevel+1;
        hud.collectionBehavior=NSWindowCollectionBehaviorCanJoinAllSpaces|NSWindowCollectionBehaviorFullScreenAuxiliary;
        label=[NSTextField wrappingLabelWithString:@"Y700    Sampling…"];
        label.frame=NSMakeRect(14,8,392,height-16);
        label.font=[NSFont monospacedSystemFontOfSize:14 weight:NSFontWeightMedium];
        label.textColor=NSColor.whiteColor;
        [hud.contentView addSubview:label];
        [hud orderFrontRegardless];
    }
    auto prevCores=show ? CpuTicks{} : readCpuTicks();
    for (unsigned i=0;i<seconds;++i) @autoreleasepool {
        if (show) [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.]];
        else [NSThread sleepForTimeInterval:1.];
        NSDictionary *now=readPerf();
        if (!now) { [hud close]; return 3; }
        NSString *info=perfText(prev,now);
        unsigned mean = 0, p95 = 0;
        bool high = false;
        NSString *line = rotation.read(mean, p95, high)
            ? [NSString stringWithFormat:@"Rotate avg/p95 %.2f/%.2f ms  QoS %@",
               mean/1000.,p95/1000.,high ? @"UI" : @"other"]
            : @"Rotate avg/p95 --";
        info=[info stringByAppendingFormat:@"\n%@",line];
        NSDictionary *nowFence=readCounters("hw.baldur_gpu_irq");
        NSString *irq=fenceSummary(prevFence,nowFence,false);
        if (irq) info=[info stringByAppendingFormat:@"\n%@",irq];
        prevFence=nowFence;
        NSString *pool=nil;
        if (showPool || !show) {
            NSDictionary *nowPool=readPool();
            pool=poolSummary(prevPool,nowPool,!show);
            if (show) info=[info stringByAppendingFormat:@"\n%@",pool ?: @"BO pool --"];
            prevPool=nowPool;
        }
        label.stringValue=info;
        if (show) [hud displayIfNeeded];
        printf("%u  %s",i+1,[[info stringByReplacingOccurrencesOfString:@"\n" withString:@"  "] UTF8String]);
        if (!show) {
            if (pool) printf("  pool %s",pool.UTF8String);
            auto cores=readCpuTicks();
            printCpuLoads(prevCores,cores);
            prevCores.swap(cores);
        }
        putchar('\n');
        prev=now;
    }
    [hud close];
    return 0;
}


// Exercise a non-uniform premultiplied BGRA input with a padded row stride.
// Disable colour conversion so a channel permutation has an exact reference.
static int ciPattern(id<MTLDevice> gpu, const char *output) {
    const size_t w=641, h=359, stride=((w*4+63)/64)*64;
    CIContext *ctx=[CIContext contextWithMTLDevice:gpu options:@{kCIContextWorkingColorSpace:NSNull.null}];
    if (!ctx) return 2;
    std::vector<uint8_t> dst(h*stride,0);
    size_t bad=0,alpha=0;
    unsigned maxDiff=0;
    for (int round=0;round<3;++round) @autoreleasepool {
        NSMutableData *source=[NSMutableData dataWithLength:h*stride];
        auto *src=static_cast<uint8_t *>(source.mutableBytes);
        memset(src,0xA5,h*stride);
        for (size_t y=0;y<h;++y) for (size_t x=0;x<w;++x) {
            uint8_t *p=src+y*stride+x*4;
            p[3]=((x/80+y/45+round)%3==0) ? 128 : 255;
            p[0]=(((x+round*173)%w)*255/(w-1))*p[3]/255;
            p[1]=(y*255/(h-1))*p[3]/255;
            p[2]=(((x/32)^(y/32)^round)&1 ? 192 : 36)*p[3]/255;
        }
        CIImage *input=[CIImage imageWithBitmapData:source bytesPerRow:stride size:CGSizeMake(w,h)
            format:kCIFormatBGRA8 colorSpace:nil];
        CIImage *im=[input imageByApplyingFilter:@"CIColorMatrix" withInputParameters:@{
            @"inputRVector":[CIVector vectorWithX:0 Y:0 Z:1 W:0],
            @"inputBVector":[CIVector vectorWithX:1 Y:0 Z:0 W:0]}];
        if (!input || !im) return 2;
        std::fill(dst.begin(),dst.end(),0);
        double start=ms();
        [ctx render:im toBitmap:dst.data() rowBytes:stride bounds:im.extent format:kCIFormatBGRA8 colorSpace:nil];
        double elapsed=ms()-start;
        bad=alpha=0;
        maxDiff=0;
        for (size_t y=0;y<h;++y) for (size_t x=0;x<w;++x) {
            size_t off=y*stride+x*4;
            unsigned diff=0;
            for (int c=0;c<3;++c)
                diff=std::max(diff,unsigned(abs(int(src[off+2-c])-int(dst[off+c]))));
            maxDiff=std::max(maxDiff,diff);
            alpha+=src[off+3]!=dst[off+3];
            bad+=diff>1 || src[off+3]!=dst[off+3];
        }
        printf("CI-pattern round=%d pixels=%zu stride=%zu bad=%zu alpha_bad=%zu max_rgb_diff=%u render_ms=%.2f\n",
               round,w*h,stride,bad,alpha,maxDiff,elapsed);
        if (bad) return 3;
    }
    if (output) {
        NSURL *file=[NSURL fileURLWithPath:[NSString stringWithUTF8String:output]];
        if ([NSFileManager.defaultManager fileExistsAtPath:file.path]) return 4;
        CGColorSpaceRef cs=CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef bitmap=CGBitmapContextCreate(dst.data(),w,h,8,stride,cs,
            (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
        CGColorSpaceRelease(cs);
        if (!bitmap) return 5;
        CGImageRef image=CGBitmapContextCreateImage(bitmap);
        CGContextRelease(bitmap);
        if (!image) return 6;
        NSBitmapImageRep *rep=[[NSBitmapImageRep alloc] initWithCGImage:image];
        CGImageRelease(image);
        NSData *png=[rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (![png writeToURL:file options:NSDataWritingWithoutOverwriting error:nil]) return 7;
    }
    return 0;
}

// Three simultaneously live buffers per batch. Repeated batches give
// the driver a chance to reuse them without assuming a particular policy.
static int poolBatches(id<MTLDevice> gpu) {
    for (unsigned kib : {128u, 256u, 1024u, 4096u}) {
        const NSUInteger bytes = kib*1024u;
        for (unsigned pass=0; pass<4; ++pass) @autoreleasepool {
            NSMutableArray<id<MTLBuffer>> *batch = [NSMutableArray arrayWithCapacity:3];
            NSDictionary *before = readPool();
            uint64_t total=0, peak=0;
            for (int i=0; i<3; ++i) {
                const uint64_t t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                id<MTLBuffer> buf = [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
                const uint64_t elapsed=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-t;
                if (!buf || buf.length<bytes || !buf.contents) return 3;
                total+=elapsed;
                peak=std::max(peak,elapsed);
                [batch addObject:buf];
            }
            NSString *line = poolSummary(before,readPool(),true);
            // Check both ends of every 4 KiB page outside the timed region.
            // Leave different marks to catch stale or aliased storage.
            unsigned bad=0, tag=1+3*pass;
            for (id<MTLBuffer> buf in batch) {
                uint8_t *p = static_cast<uint8_t *>(buf.contents);
                for (NSUInteger off=0; off<bytes; off+=4096) {
                    bad += p[off]!=0 || p[off+4095]!=0;
                    p[off]=p[off+4095]=tag;
                }
                ++tag;
            }
            tag=1+3*pass;
            for (id<MTLBuffer> buf in batch) {
                const uint8_t *p = static_cast<const uint8_t *>(buf.contents);
                for (NSUInteger off=0; off<bytes; off+=4096)
                    bad += p[off]!=tag || p[off+4095]!=tag;
                ++tag;
            }
            printf("pool-batch kib=%u pass=%u buffers=3 alloc_ns=%llu peak_ns=%llu page_errors=%u %s\n",
                kib,pass,(unsigned long long)total,(unsigned long long)peak,bad,
                line ? line.UTF8String : "valid=0");
            if (bad) return 4;
        }
    }
    return 0;
}

// Remote tests need an active local desktop even when ssh itself has no
// WindowServer session. Check the console first, before asking CoreGraphics.
// Do not wake sleeping displays, synthesize activity or change login policy.
enum class TestDesktop { Ready, Unknown, Locked, NoOwner, NoDisplay };
static const char *desktopReason(TestDesktop state) {
    switch (state) {
        case TestDesktop::Ready: return "ready";
        case TestDesktop::Locked: return "locked";
        case TestDesktop::NoOwner: return "no-local-login";
        case TestDesktop::NoDisplay: return "no-awake-display";
        default: return "unavailable";
    }
}
static TestDesktop consoleState(id locked, id users, uid_t uid) {
    if (locked == (__bridge id)kCFBooleanTrue) return TestDesktop::Locked;
    if (locked != (__bridge id)kCFBooleanFalse || ![users isKindOfClass:NSArray.class])
        return TestDesktop::Unknown;
    for (id row in (NSArray *)users) {
        if (![row isKindOfClass:NSDictionary.class]) continue;
        NSDictionary *entry = row;
        if (entry[(__bridge NSString *)kCGSessionOnConsoleKey] != (__bridge id)kCFBooleanTrue ||
            entry[(__bridge NSString *)kCGSessionLoginDoneKey] != (__bridge id)kCFBooleanTrue) continue;
        id owner = entry[(__bridge NSString *)kCGSessionUserIDKey];
        if ([owner isKindOfClass:NSNumber.class] && [owner longLongValue] == uid && uid != 0)
            return TestDesktop::Ready;
    }
    return TestDesktop::NoOwner;
}
static TestDesktop testDesktop() {
    @autoreleasepool {
        io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
        if (!root) return TestDesktop::Unknown;
        id users = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            root, CFSTR("IOConsoleUsers"), kCFAllocatorDefault, 0));
        id locked = CFBridgingRelease(IORegistryEntryCreateCFProperty(
            root, CFSTR("IOConsoleLocked"), kCFAllocatorDefault, 0));
        IOObjectRelease(root);
        const TestDesktop state = consoleState(locked, users, getuid());
        if (state != TestDesktop::Ready) return state;
        CGDirectDisplayID displays[16];
        uint32_t n = 0;
        if (CGGetActiveDisplayList(16, displays, &n) != kCGErrorSuccess) return TestDesktop::Unknown;
        for (uint32_t i = 0; i < n; ++i)
            if (CGDisplayIsOnline(displays[i]) && !CGDisplayIsAsleep(displays[i]))
                return TestDesktop::Ready;
        return TestDesktop::NoDisplay;
    }
}
static int desktopSession(unsigned seconds) {
    auto report = [](TestDesktop s, unsigned holding) {
        printf("session ready=%d state=%s hold_s=%u\n", int(s == TestDesktop::Ready), desktopReason(s), holding);
        return s == TestDesktop::Ready ? 0 : 75;
    };
    TestDesktop state = testDesktop();
    if (state != TestDesktop::Ready || !seconds) return report(state,0);
    // Process-scoped, with an OS timeout in case a subsequent display query stalls.
    IOPMAssertionID ids[2]{};
    const CFStringRef types[] = {kIOPMAssertionTypePreventUserIdleSystemSleep,
                                 kIOPMAssertionTypePreventUserIdleDisplaySleep};
    unsigned count = 0;
    const uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) + seconds * 1000000000ULL;
    int rc = 75;
    for (; count < 2; ++count) {
        const IOReturn kr = IOPMAssertionCreateWithDescription(types[count],CFSTR("Baldur display test"),
            nullptr,nullptr,nullptr,seconds,kIOPMAssertionTimeoutActionTurnOff,&ids[count]);
        if (kr != kIOReturnSuccess) {
            fprintf(stderr,"session ready=0 state=assertion-failed index=%u kr=%#x\n",count,unsigned(kr));
            break;
        }
    }
    if (count == 2) {
        state = testDesktop();
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (now >= deadline) state = TestDesktop::Unknown;
        rc = report(state, state == TestDesktop::Ready ? seconds : 0);
        while (!rc && now < deadline) {
            const auto delay = std::min<uint64_t>(deadline-now, 1000000000);
            timespec t{time_t(delay/1000000000),long(delay%1000000000)};
            while (nanosleep(&t,&t) && errno == EINTR) {}
            state = testDesktop();
            if (state != TestDesktop::Ready) rc = report(state,0);
            now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        }
    }
    while (count) IOPMAssertionRelease(ids[--count]);
    if (!rc) puts("session hold=ended");
    return rc;
}

namespace baldurR151 {
struct ScopedSurface {
    IOSurfaceRef ref = nullptr;
    explicit ScopedSurface(IOSurfaceRef r) : ref(r) {}
    ~ScopedSurface() { if (ref) CFRelease(ref); }
};
static uint32_t deepCfgRef(uint32_t seed, uint32_t tid, unsigned depth, const uint32_t *lut) {
    uint32_t acc = seed ^ (tid * 0x27d4eb2du);
    for (unsigned d = 0; d < depth; ++d) {
        const uint32_t gate = (lut[(acc + d * 17u) & 255u] + tid + d) % 19u;
        if (gate != 0u) {
            const uint32_t v = lut[(acc ^ (d * 13u + tid)) & 255u];
            acc = ((acc * 0x01000193u) ^ v) + d + 1u;
        } else {
            const uint32_t v = lut[((acc >> 3) + d * 29u + (tid & 63u)) & 255u];
            acc = ((acc << 5) | (acc >> 27)) + (v ^ (0x9e3779b9u + d));
            break;
        }
    }
    return acc;
}
static int verifyDeepCfg(id<MTLDevice> gpu, id<MTLCommandQueue> q) {
    constexpr uint32_t nThreads = 16384u, tgSize = 64u;
    std::array<uint32_t, 256> lut{};
    for (uint32_t i = 0; i < 256u; ++i) lut[i] = 0x811c9dc5u ^ (i * 0x01000193u) ^ (i >> 3);
    id<MTLBuffer> inB = [gpu newBufferWithLength:nThreads * 4u options:MTLResourceStorageModeShared];
    id<MTLBuffer> lutB = [gpu newBufferWithBytes:lut.data() length:sizeof(lut) options:MTLResourceStorageModeShared];
    id<MTLBuffer> outB = [gpu newBufferWithLength:nThreads * 4u options:MTLResourceStorageModeShared];
    if (!inB || !lutB || !outB) return 10;
    auto *inP = static_cast<uint32_t *>(inB.contents);
    auto *outP = static_cast<uint32_t *>(outB.contents);
    for (unsigned depth : {36u, 60u}) @autoreleasepool {
        NSMutableString *msl = [NSMutableString stringWithString:
            @"#include <metal_stdlib>\nusing namespace metal;\n"
             "kernel void deep_cfg(device const uint *inB [[buffer(0)]],\n"
             "                     device const uint *lut [[buffer(1)]],\n"
             "                     device uint *outB [[buffer(2)]],\n"
             "                     uint tid [[thread_position_in_grid]],\n"
             "                     uint lid [[thread_index_in_threadgroup]]) {\n"
             "    threadgroup uint sharedWave[64];\n"
             "    uint acc = inB[tid] ^ (tid * 0x27d4eb2du);\n"];
        auto emit = [&](auto &&self, unsigned d) -> void {
            if (d >= depth) return;
            [msl appendFormat:@"if (((lut[(acc + %uu) & 255u] + tid + %uu) %% 19u) != 0u) {\n"
                               "uint v = lut[(acc ^ (%uu + tid)) & 255u];\n"
                               "acc = ((acc * 0x01000193u) ^ v) + %uu;\n",
                              d * 17u, d, d * 13u, d + 1u];
            self(self, d + 1u);
            [msl appendFormat:@"} else {\n"
                               "uint v = lut[((acc >> 3) + %uu + (tid & 63u)) & 255u];\n"
                               "acc = ((acc << 5) | (acc >> 27)) + (v ^ %uu);\n}\n",
                              d * 29u, 0x9e3779b9u + d];
        };
        emit(emit, 0u);
        [msl appendString:@"    sharedWave[lid] = acc;\n"
                           "    threadgroup_barrier(mem_flags::mem_threadgroup);\n"
                           "    outB[tid] = acc ^ sharedWave[(lid + 17u) & 63u];\n}\n"];
        NSError *err = nil;
        id<MTLLibrary> lib = [gpu newLibraryWithSource:msl options:nil error:&err];
        if (!lib) { fprintf(stderr, "verify-cfg depth=%u msl err=%s\n", depth, err.description.UTF8String); return 11; }
        id<MTLComputePipelineState> pso = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"deep_cfg"] error:&err];
        if (!pso) { fprintf(stderr, "verify-cfg depth=%u pso err=%s\n", depth, err.description.UTF8String); return 12; }
        for (uint32_t i = 0; i < nThreads; ++i) { inP[i] = 0x13579bdfu + i * 31u + depth; outP[i] = 0xdeadbeefu; }
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        [enc setComputePipelineState:pso];
        [enc setBuffer:inB offset:0 atIndex:0];
        [enc setBuffer:lutB offset:0 atIndex:1];
        [enc setBuffer:outB offset:0 atIndex:2];
        [enc dispatchThreadgroups:MTLSizeMake(nThreads / tgSize, 1, 1) threadsPerThreadgroup:MTLSizeMake(tgSize, 1, 1)];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 13;
        std::vector<uint32_t> ref(nThreads);
        for (uint32_t i = 0; i < nThreads; ++i) ref[i] = deepCfgRef(inP[i], i, depth, lut.data());
        uint32_t bad = 0;
        for (uint32_t i = 0; i < nThreads; ++i) {
            const uint32_t base = i & ~63u, mate = base + (((i & 63u) + 17u) & 63u);
            if (outP[i] != (ref[i] ^ ref[mate])) ++bad;
        }
        printf("verify-deep-cfg depth=%u threads=%u bad=%u\n", depth, nThreads, bad);
        if (bad) return 14;
    }
    return 0;
}
static int verifyFormats(id<MTLDevice> gpu, id<MTLCommandQueue> q) {
    constexpr unsigned W = 257u, H = 131u, blendDraws = 64u;
    NSString *src = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        vertex float4 tri(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f, 0.f, 1.f);
        }
        fragment float4 unormPaint(float4 pos [[position]]) {
            uint2 p = uint2(pos.xy);
            float r = float((p.x * 3u + 17u) & 255u) / 255.f;
            float g = float((p.y * 5u + 43u) & 255u) / 255.f;
            float b = float(((p.x ^ p.y) * 7u + 99u) & 255u) / 255.f;
            float a = float(((p.x + p.y) & 1u) ? 255u : 180u) / 255.f;
            return float4(r, g, b, a);
        }
        fragment half4 fp16Hdr(float4 pos [[position]]) {
            uint2 p = uint2(pos.xy);
            return half4(half(1.5f) + half(p.x & 7u) * half(0.125f),
                         half(-0.25f) + half(p.y & 3u) * half(0.25f),
                         half(0.125f) * half((p.x ^ p.y) & 7u), half(1.0f));
        }
        fragment half4 fp16Step() {
            return half4(half(1.f / 64.f), half(3.f / 64.f), half(5.f / 64.f), half(2.f / 64.f));
        }
    )msl";
    NSError *err = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:src options:nil error:&err];
    if (!lib) return 20;
    auto checkUnorm = [&](MTLPixelFormat fmt, const char *name, bool bgra) -> int {
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"tri"];
        pd.fragmentFunction = [lib newFunctionWithName:@"unormPaint"];
        pd.colorAttachments[0].pixelFormat = fmt;
        id<MTLRenderPipelineState> pso = [gpu newRenderPipelineStateWithDescriptor:pd error:&err];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [gpu newTextureWithDescriptor:td];
        if (!pso || !tex) return 21;
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 22;
        std::vector<uint8_t> buf(W * H * 4u, 0);
        [tex getBytes:buf.data() bytesPerRow:W * 4u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        unsigned bad = 0;
        for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
            const int r = int((x * 3u + 17u) & 255u), g = int((y * 5u + 43u) & 255u);
            const int b = int(((x ^ y) * 7u + 99u) & 255u), a = ((x + y) & 1u) ? 255 : 180;
            const uint8_t *p = &buf[(y * W + x) * 4u];
            const int c0 = bgra ? b : r, c2 = bgra ? r : b;
            bad += (std::abs(int(p[0]) - c0) > 1) || (std::abs(int(p[1]) - g) > 1) ||
                   (std::abs(int(p[2]) - c2) > 1) || (std::abs(int(p[3]) - a) > 1);
        }
        printf("verify-format fmt=%s size=%ux%u bad=%u\n", name, W, H, bad);
        return bad ? 23 : 0;
    };
    if (int rc = checkUnorm(MTLPixelFormatBGRA8Unorm, "BGRA8Unorm", true)) return rc;
    if (int rc = checkUnorm(MTLPixelFormatRGBA8Unorm, "RGBA8Unorm", false)) return rc;
    MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
    hd.storageMode = MTLStorageModeShared;
    hd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> htex = [gpu newTextureWithDescriptor:hd];
    MTLRenderPipelineDescriptor *hpd = [MTLRenderPipelineDescriptor new];
    hpd.vertexFunction = [lib newFunctionWithName:@"tri"];
    hpd.fragmentFunction = [lib newFunctionWithName:@"fp16Hdr"];
    hpd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> hpso = [gpu newRenderPipelineStateWithDescriptor:hpd error:&err];
    hpd.fragmentFunction = [lib newFunctionWithName:@"fp16Step"];
    hpd.colorAttachments[0].blendingEnabled = YES;
    hpd.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
    hpd.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    hpd.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
    hpd.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
    id<MTLRenderPipelineState> bpso = [gpu newRenderPipelineStateWithDescriptor:hpd error:&err];
    if (!htex || !hpso || !bpso) return 24;
    std::vector<__fp16> hbuf(W * H * 4u);
    for (int mode = 0; mode < 2; ++mode) {
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = htex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        [enc setRenderPipelineState:mode ? bpso : hpso];
        for (unsigned d = 0; d < (mode ? blendDraws : 1u); ++d)
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 25;
        [htex getBytes:hbuf.data() bytesPerRow:W * 8u fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
        unsigned bad = 0;
        for (unsigned y = 0; y < H; ++y) for (unsigned x = 0; x < W; ++x) {
            const __fp16 *p = &hbuf[(y * W + x) * 4u];
            const float want[4] = {
                mode ? 1.f : (1.5f + float(x & 7u) * 0.125f),
                mode ? 3.f : (-0.25f + float(y & 3u) * 0.25f),
                mode ? 5.f : (0.125f * float((x ^ y) & 7u)),
                mode ? 2.f : 1.f,
            };
            for (int c = 0; c < 4; ++c) bad += !std::isfinite(float(p[c])) || float(p[c]) != want[c];
        }
        printf("verify-format fmt=%s size=%ux%u bad=%u\n", mode ? "RGBA16Float-blend64" : "RGBA16Float-hdr", W, H, bad);
        if (bad) return 26;
    }
    return 0;
}
static int verifyIOSurfaceCoherence(id<MTLDevice> gpu, id<MTLCommandQueue> q) {
    NSString *src = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        vertex float4 tri(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f, 0.f, 1.f);
        }
        fragment float4 bgraSurf(float4 pos [[position]], constant uint &r [[buffer(0)]]) {
            uint2 p = uint2(pos.xy);
            return float4(float(((p.x >> 2) ^ r) & 255u) / 255.f, float((p.y + r * 5u) & 255u) / 255.f,
                          float((p.x + r * 11u) & 255u) / 255.f, 1.f);
        }
        fragment half4 rghaSurf(float4 pos [[position]], constant uint &r [[buffer(0)]]) {
            uint2 p = uint2(pos.xy);
            return half4(half(0.25f) * half((p.x + r) & 7u), half(0.5f) * half((p.y + r) & 3u),
                         half(1.25f), half(1.0f));
        }
    )msl";
    NSError *err = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:src options:nil error:&err];
    if (!lib) return 30;
    for (int halfFmt = 0; halfFmt < 2; ++halfFmt) @autoreleasepool {
        const uint32_t W = 320u, H = 128u, bpe = halfFmt ? 8u : 4u;
        const uint32_t bpr = W * bpe + 256u;
        const uint32_t fourcc = halfFmt ? 0x52476841u : 0x42475241u;
        const MTLPixelFormat fmt = halfFmt ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        ScopedSurface surf(IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (__bridge NSString *)kIOSurfaceWidth: @(W),
            (__bridge NSString *)kIOSurfaceHeight: @(H),
            (__bridge NSString *)kIOSurfaceBytesPerElement: @(bpe),
            (__bridge NSString *)kIOSurfaceBytesPerRow: @(bpr),
            (__bridge NSString *)kIOSurfaceAllocSize: @(bpr * H),
            (__bridge NSString *)kIOSurfacePixelFormat: @(fourcc),
        }));
        if (!surf.ref) return 31;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:W height:H mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> iosTex = [gpu newTextureWithDescriptor:td iosurface:surf.ref plane:0];
        MTLTextureDescriptor *pd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:W height:H / 2u mipmapped:NO];
        pd.storageMode = MTLStorageModePrivate;
        pd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> privTex = [gpu newTextureWithDescriptor:pd];
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        rpd.vertexFunction = [lib newFunctionWithName:@"tri"];
        rpd.fragmentFunction = [lib newFunctionWithName:halfFmt ? @"rghaSurf" : @"bgraSurf"];
        rpd.colorAttachments[0].pixelFormat = fmt;
        id<MTLRenderPipelineState> pso = [gpu newRenderPipelineStateWithDescriptor:rpd error:&err];
        if (!iosTex || !privTex || !pso) return 32;
        unsigned bad = 0, padBad = 0;
        for (uint32_t r = 0; r < 8u; ++r) {
            const uint8_t guard = uint8_t(0xa5u ^ (r * 17u));
            IOSurfaceLock(surf.ref, 0, nullptr);
            memset(IOSurfaceGetBaseAddress(surf.ref), guard, IOSurfaceGetAllocSize(surf.ref));
            IOSurfaceUnlock(surf.ref, 0, nullptr);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            auto drawHalf = [&](id<MTLTexture> dst, uint32_t h, uint32_t tag) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = dst;
                rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc setRenderPipelineState:pso];
                [enc setScissorRect:MTLScissorRect{0, 0, W, h}];
                [enc setFragmentBytes:&tag length:sizeof(tag) atIndex:0];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc endEncoding];
            };
            drawHalf(iosTex, H / 2u, r);
            drawHalf(privTex, H / 2u, r + 33u);
            id<MTLBlitCommandEncoder> benc = [cb blitCommandEncoder];
            [benc copyFromTexture:privTex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(W, H / 2u, 1) toTexture:iosTex destinationSlice:0
                 destinationLevel:0 destinationOrigin:MTLOriginMake(0, H / 2u, 0)];
            [benc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 33;
            IOSurfaceLock(surf.ref, kIOSurfaceLockReadOnly, nullptr);
            const auto *base = static_cast<const uint8_t *>(IOSurfaceGetBaseAddress(surf.ref));
            const size_t realBpr = IOSurfaceGetBytesPerRow(surf.ref);
            for (uint32_t y = 0; y < H; ++y) {
                const uint8_t *row = base + y * realBpr;
                const uint32_t tag = (y < H / 2u) ? r : (r + 33u);
                const uint32_t ly = (y < H / 2u) ? y : (y - H / 2u);
                for (uint32_t x = 0; x < W; ++x) {
                    if (!halfFmt) {
                        const uint32_t want = 0xff000000u | ((((x >> 2) ^ tag) & 255u) << 16) |
                                              (((ly + tag * 5u) & 255u) << 8) | ((x + tag * 11u) & 255u);
                        uint32_t got = 0;
                        memcpy(&got, row + x * 4u, 4u);
                        bad += got != want;
                    } else {
                        __fp16 px[4];
                        memcpy(px, row + x * 8u, 8u);
                        bad += float(px[0]) != 0.25f * float((x + tag) & 7u) ||
                               float(px[1]) != 0.5f * float((ly + tag) & 3u) ||
                               float(px[2]) != 1.25f || float(px[3]) != 1.0f;
                    }
                }
                for (size_t pad = W * bpe; pad < realBpr; ++pad) padBad += row[pad] != guard;
            }
            IOSurfaceUnlock(surf.ref, kIOSurfaceLockReadOnly, nullptr);
        }
        printf("verify-iosurface fourcc=%s rounds=8 pixel_bad=%u pad_bad=%u\n",
               halfFmt ? "RGhA" : "BGRA", bad, padBad);
        if (bad || padBad) return 34;
    }
    return 0;
}
static int runBenchAndPacing(id<MTLDevice> gpu, id<MTLCommandQueue> q, bool benchMode,
                             unsigned frames, unsigned paceHz, unsigned seconds, bool jsonOut) {
    NSString *src = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void fp32_fma(device float4 *io [[buffer(0)]], constant float4 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) {
            float4 a = io[i], b = k, c = a + b, d = a - b;
            for (uint n = 0; n < 256u; ++n) {
                a = fma(a, b, c); d = fma(d, b, a); c = fma(c, b, d); a = fma(a, b, d);
            }
            io[i] = a + c + d;
        }
        kernel void fp16_fma(device half4 *io [[buffer(0)]], constant half4 &k [[buffer(1)]], uint i [[thread_position_in_grid]]) {
            half4 a = io[i], b = k, c = a + b, d = a - b;
            for (uint n = 0; n < 256u; ++n) {
                a = fma(a, b, c); d = fma(d, b, a); c = fma(c, b, d); a = fma(a, b, d);
            }
            io[i] = a + c + d;
        }
        kernel void stream_copy(device const uint4 *src [[buffer(0)]], device uint4 *dst [[buffer(1)]], uint i [[thread_position_in_grid]]) {
            dst[i] = src[i] ^ uint4(0x55aa55aau);
        }
        vertex float4 tri(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f, 0.f, 1.f);
        }
        fragment half4 layerMix(float4 pos [[position]], constant uint &f [[buffer(0)]]) {
            uint2 p = uint2(pos.xy);
            return half4(half(((p.x + f * 7u) & 255u) / 255.f), half(((p.y + f * 3u) & 255u) / 255.f), half(0.625f), half(1.f));
        }
        fragment float4 resolveOut(float4 pos [[position]], texture2d<half> src [[texture(0)]]) {
            constexpr sampler s(coord::pixel, address::clamp_to_edge, filter::nearest);
            return float4(src.sample(s, pos.xy));
        }
    )msl";
    NSError *err = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:src options:nil error:&err];
    if (!lib) return 40;
    double fp32Gflops = 0., fp16Gflops = 0., bwGBs = 0.;
    if (benchMode) {
        constexpr uint32_t elems = 262144u;
        id<MTLComputePipelineState> p32 = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fp32_fma"] error:&err];
        id<MTLComputePipelineState> p16 = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fp16_fma"] error:&err];
        id<MTLComputePipelineState> pBw = [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"stream_copy"] error:&err];
        constexpr size_t bwBytes = 16u * 1024u * 1024u;
        id<MTLBuffer> bA = [gpu newBufferWithLength:bwBytes options:MTLResourceStorageModeShared];
        id<MTLBuffer> bB = [gpu newBufferWithLength:bwBytes options:MTLResourceStorageModeShared];
        if (!p32 || !p16 || !pBw || !bA || !bB) return 41;
        const double stageMs = std::max(250., seconds * 500.);
        auto runAlu = [&](id<MTLComputePipelineState> pso, bool halfMode) -> double {
            const float kf[4] = {0.5f, 0.25f, 0.125f, 0.5f};
            const __fp16 kh[4] = {0.5f, 0.25f, 0.125f, 0.5f};
            memset(bA.contents, 0, elems * (halfMode ? 8u : 16u));
            unsigned iters = 0;
            const double t0 = ms();
            while (ms() - t0 < stageMs || iters < 4u) @autoreleasepool {
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                [enc setComputePipelineState:pso];
                [enc setBuffer:bA offset:0 atIndex:0];
                if (halfMode) [enc setBytes:kh length:sizeof(kh) atIndex:1];
                else [enc setBytes:kf length:sizeof(kf) atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(elems / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return -1.;
                ++iters;
            }
            const double dt = (ms() - t0) * 1e-3;
            const double ops = double(iters) * double(elems) * 4. * 256. * 8.;
            return dt > 0. ? (ops * 1e-9 / dt) : 0.;
        };
        fp32Gflops = runAlu(p32, false);
        fp16Gflops = runAlu(p16, true);
        if (fp32Gflops < 0. || fp16Gflops < 0.) return 42;
        auto *srcW = static_cast<uint32_t *>(bA.contents), *dstW = static_cast<uint32_t *>(bB.contents);
        for (size_t i = 0; i < bwBytes / 4u; ++i) { srcW[i] = uint32_t(0x9e3779b9u ^ i); dstW[i] = 0; }
        unsigned bwIters = 0;
        const double t0 = ms();
        while (ms() - t0 < stageMs || bwIters < 4u) @autoreleasepool {
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            [enc setComputePipelineState:pBw];
            [enc setBuffer:bA offset:0 atIndex:0];
            [enc setBuffer:bB offset:0 atIndex:1];
            [enc dispatchThreadgroups:MTLSizeMake((bwBytes / 16u) / 64u, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 43;
            ++bwIters;
        }
        const double bwSec = (ms() - t0) * 1e-3;
        if (dstW[0] != (srcW[0] ^ 0x55aa55aau) || dstW[bwBytes / 4u - 1u] != (srcW[bwBytes / 4u - 1u] ^ 0x55aa55aau)) return 44;
        bwGBs = (double(bwIters) * double(bwBytes) * 2. * 1e-9) / std::max(bwSec, 1e-6);
        printf("bench-alu fp32_gflops=%.2f fp16_gflops=%.2f mem_bw_gbs=%.2f\n", fp32Gflops, fp16Gflops, bwGBs);
    }
    const unsigned W = benchMode ? 3840u : 1280u, H = benchMode ? 2160u : 720u;
    MTLTextureDescriptor *hd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:W height:H mipmapped:NO];
    hd.storageMode = MTLStorageModePrivate;
    hd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> htex = [gpu newTextureWithDescriptor:hd];
    ScopedSurface surf(IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(W), (__bridge NSString *)kIOSurfaceHeight: @(H),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4), (__bridge NSString *)kIOSurfaceBytesPerRow: @(W * 4u),
        (__bridge NSString *)kIOSurfaceAllocSize: @(W * H * 4u), (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u),
    }));
    if (!htex || !surf.ref) return 45;
    MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
    od.storageMode = MTLStorageModeShared;
    od.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> outTex = [gpu newTextureWithDescriptor:od iosurface:surf.ref plane:0];
    MTLRenderPipelineDescriptor *pd1 = [MTLRenderPipelineDescriptor new];
    pd1.vertexFunction = [lib newFunctionWithName:@"tri"];
    pd1.fragmentFunction = [lib newFunctionWithName:@"layerMix"];
    pd1.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> pso1 = [gpu newRenderPipelineStateWithDescriptor:pd1 error:&err];
    MTLRenderPipelineDescriptor *pd2 = [MTLRenderPipelineDescriptor new];
    pd2.vertexFunction = [lib newFunctionWithName:@"tri"];
    pd2.fragmentFunction = [lib newFunctionWithName:@"resolveOut"];
    pd2.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pso2 = [gpu newRenderPipelineStateWithDescriptor:pd2 error:&err];
    if (!outTex || !pso1 || !pso2) return 46;
    const unsigned warmup = 8u;
    NSDictionary *perfBefore = readPerf(), *poolBefore = readPool();
    std::vector<double> frameMs;
    frameMs.reserve(frames);
    const uint64_t periodNs = paceHz ? (1000000000ULL / paceHz) : 0ULL;
    uint64_t nextDue = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned f = 0; f < warmup + frames; ++f) @autoreleasepool {
        if (periodNs) {
            nextDue += periodNs;
            const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (nextDue > now) {
                const uint64_t waitNs = nextDue - now;
                timespec ts{time_t(waitNs / 1000000000ULL), long(waitNs % 1000000000ULL)};
                nanosleep(&ts, nullptr);
            } else nextDue = now;
        }
        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp1.colorAttachments[0].texture = htex;
        rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e1 = [cb renderCommandEncoderWithDescriptor:rp1];
        [e1 setRenderPipelineState:pso1];
        [e1 setFragmentBytes:&f length:sizeof(f) atIndex:0];
        [e1 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e1 endEncoding];
        MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
        rp2.colorAttachments[0].texture = outTex;
        rp2.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e2 = [cb renderCommandEncoderWithDescriptor:rp2];
        [e2 setRenderPipelineState:pso2];
        [e2 setFragmentTexture:htex atIndex:0];
        [e2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e2 endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) return 47;
        if (f >= warmup) frameMs.push_back((t1 - t0) * 1e-6);
    }
    NSDictionary *perfAfter = readPerf(), *poolAfter = readPool();
    IOSurfaceLock(surf.ref, kIOSurfaceLockReadOnly, nullptr);
    const auto *px = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(surf.ref));
    const uint32_t lastF = warmup + frames - 1u;
    const uint32_t want0 = 0xff000000u | (((lastF * 7u) & 255u) << 16) | (((lastF * 3u) & 255u) << 8) | 159u;
    const bool witnessOk = ((px[0] >> 24) == 0xffu) && (std::abs(int((px[0] >> 16) & 255u) - int((want0 >> 16) & 255u)) <= 2) &&
                           (std::abs(int((px[0] >> 8) & 255u) - int((want0 >> 8) & 255u)) <= 2);
    IOSurfaceUnlock(surf.ref, kIOSurfaceLockReadOnly, nullptr);
    if (!witnessOk) return 48;
    std::sort(frameMs.begin(), frameMs.end());
    const size_t n = frameMs.size();
    double sum = 0.;
    size_t miss120 = 0, miss60 = 0;
    for (double v : frameMs) { sum += v; miss120 += v > 8.333; miss60 += v > 16.667; }
    const double p50 = frameMs[(50 * n - 1) / 100], p95 = frameMs[(95 * n - 1) / 100];
    const double p99 = frameMs[(99 * n - 1) / 100], hi = frameMs.back();
    const double fps = sum > 0. ? (1000. * double(n) / sum) : 0.;
    const long long underDelta = (perfBefore && perfAfter) ?
        (counterValue(perfAfter[@"dp_under"]) - counterValue(perfBefore[@"dp_under"])) : 0;
    NSString *poolTxt = poolSummary(poolBefore, poolAfter, true);
    printf("%s size=%ux%u frames=%zu gpu_fps=%.2f p50_ms=%.3f p95_ms=%.3f p99_ms=%.3f max_ms=%.3f"
           " miss_8.33ms=%zu miss_16.67ms=%zu dp_under_delta=%lld pool=%s\n",
           benchMode ? "bench-compositor" : "verify-pacing", W, H, n, fps, p50, p95, p99, hi,
           miss120, miss60, underDelta, poolTxt ? [poolTxt stringByReplacingOccurrencesOfString:@" " withString:@","].UTF8String : "na");
    if (jsonOut) {
        printf("{\"mode\":\"%s\",\"gpu\":\"%s\",\"fp32_gflops\":%.2f,\"fp16_gflops\":%.2f,\"mem_bw_gbs\":%.2f,"
               "\"frames\":%zu,\"gpu_fps\":%.2f,\"p50_ms\":%.3f,\"p95_ms\":%.3f,\"p99_ms\":%.3f,"
               "\"max_ms\":%.3f,\"miss_8_33ms\":%zu,\"miss_16_67ms\":%zu,\"dp_under_delta\":%lld}\n",
               benchMode ? "bench" : "verify", gpu.name.UTF8String, fp32Gflops, fp16Gflops, bwGBs,
               n, fps, p50, p95, p99, hi, miss120, miss60, underDelta);
    }
    return underDelta > 0 ? 49 : 0;
}
static int runVerifyOrBench(id<MTLDevice> gpu, int argc, char **argv) {
    const bool benchMode = !strcmp(argv[1], "bench");
    unsigned frames = benchMode ? 60u : 120u, paceHz = 0u, seconds = 2u;
    bool jsonOut = false;
    for (int i = 2; i < argc; ++i) {
        if (!strcmp(argv[i], "--json")) jsonOut = true;
        else if (!strncmp(argv[i], "--frames=", 9)) {
            char *e = nullptr; long v = strtol(argv[i] + 9, &e, 10);
            if (!e || *e || v < 4 || v > 10000) return 2;
            frames = unsigned(v);
        } else if (!strncmp(argv[i], "--pace=", 7)) {
            char *e = nullptr; long v = strtol(argv[i] + 7, &e, 10);
            if (!e || *e || v < 1 || v > 1000) return 2;
            paceHz = unsigned(v);
        } else if (!strncmp(argv[i], "--seconds=", 10)) {
            char *e = nullptr; long v = strtol(argv[i] + 10, &e, 10);
            if (!e || *e || v < 1 || v > 120) return 2;
            seconds = unsigned(v);
        } else return 2;
    }
    id<MTLCommandQueue> q = [gpu newCommandQueue];
    if (!q) return 2;
    if (!benchMode) {
        if (int rc = verifyFormats(gpu, q)) return rc;
        if (int rc = verifyDeepCfg(gpu, q)) return rc;
        if (int rc = verifyIOSurfaceCoherence(gpu, q)) return rc;
    }
    if (int rc = runBenchAndPacing(gpu, q, benchMode, frames, paceHz, seconds, jsonOut)) return rc;
    puts(benchMode ? "PASS baldur-metal-check bench" : "PASS baldur-metal-check verify");
    return 0;
}
} // namespace baldurR151

int main(int argc, char **argv) { @autoreleasepool {
    // A trace is often piped over SSH. Flush at each complete row instead
    // of writing a separate packet-sized fragment for every scalar.
    const bool trace=argc>1 && !strcmp(argv[1],"thermal-trace");
    if (trace) {
        if (setvbuf(stdout,nullptr,_IOLBF,4096)) return 1;
    } else setbuf(stdout,nullptr);
    if (argc>1 && !strcmp(argv[1],"session")) {
        if (argc==2) return desktopSession(0);
        if (argc!=3 || strncmp(argv[2],"--hold=",7)) return 2;
        const char *s=argv[2]+7;
        if (!*s || s[strspn(s,"0123456789")]) return 2;
        const long seconds=strtol(s,nullptr,10);
        if (seconds<1 || seconds>3600) return 2;
        return desktopSession(unsigned(seconds));
    }
    if (argc>1) {
        if (!strcmp(argv[1],"hud") || !strcmp(argv[1],"metrics") || trace) {
            char *end=nullptr;
            const long seconds=argc>2 ? strtol(argv[2],&end,10) : 30;
            const bool live=trace && argc==4 && !strcmp(argv[3],"--live");
            if ((argc>3 && !live) || (end && *end) || seconds<1 || seconds>3600) return 2;
            if (trace) return traceThermal(unsigned(seconds),live);
            return monitor(!strcmp(argv[1],"hud"),unsigned(seconds));
        }
        if (!strcmp(argv[1],"panel-window") || !strcmp(argv[1],"external-window")) {
            // Both window probes accept [--backdrop | --cover=x,y,w,h]
            // and [--region=x,y,w,h] in addition to timing and shadow flags.
            NSRect cover = NSZeroRect, region = NSZeroRect;
            // --steps emits CLOCK_UPTIME_RAW ns for the timed moves.
            // --material needs --cover. Optional --over puts the stationary
            // effect in front so its source changes during movement.
            const char *material = nullptr;
            bool over = false, steps = false, checkSession = false, webkit = false;
            bool eventCPU = false, latchTiming = false, latchLoad = false;
            NSSize size = NSZeroSize;
            bool shadow = true, timed = false, backdrop = false;
            unsigned pace = 0;
            unsigned seconds = 12;
            for (int i=2; i<argc; ++i) {
                if (shadow && !strcmp(argv[i],"no-shadow")) shadow = false;
                else if (!steps && !strcmp(argv[i],"--steps")) steps = true;
                else if (!latchTiming && !strcmp(argv[i],"--latch-timing")) latchTiming = true;
                else if (!latchLoad && !strcmp(argv[i],"--latch-load")) latchLoad = true;
                else if (!eventCPU && !strcmp(argv[i],"--event-cpu")) eventCPU = true;
                else if (!webkit && !strcmp(argv[i],"--webkit")) webkit = true;
                else if (!size.width && !strncmp(argv[i],"--size=",7)) {
                    NSRect r;
                    if (!parseWindowRect((std::string("0,0,")+(argv[i]+7)).c_str(),r)) return 2;
                    size=r.size;
                }
                else if (!checkSession && !strcmp(argv[i],"--check-session")) checkSession = true;
                else if (!over && !strcmp(argv[i],"--over")) over = true;
                else if (!material && !strncmp(argv[i],"--material=",11)) {
                    material = argv[i]+11;
                    if (strcmp(material,"plain") && strcmp(material,"active") && strcmp(material,"inactive") &&
                        strcmp(material,"glass") && strcmp(material,"grouped")) return 2;
                }
                else if (!backdrop && NSIsEmptyRect(cover) && !strcmp(argv[i],"--backdrop")) backdrop = true;
                else if (!backdrop && NSIsEmptyRect(cover) && !strncmp(argv[i],"--cover=",8)) {
                    if (!parseWindowRect(argv[i]+8,cover)) return 2;
                } else if (NSIsEmptyRect(region) && !strncmp(argv[i],"--region=",9)) {
                    if (!parseWindowRect(argv[i]+9,region)) return 2;
                } else if (!pace && !strncmp(argv[i],"--pace=",7)) {
                    char *end = nullptr;
                    long value = strtol(argv[i]+7,&end,10);
                    if (!end || *end || value<1 || value>1000) return 2;
                    pace = unsigned(value);
                } else if (!timed && !strncmp(argv[i],"--seconds=",10)) {
                    char *end = nullptr;
                    long value = strtol(argv[i]+10,&end,10);
                    if (*end || value<1 || value>3600) return 2;
                    seconds = unsigned(value);
                    timed = true;
                } else return 2;
            }
            if ((over && !material) || (material && NSIsEmptyRect(cover)) ||
                (steps && seconds>120) || (eventCPU && !steps) ||
                ((latchTiming || latchLoad) && (!steps || strcmp(argv[1],"external-window")))) return 2;
            return moveWindow(!strcmp(argv[1],"external-window"),shadow,seconds,backdrop,pace,
                              cover,region,material,over,steps,checkSession,size,webkit,eventCPU,latchTiming || latchLoad,latchLoad);
        }
        if (!strcmp(argv[1],"ext-pacing") && argc==3 && (!strcmp(argv[2],"0") || !strcmp(argv[2],"1")))
            return requestDisplay(CFSTR("BaldurExtPacing"),unsigned(argv[2][0]-'0'));
        if (!strcmp(argv[1],"ext-flush") && argc==3 && argv[2][0]>='0' && argv[2][0]<='4' && !argv[2][1])
            return requestDisplay(CFSTR("BaldurExtFlush"),unsigned(argv[2][0]-'0'));
        for (unsigned i=1;i<sizeof(dpOps)/sizeof(dpOps[0]);++i)
            if (!strcmp(argv[1],dpOps[i])) return requestDisplay(CFSTR("BaldurDpPattern"), i);
        const char *ops[]={"desktop","plane","detach","compose","poll","irq","cursor","plane-flip","panel-vig"};
        for (unsigned i=0;i<sizeof(ops)/sizeof(ops[0]);++i) if (!strcmp(argv[1],ops[i])) {
            DesktopProbe *probe=[DesktopProbe new];
            probe.control=i;
            return [probe run];
        }
    }
    if (argc>1 && !strcmp(argv[1],"tables")) return tables();
    if (argc==2 && !strcmp(argv[1],"cpu-qos")) return cpuQos();
    if (argc==2 && !strcmp(argv[1],"cpu-qos8")) return cpuQos8();
    if (argc==2 && !strcmp(argv[1],"cpu-placement")) {
        // Longer samples than "cpu" for the relatively coarse scheduler tick.
        for (unsigned n : {1,8,1,8,1,8}) cpu(n,12);
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"cpu")) {
        for (unsigned n : {1,8,1,8,1,8,1,8,1,8}) cpu(n);
        return 0;
    }
    id<MTLDevice> gpu=MTLCreateSystemDefaultDevice();
    if (!gpu) return 2;
    printf("gpu=%s\n",gpu.name.UTF8String);
    if (argc>1 && (!strcmp(argv[1],"verify") || !strcmp(argv[1],"bench")))
        return baldurR151::runVerifyOrBench(gpu, argc, argv);
    if (argc>1 && !strcmp(argv[1],"pool")) return argc==2 ? poolBatches(gpu) : 2;
    if (argc>1 && !strcmp(argv[1],"layers")) return layers(gpu);
    if (argc>1 && !strcmp(argv[1],"fullscreen")) return fullscreen(gpu,false);
    if (argc>1 && !strcmp(argv[1],"panel")) return fullscreen(gpu,true);
    if (argc>1 && !strcmp(argv[1],"panel-rate")) return fullscreen(gpu,true,true);
    if (argc>1 && !strcmp(argv[1],"external-rate")) return fullscreen(gpu,true,true,true);

    if (argc>1 && !strcmp(argv[1],"ci-pattern"))
        return argc<=3 ? ciPattern(gpu,argc>2?argv[2]:nullptr) : 2;
    if (argc>1 && !strcmp(argv[1],"pipelines")) return pipelines(gpu);
    if (argc>1) { fprintf(stderr,"Unknown or invalid diagnostic command\n"); return 2; }
    bool pass = probe(gpu,false);
    probe(gpu,true);
    double t = ms();
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CIColorKernel *k = [CIColorKernel kernelWithString:
        @"kernel vec4 baldurClamp(__sample s){ return clamp(s,0.0,1.0); }"];
#pragma clang diagnostic pop
    printf("CIColorKernel=%s %.2fms\n", k?"ok":"failed", ms()-t);
    if (!k) return 3;
    CIContext *ctx = [CIContext contextWithMTLDevice:gpu];
    CIImage *input = [CIImage imageWithColor:[CIColor colorWithRed:1 green:0 blue:0 alpha:1]];
    CGRect r = CGRectMake(0,0,64,64);
    CIImage *im = [k applyWithExtent:r arguments:@[input]];
    if (!im || !ctx) return 4;
    std::array<unsigned char,64*64*4> pixels = {};
    CGColorSpaceRef color = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    [ctx render:im toBitmap:pixels.data() rowBytes:256 bounds:r format:kCIFormatBGRA8 colorSpace:color];
    CGColorSpaceRelease(color);
    unsigned bad=0;
    for(unsigned i=0;i<pixels.size();i+=4)
        bad += pixels[i]>1 || pixels[i+1]>1 || pixels[i+2]<254 || pixels[i+3]!=255;
    printf("CI pixels=4096 bad=%u first BGRA=%u %u %u %u\n",bad,pixels[0],pixels[1],pixels[2],pixels[3]);
    return pass && !bad ? 0 : 5;
} }
