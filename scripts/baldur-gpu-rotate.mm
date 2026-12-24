// SPDX-License-Identifier: MIT
// Build with ARC, -I <UniXNU>/drivers/GopFramebuffer and Foundation, Metal, IOKit.
// Run as root for the GOP hand-off. Both test directions use anonymous pages.
// --test-reverse --compare [--depth=3] benchmarks the original three kernels.
// BALDUR_ROTATE=compare --test-reverse compares tile and tile4 offscreen.
// BALDUR_ROTATE=tile4 opts in to vectorized tiling. Explicit CLI choices win.
// Live scanout always serializes completion against its one physical buffer.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "NativeGOPWire.h"

namespace {
constexpr uint32_t W = 3040, H = 1904;
constexpr unsigned interval = 120;
enum class Kernel { Scalar, Tile, Quad, Tile4 };
constexpr Kernel defaultKernel = Kernel::Tile;
const char *kernelName(Kernel k) {
    if (k == Kernel::Tile4) return "tile4";
    return k == Kernel::Tile ? "tile" : k == Kernel::Quad ? "quad" : "scalar";
}
bool vectorPitch(Kernel k) { return k == Kernel::Quad || k == Kernel::Tile4; }
volatile sig_atomic_t stopping;
void stop(int) { stopping = 1; }
uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
size_t wholePages(size_t n) {
    const size_t mask = size_t(getpagesize()) - 1;
    return (n + mask) & ~mask;
}

bool hasReverse(const char *args) {
    constexpr char key[] = "tb-land=3", spaces[] = " \t\r\n\v\f";
    while (*args) {
        args += strspn(args, spaces);
        const size_t length = strcspn(args, spaces);
        if (length == sizeof key - 1 && !memcmp(args, key, length)) return true;
        args += length;
    }
    return false;
}

bool reverseBoot() {
    char args[4096] = {};
    size_t length = sizeof args - 1;
    if (sysctlbyname("kern.bootargs", args, &length, nullptr, 0)) {
        perror("rotate: kern.bootargs unavailable, using original direction");
        return false;
    }
    return hasReverse(args);
}

// One thread per physical pixel. The grid is exactly 1904 x 3040.
// A uint load/store preserves all four bytes, including the compositor's alpha.
NSString *const scalarShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint *src [[buffer(0)]],
                          device uint *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
#ifdef TB_REVERSE
    dst[p.y * pitch.y + p.x] = src[(1903u - p.x) * pitch.x + p.y];
#else
    dst[p.y * pitch.y + p.x] = src[p.x * pitch.x + (3039u - p.y)];
#endif
}
)metal";

// The input group covers 32 columns by 16 rows. Each lane reads four
// pixels in four adjacent 32-wide spans, then writes one pixel in each
// of four 16-wide output spans. A spare column skews shared-memory banks.
NSString *const tileShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint *src [[buffer(0)]],
                          device uint *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
    threadgroup uint tile[16 * 33];
    const uint x = p.x & 31u, y = p.y & 3u;
    const uint bx = p.x - x, by = (p.y - y) * 4u;
    for (uint j = 0; j < 16; j += 4)
        tile[(y + j) * 33u + x] = src[(by + y + j) * pitch.x + p.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint ox = x & 15u, oy = y * 2u + (x >> 4);
    for (uint j = 0; j < 32; j += 8) {
#ifdef TB_REVERSE
        dst[(bx + oy + j) * pitch.y + 1888u - by + ox] =
            tile[(15u - ox) * 33u + oy + j];
#else
        dst[(3008u - bx + oy + j) * pitch.y + by + ox] =
            tile[ox * 33u + 31u - oy - j];
#endif
    }
}
)metal";

