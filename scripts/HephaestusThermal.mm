// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hephaestus • TB323FU thermal controls for the local console
#import <AppKit/AppKit.h>
#import <IOKit/IOKitLib.h>
#include <initializer_list>
#include <unistd.h>
#include <sys/sysctl.h>

// Fetch the published caches only. Opening the app never switches the
// thermal source, starts MMIO sampling or changes the saved thresholds.
static NSDictionary *snapshot(const char *name) {
    char buf[2048] = {};
    size_t size = sizeof(buf);
    if (sysctlbyname(name, buf, &size, nullptr, 0) || !size || size>sizeof(buf) || buf[size-1]) return nil;
    NSMutableDictionary *fields = [NSMutableDictionary dictionary];
    for (NSString *token in [[NSString stringWithUTF8String:buf] componentsSeparatedByString:@" "]) {
        NSRange split = [token rangeOfString:@"="];
        if (split.location != NSNotFound && NSMaxRange(split) < token.length)
            fields[[token substringToIndex:split.location]] = [token substringFromIndex:NSMaxRange(split)];
    }
    return fields;
}

static NSString *gpuProbe(NSDictionary *d) {
    if (!d || ![d[@"mode"] intValue]) return @"GPU 独立测温未开启";
    NSString *mode = [d[@"mode"] intValue] == 1 ? @"只测温" : @"独立温控试验";
    unsigned mask = [d[@"valid"] intValue];
    int channel = [d[@"channel"] intValue];
    if (!d[@"age_us"] || [d[@"age_us"] longLongValue] < 0 || [d[@"age_us"] longLongValue] > 500000 ||
        !d[@"hot_dC"] || !d[@"channel"] || channel < 0 || channel > 10 || !(mask & (1u<<channel)))
        return [mode stringByAppendingString:@"   ·   暂无新读数"];
    return [NSString stringWithFormat:@"GPU 热点 %.1f °C   ·   %d/11 路有效   ·   %@",
        [d[@"hot_dC"] intValue]/10., __builtin_popcount(mask & 2047u), mode];
}

// Time with a nonzero tier may include an idle GPU. gpu_clip_us counts
// only demand in excess of a cap. Neither counter represents lost frames.
static NSString *pressure(NSDictionary *prev, NSDictionary *now) {
    if (!now) return @"当前内核没有提供温控占时";
    auto delta = [&](NSString *key) -> long long {
        if (!prev[key] || !now[key]) return -1;
        return [now[key] longLongValue] - [prev[key] longLongValue];
    };
    long long dt = delta(@"elapsed_us"), wall = delta(@"display_us");
    if (dt < 500000 || wall < 500000 || wall > 5000000 || dt > wall + 500000 || dt < wall - 500000)
        return @"等待下一次采样…";
    auto percent = [&](NSString *key) -> NSString * {
        long long q = delta(key);
        if (q < 0 || q > dt) return @"—";
        if (q && q * 2000 < dt) return @"<0.1%";
        return [NSString stringWithFormat:@"%.1f%%",100.*q/dt];
    };
    return [NSString stringWithFormat:@"近 %.1f 秒   ·   CPU 限温 %@   ·   GPU 限温 %@   ·   GPU 需求超上限 %@",
        dt/1e6, percent(@"cpu_limit_us"), percent(@"gpu_limit_us"), percent(@"gpu_clip_us")];
}


static constexpr unsigned Query = 0x10000;
static NSString *lastError;
static NSDictionary *transaction(unsigned request) {
    for (const char *name : {"AppleARMBacklight", "BaldurBacklight"}) {
        io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
        if (!dev) continue;
        // The original backlight driver accepted arbitrary properties. Never send
        // a command based only on a matching service name.
        id version = CFBridgingRelease(IORegistryEntryCreateCFProperty(dev,
            CFSTR("HephaestusThermalVersion"), kCFAllocatorDefault, 0));
        if (![version isEqual:@1]) { IOObjectRelease(dev); continue; }
        IOReturn rc = IORegistryEntrySetCFProperty(dev, CFSTR("HephaestusThermalControl"),
                                                   (__bridge CFNumberRef)@(request));
        NSDictionary *d = nil;
        if (rc == kIOReturnSuccess)
            d = CFBridgingRelease(IORegistryEntryCreateCFProperty(dev,
                CFSTR("HephaestusThermalStatus"), kCFAllocatorDefault, 0));
        IOObjectRelease(dev);
        if (![d isKindOfClass:NSDictionary.class] || !d[@"CPU"] || !d[@"GPU"]) {
            lastError = [NSString stringWithFormat:@"无法读取温控策略（0x%08x）", unsigned(rc)];
            return nil;
        }
        unsigned want = request == 0 ? 70 | (70 << 8) : request;
        if (request != Query && (want != ([d[@"CPU"] unsignedIntValue] | ([d[@"GPU"] unsignedIntValue] << 8)))) {
            lastError = @"回读的温度和设置不一致，请重新读取。";
            return nil;
        }
        return d;
    }
    lastError = @"需要支持温控接口的 Y700 内核（R36 或更新版本）。";
    return nil;
}

