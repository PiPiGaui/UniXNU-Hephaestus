// SPDX-License-Identifier: MIT
// Standalone, process-local NativeMetal V2 smoke test for Baldur / Adreno 840.
// xcrun --sdk macosx clang++ -target arm64e-apple-macos27.0 -O2 -std=c++17 -fobjc-arc -framework Foundation -framework Metal -framework IOKit baldur-native-probe.mm -o baldur-native-probe
// codesign --force --sign - baldur-native-probe
// ./baldur-native-probe /absolute/staging/NativeAdrenoMetal.bundle
#import "BaldurNativeDevice.h"

#include <algorithm>
#include <time.h>
#include <vector>

// Exercise rasterization and CPU readback without creating a layer or presenting.
static int render(id<MTLDevice> gpu, unsigned w, unsigned h, unsigned frames) {
    NSString *source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        vertex float4 corner(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
        }
        fragment float4 squares(float4 p [[position]], constant uint& phase [[buffer(0)]]) {
            uint2 xy = uint2(p.xy);
            bool red = ((xy.x >> 4) ^ (xy.y >> 4) ^ phase) & 1u;
            return red ? float4(1, 0, 0, 1) : float4(0, 1, 0, 1);
        }
    )msl";
    NSError *error = nil;
    auto lib = [gpu newLibraryWithSource:source options:nil error:&error];
    if (!lib) return baldurNativeError(21, "MSL-render", error.description.UTF8String);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"corner"];
    d.fragmentFunction = [lib newFunctionWithName:@"squares"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    auto pipeline = [gpu newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pipeline) return baldurNativeError(22, "render-pipeline", error.description.UTF8String);
    auto td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                          width:w height:h mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    auto target = [gpu newTextureWithDescriptor:td];
    auto q = [gpu newCommandQueue];
    if (!target || !q) return baldurNativeError(23, "texture-queue");
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    std::vector<uint32_t> pixels(w*h);
    std::vector<uint64_t> times, encode, commit, wait;
    for (auto samples : {&times, &encode, &commit, &wait}) samples->reserve(frames);
    printf("stage=draw device=%s width=%u height=%u frames=%u\n", gpu.name.UTF8String,w,h,frames);
    const unsigned warmup = frames > 1 ? 6 : 0;
    for (unsigned i = 0; i < warmup + frames; i++) @autoreleasepool {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto cb = [q commandBuffer];
        auto enc = [cb renderCommandEncoderWithDescriptor:pass];
        if (!enc) return baldurNativeError(24, "render-encoder");
        [enc setRenderPipelineState:pipeline];
        [enc setFragmentBytes:&i length:sizeof(i) atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        const auto encoded = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb commit];
        const auto submitted = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb waitUntilCompleted];
        const auto finished = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error)
            return baldurNativeError(25, "render-completion", cb.error.description.UTF8String);
        if (i >= warmup) {
            times.push_back(finished - start);
            encode.push_back(encoded - start);
            commit.push_back(submitted - encoded);
            wait.push_back(finished - submitted);
        }
        if (i < 2 || i+1 == frames+warmup) {
            [target getBytes:pixels.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            unsigned mismatches = 0;
            for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
                uint32_t wanted = (((x>>4) ^ (y>>4) ^ i) & 1) ? 0xffff0000u : 0xff00ff00u;
                if (pixels[y*w+x] != wanted) ++mismatches;
            }
            printf("stage=render-readback i=%u pixels=%u mismatches=%u first=%08x\n",
                   i,w*h,mismatches,pixels[0]);
            if (mismatches) return baldurNativeError(26, "render-readback");
        }
    }
    // Host wall time only. A backend may complete commands inside commit,
    // and waitUntilCompleted may include CPU work or unrelated queueing.
    auto describe = [](const char *name, std::vector<uint64_t> &ns) {
        std::sort(ns.begin(), ns.end());
        printf("host %s p50_us=%.1f p95_us=%.1f p99_us=%.1f max_us=%.1f\n", name,
               ns[(ns.size()-1)/2]/1000., ns[(ns.size()*95+99)/100-1]/1000.,
               ns[(ns.size()*99+99)/100-1]/1000., ns.back()/1000.);
    };
    describe("encode", encode);
    describe("commit", commit);
    describe("wait", wait);
    describe("total", times);
    printf("draw %ux%u n=%u p50_us=%.1f p95_us=%.1f\n",w,h,frames,
           times[(frames-1)/2]/1000.,times[(frames*95+99)/100-1]/1000.);
    return 0;
}