// Same 32x16 pixels and 128 threads as tile. A lane reads one group of four
// adjacent BGRA pixels, then stores four adjacent pixels in the rotated image.
// No scratch surface, format conversion or per-frame import is introduced.
// This changes access granularity, not the 8 bytes/pixel of logical traffic.
NSString *const tile4Shader = @R"metal(
#include <metal_stdlib>
using namespace metal;
// For rows 4n..4n+3 the starts are 136n + {0,34,69,103} words. With 32
// interleaved banks, both the 8x4 scatter and the 4x8 gather touch all 32
// banks for each component. Correctness does not depend on the bank count.
inline uint rowStart(uint r) { return r * 34u + ((r >> 1) & 1u); }
kernel void baldur_rotate(device const uint4 *src [[buffer(0)]],
                          device uint4 *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
    threadgroup uint tile[16 * 34];
    const uint x = p.x & 31u, y = p.y & 3u;
    const uint bx = p.x - x, by = (p.y - y) * 4u;
    const uint ix = x & 7u, iy = y * 4u + (x >> 3);
    const uint4 v = src[(by + iy) * (pitch.x >> 2) + (bx >> 2) + ix];
    const uint base = rowStart(iy) + 4u * ix;
    tile[base] = v.x; tile[base+1u] = v.y;
    tile[base+2u] = v.z; tile[base+3u] = v.w;
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint ox = x & 3u, oy = y * 8u + (x >> 2);
#ifdef TB_REVERSE
    const uint first = rowStart((3u - ox) * 4u) + oy;
    const uint outIndex = (bx + oy) * (pitch.y >> 2) + ((1888u - by) >> 2) + ox;
    dst[outIndex] = uint4(tile[first+103u], tile[first+69u], tile[first+34u], tile[first]);
#else
    const uint first = rowStart(ox * 4u) + 31u - oy;
    const uint outIndex = (3008u - bx + oy) * (pitch.y >> 2) + (by >> 2) + ox;
    dst[outIndex] = uint4(tile[first], tile[first+34u], tile[first+69u], tile[first+103u]);
#endif
}
)metal";

// Register-only 4x4 transpose. Four vector loads and stores per invocation.
// This variant does not require shared memory or a threadgroup barrier.
NSString *const quadShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint4 *src [[buffer(0)]],
                          device uint4 *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
    const uint sp = pitch.x >> 2, dp = pitch.y >> 2;
    const uint base = p.y * 4u * sp + p.x;
    const uint4 a = src[base], b = src[base + sp];
    const uint4 c = src[base + 2u * sp], d = src[base + 3u * sp];
#ifdef TB_REVERSE
    const uint outBase = p.x * 4u * dp + 475u - p.y;
    dst[outBase]           = uint4(d.x, c.x, b.x, a.x);
    dst[outBase + dp]      = uint4(d.y, c.y, b.y, a.y);
    dst[outBase + 2u * dp] = uint4(d.z, c.z, b.z, a.z);
    dst[outBase + 3u * dp] = uint4(d.w, c.w, b.w, a.w);
#else
    const uint outBase = (3036u - p.x * 4u) * dp + p.y;
    dst[outBase]           = uint4(a.w, b.w, c.w, d.w);
    dst[outBase + dp]      = uint4(a.z, b.z, c.z, d.z);
    dst[outBase + 2u * dp] = uint4(a.y, b.y, c.y, d.y);
    dst[outBase + 3u * dp] = uint4(a.x, b.x, c.x, d.x);
#endif
}
)metal";

bool validPlane(uint64_t address, uint64_t bytes, uint64_t pitch, uint32_t w, uint32_t h) {
    return address && !(address % getpagesize()) && pitch >= uint64_t(w) * 4 && !(pitch & 3) &&
           bytes <= UINT32_MAX && pitch <= bytes / h;
}

struct Rotator {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipeline;
    id<MTLBuffer> target;
    uint32_t dstPitch = 0;
    Kernel kernel = defaultKernel;
    // The presenter keeps six task mappings. Retain only the four most recent
    // GPU imports. A virtual address alone can refer to a new mapping later.
    struct Entry {
        uint32_t mapping;
        uint64_t address, bytes, used;
        id<MTLBuffer> buffer;
    } sources[4] = {};
    uint64_t serial = 0, imports = 0;

