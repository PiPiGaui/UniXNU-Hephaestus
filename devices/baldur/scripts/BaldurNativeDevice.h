// SPDX-License-Identifier: MIT
#pragma once
// Used only by the single-threaded entry points of standalone diagnostics.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <dispatch/dispatch.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// The bundle's discovery shell returns its own dynamically created _MTLDevice subclass.
// Declare the selector without linking the probe against a driver or private framework.
@interface NSObject (BaldurNativeFactory)
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

static int baldurNativeError(int code, const char *stage, const char *detail = nullptr) {
    fprintf(stderr, "FAIL stage=%s code=%d%s%s\n", stage, code, detail ? " " : "", detail ?: "");
    return code;
}

static bool sameFile(const char *a, const char *b) {
    struct stat x{}, y{};
    return a && b && stat(a, &x) == 0 && stat(b, &y) == 0 &&
           x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

static int baldurOpenNative(NSString *path, id<MTLDevice> *out) {
    if ([path.pathExtension isEqualToString:@"bundle"])
        path = [[path stringByAppendingPathComponent:@"Contents/MacOS"]
                stringByAppendingPathComponent:path.lastPathComponent.stringByDeletingPathExtension];
    static id<MTLDevice> cached;
    static NSString *openedPath;
    if (cached) {
        if (![openedPath isEqualToString:path]) return baldurNativeError(3, "driver-changed");
        *out = cached;
        return 0;
    }
    const char *executable = path.fileSystemRepresentation;
    if (!executable || executable[0] != '/') return baldurNativeError(2, "absolute-path");
    if (objc_lookUpClass("NativeAdrenoMetalDevice") || objc_lookUpClass("NMV2MetalDevice"))
        return baldurNativeError(3, "preloaded-driver", "run in a fresh command-line process");

    // The plugin explicitly supports a standalone marker override. Never create a
    // .publish file or share a writable shader cache with the compositor.
    if (setenv("NATIVE_ADRENO_METAL_FORCE_PUBLISH", "1", 1) ||
        setenv("NATIVE_METAL_DISABLE_DISK_CACHE", "1", 1))
        return baldurNativeError(4, "environment");
    printf("stage=load path=%s\n", executable);
    // Keep the image loaded through process exit; its Objective-C classes stay registered.
    if (!dlopen(executable, RTLD_LOCAL | RTLD_NOW)) return baldurNativeError(5, "dlopen", dlerror());
    Class factory = objc_lookUpClass("NativeAdrenoMetalDevice");
    if (!factory || !sameFile(executable, class_getImageName(factory)) ||
        !class_getInstanceMethod(factory, @selector(initWithAcceleratorPort:)))
        return baldurNativeError(6, "factory-image");

    puts("stage=device AGXAccelerator");
    io_service_t accelerator = IOServiceGetMatchingService(kIOMainPortDefault,
                                                           IOServiceMatching("AGXAccelerator"));
    if (!accelerator) return baldurNativeError(7, "AGXAccelerator");
    uint64_t registryID = 0;
    kern_return_t kr = IORegistryEntryGetRegistryEntryID(accelerator, &registryID);
    id<MTLDevice> gpu = (id<MTLDevice>)[[factory alloc] initWithAcceleratorPort:accelerator];
    IOObjectRelease(accelerator); // NMV2BackendBox retains its own reference.
    if (!gpu) return baldurNativeError(8, "initWithAcceleratorPort");
    const char *className = object_getClassName(gpu);
    printf("device=%s class=%s registry=%#llx\n", gpu.name.UTF8String, className,
           (unsigned long long)gpu.registryID);
    if (strcmp(className, "NMV2MetalDevice") || ![gpu.name containsString:@"Adreno 840"] ||
        (kr == KERN_SUCCESS && gpu.registryID != registryID))
        return baldurNativeError(9, "unexpected-device");

    cached = gpu;
    openedPath = [path copy];
    *out = cached;
    return 0;
}