static int probe(id<MTLDevice> gpu) {
    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    if (!queue) return baldurNativeError(10, "queue");
    printf("queue=%s stage=compile\n", object_getClassName(queue));
    NSString *source =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "kernel void baldur_probe(device const uint *src [[buffer(0)]],\n"
         "                         device uint *dst [[buffer(1)]],\n"
         "                         uint i [[thread_position_in_grid]]) {\n"
         "    dst[i] = (src[i] ^ 0x9e3779b9u) + 17u*i + 23u;\n"
         "}\n";
    NSError *error = nil;
    id<MTLLibrary> library = [gpu newLibraryWithSource:source options:nil error:&error];
    if (!library) return baldurNativeError(11, "MSL", error.description.UTF8String);
    id<MTLFunction> fn = [library newFunctionWithName:@"baldur_probe"];
    if (!fn) return baldurNativeError(12, "function");
    error = nil;
    id<MTLComputePipelineState> pso = [gpu newComputePipelineStateWithFunction:fn error:&error];
    if (!pso) return baldurNativeError(13, "pipeline", error.description.UTF8String);

    constexpr uint32_t count = 256, threads = 64;
    constexpr NSUInteger bytes = count * sizeof(uint32_t);
    id<MTLBuffer> input = [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    // Keep the shared mapping alive while comparing through a raw pointer under ARC.
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> output =
        [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    auto *src = static_cast<volatile uint32_t *>(input.contents);
    auto *dst = static_cast<volatile uint32_t *>(output.contents);
    if (!src || !dst || src == dst) return baldurNativeError(14, "shared-buffers");
    uint32_t expected[count];
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t v = 0x137au + 0x01010101u * i;
        src[i] = v;
        expected[i] = (v ^ 0x9e3779b9u) + 17u * i + 23u;
        dst[i] = ~expected[i]; // Every untouched word must fail.
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return baldurNativeError(15, "command-buffer");
    id<MTLComputeCommandEncoder> encoder = [cb computeCommandEncoder];
    if (!encoder) return baldurNativeError(16, "encoder");
    [encoder setComputePipelineState:pso];
    [encoder setBuffer:input offset:0 atIndex:0];
    [encoder setBuffer:output offset:0 atIndex:1];
    [encoder dispatchThreadgroups:MTLSizeMake(count / threads, 1, 1)
           threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
    [encoder endEncoding];
    dispatch_semaphore_t completed = dispatch_semaphore_create(0);
    [cb addCompletedHandler:^(id<MTLCommandBuffer>) { dispatch_semaphore_signal(completed); }];
    printf("stage=commit words=%u threads=%u\n", count, threads);
    [cb commit];
    if (dispatch_semaphore_wait(completed, dispatch_time(DISPATCH_TIME_NOW, 70LL * NSEC_PER_SEC))) {
        baldurNativeError(124, "completion-timeout");
        _exit(124); // Avoid waiting again during teardown of an unresponsive queue.
    }
    printf("stage=completed status=%lu\n", (unsigned long)cb.status);
    if (cb.status != MTLCommandBufferStatusCompleted || cb.error)
        return baldurNativeError(17, "completion", cb.error.description.UTF8String);
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t got = dst[i];
        if (got != expected[i]) {
            if (!mismatches)
                fprintf(stderr, "first mismatch i=%u expected=%#x got=%#x\n", i, expected[i], got);
            ++mismatches;
        }
    }
    printf("stage=readback words=%u mismatches=%u\n", count, mismatches);
    return mismatches ? baldurNativeError(18, "readback") : 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool system = argc >= 2 && !strcmp(argv[1], "--system");
    if (argc < 2 || argc > 3 || (!system && argv[1][0] != '/'))
        return baldurNativeError(2,"usage","baldur-native-probe /path/to/bundle|--system [draw|1080p|4k]");
    @autoreleasepool {
        @try {
            id<MTLDevice> gpu = nil;
            if (system) gpu = MTLCreateSystemDefaultDevice();
            else {
                int open = baldurOpenNative([NSString stringWithUTF8String:argv[1]], &gpu);
                if (open) return open;
            }
            if (!gpu) return baldurNativeError(8,"device");
            int rc;
            if (argc == 2) rc = probe(gpu);
            else if (!strcmp(argv[2], "draw")) rc = render(gpu,256,128,1);
            else if (!strcmp(argv[2], "1080p")) rc = render(gpu,1920,1080,120);
            else if (!strcmp(argv[2], "4k")) rc = render(gpu,3840,2160,120);
            else return baldurNativeError(2,"mode");
            if (!rc) puts(system ? "PASS system Metal" : "PASS NativeMetal V2 Adreno 840");
            return rc;
        } @catch (NSException *exception) {
            return baldurNativeError(19, "exception", exception.description.UTF8String);
        }
    }
}