    bool start(uint64_t address, uint64_t bytes, uint64_t stride, bool reverse, Kernel chosen) {
        kernel = chosen;
        if (!validPlane(address, bytes, stride, H, W) || (vectorPitch(kernel) && (stride & 15))) return false;
        device = MTLCreateSystemDefaultDevice();
        if (!device) { fprintf(stderr, "rotate: no Metal device\n"); return false; }
        fprintf(stderr, "rotate: %s kernel=%s page=%d panel=%ux%u stride=%llu direction=%s\n",
                device.name.UTF8String, kernelName(kernel), getpagesize(), H, W, stride,
                reverse ? "reverse (tb-land=3)" : "original (tb-land=1)");
        NSError *error = nil;
        NSString *shader = kernel == Kernel::Tile4 ? tile4Shader : kernel == Kernel::Tile ? tileShader :
                           kernel == Kernel::Quad ? quadShader : scalarShader;
        NSString *program = reverse ? [@"#define TB_REVERSE 1\n" stringByAppendingString:shader] : shader;
        id<MTLLibrary> library = [device newLibraryWithSource:program options:nil error:&error];
        id<MTLFunction> function = [library newFunctionWithName:@"baldur_rotate"];
        if (function) pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        queue = [device newCommandQueue];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < (kernel == Kernel::Quad ? 32u : 128u) || !queue) {
            fprintf(stderr, "rotate: compute unavailable: %s\n", error ? error.description.UTF8String : "pipeline/queue");
            return false;
        }
        target = [device newBufferWithBytesNoCopy:(void *)address length:wholePages(bytes)
                                         options:MTLResourceStorageModeShared deallocator:nil];
        if (!target) { fprintf(stderr, "rotate: scanout import failed (%llu bytes)\n", bytes); return false; }
        dstPitch = uint32_t(stride / 4);
        return true;
    }

    id<MTLBuffer> source(const NGPSwap &s) {
        Entry *victim = sources;
        for (auto &e : sources) {
            if (s.reserved && e.mapping == s.reserved && e.address == s.address && e.bytes == s.bytes) {
                e.used = ++serial;
                return e.buffer;
            }
            if (e.used < victim->used) victim = &e;
        }
        id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:(void *)s.address length:wholePages(s.bytes)
                                                       options:MTLResourceStorageModeShared deallocator:nil];
        if (buffer) {
            ++imports;
            if (s.reserved) *victim = {s.reserved, s.address, s.bytes, ++serial, buffer};
        }
        return buffer;
    }

    id<MTLCommandBuffer> submit(const NGPSwap &s, id<MTLBuffer> output) {
        if (s.width != W || s.height != H || s.format != NGP_BGRX8888 ||
            !validPlane(s.address, s.bytes, s.stride, W, H) || !output ||
            (vectorPitch(kernel) && (s.stride & 15))) return nil;
        id<MTLBuffer> src = source(s);
        if (!src) return nil;
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        if (!encoder) return nil;
        const uint32_t pitch[] = {uint32_t(s.stride / 4), dstPitch};
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:src offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder setBytes:pitch length:sizeof pitch atIndex:2];
        static_assert(H % 16 == 0 && W % 32 == 0);
        if (kernel == Kernel::Scalar) {
            [encoder dispatchThreadgroups:MTLSizeMake(H / 16, W / 8, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        } else {
            [encoder dispatchThreadgroups:MTLSizeMake(W / 32, H / 16, 1)
                    threadsPerThreadgroup:MTLSizeMake(kernel == Kernel::Quad ? 8 : 32, 4, 1)];
        }
        [encoder endEncoding];
        [command commit];
        return command;
    }

    static bool complete(id<MTLCommandBuffer> command) {
        if (!command) return false;
        [command waitUntilCompleted];
        if (command.status == MTLCommandBufferStatusCompleted) return true;
        fprintf(stderr, "rotate: command failed: %s\n", command.error.description.UTF8String);
        return false;
    }

    bool run(const NGPSwap &s) { return complete(submit(s, target)); }
};

// Each in-flight command owns a separate input, output, and import ID.
// Destroy Metal resources before unmapping even if a validation fails.
struct TestPages {
    uint32_t *src = nullptr, *dst = nullptr;
    size_t srcBytes = 0, dstBytes = 0;
    NGPSwap swap{};
    static constexpr size_t sp = W + 32;

