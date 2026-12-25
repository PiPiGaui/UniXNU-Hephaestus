// SPDX-License-Identifier: MIT
// Standalone, process-local NativeMetal V2 smoke test for Baldur / Adreno 840.
// xcrun --sdk macosx clang++ -target arm64e-apple-macos27.0 -O2 -std=c++17 -fobjc-arc -framework Foundation -framework Metal -framework IOKit baldur-native-probe.mm -o baldur-native-probe
// codesign --force --sign - --pagesize 4096 baldur-native-probe
// ./baldur-native-probe /absolute/staging/NativeAdrenoMetal.bundle [mode] [--telemetry] [--readback=auto|final|all]
#import "BaldurNativeDevice.h"

#import <IOSurface/IOSurface.h>
#import <objc/runtime.h>
#include <algorithm>
#include <cmath>
#include <time.h>
#include <utility>
#include <vector>

@protocol BaldurProbeTelemetry <MTLDevice>
- (NSDictionary<NSString *, NSNumber *> *)nmTelemetrySnapshot;
@end

enum class ReadbackMode { Auto, Final, All };

struct ProbeConfig {
    bool telemetry = false;
    ReadbackMode readback = ReadbackMode::Auto;
};

static const char *readbackModeName(ReadbackMode m) {
    switch (m) {
        case ReadbackMode::Auto: return "auto";
        case ReadbackMode::Final: return "final";
        case ReadbackMode::All: return "all";
    }
    return "auto";
}

static bool parseReadbackMode(const char *s, ReadbackMode &out) {
    if (!s) return false;
    if (!strcmp(s, "auto")) { out = ReadbackMode::Auto; return true; }
    if (!strcmp(s, "final")) { out = ReadbackMode::Final; return true; }
    if (!strcmp(s, "all")) { out = ReadbackMode::All; return true; }
    return false;
}

struct ProbeTelemetry {
    bool valid = false;
    bool has_submit_split = false;
    const char *missing_key = "nmTelemetrySnapshot";
    uint64_t submit_count = 0;
    uint64_t completed_count = 0;
    uint64_t inline_submit_count = 0;
    uint64_t queued_submit_count = 0;
    uint64_t cache_clean_calls = 0;
    uint64_t cache_clean_bytes = 0;
    uint64_t cache_invalidate_calls = 0;
    uint64_t cache_invalidate_bytes = 0;
    uint64_t gmem_pass_count = 0;
    uint64_t sysmem_pass_count = 0;
    uint64_t ubwc_pass_count = 0;
    uint64_t allocated_bytes = 0;
    uint64_t resident_bytes = 0;
};

static ProbeTelemetry readTelemetry(id<MTLDevice> gpu) {
    ProbeTelemetry out{};
    if (![gpu respondsToSelector:@selector(nmTelemetrySnapshot)]) {
        out.missing_key = "nmTelemetrySnapshot";
        return out;
    }
    @try {
        NSDictionary *s = [(id<BaldurProbeTelemetry>)gpu nmTelemetrySnapshot];
        if (![s isKindOfClass:[NSDictionary class]]) {
            out.missing_key = "nmTelemetrySnapshot-nil";
            return out;
        }
        auto reqField = [&](NSString *key, const char *cname, uint64_t &dst) {
            id v = s[key];
            if (![v isKindOfClass:[NSNumber class]]) {
                out.missing_key = cname;
                return false;
            }
            dst = [v unsignedLongLongValue];
            return true;
        };
        if (!reqField(@"submit_count", "submit_count", out.submit_count) ||
            !reqField(@"completed_count", "completed_count", out.completed_count) ||
            !reqField(@"cache_clean_calls", "cache_clean_calls", out.cache_clean_calls) ||
            !reqField(@"cache_clean_bytes", "cache_clean_bytes", out.cache_clean_bytes) ||
            !reqField(@"cache_invalidate_calls", "cache_invalidate_calls", out.cache_invalidate_calls) ||
            !reqField(@"cache_invalidate_bytes", "cache_invalidate_bytes", out.cache_invalidate_bytes) ||
            !reqField(@"gmem_pass_count", "gmem_pass_count", out.gmem_pass_count) ||
            !reqField(@"sysmem_pass_count", "sysmem_pass_count", out.sysmem_pass_count) ||
            !reqField(@"ubwc_pass_count", "ubwc_pass_count", out.ubwc_pass_count) ||
            !reqField(@"allocated_bytes", "allocated_bytes", out.allocated_bytes) ||
            !reqField(@"resident_bytes", "resident_bytes", out.resident_bytes)) {
            out.valid = false;
            return out;
        }
        id inl = s[@"inline_submit_count"];
        id qd = s[@"queued_submit_count"];
        if ([inl isKindOfClass:[NSNumber class]] && [qd isKindOfClass:[NSNumber class]]) {
            out.inline_submit_count = [inl unsignedLongLongValue];
            out.queued_submit_count = [qd unsignedLongLongValue];
            out.has_submit_split = true;
        }
        out.valid = true;
    } @catch (NSException *) {
        out.valid = false;
        out.missing_key = "nmTelemetrySnapshot-exception";
        return out;
    }
    return out;
}