// A single root-owned launchd job holds the two saved values. There is
// no always-running helper. With no file the kernel owns the defaults.
static NSString * const jobLabel = @"io.github.pipigaui.hephaestus.thermal";
static NSString * const jobPath = @"/Library/LaunchDaemons/io.github.pipigaui.hephaestus.thermal.plist";
static NSString * const installed = @"/Applications/Hephaestus Thermal.app/Contents/MacOS/HephaestusThermal";

static BOOL persist(unsigned op) {
    NSFileManager *fm = NSFileManager.defaultManager;
    NSError *err = nil;
    if (op == 0) {
        if (![fm fileExistsAtPath:jobPath] || [fm removeItemAtPath:jobPath error:&err]) return YES;
    } else if (![fm isExecutableFileAtPath:installed]) {
        lastError = @"请先安装到「应用程序」文件夹。";
        return NO;
    } else {
        NSDictionary *job = @{@"Label":jobLabel, @"RunAtLoad":@YES,
            @"ProgramArguments":@[installed, @"restore", @(op & 255).stringValue, @(op >> 8).stringValue]};
        NSData *xml = [NSPropertyListSerialization dataWithPropertyList:job
            format:NSPropertyListXMLFormat_v1_0 options:0 error:&err];
        if ([xml writeToFile:jobPath options:NSDataWritingAtomic error:&err]) return YES;
    }
    lastError = err.localizedDescription ?: @"无法保存开机策略";
    return NO;
}

static NSDictionary *applyPolicy(unsigned op) {
    if (geteuid() != 0) {
        // The privileged command is fixed and accepts only two bounded integers.
        NSString *subcommand = op ? [NSString stringWithFormat:@"set %u %u", op&255,op>>8] : @"reset";
        NSString *script = [NSString stringWithFormat:@"do shell script \"'%@' %@\" with administrator privileges",
                            installed, subcommand];
        NSDictionary *error = nil;
        if (![[[NSAppleScript alloc] initWithSource:script] executeAndReturnError:&error]) {
            lastError = [error[NSAppleScriptErrorNumber] intValue] == -128 ?
                @"已取消。设置保持不变。" : (error[NSAppleScriptErrorMessage] ?: @"未能保存");
            return nil;
        }
        return transaction(Query);
    }
    NSDictionary *old = transaction(Query);
    if (!old) return nil;
    NSDictionary *updated = transaction(op);
    if (!updated) return nil;
    if (persist(op)) return updated;
    NSString *reason = lastError;
    BOOL reverted = transaction([old[@"CPU"] unsignedIntValue] | ([old[@"GPU"] unsignedIntValue] << 8)) != nil;
    lastError = reverted ? reason : @"保存失败，内核回退未确认。";
    return nil;
}

static NSString *temperature(NSNumber *n) {
    int dc = n ? n.intValue : -1000;
    return dc == -1000 ? @"暂无读数" : [NSString stringWithFormat:@"%.1f °C", dc / 10.0];
}
static NSString *sensor(NSDictionary *d) {
    switch ([d[@"GPUTempSource"] intValue]) {
        case 1: return @"按 GPU 调节";
        case 2: return @"按 CPU 调节";
        default: return @"传感器不可用";
    }
}
static NSTextField *label(NSView *v, NSString *s, NSRect frame, CGFloat pt, CGFloat weight) {
    NSTextField *l = [NSTextField labelWithString:s];
    l.font = [NSFont systemFontOfSize:pt weight:weight];
    l.frame = frame;
    [v addSubview:l];
    return l;
}