    ~TestPages() {
        if (src && src != MAP_FAILED) munmap(src, wholePages(srcBytes));
        if (dst && dst != MAP_FAILED) munmap(dst, wholePages(dstBytes));
    }
    uint32_t pattern(size_t i) const {
        return uint32_t(i) * 0x9e3779b1u + 0x107f0081u + 0x10007u * (swap.reserved - 1u);
    }
    bool init(size_t dp, unsigned slot) {
        auto pages = [](size_t bytes) {
            return (uint32_t *)mmap(nullptr, wholePages(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        };
        srcBytes = sp * H * 4;
        dstBytes = dp * W * 4;
        src = pages(srcBytes);
        dst = pages(dstBytes);
        if (src == MAP_FAILED || dst == MAP_FAILED) { perror("rotate: mmap"); return false; }
        swap = {slot + 1u, uintptr_t(src), srcBytes, sp * 4, W, H, NGP_BGRX8888, slot + 1u};
        for (size_t i = 0; i < wholePages(srcBytes) / 4; ++i) src[i] = pattern(i);
        memset(dst, 0x5a, wholePages(dstBytes));
        return true;
    }
    size_t check(bool reverse, size_t dp) const {
        size_t errors = 0;
        for (size_t y = 0; y < H; ++y) for (size_t x = 0; x < W; ++x) {
            const size_t index = reverse ? x * dp + H - 1 - y : (W - 1 - x) * dp + y;
            const uint32_t actual = dst[index], expected = pattern(y * sp + x);
            if (actual != expected && ++errors == 1)
                fprintf(stderr, "rotate: src %zu,%zu expected=%08x actual=%08x\n", x, y, expected, actual);
        }
        for (size_t r = 0; r < W; ++r) for (size_t x = H; x < dp; ++x)
            if (dst[r * dp + x] != 0x5a5a5a5au) ++errors;
        for (size_t i = dp * W; i < wholePages(dstBytes) / 4; ++i)
            if (dst[i] != 0x5a5a5a5au) ++errors;
        for (size_t i = 0; i < wholePages(srcBytes) / 4; ++i)
            if (src[i] != pattern(i)) ++errors;
        return errors;
    }
};

int testPlane(bool reverse, Kernel kernel, size_t dp, unsigned frames, unsigned depth) {
    TestPages plane[3];
    for (unsigned i = 0; i < depth; ++i) if (!plane[i].init(dp, i)) return 1;
    @autoreleasepool {
        Rotator gpu{};
        if (!gpu.start(uintptr_t(plane[0].dst), plane[0].dstBytes, dp * 4, reverse, kernel)) return 1;
        id<MTLBuffer> targets[3] = {gpu.target, nil, nil};
        for (unsigned i = 1; i < depth; ++i) {
            targets[i] = [gpu.device newBufferWithBytesNoCopy:plane[i].dst length:wholePages(plane[i].dstBytes)
                                                       options:MTLResourceStorageModeShared deallocator:nil];
            if (!targets[i]) return 1;
        }
        // Compile, import all mappings, and warm the queue before starting the clock.
        for (unsigned i = 0; i < 6; ++i) @autoreleasepool {
            const unsigned s = i % depth;
            if (!Rotator::complete(gpu.submit(plane[s].swap, targets[s]))) {
                fprintf(stderr, "rotate: warmup failed kernel=%s slot=%u\n", kernelName(kernel), s);
                return 1;
            }
        }
        // Warmup must not leave correct pixels behind for a no-op measured run.
        for (unsigned i = 0; i < depth; ++i) memset(plane[i].dst, 0x5a, wholePages(plane[i].dstBytes));
        id<MTLCommandBuffer> pending[3] = {};
        uint64_t begin[3] = {}, latency[interval] = {};
        bool ok = true;
        uint64_t elapsed = 0;
        @try {
            const uint64_t start = now();
            for (unsigned i = 0; i < frames + depth; ++i) @autoreleasepool {
                const unsigned s = i % depth;
                if (i >= depth) {
                    ok = Rotator::complete(pending[s]);
                    latency[i - depth] = now() - begin[s];
                    pending[s] = nil;
                    if (!ok) break;
                }
                if (i < frames) {
                    begin[s] = now();
                    pending[s] = gpu.submit(plane[s].swap, targets[s]);
                    if (!pending[s]) { ok = false; break; }
                }
            }
            elapsed = now() - start;
        } @finally {
            for (unsigned i = 0; i < depth; ++i) if (pending[i]) [pending[i] waitUntilCompleted];
        }
        if (!ok || !elapsed) { fprintf(stderr, "rotate: test submission or wait failed\n"); return 1; }
        size_t mismatches = 0;
        for (unsigned i = 0; i < depth; ++i) mismatches += plane[i].check(reverse, dp);
        qsort(latency, frames, sizeof(latency[0]), [](const void *a, const void *b) {
            const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
            return (x > y) - (x < y);
        });
        // avg_us is inverse throughput. Reap percentiles include queueing
        // and host wait overhead, and are not pure GPU execution time. Payload
        // counts one full read and write, not measured DRAM/cache transactions.
        fprintf(stderr, "rotate: test kernel=%s direction=%s stride=%zu depth=%u pixels=%u mismatches=%zu "
                "frames=%u imports=%llu avg_us=%.1f fps=%.1f reap_p50_us=%.1f reap_p95_us=%.1f payload_GBs=%.2f\n",
                kernelName(kernel), reverse ? "reverse" : "original", dp * 4, depth, W * H * depth,
                mismatches, frames, gpu.imports, elapsed / (1000.0 * frames), frames * 1e9 / elapsed,
                latency[(frames - 1) / 2] / 1000.0, latency[(frames * 95 + 99) / 100 - 1] / 1000.0,
                (8.0 * W * H * frames) / elapsed);
        return mismatches || gpu.imports != depth;
    }
}

int test(bool reverse, Kernel kernel, unsigned depth) {
    // Check padding separately, then time the panel's actual 7616-byte stride.
    if (testPlane(reverse, kernel, H + 16, 1, 1)) return 1;
    return testPlane(reverse, kernel, H, interval, depth);
}

int failed(const char *operation, kern_return_t kr) {
    fprintf(stderr, "rotate: %s failed 0x%08x\n", operation, unsigned(kr));
    return 1;
}

int serve(io_connect_t connection, const NGPMode &mode, mach_vm_address_t address, Kernel kernel) {
    Rotator gpu{};
    if (!gpu.start(address, mode.bytes, mode.stride, reverseBoot(), kernel)) return 1;
    uint64_t frames = 0, errors = 0, total = 0, peak = 0, timeouts = 0;
    uint64_t latency[interval] = {};
    const NGPWait wait = {500};
    fprintf(stderr, "rotate: waiting for %ux%u BGRX frames\n", W, H);
    while (!stopping) @autoreleasepool {
        NGPSwap swap = {};
        size_t size = sizeof swap;
        kern_return_t kr = IOConnectCallStructMethod(connection, NGP_METHOD_WAIT_SWAP, &wait, sizeof wait, &swap, &size);
        if (kr == kIOReturnTimeout) { ++timeouts; continue; }
        if (kr) return failed("wait", kr);
        if (size != sizeof swap) return failed("swap size", kIOReturnBadArgument);
        const uint64_t begin = now();
        bool ok = false;
        @try {
            ok = gpu.run(swap);
        } @catch (NSException *exception) {
            fprintf(stderr, "rotate: Metal exception: %s\n", exception.reason.UTF8String);
        }
        // Even rejected frames must be completed. Nonzero status requests the
        // display driver's CPU fallback, with no software copy by this client.
        const NGPComplete done = {swap.sequence, ok ? 0u : uint32_t(kIOReturnError), 0};
        kr = IOConnectCallStructMethod(connection, NGP_METHOD_COMPLETE_SWAP, &done, sizeof done, nullptr, nullptr);
        if (kr) return failed("complete", kr);
        const uint64_t ns = now() - begin;
        latency[frames % interval] = ns;
        total += ns;
        if (ns > peak) peak = ns;
        ++frames;
        if (!ok) ++errors;
        if (frames == 1 || (!ok && errors <= 3))
            fprintf(stderr, "rotate: seq=%llu %ux%u stride=%llu fmt=%u map=%u %s %lluus\n",
                    swap.sequence, swap.width, swap.height, swap.stride, swap.format, swap.reserved,
                    ok ? "ok" : "fallback", ns / 1000);
        if (frames % interval == 0) {
            qsort(latency, interval, sizeof(latency[0]), [](const void *a, const void *b) {
                const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
                return (x > y) - (x < y);
            });
            fprintf(stderr, "rotate: frames=%llu failed=%llu imports=%llu idle=%llu avg_us=%llu max_us=%llu p50_us=%llu p95_us=%llu\n",
                    frames, errors, gpu.imports, timeouts, total / interval / 1000, peak / 1000,
                    latency[(interval-1)/2] / 1000, latency[(interval*95-1)/100] / 1000);
            total = peak = 0;
        }
    }
    return 0;
}

int run(Kernel kernel) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeGOPPresenter"));
    if (!service) return failed("find NativeGOPPresenter", kIOReturnNotFound);
    io_connect_t connection = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (kr) return failed("open (requires root)", kr);
    int result = 1;
    NGPMode mode = {};
    size_t size = sizeof mode;
    kr = IOConnectCallStructMethod(connection, NGP_METHOD_MODE, nullptr, 0, &mode, &size);
    if (kr) failed("mode", kr);
    else if (size != sizeof mode || mode.version != NGP_VERSION || mode.format != NGP_BGRX8888 ||
             mode.width != H || mode.height != W || mode.stride < H * 4 || mode.stride > mode.bytes / W) {
        fprintf(stderr, "rotate: invalid scanout %llux%llu stride=%llu fmt=%u\n",
                mode.width, mode.height, mode.stride, mode.format);
    } else {
        mach_vm_address_t address = 0;
        mach_vm_size_t length = 0;
        kr = IOConnectMapMemory64(connection, NGP_MEMORY_SCANOUT_RW, mach_task_self(), &address, &length, kIOMapAnywhere);
        if (kr) failed("map scanout", kr);
        else {
            if (length < mode.bytes) failed("short scanout", kIOReturnBadArgument);
            else @autoreleasepool { result = serve(connection, mode, address, kernel); }
            IOConnectUnmapMemory64(connection, NGP_MEMORY_SCANOUT_RW, mach_task_self(), address);
        }
    }
    IOServiceClose(connection);
    return result;
}

int usage() {
    fprintf(stderr, "usage: baldur-rotate [--scalar|--tile|--quad]\n"
                    "       baldur-rotate (--test|--test-reverse) [--scalar|--tile|--quad|--compare] [--depth=1|--depth=3]\n"
                    "       BALDUR_ROTATE=tile4 selects the vector tile; compare pairs it with tile in tests only.\n");
    return 2;
}
} // namespace