// Report NativeMetal V2 planned/tracked cache counters across a measured loop.
// Note: cache_clean_bytes sums planner/descriptor/dirty-range counts (not
// measured hardware DRAM bandwidth, and excludes backend PM4 IB/ring cleans).
// Diagnostic builds with --submission-timing can additionally log per-submit
// pending_cleans bytes via BALDUR_NATIVE_PHASES=1.
static int verifyAndReportTelemetry(const ProbeConfig &cfg,
                                    const char *modeTag,
                                    const ProbeTelemetry &a,
                                    const ProbeTelemetry &b,
                                    unsigned expectedSubmits,
                                    unsigned midReadbacks,
                                    unsigned targetCleanRearms,
                                    uint64_t targetBoBytes) {
    if (!cfg.telemetry) return 0;
    if (!a.valid || !b.valid)
        return baldurNativeError(71, "telemetry-missing-field",
                                 !a.valid ? a.missing_key : b.missing_key);
    // Check monotonic counters only; allocated_bytes / resident_bytes are live gauges
    // that can legitimately decrease when pending destroys drain.
    if (b.submit_count < a.submit_count ||
        b.completed_count < a.completed_count ||
        b.cache_clean_calls < a.cache_clean_calls ||
        b.cache_clean_bytes < a.cache_clean_bytes ||
        b.cache_invalidate_calls < a.cache_invalidate_calls ||
        b.cache_invalidate_bytes < a.cache_invalidate_bytes ||
        b.gmem_pass_count < a.gmem_pass_count ||
        b.sysmem_pass_count < a.sysmem_pass_count ||
        b.ubwc_pass_count < a.ubwc_pass_count ||
        (a.has_submit_split && b.has_submit_split &&
         (b.inline_submit_count < a.inline_submit_count ||
          b.queued_submit_count < a.queued_submit_count)))
        return baldurNativeError(72, "telemetry-regression", modeTag);

    const uint64_t submits = b.submit_count - a.submit_count;
    const uint64_t completed = b.completed_count - a.completed_count;
    const uint64_t inl = (a.has_submit_split && b.has_submit_split)
                         ? (b.inline_submit_count - a.inline_submit_count) : 0;
    const uint64_t queued = (a.has_submit_split && b.has_submit_split)
                            ? (b.queued_submit_count - a.queued_submit_count) : 0;
    const uint64_t cleanCalls = b.cache_clean_calls - a.cache_clean_calls;
    const uint64_t cleanBytes = b.cache_clean_bytes - a.cache_clean_bytes;
    const uint64_t invCalls = b.cache_invalidate_calls - a.cache_invalidate_calls;
    const uint64_t invBytes = b.cache_invalidate_bytes - a.cache_invalidate_bytes;
    const uint64_t gmemPasses = b.gmem_pass_count - a.gmem_pass_count;
    const uint64_t sysmemPasses = b.sysmem_pass_count - a.sysmem_pass_count;
    const uint64_t ubwcPasses = b.ubwc_pass_count - a.ubwc_pass_count;
    const int64_t allocDelta = int64_t(b.allocated_bytes) - int64_t(a.allocated_bytes);
    const int64_t resDelta = int64_t(b.resident_bytes) - int64_t(a.resident_bytes);

    printf("telemetry mode=%s valid=1 frames=%u readback_mode=%s mid_readbacks=%u "
           "target_clean_rearms=%u target_bo_bytes=%llu submits=%llu completed=%llu "
           "inline=%llu queued=%llu clean_calls=%llu clean_bytes=%llu "
           "inv_calls=%llu inv_bytes=%llu gmem_passes=%llu sysmem_passes=%llu "
           "ubwc_passes=%llu alloc_before=%llu alloc_after=%llu alloc_delta=%lld "
           "resident_before=%llu resident_after=%llu resident_delta=%lld\n",
           modeTag, expectedSubmits, readbackModeName(cfg.readback), midReadbacks,
           targetCleanRearms, (unsigned long long)targetBoBytes,
           (unsigned long long)submits, (unsigned long long)completed,
           (unsigned long long)inl, (unsigned long long)queued,
           (unsigned long long)cleanCalls, (unsigned long long)cleanBytes,
           (unsigned long long)invCalls, (unsigned long long)invBytes,
           (unsigned long long)gmemPasses, (unsigned long long)sysmemPasses,
           (unsigned long long)ubwcPasses,
           (unsigned long long)a.allocated_bytes, (unsigned long long)b.allocated_bytes,
           (long long)allocDelta,
           (unsigned long long)a.resident_bytes, (unsigned long long)b.resident_bytes,
           (long long)resDelta);
    if (expectedSubmits > 0) {
        printf("telemetry-per-frame mode=%s clean_calls=%.2f clean_bytes=%.1f "
               "inv_calls=%.2f inv_bytes=%.1f sysmem_passes=%.2f\n",
               modeTag,
               double(cleanCalls) / double(expectedSubmits),
               double(cleanBytes) / double(expectedSubmits),
               double(invCalls) / double(expectedSubmits),
               double(invBytes) / double(expectedSubmits),
               double(sysmemPasses) / double(expectedSubmits));
    }
    if (submits != expectedSubmits || completed != submits)
        return baldurNativeError(73, "telemetry-submit-completed-mismatch", modeTag);
    return 0;
}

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
                  const ProbeConfig &cfg, const char *modeTag,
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
    const uint64_t targetBpr = (uint64_t(w) * 4ull + 63ull) & ~63ull;
    const uint64_t targetRows = (uint64_t(h) + 3ull) & ~3ull;
    const uint64_t targetBoBytes = (targetBpr * targetRows + 4095ull) & ~4095ull;
    ProbeTelemetry telBefore{}, telAfter{};
    bool targetRearmed = false;
    unsigned midReadbacks = 0, targetCleanRearms = 0;
    for (unsigned i = 0; i < warmup + frames; i++) @autoreleasepool {
        if (cfg.telemetry && i == warmup) telBefore = readTelemetry(gpu);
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
        if (i >= warmup && targetRearmed) ++targetCleanRearms;
        targetRearmed = false;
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
        if (cfg.telemetry && i + 1 == warmup + frames) telAfter = readTelemetry(gpu);
        const bool isEarlyOrFinal = (i < 2) || (i + 1 == frames + warmup);
        const bool doReadback =
            (cfg.readback == ReadbackMode::All) ? true :
            (cfg.readback == ReadbackMode::Final) ? isEarlyOrFinal :
            (offscreen || strips || isEarlyOrFinal);
        if (doReadback) {
            if (i >= warmup && i + 1 < warmup + frames) ++midReadbacks;
            [target getBytes:pixels.data() bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            targetRearmed = true;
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
    return verifyAndReportTelemetry(cfg, modeTag, telBefore, telAfter, frames,
                                    midReadbacks, targetCleanRearms, targetBoBytes);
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

// Exercise repeated Owned Shared CPU-write -> GPU-read/write coherency across
// standalone buffers (>64 KiB, GPU-read-only so owner stays Clean!), small-slab
// buffers (<=64 KiB), ping-pong compute buffers, dynamic replaceRegion: textures,
// plus static read-only Owned buffers, textures, and a Private MTLHeap.
// A 512x384 RenderPass writes a live view (y<256) and a per-frame witness column
// (y>=256) so --readback=final verifies all 120 measured frames with zero mid-readback
// cache_invalidate/target-clean pollution.
static int sharedRw(id<MTLDevice> gpu, unsigned frames, const ProbeConfig &cfg) {
    id<MTLCommandQueue> q = [gpu newCommandQueue];
    if (!q) return baldurNativeError(50, "shared-rw-queue");
    NSString *source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void shared_pingpong(device const uint *src [[buffer(0)]],
                                    device const uint *lut [[buffer(1)]],
                                    device const uint *dynSolo [[buffer(2)]],
                                    device const uint *dynSlab [[buffer(3)]],
                                    device uint *dst [[buffer(4)]],
                                    constant uint &round [[buffer(5)]],
                                    uint i [[thread_position_in_grid]]) {
            uint a = src[i];
            uint b = lut[(i * 13u + round * 7u) & 1048575u];
            uint c = dynSolo[(i * 2u + (round & 1u)) & 32767u];
            uint d = dynSlab[i & 4095u];
            dst[i] = ((a ^ b ^ c ^ d) + (round * 0x9e3779b9u) + (i * 17u + 31u));
        }
        vertex float4 quadCorner(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
        }
        fragment float4 sharedRender(float4 pos [[position]],
                                     device const uint *dynSolo [[buffer(0)]],
                                     device const uint *dynSlab [[buffer(1)]],
                                     constant uint &round [[buffer(2)]],
                                     texture2d<float, access::read> dynTex [[texture(0)]],
                                     texture2d<float, access::read> roTex [[texture(1)]],
                                     texture2d<float, access::read> heapTex [[texture(2)]]) {
            uint2 xy = uint2(pos.xy);
            uint lx = (xy.y >= 256u) ? (((xy.x & 3u) * 16u + ((xy.y - 256u) & 15u)) & 63u) : (xy.x & 63u);
            uint ly = (xy.y >= 256u) ? (((xy.y - 256u) >> 1) & 63u) : (xy.y & 63u);
            uint idx = (ly << 6) | lx;
            uint sSolo = dynSolo[(idx * 7u + round) & 32767u];
            uint sSlab = dynSlab[(idx * 3u + round) & 4095u];
            uint4 td = uint4(dynTex.read(uint2(lx, ly)) * 255.0f + 0.5f);
            uint4 tr = uint4(roTex.read(uint2(lx, ly)) * 255.0f + 0.5f);
            uint4 th = uint4(heapTex.read(uint2(lx, ly)) * 255.0f + 0.5f);
            uint r = (td.r + tr.r + th.r + (sSolo & 255u)) & 255u;
            uint g = (td.g + tr.g + th.g + (sSlab & 255u)) & 255u;
            uint b = (td.b + tr.b + th.b + ((sSolo >> 8) ^ (sSlab >> 8)) + round) & 255u;
            return float4(float(r) / 255.0f, float(g) / 255.0f, float(b) / 255.0f, 1.0f);
        }
    )msl";
    NSError *error = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:nil error:&error];
    if (!lib) return baldurNativeError(51, "shared-rw-msl", error.description.UTF8String);
    id<MTLFunction> cfn = [lib newFunctionWithName:@"shared_pingpong"];
    id<MTLComputePipelineState> cpso = [gpu newComputePipelineStateWithFunction:cfn error:&error];
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"quadCorner"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"sharedRender"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [gpu newRenderPipelineStateWithDescriptor:rpd error:&error];
    if (!cfn || !cpso || !rpso) return baldurNativeError(52, "shared-rw-pso", error.description.UTF8String);

    constexpr uint32_t words = 16384u;       // 64 KiB ping-pong
    constexpr uint32_t soloWords = 32768u;   // 128 KiB standalone (>64 KiB) CPU-write-only / GPU-read-only
    constexpr uint32_t slabWords = 4096u;    // 16 KiB SmallBufferSlab CPU-write-only / GPU-read-only
    constexpr uint32_t lutWords = 1048576u;  // 4 MiB static read-only Owned Shared buffer
    constexpr uint32_t threads = 64u;
    constexpr unsigned roTexCount = 32u, heapTexCount = 16u;
    constexpr unsigned rtW = 512u, rtH = 384u;

    __attribute__((objc_precise_lifetime)) id<MTLBuffer> bufA =
        [gpu newBufferWithLength:words * 4u options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> bufB =
        [gpu newBufferWithLength:words * 4u options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> dynSoloBuf =
        [gpu newBufferWithLength:soloWords * 4u options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> dynSlabBuf =
        [gpu newBufferWithLength:slabWords * 4u options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> staticLut =
        [gpu newBufferWithLength:lutWords * 4u options:MTLResourceStorageModeShared];
    auto *ptrA = static_cast<volatile uint32_t *>(bufA.contents);
    auto *ptrB = static_cast<volatile uint32_t *>(bufB.contents);
    auto *soloPtr = static_cast<volatile uint32_t *>(dynSoloBuf.contents);
    auto *slabPtr = static_cast<volatile uint32_t *>(dynSlabBuf.contents);
    auto *lut = static_cast<uint32_t *>(staticLut.contents);
    if (!ptrA || !ptrB || !soloPtr || !slabPtr || !lut)
        return baldurNativeError(53, "shared-rw-alloc");
    for (uint32_t i = 0; i < lutWords; ++i)
        lut[i] = (i * 0x45d9f3bu) ^ 0xa5a55a5au;

    MTLTextureDescriptor *t64 = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    t64.storageMode = MTLStorageModeShared;
    t64.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> dynTex = [gpu newTextureWithDescriptor:t64];
    id<MTLTexture> roTextures[roTexCount] = {};
    if (!dynTex) return baldurNativeError(53, "shared-rw-dyntex");
    std::vector<uint32_t> tile(64 * 64);
    auto makeStaticPixel = [](unsigned salt, uint32_t lx, uint32_t ly) -> uint32_t {
        uint32_t r = (salt * 19u + lx * 3u + ly) & 255u;
        uint32_t g = (salt * 31u + ly * 5u + 7u) & 255u;
        uint32_t b = (salt * 11u + (lx ^ ly) * 7u) & 255u;
        return 0xff000000u | (r << 16) | (g << 8) | b;
    };
    for (unsigned t = 0; t < roTexCount; ++t) {
        roTextures[t] = [gpu newTextureWithDescriptor:t64];
        if (!roTextures[t]) return baldurNativeError(53, "shared-rw-rotex");
        for (uint32_t y = 0; y < 64; ++y)
            for (uint32_t x = 0; x < 64; ++x)
                tile[y * 64 + x] = makeStaticPixel(100u + t, x, y);
        [roTextures[t] replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0
                           withBytes:tile.data() bytesPerRow:64 * 4];
    }

    // Static read-only Private MTLHeap with 16 sub-allocated 64x64 textures.
    MTLTextureDescriptor *htd = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    htd.storageMode = MTLStorageModePrivate;
    htd.usage = MTLTextureUsageShaderRead;
    MTLSizeAndAlign sa = [gpu heapTextureSizeAndAlignWithDescriptor:htd];
    const NSUInteger align = sa.align ? sa.align : 4096u;
    const NSUInteger stride = ((sa.size + align - 1u) / align) * align;
    MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
    hd.storageMode = MTLStorageModePrivate;
    hd.size = std::max<NSUInteger>(stride * heapTexCount + align * 4u, 512u * 1024u);
    id<MTLHeap> roHeap = [gpu newHeapWithDescriptor:hd];
    id<MTLTexture> heapTextures[heapTexCount] = {};
    if (roHeap) {
        htd.storageMode = roHeap.storageMode;
        htd.cpuCacheMode = roHeap.cpuCacheMode;
        htd.hazardTrackingMode = roHeap.hazardTrackingMode;
        id<MTLTexture> stage = [gpu newTextureWithDescriptor:t64];
        if (!stage) return baldurNativeError(53, "shared-rw-heap-stage");
        for (unsigned h = 0; h < heapTexCount; ++h) {
            heapTextures[h] = [roHeap newTextureWithDescriptor:htd];
            if (!heapTextures[h]) return baldurNativeError(53, "shared-rw-heaptex");
            for (uint32_t y = 0; y < 64; ++y)
                for (uint32_t x = 0; x < 64; ++x)
                    tile[y * 64 + x] = makeStaticPixel(200u + h, x, y);
            [stage replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0
                       withBytes:tile.data() bytesPerRow:64 * 4];
            id<MTLCommandBuffer> scb = [q commandBuffer];
            id<MTLBlitCommandEncoder> benc = [scb blitCommandEncoder];
            if (!scb || !benc) return baldurNativeError(53, "shared-rw-heap-blit");
            [benc copyFromTexture:stage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(64, 64, 1) toTexture:heapTextures[h]
                 destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [benc endEncoding];
            [scb commit];
            [scb waitUntilCompleted];
            if (scb.status != MTLCommandBufferStatusCompleted || scb.error)
                return baldurNativeError(53, "shared-rw-heap-init", scb.error.description.UTF8String);
        }
    } else {
        // Fallback only if a test device does not expose MTLHeap.
        for (unsigned h = 0; h < heapTexCount; ++h) {
            heapTextures[h] = [gpu newTextureWithDescriptor:t64];
            if (!heapTextures[h]) return baldurNativeError(53, "shared-rw-heap-fallback");
            for (uint32_t y = 0; y < 64; ++y)
                for (uint32_t x = 0; x < 64; ++x)
                    tile[y * 64 + x] = makeStaticPixel(200u + h, x, y);
            [heapTextures[h] replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0
                                 withBytes:tile.data() bytesPerRow:64 * 4];
        }
    }

    MTLTextureDescriptor *rtDesc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:rtW height:rtH mipmapped:NO];
    rtDesc.storageMode = MTLStorageModeShared;
    rtDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [gpu newTextureWithDescriptor:rtDesc];
    if (!target) return baldurNativeError(53, "shared-rw-target");
    MTLRenderPassDescriptor *rpass = [MTLRenderPassDescriptor renderPassDescriptor];
    rpass.colorAttachments[0].texture = target;
    rpass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rpass.colorAttachments[0].storeAction = MTLStoreActionStore;

    auto dynSoloVal = [](unsigned r, uint32_t idx) -> uint32_t {
        return (0x517cc1b7u + r * 0x01010101u) ^ (idx * 0x2c1b3c6du);
    };
    auto dynSlabVal = [](unsigned r, uint32_t idx) -> uint32_t {
        return (0x9e3779b1u + r * 0x1020304u) ^ (idx * 0x85ebca6bu);
    };
    auto dynTexPixel = [](unsigned r, uint32_t lx, uint32_t ly) -> uint32_t {
        uint32_t red = (r * 13u + lx * 5u + ly) & 255u;
        uint32_t grn = (r * 29u + ly * 3u + 11u) & 255u;
        uint32_t blu = (r * 7u + (lx ^ ly) * 9u) & 255u;
        return 0xff000000u | (red << 16) | (grn << 8) | blu;
    };
    auto expectedTargetPixel = [&](unsigned r, uint32_t x, uint32_t y) -> uint32_t {
        const uint32_t lx = (y >= 256u) ? (((x & 3u) * 16u + ((y - 256u) & 15u)) & 63u) : (x & 63u);
        const uint32_t ly = (y >= 256u) ? (((y - 256u) >> 1) & 63u) : (y & 63u);
        const uint32_t idx = (ly << 6) | lx;
        const uint32_t sSolo = dynSoloVal(r, (idx * 7u + r) & 32767u);
        const uint32_t sSlab = dynSlabVal(r, (idx * 3u + r) & 4095u);
        const uint32_t pd = dynTexPixel(r, lx, ly);
        const uint32_t pr = makeStaticPixel(100u + (r % roTexCount), lx, ly);
        const uint32_t ph = makeStaticPixel(200u + (r % heapTexCount), lx, ly);
        auto ch = [](uint32_t p, unsigned shift) { return (p >> shift) & 255u; };
        const uint32_t red = (ch(pd, 16) + ch(pr, 16) + ch(ph, 16) + (sSolo & 255u)) & 255u;
        const uint32_t grn = (ch(pd, 8) + ch(pr, 8) + ch(ph, 8) + (sSlab & 255u)) & 255u;
        const uint32_t blu = (ch(pd, 0) + ch(pr, 0) + ch(ph, 0) + ((sSolo >> 8) ^ (sSlab >> 8)) + r) & 255u;
        return 0xff000000u | (red << 16) | (grn << 8) | blu;
    };

    const unsigned warmup = frames > 1 ? 6 : 0;
    const uint64_t targetBpr = (uint64_t(rtW) * 4ull + 63ull) & ~63ull;
    const uint64_t targetRows = (uint64_t(rtH) + 3ull) & ~3ull;
    const uint64_t targetBoBytes = (targetBpr * targetRows + 4095ull) & ~4095ull;
    std::vector<uint32_t> pixels(rtW * rtH);
    std::vector<uint64_t> times, encode, commit, wait;
    times.reserve(frames); encode.reserve(frames); commit.reserve(frames); wait.reserve(frames);
    ProbeTelemetry telBefore{}, telAfter{};
    bool targetRearmed = false;
    unsigned midReadbacks = 0, targetCleanRearms = 0;
    printf("stage=shared-rw device=%s active_bytes=%u solo_bytes=%u slab_bytes=%u "
           "static_bytes=%u ro_tex=%u heap_tex=%u heap=%d frames=%u\n",
           gpu.name.UTF8String, words * 4u, soloWords * 4u, slabWords * 4u,
           lutWords * 4u, roTexCount, heapTexCount, roHeap ? 1 : 0, frames);

    uint64_t checkedWords = 0, checkedPixels = 0;
    for (unsigned r = 0; r < warmup + frames; ++r) @autoreleasepool {
        if (cfg.telemetry && r == warmup) telBefore = readTelemetry(gpu);
        const bool flip = (r & 1u) != 0;
        id<MTLBuffer> srcBuf = flip ? bufB : bufA;
        id<MTLBuffer> dstBuf = flip ? bufA : bufB;
        volatile uint32_t *src = flip ? ptrB : ptrA;
        volatile uint32_t *dst = flip ? ptrA : ptrB;
        const uint32_t seed = 0x13579bdfu + r * 0x01010101u;
        for (uint32_t i = 0; i < words; ++i) {
            src[i] = seed ^ (i * 0x27d4eb2du);
            dst[i] = 0xdeadbeefu ^ r ^ i;
        }
        for (uint32_t i = 0; i < soloWords; ++i) soloPtr[i] = dynSoloVal(r, i);
        for (uint32_t i = 0; i < slabWords; ++i) slabPtr[i] = dynSlabVal(r, i);
        for (uint32_t y = 0; y < 64; ++y)
            for (uint32_t x = 0; x < 64; ++x)
                tile[y * 64 + x] = dynTexPixel(r, x, y);
        [dynTex replaceRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0
                    withBytes:tile.data() bytesPerRow:64 * 4];

        const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        if (!cb || !enc) return baldurNativeError(54, "shared-rw-encoder");
        uint32_t round = r;
        [enc setComputePipelineState:cpso];
        [enc setBuffer:srcBuf offset:0 atIndex:0];
        [enc setBuffer:staticLut offset:0 atIndex:1];
        [enc setBuffer:dynSoloBuf offset:0 atIndex:2];
        [enc setBuffer:dynSlabBuf offset:0 atIndex:3];
        [enc setBuffer:dstBuf offset:0 atIndex:4];
        [enc setBytes:&round length:sizeof(round) atIndex:5];
        [enc dispatchThreadgroups:MTLSizeMake(words / threads, 1, 1)
            threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
        [enc endEncoding];

        rpass.colorAttachments[0].loadAction = (r == 0) ? MTLLoadActionClear : MTLLoadActionLoad;
        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rpass];
        if (!renc) return baldurNativeError(54, "shared-rw-render-encoder");
        if (roHeap) [renc useHeap:roHeap stages:MTLRenderStageFragment];
        [renc setRenderPipelineState:rpso];
        [renc setFragmentBuffer:dynSoloBuf offset:0 atIndex:0];
        [renc setFragmentBuffer:dynSlabBuf offset:0 atIndex:1];
        [renc setFragmentBytes:&round length:sizeof(round) atIndex:2];
        [renc setFragmentTexture:dynTex atIndex:0];
        [renc setFragmentTexture:roTextures[r % roTexCount] atIndex:1];
        [renc setFragmentTexture:heapTextures[r % heapTexCount] atIndex:2];
        [renc setScissorRect:MTLScissorRect{0u, 0u, rtW, 256u}];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc setScissorRect:MTLScissorRect{(r % 128u) * 4u, 256u, 4u, 128u}];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc endEncoding];

        const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb commit];
        const uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        [cb waitUntilCompleted];
        const uint64_t t3 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error)
            return baldurNativeError(55, "shared-rw-complete", cb.error.description.UTF8String);
        if (r >= warmup && targetRearmed) ++targetCleanRearms;
        targetRearmed = false;
        if (cfg.telemetry && r + 1 == warmup + frames) telAfter = readTelemetry(gpu);
        if (r >= warmup) {
            times.push_back(t3 - t0);
            encode.push_back(t1 - t0);
            commit.push_back(t2 - t1);
            wait.push_back(t3 - t2);
        }

        uint32_t mismatches = 0;
        for (uint32_t i = 0; i < words; ++i) {
            const uint32_t a = seed ^ (i * 0x27d4eb2du);
            const uint32_t b = lut[(i * 13u + r * 7u) & 1048575u];
            const uint32_t c = dynSoloVal(r, (i * 2u + (r & 1u)) & 32767u);
            const uint32_t d = dynSlabVal(r, i & 4095u);
            const uint32_t want = ((a ^ b ^ c ^ d) + (r * 0x9e3779b9u) + (i * 17u + 31u));
            const uint32_t got = dst[i];
            if (got != want) {
                if (!mismatches)
                    fprintf(stderr, "shared-rw compute mismatch round=%u i=%u want=%#x got=%#x\n", r, i, want, got);
                ++mismatches;
            }
        }
        checkedWords += words;
        if (mismatches) return baldurNativeError(56, "shared-rw-verify");

        const bool isEarlyOrFinal = (r < 2) || (r + 1 == warmup + frames);
        const bool doReadback =
            (cfg.readback == ReadbackMode::Final) ? isEarlyOrFinal : true;
        if (doReadback) {
            if (r >= warmup && r + 1 < warmup + frames) ++midReadbacks;
            [target getBytes:pixels.data() bytesPerRow:rtW * 4u
                  fromRegion:MTLRegionMake2D(0, 0, rtW, rtH) mipmapLevel:0];
            targetRearmed = true;
            uint32_t pxBad = 0;
            // Verify live top region (y in [0, 256)) for current frame r.
            for (uint32_t y = 0; y < 256u; ++y) {
                for (uint32_t x = 0; x < rtW; ++x) {
                    const uint32_t want = expectedTargetPixel(r, x, y);
                    const uint32_t got = pixels[y * rtW + x];
                    if (got != want) {
                        if (!pxBad)
                            fprintf(stderr, "shared-rw live mismatch r=%u x=%u y=%u want=%08x got=%08x\n",
                                    r, x, y, want, got);
                        ++pxBad;
                    }
                }
            }
            checkedPixels += uint64_t(rtW) * 256u;
            // Verify all written witness columns (y in [256, 384)); on final frame
            // this validates all last min(r+1, 128) frames (including all 120 measured frames!).
            const unsigned cols = std::min<unsigned>(r + 1u, 128u);
            for (unsigned col = 0; col < cols; ++col) {
                const unsigned witnessFrame = ((r - col) / 128u) * 128u + col;
                for (uint32_t y = 256u; y < rtH; ++y) {
                    for (uint32_t dx = 0; dx < 4u; ++dx) {
                        const uint32_t x = col * 4u + dx;
                        const uint32_t want = expectedTargetPixel(witnessFrame, x, y);
                        const uint32_t got = pixels[y * rtW + x];
                        if (got != want) {
                            if (!pxBad)
                                fprintf(stderr, "shared-rw witness mismatch r=%u col=%u wf=%u x=%u y=%u want=%08x got=%08x\n",
                                        r, col, witnessFrame, x, y, want, got);
                            ++pxBad;
                        }
                    }
                }
            }
            checkedPixels += uint64_t(cols) * 4u * 128u;
            if (pxBad) return baldurNativeError(56, "shared-rw-render-verify");
        }
    }
    auto describe = [](const char *name, std::vector<uint64_t> &ns) {
        std::sort(ns.begin(), ns.end());
        printf("host %s p50_us=%.1f p95_us=%.1f p99_us=%.1f max_us=%.1f\n", name,
               ns[(ns.size() - 1) / 2] / 1000., ns[(ns.size() * 95 + 99) / 100 - 1] / 1000.,
               ns[(ns.size() * 99 + 99) / 100 - 1] / 1000., ns.back() / 1000.);
    };
    describe("encode", encode);
    describe("commit", commit);
    describe("wait", wait);
    describe("total", times);
    printf("shared-rw checked_words=%llu checked_pixels=%llu mismatches=0\n",
           (unsigned long long)checkedWords, (unsigned long long)checkedPixels);
    return verifyAndReportTelemetry(cfg, "shared-rw", telBefore, telAfter, frames,
                                    midReadbacks, targetCleanRearms, targetBoBytes);
}

// Exercise imported host memory coherency across three distinct paths:
// 1) Shared newBufferWithBytesNoCopy: repeated CPU write -> GPU read (verified via
//    Owned Shared sOutOwned; optional raw sOutNoCopy GPU-write check behind env).
// 2) Managed newBufferWithBytesNoCopy: subrange didModifyRange: + synchronizeResource:.
// 3) Direct IOSurface-backed BGRA8 texture: CPU write -> GPU render -> direct
//    IOSurfaceLock(ReadOnly) readback WITHOUT [MTLTexture getBytes:].
static int nocopyRw(id<MTLDevice> gpu, unsigned frames, const ProbeConfig &cfg) {
    id<MTLCommandQueue> q = [gpu newCommandQueue];
    if (!q) return baldurNativeError(60, "nocopy-rw-queue");
    NSString *source = @R"msl(
        #include <metal_stdlib>
        using namespace metal;
        kernel void nocopy_mix(device const uint *sharedIn [[buffer(0)]],
                               device const uint *managedIn [[buffer(1)]],
                               device uint *sharedOutOwned [[buffer(2)]],
                               device uint *managedOut [[buffer(3)]],
                               device uint *sharedOutRaw [[buffer(4)]],
                               constant uint &round [[buffer(5)]],
                               uint i [[thread_position_in_grid]]) {
            uint s = sharedIn[i];
            uint m = managedIn[i];
            uint outS = (s ^ 0x55aa33ccu) + m + round * 19u + i * 7u;
            sharedOutOwned[i] = outS;
            sharedOutRaw[i] = outS;
            managedOut[i] = (m ^ 0xa55a6996u) + s + round * 29u + i * 11u;
        }
        vertex float4 quadCorner(uint id [[vertex_id]]) {
            return float4(id == 1 ? 3.0f : -1.0f, id == 2 ? 3.0f : -1.0f, 0, 1);
        }
        fragment float4 iosPaint(float4 pos [[position]], constant uint &round [[buffer(0)]]) {
            uint2 xy = uint2(pos.xy);
            uint b = (xy.x + round * 13u) & 255u;
            uint g = (xy.y + round * 7u) & 255u;
            uint r = ((xy.x >> 4) ^ (xy.y >> 3) ^ round) & 255u;
            return float4(float(r) / 255.f, float(g) / 255.f, float(b) / 255.f, 1.f);
        }
    )msl";
    NSError *error = nil;
    id<MTLLibrary> lib = [gpu newLibraryWithSource:source options:nil error:&error];
    if (!lib) return baldurNativeError(61, "nocopy-rw-msl", error.description.UTF8String);
    id<MTLComputePipelineState> cpso =
        [gpu newComputePipelineStateWithFunction:[lib newFunctionWithName:@"nocopy_mix"] error:&error];
    MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
    rpd.vertexFunction = [lib newFunctionWithName:@"quadCorner"];
    rpd.fragmentFunction = [lib newFunctionWithName:@"iosPaint"];
    rpd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [gpu newRenderPipelineStateWithDescriptor:rpd error:&error];
    if (!cpso || !rpso) return baldurNativeError(62, "nocopy-rw-pso", error.description.UTF8String);

    constexpr uint32_t words = 16384u; // 64 KiB each
    constexpr size_t bytes = words * sizeof(uint32_t);
    constexpr uint32_t threads = 64u;
    auto makeNoCopy = [&](MTLResourceOptions opts, void **rawOut) -> id<MTLBuffer> {
        void *mem = nullptr;
        if (posix_memalign(&mem, 16384, bytes) != 0 || !mem) return nil;
        memset(mem, 0, bytes);
        *rawOut = mem;
        return [gpu newBufferWithBytesNoCopy:mem length:bytes options:opts
                                 deallocator:^(void *p, NSUInteger) { free(p); }];
    };
    void *sInRaw = nullptr, *sOutRawMem = nullptr, *mInRaw = nullptr, *mOutRaw = nullptr;
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> sIn =
        makeNoCopy(MTLResourceStorageModeShared, &sInRaw);
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> sOutOwned =
        [gpu newBufferWithLength:bytes options:MTLResourceStorageModeShared];
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> sOutNoCopy =
        makeNoCopy(MTLResourceStorageModeShared, &sOutRawMem);
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> mIn =
        makeNoCopy(MTLResourceStorageModeManaged, &mInRaw);
    __attribute__((objc_precise_lifetime)) id<MTLBuffer> mOut =
        makeNoCopy(MTLResourceStorageModeManaged, &mOutRaw);
    if (!sIn || !sOutOwned || !sOutOwned.contents || !sOutNoCopy || !mIn || !mOut)
        return baldurNativeError(63, "nocopy-rw-alloc");
    auto *sInP = static_cast<uint32_t *>(sInRaw);
    auto *sOutOwnedP = static_cast<volatile uint32_t *>(sOutOwned.contents);
    auto *sOutRawP = static_cast<uint32_t *>(sOutRawMem);
    auto *mInP = static_cast<uint32_t *>(mInRaw);
    auto *mOutP = static_cast<uint32_t *>(mOutRaw);
    for (uint32_t i = 0; i < words; ++i) mInP[i] = 0x31415926u ^ (i * 17u);
    [mIn didModifyRange:NSMakeRange(0, bytes)];

    constexpr uint32_t iosW = 512u, iosH = 256u, iosBpr = iosW * 4u;
    NSDictionary *iosProps = @{
        (__bridge NSString *)kIOSurfaceWidth: @(iosW),
        (__bridge NSString *)kIOSurfaceHeight: @(iosH),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(iosBpr),
        (__bridge NSString *)kIOSurfaceAllocSize: @(iosBpr * iosH),
        (__bridge NSString *)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)iosProps);
    if (!surf) return baldurNativeError(64, "nocopy-iosurface-create");
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                     width:iosW height:iosH mipmapped:NO];
    td.storageMode = MTLStorageModeShared;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> iosTex = [gpu newTextureWithDescriptor:td iosurface:surf plane:0];
    if (!iosTex) {
        CFRelease(surf);
        return baldurNativeError(65, "nocopy-iosurface-tex");
    }
    MTLRenderPassDescriptor *rpass = [MTLRenderPassDescriptor renderPassDescriptor];
    rpass.colorAttachments[0].texture = iosTex;
    rpass.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
    rpass.colorAttachments[0].storeAction = MTLStoreActionStore;

    const unsigned warmup = frames > 1 ? 6 : 0;
    const bool checkRawNoCopyWrite = getenv("BALDUR_CHECK_RAW_NOCOPY_GPU_WRITE") &&
                                     atoi(getenv("BALDUR_CHECK_RAW_NOCOPY_GPU_WRITE")) != 0;
    ProbeTelemetry telBefore{}, telAfter{};
    uint64_t nocopyMismatches = 0, rawNoCopyWriteMismatches = 0;
    uint64_t iosLockMismatches = 0, iosGetBytesMismatches = 0;
    std::vector<uint32_t> getBytesBuf(iosW * iosH);
    printf("stage=nocopy-rw device=%s bytes=%zu ios=%ux%u warmup=%u frames=%u\n",
           gpu.name.UTF8String, bytes, iosW, iosH, warmup, frames);

    for (unsigned r = 0; r < warmup + frames; ++r) @autoreleasepool {
        if (cfg.telemetry && r == warmup) telBefore = readTelemetry(gpu);
        // 1) Shared NoCopy CPU write WITHOUT didModifyRange:
        const uint32_t sSeed = 0x2468ace0u + r * 0x01010101u;
        for (uint32_t i = 0; i < words; ++i) {
            sInP[i] = sSeed ^ (i * 0x1b873593u);
            sOutOwnedP[i] = 0xbad00001u ^ r ^ i;
            if (checkRawNoCopyWrite) sOutRawP[i] = 0xbad00003u ^ r ^ i;
            mOutP[i] = 0xbad00002u ^ r ^ i;
        }
        // 2) Managed NoCopy subrange update (4 KiB = 1024 words sliding window)
        const uint32_t subWords = 1024u;
        const uint32_t subStart = ((r * 257u) % (words / subWords)) * subWords;
        for (uint32_t i = 0; i < subWords; ++i)
            mInP[subStart + i] = 0x76543210u ^ ((r + 1u) * 0x9e3779b9u) ^ ((subStart + i) * 31u);
        [mIn didModifyRange:NSMakeRange(subStart * 4u, subWords * 4u)];

        // 3) Warm CPU cache lines of direct IOSurface before GPU render
        IOSurfaceLock(surf, 0, nullptr);
        auto *iosCpu = static_cast<uint32_t *>(IOSurfaceGetBaseAddress(surf));
        const uint32_t sentinel = 0xff112233u ^ (r << 1);
        for (uint32_t i = 0; i < iosW * iosH; ++i) iosCpu[i] = sentinel;
        IOSurfaceUnlock(surf, 0, nullptr);

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
        if (!cb || !cenc) {
            CFRelease(surf);
            return baldurNativeError(66, "nocopy-rw-cenc");
        }
        uint32_t round = r;
        [cenc setComputePipelineState:cpso];
        [cenc setBuffer:sIn offset:0 atIndex:0];
        [cenc setBuffer:mIn offset:0 atIndex:1];
        [cenc setBuffer:sOutOwned offset:0 atIndex:2];
        [cenc setBuffer:mOut offset:0 atIndex:3];
        [cenc setBuffer:sOutNoCopy offset:0 atIndex:4];
        [cenc setBytes:&round length:sizeof(round) atIndex:5];
        [cenc dispatchThreadgroups:MTLSizeMake(words / threads, 1, 1)
             threadsPerThreadgroup:MTLSizeMake(threads, 1, 1)];
        [cenc endEncoding];

        id<MTLBlitCommandEncoder> benc = [cb blitCommandEncoder];
        [benc synchronizeResource:mOut];
        [benc endEncoding];

        id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:rpass];
        if (!renc) {
            CFRelease(surf);
            return baldurNativeError(67, "nocopy-rw-renc");
        }
        [renc setRenderPipelineState:rpso];
        [renc setFragmentBytes:&round length:sizeof(round) atIndex:0];
        [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [renc endEncoding];

        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            CFRelease(surf);
            return baldurNativeError(68, "nocopy-rw-complete", cb.error.description.UTF8String);
        }
        if (cfg.telemetry && r + 1 == warmup + frames) telAfter = readTelemetry(gpu);

        // Verify Shared NoCopy input (via Owned Shared output) & Managed NoCopy output
        for (uint32_t i = 0; i < words; ++i) {
            const uint32_t s = sInP[i], m = mInP[i];
            const uint32_t wantS = (s ^ 0x55aa33ccu) + m + r * 19u + i * 7u;
            const uint32_t wantM = (m ^ 0xa55a6996u) + s + r * 29u + i * 11u;
            const uint32_t gotS = sOutOwnedP[i];
            if (gotS != wantS) {
                if (!nocopyMismatches)
                    fprintf(stderr, "nocopy shared-in mismatch r=%u i=%u want=%#x got=%#x\n", r, i, wantS, gotS);
                ++nocopyMismatches;
            }
            if (mOutP[i] != wantM) {
                if (!nocopyMismatches)
                    fprintf(stderr, "nocopy managed mismatch r=%u i=%u want=%#x got=%#x\n", r, i, wantM, mOutP[i]);
                ++nocopyMismatches;
            }
            if (checkRawNoCopyWrite && sOutRawP[i] != wantS) {
                if (!rawNoCopyWriteMismatches)
                    fprintf(stderr, "nocopy raw-shared-out mismatch r=%u i=%u want=%#x got=%#x\n",
                            r, i, wantS, sOutRawP[i]);
                ++rawNoCopyWriteMismatches;
            }
        }

        // Verify direct IOSurfaceLock(ReadOnly) BEFORE any [MTLTexture getBytes:]
        IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        const auto *iosRead = static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(surf));
        for (uint32_t y = 0; y < iosH; ++y) {
            for (uint32_t x = 0; x < iosW; ++x) {
                const uint32_t b = (x + r * 13u) & 255u;
                const uint32_t g = (y + r * 7u) & 255u;
                const uint32_t red = ((x >> 4) ^ (y >> 3) ^ r) & 255u;
                const uint32_t want = 0xff000000u | (red << 16) | (g << 8) | b;
                const uint32_t got = iosRead[y * iosW + x];
                if (got != want) {
                    if (!iosLockMismatches)
                        fprintf(stderr, "iosurface-lock mismatch r=%u x=%u y=%u want=%08x got=%08x sentinel=%08x\n",
                                r, x, y, want, got, sentinel);
                    ++iosLockMismatches;
                }
            }
        }
        IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);

        // Also check [MTLTexture getBytes:] on last frame for contrast (after telAfter)
        if (r + 1 == warmup + frames) {
            [iosTex getBytes:getBytesBuf.data() bytesPerRow:iosBpr
                  fromRegion:MTLRegionMake2D(0, 0, iosW, iosH) mipmapLevel:0];
            for (uint32_t y = 0; y < iosH; ++y) {
                for (uint32_t x = 0; x < iosW; ++x) {
                    const uint32_t b = (x + r * 13u) & 255u;
                    const uint32_t g = (y + r * 7u) & 255u;
                    const uint32_t red = ((x >> 4) ^ (y >> 3) ^ r) & 255u;
                    const uint32_t want = 0xff000000u | (red << 16) | (g << 8) | b;
                    if (getBytesBuf[y * iosW + x] != want) ++iosGetBytesMismatches;
                }
            }
        }
    }
    CFRelease(surf);
    printf("nocopy-rw nocopy_mismatches=%llu raw_nocopy_write_mismatches=%llu "
           "ios_lock_mismatches=%llu ios_getbytes_mismatches=%llu\n",
           (unsigned long long)nocopyMismatches,
           (unsigned long long)rawNoCopyWriteMismatches,
           (unsigned long long)iosLockMismatches,
           (unsigned long long)iosGetBytesMismatches);
    int telRc = verifyAndReportTelemetry(cfg, "nocopy-rw", telBefore, telAfter, frames, 0, 0, 0);
    if (nocopyMismatches || iosGetBytesMismatches)
        return baldurNativeError(69, "nocopy-rw-verify");
    if (iosLockMismatches && getenv("BALDUR_REQUIRE_IOSURFACE_LOCK"))
        return baldurNativeError(70, "iosurface-lock-coherency");
    return telRc;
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
    ProbeConfig cfg{};
    if (const char *envTel = getenv("BALDUR_NATIVE_TELEMETRY"))
        cfg.telemetry = atoi(envTel) != 0;
    if (const char *envRb = getenv("BALDUR_NATIVE_READBACK")) {
        if (!parseReadbackMode(envRb, cfg.readback))
            return baldurNativeError(2, "usage", "invalid BALDUR_NATIVE_READBACK (use auto|final|all)");
    }
    const char *targetArg = nullptr;
    const char *modeArg = nullptr;
    bool system = false;
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--telemetry")) {
            cfg.telemetry = true;
        } else if (!strncmp(arg, "--readback=", 11)) {
            if (!parseReadbackMode(arg + 11, cfg.readback))
                return baldurNativeError(2, "usage", "invalid --readback= (use auto|final|all)");
        } else if (!strcmp(arg, "--system") && !targetArg) {
            system = true;
            targetArg = arg;
        } else if (arg[0] == '-' && arg[1] == '-') {
            return baldurNativeError(2, "usage", "unknown option");
        } else if (!targetArg) {
            targetArg = arg;
        } else if (!modeArg) {
            modeArg = arg;
        } else {
            return baldurNativeError(2, "usage", "too many positional arguments");
        }
    }
    if (!targetArg || (!system && targetArg[0] != '/'))
        return baldurNativeError(2,"usage","baldur-native-probe /path/to/bundle|--system [bc7|bc7-offset|bc7-mips|draw|strips|layers|rt-private|rt-panel|buffers|views12|textures12|textures12-100|textures12-200|1080p|4k|mask|mask62|mask-fixed|indexed|shared-rw|nocopy-rw] [--telemetry] [--readback=auto|final|all]");
    @autoreleasepool {
        @try {
            id<MTLDevice> gpu = nil;
            if (system) gpu = MTLCreateSystemDefaultDevice();
            else {
                int open = baldurOpenNative([NSString stringWithUTF8String:targetArg], &gpu);
                if (open) return open;
            }
            if (!gpu) return baldurNativeError(8,"device");
            int rc;
            if (!modeArg) rc = probe(gpu);
            else if (!strcmp(modeArg, "bc7")) rc = bc7(gpu,false);
            else if (!strcmp(modeArg, "bc7-offset")) rc = bc7(gpu,true);
            else if (!strcmp(modeArg, "bc7-mips")) rc = bc7Mips(gpu);
            else if (!strcmp(modeArg, "mask")) rc = maskChain(gpu,63);
            else if (!strcmp(modeArg, "mask62")) rc = maskChain(gpu,62);
            else if (!strcmp(modeArg, "mask-fixed")) rc = maskChain(gpu,62,true);
            else if (!strcmp(modeArg, "indexed")) rc = maskChain(gpu,0,false,true);
            else if (!strcmp(modeArg, "draw")) rc = render(gpu,256,128,1,cfg,"draw");
            else if (!strcmp(modeArg, "rt-private")) rc = render(gpu,1027,577,120,cfg,"rt-private",Scene::Private);
            else if (!strcmp(modeArg, "rt-panel")) rc = render(gpu,3040,1904,120,cfg,"rt-panel",Scene::Private);
            else if (!strcmp(modeArg, "strips")) rc = render(gpu,384,264,120,cfg,"strips",Scene::Strips);
            else if (!strcmp(modeArg, "layers")) rc = render(gpu,512,184,120,cfg,"layers",Scene::Layers);
            else if (!strcmp(modeArg, "buffers")) rc = render(gpu,512,360,120,cfg,"buffers",Scene::Buffers);
            else if (!strcmp(modeArg, "views12")) rc = render(gpu,512,432,120,cfg,"views12",Scene::Views12);
            else if (!strcmp(modeArg, "textures12")) rc = render(gpu,512,432,120,cfg,"textures12",Scene::Textures12);
            // Only the pass boundaries vary. Draw order, inputs, output, load
            // actions after the first clear and submission count stay fixed.
            else if (!strcmp(modeArg, "textures12-100")) rc = render(gpu,512,432,120,cfg,"textures12-100",Scene::Textures12,100);
            else if (!strcmp(modeArg, "textures12-200")) rc = render(gpu,512,432,120,cfg,"textures12-200",Scene::Textures12,200);
            else if (!strcmp(modeArg, "1080p")) rc = render(gpu,1920,1080,120,cfg,"1080p");
            else if (!strcmp(modeArg, "4k")) rc = render(gpu,3840,2160,120,cfg,"4k");
            else if (!strcmp(modeArg, "shared-rw")) rc = sharedRw(gpu,120,cfg);
            else if (!strcmp(modeArg, "nocopy-rw")) rc = nocopyRw(gpu,60,cfg);
            else return baldurNativeError(2,"mode");
            if (!rc) puts(system ? "PASS system Metal" : "PASS NativeMetal V2 Adreno 840");
            return rc;
        } @catch (NSException *exception) {
            return baldurNativeError(19, "exception", exception.description.UTF8String);
        }
    }
}