@interface Thermal : NSObject <NSApplicationDelegate> {
    NSWindow *win;
    NSSlider *sliders[2];
    NSTextField *values[2], *readings[2], *message, *probe, *load;
    NSDictionary *baseline;
    NSButton *apply, *reset;
    BOOL loaded;
}
@end
@implementation Thermal
- (void)changed:(id)sender {
    for (int i=0;i<2;i++) values[i].stringValue = [NSString stringWithFormat:@"%d °C", sliders[i].intValue];
    if (sender) message.stringValue = @"尚未应用";
}
- (void)refresh:(unsigned)request {
    NSDictionary *d = request == Query ? transaction(Query) : applyPolicy(request);
    NSDictionary *now = snapshot("hw.baldur_dvfs");
    if ([now[@"ready"] intValue] != 1 || !now[@"gpu_age_us"] ||
        [now[@"gpu_age_us"] longLongValue] < 0 || [now[@"gpu_age_us"] longLongValue] > 500000) now = nil;
    probe.stringValue = gpuProbe(snapshot("hw.baldur_gpuss"));
    load.stringValue = pressure(baseline, now);
    baseline = now;
    BOOL ok = d != nil;
    apply.enabled = reset.enabled = ok;
    for (int i=0;i<2;i++) sliders[i].enabled = ok;
    if (!ok) {
        message.textColor = NSColor.systemOrangeColor;
        message.stringValue = lastError;
        for (int i=0;i<2;i++) readings[i].stringValue = @"暂无读数";
        return;
    }
    message.textColor = NSColor.secondaryLabelColor;
    if (!loaded || request != Query) {
        sliders[0].intValue = [d[@"CPU"] intValue];
        sliders[1].intValue = [d[@"GPU"] intValue];
        [self changed:nil];
        message.stringValue = request == 0 ? @"已恢复两项默认值" :
            (request == Query ? @"限温占时包含空闲时间" : @"已保存，重启后自动恢复");
        loaded = YES;
    }
    readings[0].stringValue = [NSString stringWithFormat:@"CPU 最高温 %@   ·   限温档位 %@   ·   已设 %@ °C",
        temperature(d[@"CPUDeciC"]), d[@"CPUTier"], d[@"CPU"]];
    NSString *limit = [d[@"GPUCapMHz"] intValue] ? [NSString stringWithFormat:@"   ·   上限 %@ MHz",d[@"GPUCapMHz"]] : @"";
    readings[1].stringValue = [NSString stringWithFormat:@"%@ %@   ·   档位 %@   ·   已设 %@ °C%@",
        sensor(d), temperature(d[@"GPUDeciC"]), d[@"GPUTier"], d[@"GPU"], limit];
}
- (void)apply:(id)sender { [self refresh:(unsigned)(sliders[0].intValue | (sliders[1].intValue << 8))]; }
- (void)reset:(id)sender { [self refresh:0]; }
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)app { return YES; }
- (void)applicationDidFinishLaunching:(NSNotification *)note {
    win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0,0,546,470)
        styleMask:NSWindowStyleMaskTitled|NSWindowStyleMaskClosable|NSWindowStyleMaskMiniaturizable
        backing:NSBackingStoreBuffered defer:NO];
    win.releasedWhenClosed = NO;
    win.title = @"Hephaestus · Y700 温控";
    NSView *v = win.contentView;
    NSImageView *icon = [NSImageView imageViewWithImage:[NSImage imageWithSystemSymbolName:@"flame.fill" accessibilityDescription:@"温控"]];
    icon.frame = NSMakeRect(19,412,34,34);
    icon.symbolConfiguration = [NSImageSymbolConfiguration configurationWithPointSize:24 weight:NSFontWeightMedium];
    icon.contentTintColor = NSColor.systemOrangeColor;
    [v addSubview:icon];
    label(v,@"温控与降频起点",NSMakeRect(60,414,350,29),21,NSFontWeightSemibold);
    for (int i=0;i<2;i++) {
        CGFloat y = 360 - 106*i;
        label(v,i ? @"GPU   Adreno 840" : @"CPU   Oryon",NSMakeRect(26,y,290,24),16,NSFontWeightSemibold);
        values[i] = label(v,@"70 °C",NSMakeRect(430,y,90,24),17,NSFontWeightMedium);
        values[i].alignment = NSTextAlignmentRight;
        sliders[i] = [NSSlider sliderWithValue:70 minValue:55 maxValue:73 target:self action:@selector(changed:)];
        sliders[i].frame = NSMakeRect(24,y-33,498,31);
        sliders[i].numberOfTickMarks = 19;
        sliders[i].allowsTickMarkValuesOnly = YES;
        [sliders[i] setAccessibilityLabel:i ? @"GPU 调频起点" : @"CPU 调频起点"];
        [v addSubview:sliders[i]];
        readings[i] = label(v,@"读取中…",NSMakeRect(26,y-57,498,20),12,NSFontWeightRegular);
        readings[i].textColor = NSColor.secondaryLabelColor;
    }
    probe = label(v,@"",NSMakeRect(26,155,502,20),13,NSFontWeightMedium);
    load = label(v,@"",NSMakeRect(26,131,502,20),13,NSFontWeightMedium);
    NSBox *rule = [[NSBox alloc] initWithFrame:NSMakeRect(26,119,494,1)];
    rule.boxType = NSBoxSeparator;
    [v addSubview:rule];
    label(v,@"默认 70 °C，降温 3 °C 后退出第一档。后两档固定为 76 °C 和 82 °C。",
          NSMakeRect(26,91,504,20),13,NSFontWeightRegular);
    label(v,@"应用后自动保存，开机时恢复。恢复默认会删除已保存的策略。",NSMakeRect(26,69,502,20),13,NSFontWeightRegular);
    message = label(v,@"",NSMakeRect(26,24,320,22),12,NSFontWeightRegular);
    reset = [NSButton buttonWithTitle:@"恢复默认" target:self action:@selector(reset:)];
    apply = [NSButton buttonWithTitle:@"保存" target:self action:@selector(apply:)];
    reset.frame = NSMakeRect(345,16,98,36);
    apply.frame = NSMakeRect(443,16,82,36);
    apply.keyEquivalent = @"\r";
    [v addSubview:reset]; [v addSubview:apply];
    [win center]; [win makeKeyAndOrderFront:nil]; [NSApp activateIgnoringOtherApps:YES];
    [self refresh:Query];
    [NSTimer scheduledTimerWithTimeInterval:2 repeats:YES block:^(NSTimer *timer) {
        if (self->win.isVisible && !self->win.miniaturized) [self refresh:Query];
    }];
}
@end