int main(int argc, char **argv) {
    @autoreleasepool {
        bool testing = false, reverse = false, compare = false, selected = false;
        unsigned depth = 0;
        Kernel kernel = defaultKernel;
        for (int i = 1; i < argc; ++i) {
            const char *arg = argv[i];
            if (!strcmp(arg, "--test") || !strcmp(arg, "--test-reverse")) {
                if (testing) return usage();
                testing = true;
                reverse = !strcmp(arg, "--test-reverse");
            } else if (!strcmp(arg, "--depth=1") || !strcmp(arg, "--depth=3")) {
                if (depth) return usage();
                depth = !strcmp(arg, "--depth=3") ? 3 : 1;
            } else {
                if (selected) return usage();
                selected = true;
                if (!strcmp(arg, "--scalar")) kernel = Kernel::Scalar;
                else if (!strcmp(arg, "--tile")) kernel = Kernel::Tile;
                else if (!strcmp(arg, "--quad")) kernel = Kernel::Quad;
                else if (!strcmp(arg, "--compare")) compare = true;
                else return usage();
            }
        }
        bool paired = false;
        const char *choice = selected ? nullptr : getenv("BALDUR_ROTATE");
        if (choice && *choice) {
            if (!strcmp(choice, "tile4")) kernel = Kernel::Tile4;
            else if (!strcmp(choice, "compare")) paired = testing;
            else if (strcmp(choice, "tile")) return usage();
        }
        if (testing) {
            const Kernel variants[] = {Kernel::Scalar, Kernel::Tile, Kernel::Quad, Kernel::Tile4};
            int result = 0;
            for (Kernel k : variants) if (k == kernel || (k == Kernel::Tile4 ? paired : compare)) @autoreleasepool {
                @try {
                    result |= test(reverse, k, depth ? depth : 1);
                } @catch (NSException *e) {
                    fprintf(stderr, "rotate: test kernel=%s exception: %s\n", kernelName(k), e.reason.UTF8String);
                    result = 1;
                }
            }
            return result;
        }
        if (compare || depth) return usage();
        signal(SIGINT, stop);
        signal(SIGTERM, stop);
        return run(kernel);
    }
}
