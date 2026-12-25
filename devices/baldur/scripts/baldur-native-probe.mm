// SPDX-License-Identifier: MIT
// Standalone, process-local NativeMetal V2 smoke test for Baldur / Adreno 840.
// xcrun --sdk macosx clang++ -target arm64e-apple-macos27.0 -O2 -std=c++17 -fobjc-arc -framework Foundation -framework Metal -framework IOKit baldur-native-probe.mm -o baldur-native-probe
// codesign --force --sign - baldur-native-probe
// ./baldur-native-probe /absolute/staging/NativeAdrenoMetal.bundle
#import "BaldurNativeDevice.h"

#import <objc/runtime.h>
#include <algorithm>
#include <cmath>
#include <time.h>
#include <utility>
#include <vector>

// Read the layout tag only from the experiment's own NMV2Texture objects.
// Never infer a layout from the requested flags or inspect Apple textures.
static int nativeLayout(id<MTLTexture> tex) {
    Class cls = objc_lookUpClass("NMV2Texture");
    if (!cls || object_getClass(tex) != cls) return -1;
    Ivar field = class_getInstanceVariable(cls, "_layout");
    if (!field || !ivar_getTypeEncoding(field) ||
        strcmp(ivar_getTypeEncoding(field), @encode(uint16_t))) return -1;
    const ptrdiff_t off = ivar_getOffset(field);
    if (off < 0 || size_t(off) + sizeof(uint16_t) > class_getInstanceSize(cls)) return -1;
    uint16_t layout = 0;
    memcpy(&layout, static_cast<const uint8_t *>((__bridge const void *)tex) + off, sizeof layout);
    return layout;
}