int main(int argc, const char **argv) { @autoreleasepool {
    if (argc > 1 && strncmp(argv[1], "-psn_", 5)) {
        unsigned op = Query;
        const bool restore = argc == 4 && !strcmp(argv[1],"restore");
        if (argc == 4 && (restore || !strcmp(argv[1],"set"))) {
            op = 0;
            for (unsigned i=0;i<2;i++) {
                char *end;
                long c = strtol(argv[i+2], &end, 10);
                if (*end || c<55 || c>73) { fprintf(stderr,"Expected two integer thresholds (55..73 C).\n");return 2; }
                op |= (unsigned)c << (i*8);
            }
        } else if (argc == 2 && !strcmp(argv[1],"reset")) op = 0;
        else if (argc != 2 || strcmp(argv[1],"status")) {
            fprintf(stderr,"Usage: HephaestusThermal [status | set CPU GPU | reset]\n");return 2;
        }
        NSDictionary *d = nil;
        if (restore) {
            if (geteuid() != 0) return 2;
            // Ignore a job loaded before a later reset or threshold change.
            for (int i=0; i<60 && !d; i++) {
                NSDictionary *job = [NSDictionary dictionaryWithContentsOfFile:jobPath];
                if (![job[@"ProgramArguments"] isEqual:@[installed,@"restore",@(op & 255).stringValue,@(op >> 8).stringValue]]) return 0;
                d = transaction(op);
                if (!d) sleep(1);
            }
        } else d = op == Query ? transaction(op) : applyPolicy(op);
        if (!d) {fprintf(stderr,"%s\n",lastError.UTF8String);return 1;}
        NSData *json = [NSJSONSerialization dataWithJSONObject:d options:NSJSONWritingSortedKeys error:nil];
        fwrite(json.bytes,1,json.length,stdout);puts("");return 0;
    }
    NSApplication *app = NSApplication.sharedApplication;
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    Thermal *controller = [Thermal new];
    app.delegate = controller;
    [app run]; return 0;
} }