// Exercise rasterization and CPU readback without creating a layer or presenting.
enum class Scene { Squares, Strips, Layers, Textures12, Views12, Buffers, Private };
static int render(id<MTLDevice> gpu, unsigned w, unsigned h, unsigned frames,
                  Scene scene = Scene::Squares, unsigned widePasses = 156) {
    const bool buffers = scene == Scene::Buffers;
    const bool views = scene == Scene::Views12;
    const bool wide = views || scene == Scene::Textures12;
    const bool layers = wide || scene == Scene::Layers;
    const bool offscreen = scene == Scene::Private;
    const bool strips = scene != Scene::Squares && !offscreen;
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
    // A wider resource working set exercises the batch planner separately
    // from the two-texture desktop probe. Each byte depends on three slots.
    if (offscreen) source = [source stringByAppendingString:@R"msl(
        fragment float4 paint(float4 p [[position]], constant uint& frame [[buffer(0)]]) {
            const uint2 xy = uint2(p.xy);
            uint3 v = uint3(xy.x + 17u * frame, xy.y + 7u * frame,
                            (xy.x >> 4) ^ (xy.y >> 3) ^ frame);
            return float4(float3(v & 255u) / 255.f, 1.f);
        }
        fragment float4 readBack(float4 p [[position]], texture2d<float, access::read> image [[texture(0)]]) {
            const uint2 xy = uint2(p.xy);
            return image.read(uint2(image.get_width() - 1u - xy.x, xy.y));
        }
    )msl"];
    else if (buffers) source = [source stringByAppendingString:@R"msl(
        struct Out { float4 position [[position]]; float2 key; };
        vertex Out bufferedCorner(uint id [[vertex_id]], constant uint2& a [[buffer(0)]]) {
            Out result;
            result.position = float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
            result.key = float2(a);
            return result;
        }
        fragment float4 bufferedPixel(Out p [[stage_in]], constant uint2& b [[buffer(0)]]) {
            uint2 xy = uint2(p.position.xy) & 63u;
            uint2 a = uint2(p.key + 0.5f);
            return float4((uint4(a,b) + uint4(xy,xy.yx)) & 255u) / 255.f;
        }
    )msl"];
    else if (wide) source = [source stringByAppendingString:@R"msl(
        #define TEX(n) texture2d<float, access::read> t##n [[texture(n)]]
        fragment float4 sampleTwelve(float4 p [[position]], TEX(0), TEX(1), TEX(2), TEX(3),
                                     TEX(4), TEX(5), TEX(6), TEX(7), TEX(8), TEX(9), TEX(10), TEX(11)) {
            uint2 xy = uint2(p.xy) & 63u;
            #define ID(n) uint(t##n.read(xy).r * 255.f + 0.5f)
            uint4 a = uint4(ID(0), ID(1), ID(2), ID(3));
            uint4 b = uint4(ID(4), ID(5), ID(6), ID(7));
            uint4 c = uint4(ID(8), ID(9), ID(10), ID(11));
            uint4 code = a + b * 3u + c * 7u;
            code += uint4(xy.x, xy.y, xy.y, xy.x);
            return float4(code & 255u) / 255.f;
        }
    )msl"];
    else if (layers) source = [source stringByAppendingString:@R"msl(
        fragment float4 samplePair(float4 p [[position]], texture2d<float> a [[texture(0)]],
                                   texture2d<float> b [[texture(1)]]) {
            constexpr sampler point(coord::normalized, address::clamp_to_edge, filter::nearest);
            float2 uv = (float2(uint2(p.xy) & 63u) + 0.5f) / 64.f;
            float4 x = a.sample(point, uv), y = b.sample(point, uv);
            return float4(x.r, y.r, x.b, y.g);
        }
    )msl"];
    NSError *error = nil;
    auto lib = [gpu newLibraryWithSource:source options:nil error:&error];
    if (!lib) return baldurNativeError(21, "MSL-render", error.description.UTF8String);
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:(buffers ? @"bufferedCorner" : @"corner")];
    d.fragmentFunction = [lib newFunctionWithName:(buffers ? @"bufferedPixel" :
        wide ? @"sampleTwelve" : layers ? @"samplePair" : offscreen ? @"paint" : @"squares")];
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
    id<MTLTexture> intermediate = nil;
    id<MTLRenderPipelineState> samplePipeline = nil;
    if (offscreen) {
        td.storageMode = MTLStorageModePrivate;
        intermediate = [gpu newTextureWithDescriptor:td];
        d.fragmentFunction = [lib newFunctionWithName:@"readBack"];
        samplePipeline = [gpu newRenderPipelineStateWithDescriptor:d error:&error];
        if (!intermediate || !samplePipeline)
            return baldurNativeError(22, "private-target", error.description.UTF8String);
        const int priv = nativeLayout(intermediate), shared = nativeLayout(target);
        const char *expect = getenv("BALDUR_EXPECT_TEX");
        printf("stage=private-rt private_layout=%d shared_layout=%d size=%ux%u\n",priv,shared,w,h);
        if (expect && ((!strcmp(expect,"0") && priv != 0) || (!strcmp(expect,"3") && priv != 3) ||
                       (strcmp(expect,"0") && strcmp(expect,"3")) || shared != 0))
            return baldurNativeError(30, "texture-layout", "expected private 0 or 3 and shared 0");
    }
    // Four sweeps of 92 sources with different partners. Change both bindings
    // across frames so a stale tile fails even if it came from the same draw.
    constexpr unsigned pool = 192;
    const unsigned count = wide ? pool : 92, draws = buffers ? 720 : wide ? 864 : 4*count;
    const unsigned passes = buffers ? 144 : wide ? widePasses : 66;
    if ((layers || buffers) && (!passes || passes > draws || w != 512 || h*2 != draws)) return baldurNativeError(28, "layers-size");
    auto textureFor = [](unsigned frame, unsigned draw, unsigned slot) {
        return (7*draw + 13*frame + slot*(17 + 2*((draw/pool)%2))) % pool;
    };
    auto pairFor = [count](unsigned frame, unsigned draw) {
        unsigned a = (draw + 13*frame) % count;
        return std::make_pair(a, (a + 1 + 17*(draw/count)) % count);
    };
    // Five draws per pass. Rebind the same object at changing offsets,
    // then change objects. In alternate passes freeze one stage, change
    // both, or share a table across stages. Both use slot zero.
    constexpr unsigned tableCount = 8, rowBytes = 256;
    id<MTLBuffer> tables[tableCount] = {};
    auto binding = [](unsigned i, unsigned col, unsigned stage) {
        const unsigned mode = (col/5)%4;
        if (mode == stage) col -= col%5;
        const unsigned shift = mode == 3 ? 0 : stage*5;
        const unsigned table = (i + (col/5)*3 + (col%5 >= 3 ? 2 : 0) + shift) % tableCount;
        // In the first warm-up also replace an object at the exact same offset.
        if (i == 0 && col%5 == 3) --col;
        const unsigned row = (i*17 + col*(stage ? 37u : 23u) + stage*59) & 255u;
        return std::make_pair(table,row);
    };
    if (buffers) {
        for (unsigned n=0; n<tableCount; ++n) {
            tables[n] = [gpu newBufferWithLength:256*rowBytes options:MTLResourceStorageModeShared];
            if (!tables[n] || !tables[n].contents) return baldurNativeError(29, "buffer-table");
            auto *base = static_cast<uint32_t *>(tables[n].contents);
            for (unsigned row=0; row<256; ++row) {
                base[row*rowBytes/4] = 1+n;
                base[row*rowBytes/4+1] = row;
            }
        }
        printf("stage=buffers tables=%u passes=%u draws=%u\n",tableCount,passes,draws);
    }
    // Same workload as textures12. One imported buffer supplies 192
    // disjoint, 16 KiB-aligned views so each bind carries a physical range.
    constexpr size_t tileBytes = 64 * 64 * 4;
    id<MTLTexture> inputs[pool] = {};
    id<MTLBuffer> storage = nil;
    if (views) {
        void *base = nullptr;
        if (posix_memalign(&base, tileBytes, tileBytes*pool) != 0)
            return baldurNativeError(27, "views-allocation");
        NSData *owner = [NSData dataWithBytesNoCopy:base length:tileBytes*pool freeWhenDone:YES];
        if (!owner) return baldurNativeError(27, "views-owner");
        storage = [gpu newBufferWithBytesNoCopy:base length:tileBytes*pool
                         options:MTLResourceStorageModeShared
                     deallocator:^(void *, NSUInteger) { (void)owner; }];
        if (!storage || storage.contents != base) return baldurNativeError(27, "views-import");
    }
    if (layers) {
        td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                               width:64 height:64 mipmapped:NO];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead;
        std::vector<uint32_t> tile(64*64);
        for (unsigned t = 0; t < count; ++t) {
            inputs[t] = views ? [storage newTextureWithDescriptor:td offset:t*tileBytes bytesPerRow:64*4]
                              : [gpu newTextureWithDescriptor:td];
            if (views && inputs[t].buffer != storage) return baldurNativeError(27, "views-parent");
            if (!inputs[t]) return baldurNativeError(27, "layer-input");
            for (unsigned y = 0; y < 64; ++y) for (unsigned x = 0; x < 64; ++x)
                tile[y*64+x] = 0xff000000u | ((t+1)<<16) | ((128+y)<<8) | (1+x);
            [inputs[t] replaceRegion:MTLRegionMake2D(0,0,64,64) mipmapLevel:0
                           withBytes:tile.data() bytesPerRow:64*4];
        }
        if (views) printf("backing=nocopy bytes=%zu views=%u\n",tileBytes*pool,count);
        printf("stage=layers textures=%u passes=%u draws=%u samples=%u\n",count,passes,draws,wide ? 12 : 2);
    }
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = intermediate ?: target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    MTLRenderPassDescriptor *samplePass = nil;
    if (offscreen) {
        samplePass = [MTLRenderPassDescriptor renderPassDescriptor];
        samplePass.colorAttachments[0].texture = target;
        samplePass.colorAttachments[0].loadAction = MTLLoadActionClear;
        samplePass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,1,1);
        samplePass.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    std::vector<uint32_t> pixels(w*h);
    std::vector<uint64_t> times, encode, commit, wait;
    std::vector<uint64_t> dispatch, worker, completion, wake;
    for (auto samples : {&times, &encode, &commit, &wait, &dispatch, &worker, &completion, &wake})
        samples->reserve(frames);
    Class nativeBuffer = NSClassFromString(@"NMV2CommandBuffer");
    printf("stage=draw device=%s width=%u height=%u frames=%u\n", gpu.name.UTF8String,w,h,frames);
    const unsigned warmup = frames > 1 ? 6 : 0;
    for (unsigned i = 0; i < warmup + frames; i++) @autoreleasepool {
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        auto cb = [q commandBuffer];
        // Reproduce the encoder count and scissor changes of a busy desktop
        // without depending on WindowServer. Each band must survive later loads.
        for (unsigned band = 0; band < (strips ? passes : 1u); ++band) {
            pass.colorAttachments[0].loadAction = band ? MTLLoadActionLoad : MTLLoadActionClear;
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            if (!enc) return baldurNativeError(24, "render-encoder");
            [enc setRenderPipelineState:pipeline];
            const unsigned first = (layers || buffers) ? band*draws/passes : 0;
            const unsigned end = (layers || buffers) ? (band+1)*draws/passes : (strips ? 6u : 1u);
            for (unsigned col = first; col < end; ++col) {
                if (layers || buffers) {
                    [enc setScissorRect:MTLScissorRect{(col%8)*64u,(col/8)*4u,64u,4u}];
                    if (buffers) {
                        auto [v,vr] = binding(i,col,0);
                        auto [f,fr] = binding(i,col,1);
                        if (col%5 == 2) {
                            [enc setVertexBufferOffset:vr*rowBytes atIndex:0];
                            [enc setFragmentBufferOffset:fr*rowBytes atIndex:0];
                        } else {
                            [enc setVertexBuffer:tables[v] offset:vr*rowBytes atIndex:0];
                            [enc setFragmentBuffer:tables[f] offset:fr*rowBytes atIndex:0];
                        }
                    } else if (wide) {
                        for (unsigned slot = 0; slot < 12; ++slot)
                            [enc setFragmentTexture:inputs[textureFor(i,col,slot)] atIndex:slot];
                    } else {
                        auto [a,b] = pairFor(i,col);
                        [enc setFragmentTexture:inputs[a] atIndex:0];
                        [enc setFragmentTexture:inputs[b] atIndex:1];
                    }
                } else {
                    if (strips) [enc setScissorRect:MTLScissorRect{col*64u,band*4u,64u,4u}];
                    // Alternate the clear-only edge, including non-tile-aligned corners.
                    if (offscreen) [enc setScissorRect:MTLScissorRect{1u+(i&1u),2u,w-4u,h-5u}];
                    const unsigned phase = i + band + col;
                    [enc setFragmentBytes:&phase length:sizeof(phase) atIndex:0];
                }
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
        }
        if (offscreen) {
            auto enc = [cb renderCommandEncoderWithDescriptor:samplePass];
            if (!enc) return baldurNativeError(24, "private-read-encoder");
            [enc setRenderPipelineState:samplePipeline];
            [enc setFragmentTexture:intermediate atIndex:0];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
        }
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
            // This NativeMetal backend records CLOCK_UPTIME_RAW at worker
            // entry, scheduling and completion. Its worker can run before
            // commit returns, so partition from the end of encoding instead.
            // Read only after the timed region, before pixel readback.
            if (nativeBuffer && object_getClass(cb) == nativeBuffer) {
                const double k0 = cb.kernelStartTime, k1 = cb.kernelEndTime;
                const double g0 = cb.GPUStartTime, g1 = cb.GPUEndTime;
                if (k0 > 0 && k0 <= k1 && k1 == g0 && g0 <= g1 &&
                    k0 >= double(encoded) * 1e-9 && g1 <= double(finished) * 1e-9) {
                    const uint64_t a = std::llround(k0 * 1e9);
                    const uint64_t b = std::llround(k1 * 1e9);
                    const uint64_t c = std::llround(g1 * 1e9);
                    if (encoded <= a && a <= b && b <= c && c <= finished) {
                        dispatch.push_back(a - encoded);
                        worker.push_back(b - a);
                        completion.push_back(c - b);
                        wake.push_back(finished - c);
                    }
                }
            }
        }
        if (offscreen || strips || i < 2 || i+1 == frames+warmup) {
            [target getBytes:pixels.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            unsigned mismatches = 0;
            for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
                const unsigned phase = strips ? i + y/4 + x/64 : i;
                uint32_t wanted = (((x>>4) ^ (y>>4) ^ phase) & 1) ? 0xffff0000u : 0xff00ff00u;
                if (offscreen) {
                    const unsigned sx = w-1-x, first = 1+(i&1);
                    const bool painted = sx >= first && sx < first+w-4 && y >= 2 && y < h-3;
                    wanted = painted ? 0xff000000u | (((sx+17*i)&255u)<<16) |
                                       (((y+7*i)&255u)<<8) | (((sx>>4)^(y>>3)^i)&255u) : 0xff0000ffu;
                    if (pixels[y*w+x] != wanted && !mismatches)
                        printf("private-first i=%u x=%u y=%u wanted=%08x got=%08x\n",i,x,y,wanted,pixels[y*w+x]);
                }
                if (layers || buffers) {
                    const unsigned draw = (y/4)*8 + x/64;
                    if (buffers) {
                        auto [v,vr] = binding(i,draw,0);
                        auto [f,fr] = binding(i,draw,1);
                        wanted = (((fr+(x&63))&255u)<<24) | ((1+v+(x&63))<<16) |
                                 (((vr+(y&63))&255u)<<8) | (1+f+(y&63));
                    } else if (wide) {
                        auto byte = [&](unsigned channel, unsigned coord) {
                            auto idAt = [&](unsigned slot) { return textureFor(i,draw,slot)+1; };
                            return (idAt(channel) + 3*idAt(channel+4) + 7*idAt(channel+8) + (coord&63)) & 255u;
                        };
                        wanted = (byte(3,x)<<24) | (byte(0,x)<<16) | (byte(1,y)<<8) | byte(2,y);
                    } else {
                        auto [a,b] = pairFor(i,draw);
                        // Little-endian BGRA bytes encode local x, both source IDs and local y.
                        wanted = ((128u+(y&63))<<24) | ((a+1)<<16) | ((b+1)<<8) | (1+(x&63));
                    }
                    if (pixels[y*w+x] != wanted && !mismatches)
                        printf("layers-first x=%u y=%u wanted=%08x got=%08x\n",x,y,wanted,pixels[y*w+x]);
                }
                if (pixels[y*w+x] != wanted) ++mismatches;
            }
            if ((!strips && !offscreen) || mismatches || i+1 == frames+warmup)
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
    // Scheduling to completion includes queue and fence latency. These
    // software timestamps do not measure on-chip execution in isolation.
    printf("timeline valid=%zu frames=%zu\n", dispatch.size(), times.size());
    if (!dispatch.empty() && dispatch.size() == times.size()) {
        describe("encodeEndToWorker", dispatch);
        describe("workerToSchedule", worker);
        describe("scheduleToComplete", completion);
        describe("completeToReturn", wake);
    }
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

// Approximate the small single-channel masks and half-float intermediates
// observed in NotificationCenter. Exercise 63 scissored draws, swapping
// mask, constants and clear contents without changing pipeline. A second
// pass immediately samples the result. No Apple glyphs or screenshots.
static int maskChain(id<MTLDevice> gpu, unsigned tiles, bool fixed=false, bool indexed=false) {
    constexpr unsigned w=576, h=224, side=64;
    NSString *source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        vertex float4 corner(uint id [[vertex_id]]) {
            return float4(id==1?3.f:-1.f, id==2?3.f:-1.f, 0, 1);
        }
        fragment float4 mask(float4 pos [[position]], texture2d<float> tex [[texture(0)]],
                             constant uint& phase [[buffer(0)]]) {
            constexpr sampler point(coord::normalized, address::clamp_to_edge, filter::nearest);
            float2 uv=(float2(uint2(pos.xy) & 63u)+0.5f)/64.f;
            float a=tex.sample(point,uv).r;
            return float4(a, phase & 1u ? 1.f-a : a, phase & 2u ? 0.25f : 0.75f, 1.f);
        }
        fragment float4 flatten(float4 pos [[position]], texture2d<float> tex [[texture(0)]]) {
            constexpr sampler linear(coord::normalized, address::clamp_to_edge, filter::linear);
            return tex.sample(linear,pos.xy/float2(576,224));
        }
    )msl";
    if (indexed)
        source=[source stringByAppendingString:@"\nfragment float4 contribution() { return float4(1.f/64.f); }\n"];
    NSError *err=nil;
    auto lib=[gpu newLibraryWithSource:source options:nil error:&err];
    if (!lib) return baldurNativeError(31,"mask-library",err.description.UTF8String);
    auto makePipeline = [&](NSString *fn, MTLPixelFormat fmt) {
        auto desc=[MTLRenderPipelineDescriptor new];
        desc.vertexFunction=[lib newFunctionWithName:@"corner"];
        desc.fragmentFunction=[lib newFunctionWithName:fn];
        desc.colorAttachments[0].pixelFormat=fmt;
        if (indexed) {
            auto color=desc.colorAttachments[0];
            color.blendingEnabled=YES;
            color.rgbBlendOperation=MTLBlendOperationAdd;
            color.alphaBlendOperation=MTLBlendOperationAdd;
            color.sourceRGBBlendFactor=MTLBlendFactorOne;
            color.destinationRGBBlendFactor=MTLBlendFactorOne;
            color.sourceAlphaBlendFactor=MTLBlendFactorOne;
            color.destinationAlphaBlendFactor=MTLBlendFactorOne;
        }
        NSError *error=nil;
        auto ps=[gpu newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!ps) baldurNativeError(32,"mask-pipeline",error.description.UTF8String);
        return ps;
    };
    auto makeTex = [&](MTLPixelFormat fmt, unsigned width, unsigned height, bool render) {
        auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:width height:height mipmapped:NO];
        td.storageMode=MTLStorageModeShared;
        td.usage=render ? (MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead) : MTLTextureUsageShaderRead;
        return [gpu newTextureWithDescriptor:td];
    };
    auto q=[gpu newCommandQueue];
    if (indexed) {
        // No warm-up. Keep the entire run eligible for indexed batching after draw 0.
        // The expected sum and every intermediate value are exact in binary16.
        constexpr unsigned width=64, height=32, draws=62;
        const uint16_t triangle[]={0,1,2};
        auto indices=[gpu newBufferWithBytes:triangle length:sizeof(triangle) options:MTLResourceStorageModeShared];
        auto ps=makePipeline(@"contribution",MTLPixelFormatRGBA16Float);
        auto target=makeTex(MTLPixelFormatRGBA16Float,width,height,true);
        if (!q || !indices || !ps || !target) return baldurNativeError(41,"indexed-resources");
        auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture=target;
        pass.colorAttachments[0].loadAction=MTLLoadActionClear;
        pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,0,0);
        pass.colorAttachments[0].storeAction=MTLStoreActionStore;
        std::vector<__fp16> pixels(width*height*4);
        unsigned failures=0;
        for (unsigned frame=0;frame<12;++frame) @autoreleasepool {
            auto cb=[q commandBuffer];
            auto enc=[cb renderCommandEncoderWithDescriptor:pass];
            if (!cb || !enc) return baldurNativeError(42,"indexed-encoder");
            [enc setRenderPipelineState:ps];
            for (unsigned i=0;i<draws;++i)
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3
                                 indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:0];
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status!=MTLCommandBufferStatusCompleted || cb.error)
                return baldurNativeError(43,"indexed-command",cb.error.description.UTF8String);
            std::fill(pixels.begin(),pixels.end(),-1.f);
            [target getBytes:pixels.data() bytesPerRow:width*8
                  fromRegion:MTLRegionMake2D(0,0,width,height) mipmapLevel:0];
            unsigned bad=0;
            for (unsigned p=0;p<width*height;++p) {
                const auto *rgba=&pixels[p*4];
                bool mismatch=false;
                for (unsigned c=0;c<4;++c) mismatch|=float(rgba[c])*64.f!=draws;
                if (mismatch && !bad)
                    printf("indexed-first x=%u y=%u counts=%.3f,%.3f,%.3f,%.3f\n",
                           p%width,p/width,rgba[0]*64.f,rgba[1]*64.f,rgba[2]*64.f,rgba[3]*64.f);
                bad+=mismatch;
            }
            printf("indexed frame=%u pixels=%u draws=%u count=%.3f bad=%u\n",
                   frame,width*height,draws,pixels[0]*64.f,bad);
            failures+=bad;
        }
        return failures?44:0;
    }
    auto compose=makePipeline(@"mask",MTLPixelFormatRGBA16Float);
    auto final=makePipeline(@"flatten",MTLPixelFormatBGRA8Unorm);
    auto half=makeTex(MTLPixelFormatRGBA16Float,w,h,true);
    auto dst=makeTex(MTLPixelFormatBGRA8Unorm,w,h,true);
    if (!q || !compose || !final || !half || !dst) return 32;
    id<MTLTexture> masks[4];
    auto pattern = [](unsigned x,unsigned y,unsigned m,unsigned frame) {
        return ((x*5u+y*3u+frame*11u+(x>>2)*m)^(m*13u+y/8u))&7u;
    };
    for (unsigned i=0;i<4;++i) {
        masks[i]=makeTex(MTLPixelFormatR16Float,side,side,false);
        if (!masks[i]) return 33;
    }
    auto encoder = [](id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> ps) {
        auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture=target;
        pass.colorAttachments[0].loadAction=MTLLoadActionClear;
        pass.colorAttachments[0].storeAction=MTLStoreActionStore;
        pass.colorAttachments[0].clearColor=MTLClearColorMake(1,0,1,0);
        auto enc=[cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:ps];
        return enc;
    };
    std::vector<uint8_t> out(w*h*4);
    std::vector<__fp16> values(side*side),mid(w*h*4);
    unsigned failures=0;
    for (unsigned frame=0;frame<12;++frame) @autoreleasepool {
        for (unsigned m=0;m<4;++m) {
            for (unsigned y=0;y<side;++y) for (unsigned x=0;x<side;++x)
                values[y*side+x]=pattern(x,y,m,frame)*0.125f;
            [masks[m] replaceRegion:MTLRegionMake2D(0,0,side,side) mipmapLevel:0
                         withBytes:values.data() bytesPerRow:side*2];
        }
        auto cb=[q commandBuffer];
        auto enc=encoder(cb,half,compose);
        if (!cb || !enc) return 34;
        for (unsigned i=0;i<tiles;++i) {
            const uint32_t phase=(fixed?0:i)+frame*3;
            const MTLScissorRect r={(i%9)*64,(i/9)*32,64,32};
            [enc setScissorRect:r];
            if (!fixed || !i) {
                [enc setFragmentTexture:masks[phase&3] atIndex:0];
                [enc setFragmentBytes:&phase length:sizeof(phase) atIndex:0];
            }
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [enc endEncoding];
        enc=encoder(cb,dst,final);
        if (!enc) return 35;
        [enc setFragmentTexture:half atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status!=MTLCommandBufferStatusCompleted)
            return baldurNativeError(36,"mask-command",cb.error.description.UTF8String);
        [half getBytes:mid.data() bytesPerRow:w*8 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
        [dst getBytes:out.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
        unsigned midBad=0,bad=0,clear=0;
        uint64_t missing=0;
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
            unsigned i=4*(y*w+x),phase=(fixed?0:(y/32)*9+x/64)+frame*3;
            // The 62-tile variant deliberately leaves the final rectangle
            // untouched. Check the clear value there as well.
            bool drawn=(y/32)*9+x/64<tiles;
            float a=pattern(x%side,y%side,phase&3,frame)*0.125f;
            float rgba[]={a,(phase&1)?1.f-a:a,(phase&2)?.25f:.75f,1.f};
            if (!drawn) { rgba[0]=rgba[2]=1.f; rgba[1]=rgba[3]=0.f; }
            bool broken=false,mismatch=false;
            for (unsigned c=0;c<4;++c) {
                float v=mid[i+c];
                broken |= !std::isfinite(v) || std::fabs(v-rgba[c])>0.001f;
                mismatch |= std::abs(int(out[i+(c==3?3:2-c)])-int(rgba[c]*255.f+0.5f))>1;
            }
            if ((broken || mismatch) && !midBad && !bad)
                printf("mask-first x=%u y=%u R=%.3f/%.3f bgra=%u,%u,%u,%u\n",x,y,float(mid[i]),a,
                       out[i],out[i+1],out[i+2],out[i+3]);
            if (broken) {
                missing |= uint64_t(1)<<((y/32)*9+x/64);
                clear+=mid[i]==1 && mid[i+1]==0 && mid[i+2]==1 && mid[i+3]==0;
            }
            midBad+=broken;
            bad+=mismatch;
        }
        printf("mask frame=%u pixels=%u half_bad=%u bgra_bad=%u clear=%u tiles=%016llx\n",
               frame,w*h,midBad,bad,clear,(unsigned long long)missing);
        failures+=midBad+bad;
    }
    return failures?37:0;
}

// Exercise metal blits rather than a shader decoder. BC7 has a 16-byte
// payload per 4x4 block. Every check includes untouched blocks and padding.
static int bc7(id<MTLDevice> gpu, bool byteOffset) {
    if (!gpu.supportsBCTextureCompression) return baldurNativeError(30,"bc7-unsupported");
    // Offset 1 and an interior non-block extent are NativeMetal regression
    // inputs. Do not send these extension cases to other Metal implementations.
    if (byteOffset && (object_getClass(gpu) != objc_lookUpClass("NMV2MetalDevice") ||
                       ![gpu.name containsString:@"Adreno 840"]))
        return baldurNativeError(31,"bc7-offset-requires-nmv2-a840");

    id<MTLCommandQueue> queue = [gpu newCommandQueue];
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm width:32 height:16 mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageShaderRead;
    if (!queue || !td) return baldurNativeError(32,"bc7-queue");
    for (unsigned pass=0; pass<4; ++pass) @autoreleasepool {
        const bool rect = (pass & 1) != 0, padded = (pass & 2) != 0;
        const unsigned offset = byteOffset ? 1 : (padded ? 256 : 0);
        const unsigned pitch = padded ? 256 : (rect ? 64 : 128);
        const unsigned rows = rect ? 2 : 4;
        const unsigned width = rect ? (byteOffset ? 10 : 12) : 32;
        const unsigned height = rect ? (byteOffset ? 6 : 8) : 16;
        const unsigned span = pitch * rows;
        const unsigned total = offset + span + 64;
        const unsigned srcX = rect ? 2 : 0, srcY = rect ? 1 : 0;
        const unsigned dstX = rect ? 4 : 2, dstY = rect ? 2 : 1;
        const unsigned blocks = (width+3)/4;
        std::vector<uint8_t> src(total,0xea), expected(total,0x69);
        std::vector<uint8_t> a(512,0x39), b(512,0x87), actual(512);
        id<MTLTexture> ta = [gpu newTextureWithDescriptor:td];
        id<MTLTexture> tb = [gpu newTextureWithDescriptor:td];
        id<MTLBuffer> up = [gpu newBufferWithLength:total options:MTLResourceStorageModeShared];
        id<MTLBuffer> down = [gpu newBufferWithLength:total options:MTLResourceStorageModeShared];
        if (!ta || !tb || !up.contents || !down.contents) return baldurNativeError(33,"bc7-allocation");
        const MTLRegion full = MTLRegionMake2D(0,0,32,16);
        [ta replaceRegion:full mipmapLevel:0 withBytes:a.data() bytesPerRow:128];
        [tb replaceRegion:full mipmapLevel:0 withBytes:b.data() bytesPerRow:128];
        memset(down.contents,0x69,total);
        for (unsigned row=0;row<rows;++row) {
            const unsigned start = offset+row*pitch;
            for (unsigned i=0;i<blocks*16;++i)
                src[start+i] = uint8_t(i*7+row*29+pass*31+3);
            memcpy(expected.data()+start,src.data()+start,blocks*16);
            memcpy(a.data()+(srcY+row)*128+srcX*16,src.data()+start,blocks*16);
        }
        memcpy(up.contents,src.data(),total);
        const unsigned x = rect ? srcX : 1, y = rect ? srcY : 1;
        for (unsigned row=0;row<2;++row)
            memcpy(b.data()+(dstY+row)*128+dstX*16,a.data()+(y+row)*128+x*16,rect ? 48 : 64);

        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        if (!blit) return baldurNativeError(34,"bc7-encoder");
        const MTLSize size = MTLSizeMake(width,height,1);
        const MTLOrigin origin = MTLOriginMake(srcX*4,srcY*4,0);
        [blit copyFromBuffer:up sourceOffset:offset sourceBytesPerRow:pitch sourceBytesPerImage:span
                  sourceSize:size toTexture:ta destinationSlice:0 destinationLevel:0 destinationOrigin:origin];
        [blit copyFromTexture:ta sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(x*4,y*4,0)
                   sourceSize:(rect ? size : MTLSizeMake(16,8,1)) toTexture:tb destinationSlice:0
             destinationLevel:0 destinationOrigin:MTLOriginMake(dstX*4,dstY*4,0)];
        [blit copyFromTexture:ta sourceSlice:0 sourceLevel:0 sourceOrigin:origin sourceSize:size
                     toBuffer:down destinationOffset:offset destinationBytesPerRow:pitch destinationBytesPerImage:span];
        [blit endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error)
            return baldurNativeError(35,"bc7-command",cmd.error.localizedDescription.UTF8String);

        auto equal = [&](const char *part, const void *ptr, const std::vector<uint8_t> &want) {
            const auto *got = static_cast<const uint8_t *>(ptr);
            for (size_t i=0; i<want.size(); ++i) if (got[i]!=want[i]) {
                fprintf(stderr,"bc7 pass=%u part=%s byte=%zu expected=%u got=%u\n",
                        pass,part,i,unsigned(want[i]),unsigned(got[i]));
                return false;
            }
            return true;
        };
        bool ok = equal("upload",up.contents,src);
        ok &= equal("download",down.contents,expected);
        [ta getBytes:actual.data() bytesPerRow:128 fromRegion:full mipmapLevel:0];
        ok &= equal("texture-A",actual.data(),a);
        std::fill(actual.begin(),actual.end(),0u);
        [tb getBytes:actual.data() bytesPerRow:128 fromRegion:full mipmapLevel:0];
        ok &= equal("texture-B",actual.data(),b);
        if (!ok) return baldurNativeError(36,"bc7-data");
        printf("bc7 offset=%u pitch=%u size=%ux%u blocks=%ux%u checked=%u\n",
               offset,pitch,width,height,blocks,rows,total*2+1024);
    }
    return 0;
}

// Keep every other mip and array slice observable when copying a whole level.
// Compare the compressed bytes directly. No decoder or rendering is involved.
static int bc7Mips(id<MTLDevice> gpu) {
    if (!gpu.supportsBCTextureCompression) return baldurNativeError(30,"bc7-unsupported");
    id<MTLCommandQueue> q = [gpu newCommandQueue];
    if (!q) return baldurNativeError(32,"bc7-queue");
    for (unsigned pass = 0; pass < 8; ++pass) @autoreleasepool {
        const unsigned w = pass & 1 ? 12 : 32, h = pass & 1 ? 8 : 16;
        const unsigned srcSlice = (pass >> 1) & 1, dstSlice = 1 - srcSlice;
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBC7_RGBAUnorm width:w height:h mipmapped:YES];
        desc.textureType = MTLTextureType2DArray;
        desc.arrayLength = 2;
        desc.usage = MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> src = [gpu newTextureWithDescriptor:desc];
        if (pass & 4) desc.mipmapLevelCount = 1;
        id<MTLTexture> dst = [gpu newTextureWithDescriptor:desc];
        if (!src || !dst) return baldurNativeError(33,"bc7-mip-allocation");
        size_t checked = 0;
        auto data = [&](bool verify) {
            for (unsigned out = 0; out < 2; ++out) {
                id<MTLTexture> t = out ? dst : src;
                for (unsigned s = 0; s < 2; ++s) for (unsigned m = 0; m < t.mipmapLevelCount; ++m) {
                    const auto region = MTLRegionMake2D(0,0,std::max(w >> m,1u),std::max(h >> m,1u));
                    const size_t pitch = (region.size.width+3)/4*16;
                    const size_t bytes = pitch*((region.size.height+3)/4);
                    const bool copied = verify && out && s == dstSlice && m == 0;
                    const unsigned tag = copied ? srcSlice*32 : out*128 + s*32 + m;
                    std::vector<uint8_t> buf(bytes,0);
                    if (verify) [t getBytes:buf.data() bytesPerRow:pitch bytesPerImage:bytes
                                 fromRegion:region mipmapLevel:m slice:s];
                    for (size_t i = 0; i < bytes; ++i) {
                        uint8_t want = uint8_t(1 + tag + i*29 + (i>>6)*7);
                        if (verify && buf[i] != want) {
                            fprintf(stderr,"bc7-mips pass=%u dst=%u slice=%u mip=%u byte=%zu got=%u want=%u\n",
                                    pass,out,s,m,i,unsigned(buf[i]),unsigned(want));
                            return false;
                        }
                        buf[i] = want;
                    }
                    if (verify) checked += bytes;
                    else [t replaceRegion:region mipmapLevel:m slice:s withBytes:buf.data()
                              bytesPerRow:pitch bytesPerImage:bytes];
                }
            }
            return true;
        };
        data(false);
        id<MTLCommandBuffer> cmd = [q commandBuffer];
        id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
        if (!enc) return baldurNativeError(34,"bc7-mip-encoder");
        [enc copyFromTexture:src sourceSlice:srcSlice sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                  sourceSize:MTLSizeMake(w,h,1) toTexture:dst destinationSlice:dstSlice
            destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted || cmd.error)
            return baldurNativeError(35,"bc7-mip-command",cmd.error.localizedDescription.UTF8String);
        if (!data(true)) return baldurNativeError(36,"bc7-mip-data");
        printf("bc7-mips pass=%u %ux%u slice=%u->%u checked=%zu\n",pass,w,h,srcSlice,dstSlice,checked);
    }
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const bool system = argc >= 2 && !strcmp(argv[1], "--system");
    if (argc < 2 || argc > 3 || (!system && argv[1][0] != '/'))
        return baldurNativeError(2,"usage","baldur-native-probe /path/to/bundle|--system [bc7|bc7-offset|bc7-mips|draw|strips|layers|rt-private|rt-panel|buffers|views12|textures12|textures12-100|textures12-200|1080p|4k|mask|mask62|mask-fixed|indexed]");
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
            else if (!strcmp(argv[2], "bc7")) rc = bc7(gpu,false);
            else if (!strcmp(argv[2], "bc7-offset")) rc = bc7(gpu,true);
            else if (!strcmp(argv[2], "bc7-mips")) rc = bc7Mips(gpu);
            else if (!strcmp(argv[2], "mask")) rc = maskChain(gpu,63);
            else if (!strcmp(argv[2], "mask62")) rc = maskChain(gpu,62);
            else if (!strcmp(argv[2], "mask-fixed")) rc = maskChain(gpu,62,true);
            else if (!strcmp(argv[2], "indexed")) rc = maskChain(gpu,0,false,true);
            else if (!strcmp(argv[2], "draw")) rc = render(gpu,256,128,1);
            else if (!strcmp(argv[2], "rt-private")) rc = render(gpu,1027,577,120,Scene::Private);
            else if (!strcmp(argv[2], "rt-panel")) rc = render(gpu,3040,1904,120,Scene::Private);
            else if (!strcmp(argv[2], "strips")) rc = render(gpu,384,264,120,Scene::Strips);
            else if (!strcmp(argv[2], "layers")) rc = render(gpu,512,184,120,Scene::Layers);
            else if (!strcmp(argv[2], "buffers")) rc = render(gpu,512,360,120,Scene::Buffers);
            else if (!strcmp(argv[2], "views12")) rc = render(gpu,512,432,120,Scene::Views12);
            else if (!strcmp(argv[2], "textures12")) rc = render(gpu,512,432,120,Scene::Textures12);
            // Only the pass boundaries vary. Draw order, inputs, output, load
            // actions after the first clear and submission count stay fixed.
            else if (!strcmp(argv[2], "textures12-100")) rc = render(gpu,512,432,120,Scene::Textures12,100);
            else if (!strcmp(argv[2], "textures12-200")) rc = render(gpu,512,432,120,Scene::Textures12,200);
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
