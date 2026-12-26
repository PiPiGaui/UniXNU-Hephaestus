// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in NativeLegacyDisplay. The external framebuffer owns its workloop,
// validated queue and source mappings. Only the DP worker owns scanout slots.
// As with validatedAt, these instance fields are zeroed by the IOKit allocator.
IOTimerEventSource *tbExtTimer;
IOInterruptEventSource *tbExtWake;
uint64_t tbExtPoll, tbExtNext, tbExtInterval, tbExtAnchor;
uint32_t tbExtStreamEpoch;
uint32_t tbExtRate, tbExtFrames, tbExtRetries, tbExtDrops, tbExtRejects, tbExtScales, tbExtProbeFrame;
bool tbExtTicking, tbExtDraining, tbExtDrainPending, tbExtAdjusted;
const OriginalLegacySwapRequest *tbExtHead;
uint64_t tbExtSince, tbExtFenceStart, tbExtSlotStart;
bool tbExtFirstRetry;
// This is only a timer policy. Never infer retirement from elapsed time.
// A head gets at most six additional short intervals, after the usual
// 200 us first retry. Stop early on slow or repeatedly delayed wakes.
struct TbExtPace {
    // Absolute workloop ticks. A slot interrupt or VSync can wake us
    // early, but must not replace a pending retry with a later deadline.
    uint64_t due;
    unsigned left;
    void arm(bool exactWriter, int32_t pending, unsigned hz, bool enabled) {
        due=0;
        left=exactWriter && pending==1 && hz>=100 && enabled ? 6U : 0U;
    }
    bool sooner(uint64_t elapsed) {
        if(!left || elapsed>=1200U){left=0;return false;}
        --left;
        return true;
    }
    uint64_t deadline(uint64_t now,uint64_t elapsed,bool first,unsigned &shortRetries) {
        if(due>now)return due;
        const bool early=!first && sooner(elapsed);
        if(early)++shortRetries;
        uint64_t delta=0;
        nanoseconds_to_absolutetime(first?200000ULL:early?150000ULL:500000ULL,&delta);
        due=now+delta;
        return due;
    }
};
TbExtPace tbExtPace;
// Split the existing copy-to-validation gap at the parent completion call.
// These timestamps belong to one copied head, never to an IOSurface pointer.
// Queue clearing during the callback must invalidate the old observation.
struct TbExtDelivery {
    uint64_t copied, entered, returned;
    uint32_t epoch;
    void finish(uint64_t copy, uint32_t stream, uint64_t start, uint64_t end) {
        if(copy && copied==copy && epoch==stream && copy<=start && start<=end) {
            entered=start;
            returned=end;
        }
    }
};
TbExtDelivery tbExtDelivery;
struct TbExtGapParts {
    unsigned paired, missing, beforeReturn;
    uint64_t beforeUs, parentUs, afterUs, maxParentUs, maxAfterUs;
    void add(const TbExtDelivery &d, uint32_t stream, uint64_t copy, uint64_t accepted) {
        if(!copy || d.copied!=copy || d.epoch!=stream || !d.returned ||
           d.entered<copy || d.returned<d.entered || accepted<copy || accepted-copy>100000U) {
            ++missing;
            return;
        }
        // Validation can precede activation or reenter completion. Only
        // account time up to validation, without overlapping the next head.
        const uint64_t enter=d.entered<accepted?d.entered:accepted;
        const uint64_t leave=d.returned<accepted?d.returned:accepted;
        ++paired;
        if(accepted<d.returned)++beforeReturn;
        beforeUs+=enter-copy;
        parentUs+=leave-enter;
        afterUs+=accepted-leave;
        if(leave-enter>maxParentUs)maxParentUs=leave-enter;
        if(accepted-leave>maxAfterUs)maxAfterUs=accepted-leave;
    }
};
uint64_t tbExtLastCopy;
uint32_t tbExtTarget;
struct TbExtPerf {
    TbExtGapParts parts;
    uint64_t flushUs, copyUs, headUs;
    unsigned flushJobs, flushShared, flushCanceled, flushHelperKiB, flushMax;
    unsigned physical, physPages, physRanges, physFallback;
    uint64_t physUs;
    unsigned layer, fence, busy, activate, missed, wakes, phased;
    unsigned gpuFrames, gpuUs, gpuMax, depthMax, unavailable;
    unsigned slotFrames, slotUs, slotMax;
    unsigned samples, sampleUs, sampleMax, contended, pagesHit, pagesMiss, pagesFailed;
    unsigned unknown, writer, clear, trimmed;
    unsigned armed, shortRetries, overBudget, gapSamples, idle, overlap;
    unsigned zcEarlyReuse, zcDefRel;
    uint64_t gapUs, queueUs, gapMax, queueMax, headMax;
};
TbExtPerf tbExtPerf;
// Completion counters close after the family's report for frame 120,
// including when activation is deferred past the CPU copy.
struct TbExtSignals {
    unsigned wanted, vsync, vsyncFailed, reports, clients, released, failed, error;
};
TbExtSignals tbExtSignals={};
const void *tbExtReleaseFor=nullptr;
const OriginalLegacySwapRequest *tbExtHeldZc=nullptr;
uint64_t tbExtHeldZcCopy=0, tbExtWaitLatchSeq=0;
bool tbExtLastWasZc=false;
bool tbExtCleanedOnly=false;
struct TbExtDeferredRelbuf {
    uint32_t swapId;
    uintptr_t surface;
    uint64_t waitSeq;
};
TbExtDeferredRelbuf tbExtDefCur={}, tbExtDefRet={};
bool tbExtCaptureSwapId=false;
bool tbExtZcSplitDisabled=false;
uintptr_t tbExtLastZcSurface=0;
enum class TbExtStage { New, Fence, Ready, Flushed, CleanedZc, Copied, Dropped };
TbExtStage tbExtStage;

struct TbExtFrame {
    IOMemoryDescriptor *memory;
    uint64_t base, bytes;
    uint32_t stride, format;
    bool half;
};

// First ready attempt for this head. The family owns the descriptor;
// compare its identity only, never follow the saved address on a retry.
struct TbExtSource {
    uintptr_t memory;
    uint64_t base, bytes;
    uint32_t stride, format;
    bool matches(const TbExtFrame &f) const {
        return memory==uintptr_t(f.memory) && base==f.base && bytes==f.bytes &&
               stride==f.stride && format==f.format;
    }
};
TbExtSource tbExtSource;

// Keep the physical identity stable while reusing a sorted set. A CPU map
// alone need not wire a pageable descriptor. Each cache entry follows one
// of this display's source views and owns one successful prepare().
static constexpr unsigned kTbExtMaxPages=16384;
struct TbExtPages {
    IOMemoryDescriptor *memory;
    uint64_t base, bytes;
    uint32_t *pfns;
    unsigned count;
};
TbExtPages tbExtPages[kTbSources]={};
struct TbExtRadix {
    uint32_t offsets[256], tmp[kTbExtMaxPages];
};
TbExtRadix *tbExtRadix=nullptr;
static void tbExtUnpin(TbExtPages &p) {
    if(p.memory) {
        p.memory->complete();
        OSSafeReleaseNULL(p.memory);
    }
    p.count=0;
}
void tbExtClearPages() {
    for(auto &p:tbExtPages) {
        tbExtUnpin(p);
        if(p.pfns)IOFreeData(p.pfns,kTbExtMaxPages*sizeof(uint32_t));
        p={};
    }
    if(tbExtRadix){IOFreeData(tbExtRadix,sizeof(TbExtRadix));tbExtRadix=nullptr;}
}
IOMemoryMap *tbExtMap(const TbExtFrame &f,TbExtPages **pages=nullptr) {
    IOMemoryMap *map=tbMapSource(f.memory);
    if(!map || !map->getVirtualAddress() || f.base>map->getLength() ||
       f.bytes>map->getLength()-f.base)return nullptr;
    for(unsigned i=0;i<kTbSources;++i)if(tbSources[i].view==map) {
        auto &p=tbExtPages[i];
        if(p.memory && (p.memory!=f.memory || p.base!=f.base || p.bytes!=f.bytes))tbExtUnpin(p);
        if(pages)*pages=&p;
        break;
    }
    return map;
}
// Four byte passes, stable and nonrecursive. Both the per-map page sets
// and the shared sorting workspace live off the kernel stack.
bool tbExtSortPages(uint32_t *pfns,unsigned count) {
    if(!tbExtRadix)tbExtRadix=static_cast<TbExtRadix *>(IOMallocData(sizeof(TbExtRadix)));
    if(!tbExtRadix)return false;
    auto *bins=tbExtRadix->offsets;
    auto *src=pfns,*dst=tbExtRadix->tmp;
    for(unsigned shift=0;shift<32;shift+=8) {
        memset(bins,0,sizeof(tbExtRadix->offsets));
        for(unsigned i=0;i<count;++i)++bins[(src[i]>>shift)&255u];
        unsigned next=0;
        for(unsigned i=0;i<256;++i){const unsigned n=bins[i];bins[i]=next;next+=n;}
        for(unsigned i=0;i<count;++i)dst[bins[(src[i]>>shift)&255u]++]=src[i];
        auto *swap=src;src=dst;dst=swap;
    }
    return true;
}
unsigned tbExtReadPages(const TbExtFrame &f,uint32_t *pfns) {
    uint64_t off=f.base,left=f.bytes;
    unsigned count=0;
    bool sorted=true;
    while(left) {
        IOByteCount len=0;
        const uint64_t pa=f.memory->getPhysicalSegment(off,&len,kIOMemoryMapperNone);
        const uint64_t n=len<left?len:left;
        // Include both partial edge pages. Never pass a truncated list or
        // silently wrap a physical address into a 32-bit 4 KiB PFN.
        if(!n || pa<4096 || pa>(1ULL<<44)-n)return 0;
        const uint64_t first=pa>>12,end=((pa+n-1)>>12)+1;
        if(end-first>kTbExtMaxPages-count)return 0;
        if(count && first<pfns[count-1])sorted=false;
        for(uint64_t page=first;page<end;++page)pfns[count++]=uint32_t(page);
        off+=n;
        left-=n;
    }
    return sorted || tbExtSortPages(pfns,count)?count:0;
}
const TbExtPages *tbExtSourcePages(const TbExtFrame &f) {
    TbExtPages *p=nullptr;
    if(!f.bytes || f.bytes>4096ULL*kTbExtMaxPages || !tbExtMap(f,&p) || !p)return nullptr;
    if(p->memory){++tbExtPerf.pagesHit;return p;}
    ++tbExtPerf.pagesMiss;
    if(!p->pfns)p->pfns=static_cast<uint32_t *>(IOMallocData(kTbExtMaxPages*sizeof(uint32_t)));
    if(!p->pfns || f.memory->prepare()!=kIOReturnSuccess)return nullptr;
    p->count=tbExtReadPages(f,p->pfns);
    if(!p->count){f.memory->complete();return nullptr;}
    f.memory->retain();
    p->memory=f.memory;p->base=f.base;p->bytes=f.bytes;
    return p;
}
bool tbExtMode() const {
    if(tbExtSelected>=tbExtCount || tbExtCount>baldurVideo::DesktopCount)return false;
    const auto &mode=tbExtModes[tbExtSelected]; // already matched against desktop timings
    return tbExtWidth==mode.width && tbExtHeight==mode.height && tbExtHz==mode.refresh_hz;
}
// Keep the accepted geometry with each validated request, including across
// retries. The family owns the surface. Never dereference its saved address.
struct TbExtTicket {
    uint64_t accepted;
    uintptr_t surface;
    uint32_t ready, src[4], dst[4];
    bool scaled;
    uint64_t acceptedAt(const TbExtTicket *previous,uint64_t now) const {
        return previous && previous->accepted && sameLayer(*previous) ? previous->accepted : now;
    }
    bool sameLayer(const TbExtTicket &t) const {
        // ready may advance between validation and the first attempt.
        return surface==t.surface && scaled==t.scaled &&
               !memcmp(src,t.src,sizeof(src)) && !memcmp(dst,t.dst,sizeof(dst));
    }
};
TbExtTicket tbExtTickets[8];
TbExtTicket *tbExtTicket(const OriginalLegacySwapRequest *r) {
    for(unsigned i=0;i<8;++i)if(validated[i]==r)return &tbExtTickets[i];
    return nullptr;
}
bool tbExtFrame(const OriginalLegacySwapRequest *request,TbExtFrame &f,TbExtTicket &ticket,bool pending) const {
    if(!request || !tbExtMode())return false;
    const auto *bytes=reinterpret_cast<const unsigned char *>(request);
    auto word=[&](unsigned off){uint32_t v;memcpy(&v,bytes+off,sizeof(v));return v;};
    OSObject *surfaces[4];memcpy(surfaces,bytes+kRequestSurfaces,sizeof(surfaces));
    OSObject *s=surfaces[0];
    const uint32_t update=word(kRequestMasks),ready=word(kRequestMasks+4),bg=word(kRequestMasks+8);
    if(surfaces[1] || surfaces[2] || surfaces[3] || word(kRequestDropReasons))return false;
    if(!pending) {
        const uint32_t reqW=word(kRequestDims), reqH=word(kRequestDims+4);
        const bool dimMatch=(reqW==tbExtWidth && reqH==tbExtHeight);
        if(word(kRequestOptions) || word(kRequestOptions+4))return false;
        if(!dimMatch && (!s || !baldur_dp_external_scale ||
           reqW<320U || reqH<200U || reqW>16384U || reqH>16384U))return false;
        ticket.surface=uintptr_t(s);
        ticket.ready=ready;
        if(!s)return native_legacy_blank_state(update,ready,bg);
        // With a real layer 0, bit 0 can also mean already completed.
        // Accept pillarboxed/letterboxed swaps that paint an opaque black background.
        const bool blackBg=update==0x80000001U && bg==0xff000000U && !(ready & ~0x80000001U);
        if(!blackBg && !native_legacy_single_layer_state(update,ready&~1U,bg))return false;
        if((word(0x268u) & 7U)!=0U)return false;
        memcpy(ticket.src,bytes+kRequestRect0,sizeof(ticket.src));
        memcpy(ticket.dst,bytes+kRequestRect1,sizeof(ticket.dst));
        if(!dimMatch) {
            /* R158 (DP-BUG-3): Scale logical macOS mirror/720p destination coordinates
             * proportionally into the active physical DP link geometry while preserving
             * aspect ratio / exact sub-rectangle placement. */
            if(!native_legacy_rect_in_bounds(ticket.dst,reqW,reqH))return false;
            const uint32_t sx0=uint32_t((uint64_t(ticket.dst[0])*tbExtWidth)/reqW);
            const uint32_t sy0=uint32_t((uint64_t(ticket.dst[1])*tbExtHeight)/reqH);
            const uint32_t sx1=uint32_t((uint64_t(ticket.dst[0]+ticket.dst[2])*tbExtWidth+reqW-1U)/reqW);
            const uint32_t sy1=uint32_t((uint64_t(ticket.dst[1]+ticket.dst[3])*tbExtHeight+reqH-1U)/reqH);
            const uint32_t dx1=sx1>tbExtWidth?tbExtWidth:sx1;
            const uint32_t dy1=sy1>tbExtHeight?tbExtHeight:sy1;
            if(dx1<=sx0 || dy1<=sy0)return false;
            ticket.dst[0]=sx0; ticket.dst[1]=sy0;
            ticket.dst[2]=dx1-sx0; ticket.dst[3]=dy1-sy0;
            ticket.scaled=true;
        } else {
            ticket.scaled=!native_legacy_is_full_rect(ticket.src,tbExtWidth,tbExtHeight) ||
                          !native_legacy_is_full_rect(ticket.dst,tbExtWidth,tbExtHeight);
        }
        if(ticket.scaled && (!baldur_dp_external_scale ||
           !native_legacy_rect_in_bounds(ticket.dst,tbExtWidth,tbExtHeight)))return false;
    } else {
        // IOMFB ORs the completed layers into masks+4 before kickSwapQueue.
        // A valid 1/0 becomes 1/1 while the IOSurface is still present.
        // Replaying the original disable test here discarded every R49 frame.
        if(uintptr_t(s)!=ticket.surface)return false;
        if(!s)return true;
    }
    if(!s->metaCast("IOSurface"))return false;
    f.format=native_legacy_surface_format(s);
    const uint32_t planes=native_legacy_surface_planes(s);
    f.half=nativeHalf(f.format,planes);
    const auto *src=ticket.src;
    if((!f.half && !nativeBgra(f.format,planes)) ||
       (f.half && (!&baldur_dp_external_blit || !native_legacy_rect_in_bounds(ticket.dst,tbExtWidth,tbExtHeight))) ||
       !native_legacy_rect_in_bounds(src,native_legacy_surface_width(s),native_legacy_surface_height(s)))return false;
    // The DP copier receives the plane origin and offsets into it with src.
    // Bound the bottom-right pixel of a crop, not the physical output size.
    const uint32_t bpp=f.half?8u:4u;
    const uint32_t rows=src[1]+src[3];
    f.memory=native_legacy_surface_descriptor(s);
    f.base=native_legacy_surface_base_offset(s);
    const uint64_t pitch=native_legacy_surface_stride(s);
    if(!f.memory || !f.memory->metaCast("IOMemoryDescriptor") || ((pitch|f.base)&(bpp-1u)) ||
       pitch>UINT32_MAX/rows || !native_legacy_surface_bounds_bpp(src[0]+src[2],rows,bpp,pitch,
           native_legacy_surface_allocation(s),f.memory->getLength()) ||
       !baldur_gop_plane_span(f.base,pitch,rows,f.memory->getLength(),nullptr,nullptr))return false;
    f.stride=uint32_t(pitch);
    f.bytes=pitch*rows;
    return true;
}
void tbExtGeometry(const char *tag,const OriginalLegacySwapRequest *r,const TbExtFrame &f) const {
    const auto *bytes=reinterpret_cast<const unsigned char *>(r);
    uint32_t src[4],dst[4],options[3];
    memcpy(src,bytes+kRequestRect0,sizeof(src));
    memcpy(dst,bytes+kRequestRect1,sizeof(dst));
    memcpy(options,bytes+kRequestOptions,sizeof(options));
    IOLog("BALDUR-EXTDISP: %s src=%u,%u+%ux%u dst=%u,%u+%ux%u fmt=%x pitch=%u opts=%x/%x drop=%x\n",
          tag,src[0],src[1],src[2],src[3],dst[0],dst[1],dst[2],dst[3],f.format,f.stride,
          options[0],options[1],options[2]);
}
bool tbExtValidate(const OriginalLegacySwapRequest *request) {
    TbExtFrame f={};
    TbExtTicket ticket={};
    // addValidated normally evicts the first entry on overflow. Keep every
    // outstanding external request until the family releases it.
    if(tbExternal && tbExtConnected && !tbExtDraining && !tbExtDrainPending && tbExtTimer && &baldur_dp_external_present &&
       (isValidated(request) || validatedCount()<8) && tbExtFrame(request,f,ticket,false)) {
        // A validated slot can be offered again before activation succeeds.
        // Do not replace its source after taking a writer snapshot or copying.
        if(request==tbExtHead && tbExtStage!=TbExtStage::New) {
            auto *slot=tbExtTicket(request);
            return slot && tbExtStage!=TbExtStage::Dropped &&
                   slot->sameLayer(ticket) && tbExtSource.matches(f);
        }
        const auto *previous=tbExtTicket(request);
        ticket.accepted=ticket.acceptedAt(previous,nowUs());
        addValidated(request);
        if(auto *slot=tbExtTicket(request)) {
            *slot=ticket;
            if(ticket.scaled && ++tbExtScales<=2)tbExtGeometry("scale",request,f);
            return true;
        }
    }
    if(tbExtConnected && request && (++tbExtRejects<=8U || (tbExtRejects%256U)==0U)) {
        const auto *bytes=reinterpret_cast<const unsigned char *>(request);
        uint32_t masks[3],dims[2];
        memcpy(masks,bytes+kRequestMasks,sizeof(masks));memcpy(dims,bytes+kRequestDims,sizeof(dims));
        IOLog("BALDUR-EXTDISP: rejected #%u %ux%u on %ux%u@%u masks=%x/%x/%x depth=%u\n",
              tbExtRejects,dims[0],dims[1],tbExtWidth,tbExtHeight,tbExtHz,masks[0],masks[1],masks[2],validatedCount());
        tbExtGeometry("reject",request,f);
    }
    return false;
}

bool tbExtSnapshot(const TbExtFrame &f,uint32_t &submitted,uint32_t &retired,bool &writer) {
    if(!&baldur_a840_frame_fences_enabled || !&baldur_a840_frame_fence ||
       !baldur_a840_frame_fences_enabled())return true;
    const uint64_t begin=nowUs();
    // The first lockless read is only a hint for whether to collect PFNs.
    // Even an apparently idle ring can be between its doorbell and sequence
    // publication. Take the authoritative snapshot under the GPU lock, after
    // all mapping and descriptor work. Missing pages select the global tail.
    const bool pending=int32_t(submitted-retired)>0;
    const auto *pages=pending?tbExtSourcePages(f):nullptr;
    auto &p=tbExtPerf;
    if(pending && !pages)++p.pagesFailed;
    uint32_t tail=0;
    const int rc=baldur_a840_frame_fence(pages?pages->pfns:nullptr,pages?pages->count:0,
                                          &submitted,&retired,&tail);
    const unsigned us=unsigned(nowUs()-begin);
    ++p.samples;p.sampleUs+=us;
    if(us>p.sampleMax)p.sampleMax=us;
    if(rc<0){++p.contended;return false;}
    writer=rc==1;
    if(writer)++p.writer;
    else if(rc==2)++p.clear;
    else ++p.unknown;
    if(submitted!=tail)++p.trimmed;
    return true;
}
struct TbExtHalfCtx {
    const void *pixels;
    uint64_t bytes;
    uint32_t stride;
    const uint32_t *src, *dst;
    const uint8_t *table;
};
static int tbExtHalfBlit(volatile void *dst,uint64_t dstBytes,uint64_t dstStride,
                         uint32_t w,uint32_t h,void *arg) {
    const auto *c=static_cast<const TbExtHalfCtx *>(arg);
    return native_legacy_blit_scaled(dst,dstBytes,dstStride,w,h,
        c->pixels,c->bytes,c->stride,c->src,c->dst,1,c->table,0xff000000U);
}
static unsigned tbExtZcCacheMode() {
    static int cached=-1;
    int v=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(v<0) {
        unsigned m=1U; /* 0=serial dc civac, 1=2-thread dc cvac (default), 2=2-thread dc civac */
        (void)PE_parse_boot_argn("baldur-zc-cache",&m,sizeof(m));
        v=int(m<=2U?m:1U);
        __atomic_store_n(&cached,v,__ATOMIC_RELEASE);
    }
    return unsigned(v);
}
bool tbExtZcRelbufSplit() const {
    if(tbExtZcSplitDisabled)return false;
    static int cached=-1;
    int v=__atomic_load_n(&cached,__ATOMIC_ACQUIRE);
    if(v<0) {
        unsigned m=0U; /* R159 (A1): opt-in decoupled relbuf (tb-zc-relbuf-split=1); default 0 preserves tear-free held-zc for 2/3-surface swap chains */
        (void)PE_parse_boot_argn("tb-zc-relbuf-split",&m,sizeof(m));
        v=m!=0U?1:0;
        __atomic_store_n(&cached,v,__ATOMIC_RELEASE);
    }
    return v!=0;
}
void tbExtFlushDeferredRelbuf(bool force) {
    if(tbExtDefRet.swapId) {
        const bool ready=force || tbExtDraining || !tbExtConnected || !&baldur_dp_external_latched_seq ||
            (tbExtDefRet.waitSeq && baldur_dp_external_latched_seq()>=tbExtDefRet.waitSeq);
        if(ready) {
            const uint32_t id=tbExtDefRet.swapId;
            tbExtDefRet={};
            if(!force && tbExtConnected && !tbExtDraining && baldur_gop_relbuf_client(this)) {
                ++tbExtSignals.clients;
                if(tbExtRelbuf) {
                    const uint64_t stamp=mach_absolute_time();
                    const IOReturn rc=native_legacy_relbufinfo_notify_dispatch(this,id,stamp,stamp);
                    if(rc==kIOReturnSuccess){++tbExtSignals.released;++tbExtPerf.zcDefRel;}
                    else {++tbExtSignals.failed;tbExtSignals.error=unsigned(rc);}
                }
            }
        }
    }
    if(force && tbExtDefCur.swapId) {
        tbExtDefCur={};
    }
}
bool tbExtCopy(const TbExtFrame &f,const TbExtTicket &ticket) {
    if(!f.memory) {
        const bool ok=baldur_dp_external_present(nullptr,0,0,tbExtWidth,tbExtHeight);
        if(ok) {
            tbExtLastWasZc=false;
            tbExtLastZcSurface=0;
            tbExtWaitLatchSeq=&baldur_dp_external_submit_seq ? baldur_dp_external_submit_seq() : 0ULL;
            if(tbExtDefCur.swapId && !tbExtDefRet.swapId) {
                tbExtDefRet=tbExtDefCur;
                tbExtDefRet.waitSeq=tbExtWaitLatchSeq;
                tbExtDefCur={};
            }
        }
        return ok;
    }
    // Capture one A840 sequence number. Waiting on newer submissions (including
    // the panel's) on each retry would starve this head under sustained load.
    if(tbExtStage==TbExtStage::New || tbExtStage==TbExtStage::Fence) {
        if(tbGopFenceWaitEnabled() && &native_adreno_fences) {
            uint32_t submitted=0,retired=0;
            const bool first=tbExtStage==TbExtStage::New;
            tbExtFirstRetry=false;
            if(!native_adreno_fences(first?&submitted:nullptr,&retired)){
                ++tbExtPerf.unavailable;
                return false;
            }
            if(first) {
                // A busy GPU lock leaves this head New. Once captured, even
                // a conservative result is final. Poll only retirement.
                bool writer=false;
                if(!tbExtSnapshot(f,submitted,retired,writer))return false;
                tbExtPace.arm(writer,int32_t(submitted-retired),tbExtHz,
                              &baldur_dp_external_pacing && baldur_dp_external_pacing());
                if(tbExtPace.left)++tbExtPerf.armed;
                tbExtTarget=submitted;
                tbExtStage=TbExtStage::Fence;
            }
            const int32_t pending=int32_t(tbExtTarget-retired);
            if(pending>0) {
                if(first) {
                    tbExtFenceStart=nowUs();
                    if(unsigned(pending)>tbExtPerf.depthMax)tbExtPerf.depthMax=unsigned(pending);
                    tbExtFirstRetry=pending==1;
                }
                return false;
            }
            if(tbExtFenceStart) {
                const unsigned waited=unsigned(nowUs()-tbExtFenceStart);
                ++tbExtPerf.gpuFrames;
                tbExtPerf.gpuUs+=waited;
                if(waited>tbExtPerf.gpuMax)tbExtPerf.gpuMax=waited;
                tbExtFenceStart=0;
            }
        }
        tbExtStage=TbExtStage::Ready;
    }
    TbExtPages *pinned=nullptr;
    IOMemoryMap *map=tbExtMap(f,&pinned);
    if(!map)return false;
    const uintptr_t start=map->getVirtualAddress();
    if(start>UINTPTR_MAX-f.base || start+f.base>UINTPTR_MAX-f.bytes)return false;
    const void *pixels=reinterpret_cast<const void *>(start+f.base);
    bool zcEligible=!f.half && !ticket.scaled &&
        &baldur_dp_external_present_zc && &baldur_dpu_ext_smmu_zc_ready &&
        baldur_dpu_ext_smmu_zc_ready();
    tbExtFlushDeferredRelbuf(false);
    /* R159 (A1 safety fuse): If WindowServer ever reuses an IOSurface whose
     * deferred relbuf has not yet been released (still live on DMA2/3), trip
     * the fuse, revert to R158 held-zc mode, and force static copy for this frame. */
    if(zcEligible && tbExtZcRelbufSplit() &&
       ((tbExtDefCur.swapId && tbExtDefCur.surface==ticket.surface) ||
        (tbExtDefRet.swapId && tbExtDefRet.surface==ticket.surface))) {
        tbExtZcSplitDisabled=true;
        ++tbExtPerf.zcEarlyReuse;
        zcEligible=false;
        IOLog("BALDUR-EXTDISP: zc-early-reuse detected surf=%lx, reverting to held-zc\n",
              static_cast<unsigned long>(ticket.surface));
    }
    if(zcEligible) {
        /* R159 (A3): Run 2-thread dc cvac speculatively once GPU fence retires,
         * BEFORE waiting on DP slot_ready, so cache clean overlaps scanout latch! */
        if(tbExtStage!=TbExtStage::CleanedZc) {
            const uint64_t flushStart=nowUs();
            const unsigned zcMode=tbExtZcCacheMode();
            unsigned helper=0;
            bool canceled=false;
            const bool cleanedOnly=(zcMode==1U);
            if(zcMode>0U && &baldur_dp_external_clean_zc &&
               baldur_dp_external_clean_zc(pixels,unsigned(f.bytes),cleanedOnly,&helper,&canceled)) {
                ++tbExtPerf.flushJobs;
                if(helper && helper<f.bytes)++tbExtPerf.flushShared;
                if(canceled)++tbExtPerf.flushCanceled;
                tbExtPerf.flushHelperKiB+=helper>>10;
            } else if(cleanedOnly) {
                clean_dcache64((addr64_t)pixels,unsigned(f.bytes),false);
            } else {
                flush_dcache64((addr64_t)pixels,unsigned(f.bytes),false);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            const unsigned elapsed=unsigned(nowUs()-flushStart);
            tbExtPerf.flushUs+=elapsed;
            if(elapsed>tbExtPerf.flushMax)tbExtPerf.flushMax=elapsed;
            tbExtCleanedOnly=cleanedOnly;
            tbExtStage=TbExtStage::CleanedZc;
        }
        if(&baldur_dp_external_slot_ready && !baldur_dp_external_slot_ready()) {
            ++tbExtPerf.busy;
            if(!tbExtSlotStart)tbExtSlotStart=nowUs();
            return false;
        }
    } else if(tbExtStage!=TbExtStage::Flushed) {
        // Static-copy path: retry still owns the same immutable source.
        const uint64_t startUs=nowUs();
        unsigned helper=0;
        bool canceled=false;
        const bool exact=pinned && pinned->memory==f.memory && pinned->base==f.base &&
            pinned->bytes==f.bytes && !ticket.scaled && !f.half && !((start|f.base|f.bytes)&4095u);
        const int ranges=&baldur_dp_flush_pinned ?
            baldur_dp_flush_pinned(exact?pinned->pfns:nullptr,exact?pinned->count:0,unsigned(f.bytes)):0;
        if(ranges>0) {
            ++tbExtPerf.physical;
            tbExtPerf.physPages+=pinned->count;
            tbExtPerf.physRanges+=unsigned(ranges);
        } else if(!ranges && &baldur_dp_external_flush && baldur_dp_external_flush(pixels,unsigned(f.bytes),&helper,&canceled)) {
            ++tbExtPerf.flushJobs;
            if(helper && helper<f.bytes)++tbExtPerf.flushShared;
            if(canceled)++tbExtPerf.flushCanceled;
            tbExtPerf.flushHelperKiB+=helper>>10;
        } else flush_dcache64((addr64_t)pixels,unsigned(f.bytes),false);
        const unsigned elapsed=unsigned(nowUs()-startUs);
        if(ranges>0)tbExtPerf.physUs+=elapsed;
        if(ranges<0)++tbExtPerf.physFallback;
        tbExtPerf.flushUs+=elapsed;
        if(elapsed>tbExtPerf.flushMax)tbExtPerf.flushMax=elapsed;
        tbExtStage=TbExtStage::Flushed;
    }
    const uint64_t startUs=nowUs();
    bool ok=false, usedZc=false;
    if(f.half) {
        const uint8_t *table=halfTable();
        if(table && &baldur_dp_external_blit) {
            TbExtHalfCtx ctx={pixels,f.bytes,f.stride,ticket.src,ticket.dst,table};
            ok=baldur_dp_external_blit(tbExtWidth,tbExtHeight,&NativeLegacyDisplay::tbExtHalfBlit,&ctx);
        }
    } else {
        if(zcEligible) {
            ok=baldur_dp_external_present_zc(f.memory,f.base,f.bytes,f.stride,tbExtWidth,tbExtHeight);
            usedZc=ok;
        }
        if(!ok) {
            /* If we only ran clean_dcache64 (dc cvac) for zero-copy and fell back to CPU
             * memcpy, invalidate CPU lines before reading GPU-written pixels! */
            if(tbExtCleanedOnly) {
                flush_dcache64((addr64_t)pixels,unsigned(f.bytes),false);
                tbExtCleanedOnly=false;
                tbExtStage=TbExtStage::Flushed;
            }
            ok=ticket.scaled ?
                baldur_dp_external_scale(pixels,f.bytes,f.stride,tbExtWidth,tbExtHeight,ticket.src,ticket.dst) :
                baldur_dp_external_present(pixels,f.bytes,f.stride,tbExtWidth,tbExtHeight);
        }
    }
    if(ok) {
        tbExtLastWasZc=usedZc;
        tbExtLastZcSurface=usedZc?ticket.surface:0;
        tbExtWaitLatchSeq=&baldur_dp_external_submit_seq ? baldur_dp_external_submit_seq() : 0ULL;
        tbExtFlushDeferredRelbuf(false);
        if(tbExtDefCur.swapId && !tbExtDefRet.swapId) {
            tbExtDefRet=tbExtDefCur;
            tbExtDefRet.waitSeq=tbExtWaitLatchSeq;
            tbExtDefCur={};
        }
        tbExtPerf.copyUs+=nowUs()-startUs;
        if(tbExtSlotStart) {
            const unsigned waited=unsigned(startUs-tbExtSlotStart);
            ++tbExtPerf.slotFrames;
            tbExtPerf.slotUs+=waited;
            if(waited>tbExtPerf.slotMax)tbExtPerf.slotMax=waited;
        }
    } else {
        ++tbExtPerf.busy;
        if(!tbExtSlotStart)tbExtSlotStart=startUs;
    }
    return ok;
}
// collectCompletionReports has already checked the current swap and its
// drop mask. Consume the token before dispatch in case the family reenters.
void tbExtRelease(const void *swap,uint32_t swapID) {
    if(!swap || swap!=tbExtReleaseFor || !swapID || !pendingSwapAbsTime)return;
    tbExtReleaseFor=nullptr;
    auto &s=tbExtSignals;
    ++s.reports;
    if(tbExtCaptureSwapId) {
        tbExtCaptureSwapId=false;
        tbExtDefCur={swapID,tbExtLastZcSurface,0ULL};
        return;
    }
    if(!baldur_gop_relbuf_client(this))return;
    ++s.clients;
    if(!tbExtRelbuf)return;
    const uint64_t stamp=pendingSwapAbsTime;
    const IOReturn rc=native_legacy_relbufinfo_notify_dispatch(this,swapID,stamp,stamp);
    if(rc==kIOReturnSuccess)++s.released;
    else {++s.failed;s.error=unsigned(rc);}
}
// The family may recycle a request at the same address with the same
// IOSurface. Forget all work on pending requests before it releases them.
// An in-flight completeCurrentSwap still owns its timestamp and release
// token. The map cache and the DP worker hold independent references.
void tbExtForgetPending() {
    for(auto r:validated)if(r)removeValidated(r);
    for(auto &ticket:tbExtTickets)ticket={};
    tbExtHead=nullptr;
    tbExtSource={};
    tbExtStage=TbExtStage::New;
    tbExtTarget=0;
    tbExtPace={};tbExtLastCopy=0;tbExtDelivery={};
    tbExtSince=tbExtSlotStart=tbExtFenceStart=0;
    tbExtFirstRetry=false;
    tbExtLastWasZc=false;
    tbExtCleanedOnly=false;
    tbExtLastZcSurface=0;
    tbExtCaptureSwapId=false;
    tbExtWaitLatchSeq=0;
}
bool tbExtCanRetireHeldZc() const {
    if(!tbExtHeldZc)return true;
    if(tbExtDraining || !tbExtConnected || !&baldur_dp_external_latched_seq)return true;
    // Never retire a live-scanned zero-copy IOSurface while connected until
    // hardware confirms latching a strictly newer replacement frame.
    if(!tbExtWaitLatchSeq)return false;
    return baldur_dp_external_latched_seq()>=tbExtWaitLatchSeq;
}
void tbExtMaybeLogSignals(bool report) {
    if(report && tbExtFrames && !(tbExtFrames%120U)) {
        const auto &s=tbExtSignals;
        IOLog("BALDUR-EXTDISP: notify=%u wanted=%u vsync=%u vsync_fail=%u relbuf=%u reports=%u clients=%u released=%u failed=%u rc=%x\n",
              tbExtFrames,s.wanted,s.vsync,s.vsyncFailed,unsigned(tbExtRelbuf),s.reports,
              s.clients,s.released,s.failed,s.error);
        tbExtSignals={};
    }
}
void tbExtRetireHeldZc(bool report) {
    if(!tbExtHeldZc)return;
    const auto *held=tbExtHeldZc;
    const uint64_t copied=report?tbExtHeldZcCopy:0;
    tbExtHeldZc=nullptr;
    tbExtHeldZcCopy=0;
    pendingSwapAbsTime=report?mach_absolute_time():0;
    pendingSwapTime=report?mach_continuous_time():0;
    if(report && vsyncWanted())++tbExtSignals.wanted;
    tbExtReleaseFor=report?held:nullptr;
    const uint64_t entered=copied?nowUs():0;
    native_legacy_parent_complete_current_swap(this);
    if(copied)tbExtDelivery.finish(copied,tbExtStreamEpoch,entered,nowUs());
    tbExtReleaseFor=nullptr;
    pendingSwapTime=pendingSwapAbsTime=0;
    tbExtMaybeLogSignals(report);
}
void clear_up_swap_queue_gated() override {
    if(tbExternal) {
        /* R158 (B4): If connected and scanning a live zero-copy IOSurface, nudge DMA2/3
         * onto a static black slot before releasing the held swap. */
        if((tbExtHeldZc || tbExtDefCur.swapId || tbExtDefRet.swapId) &&
           tbExtConnected && !tbExtDraining && &baldur_dp_external_present) {
            (void)baldur_dp_external_present(nullptr,0,0,tbExtWidth,tbExtHeight);
        }
        tbExtFlushDeferredRelbuf(true);
        tbExtRetireHeldZc(false);
        tbExtForgetPending();
    }
    else tbPrimaryCancelAsync();
    native_legacy_parent_clear_swap_queue(this);
}
bool tbExtComplete(const OriginalLegacySwapRequest *request) {
    /* R158 (B4): Snapshot copied/zc ownership BEFORE retiring held ZC so any
     * reentrant clear_up_swap_queue_gated() inside parent completion is detected. */
    const bool copiedHead=(request==tbExtHead && tbExtStage==TbExtStage::Copied);
    const bool wasZc=tbExtLastWasZc;
    if(tbExtHeldZc) {
        if(!tbExtCanRetireHeldZc())return false;
        tbExtRetireHeldZc(tbExtConnected && !tbExtDraining);
        if(copiedHead && tbExtHead!=request)return false;
    }
    if(!activateOnlyPendingSwap(request))return false;
    const bool report=tbExtConnected && !tbExtDraining && copiedHead;
    const bool holdZc=report && wasZc;
    const bool splitRelbuf=holdZc && tbExtZcRelbufSplit() && !tbExtDefCur.swapId;
    removeValidated(request);
    tbExtHead=nullptr;
    tbExtLastWasZc=false;
    tbExtCleanedOnly=false;
    tbExtWaitLatchSeq=0;
    if(holdZc && !splitRelbuf) {
        // Fallback held-zc path (tb-zc-relbuf-split=0 or zc-early-reuse fuse tripped).
        tbExtHeldZc=request;
        tbExtHeldZcCopy=tbExtLastCopy;
        return true;
    }
    // Complete kLegacyCurrentSwap immediately; when splitRelbuf is true,
    // tbExtRelease() captures swapID into tbExtDefCur and defers relbuf until
    // hardware latches the next replacement frame.
    pendingSwapAbsTime=report?mach_absolute_time():0;
    pendingSwapTime=report?mach_continuous_time():0;
    if(report && vsyncWanted())++tbExtSignals.wanted;
    tbExtReleaseFor=report?request:nullptr;
    tbExtCaptureSwapId=splitRelbuf;
    const uint64_t copied=report?tbExtLastCopy:0;
    const uint64_t entered=copied?nowUs():0;
    native_legacy_parent_complete_current_swap(this);
    if(copied)tbExtDelivery.finish(copied,tbExtStreamEpoch,entered,nowUs());
    tbExtCaptureSwapId=false;
    tbExtReleaseFor=nullptr;
    tbExtLastZcSurface=0;
    pendingSwapTime=pendingSwapAbsTime=0;
    tbExtMaybeLogSignals(report);
    return true;
}
enum class TbEdge { Pass, Done, Restart };
TbEdge tbExtBeforeVbl(const OriginalLegacySwapRequest *r, uint64_t seen, bool ready) {
    if(!r || r!=tbExtHead || !tbExtHeldZc || !tbExtLastWasZc ||
       tbExtStage!=TbExtStage::Copied || tbExtZcRelbufSplit() ||
       !tbExtConnected || tbExtDraining || !tbExtWaitLatchSeq ||
       seen!=tbExtWaitLatchSeq || !ready) return TbEdge::Pass;
    return tbExtComplete(r)?TbEdge::Done:TbEdge::Restart;
}
void tbExtSubmit() {
    const auto *request=pendingSwapRequest();
    auto *ticket=request?tbExtTicket(request):nullptr;
    if(!ticket){tbExtHead=nullptr;return;}
    if(request!=tbExtHead) {
        tbExtHead=request;tbExtSince=nowUs();tbExtStage=TbExtStage::New;
        tbExtSlotStart=tbExtFenceStart=0;tbExtFirstRetry=false;tbExtCleanedOnly=false;tbExtPace={};
    }
    // A busy current-swap slot can defer completion after a successful copy.
    // In that case only retry activation, never copy this same head twice.
    if(tbExtStage!=TbExtStage::Copied && tbExtStage!=TbExtStage::Dropped) {
        TbExtFrame f={};
        // Match the family's queue readiness check before reading pixels.
        // A signal can arrive after the first kick. Never copy on timeout.
        const uint32_t update=tbPlaneWord(request,kRequestMasks);
        const uint32_t ready=tbPlaneWord(request,kRequestMasks+4);
        const bool layerReady=!(ready & ~update) && (ready & ~0x80000000U)==(update & ~0x80000000U);
        if(!layerReady && !tbPlaneWord(request,kRequestDropReasons) &&
           nowUs()-tbExtSince<250000u){++tbExtPerf.layer;++tbExtRetries;return;}
        bool valid=layerReady && tbExtFrame(request,f,*ticket,true);
        if(valid) {
            if(tbExtStage==TbExtStage::New)
                tbExtSource={uintptr_t(f.memory),f.base,f.bytes,f.stride,f.format};
            else if(!tbExtSource.matches(f))
                valid=false; // a fence or cache operation on a different view cannot be reused
        }
        if(tbExtStage==TbExtStage::New && (!tbExtFrames || !valid) && tbExtDrops<3)
            IOLog("BALDUR-EXTDISP: head update=%x ready=%x->%x drop=%x valid=%u blank=%u\n",
                  update,ticket->ready,ready,
                  tbPlaneWord(request,kRequestDropReasons),unsigned(valid),unsigned(!ticket->surface));
        if(!valid)tbExtStage=TbExtStage::Dropped;
        else if(tbExtCopy(f,*ticket)) {
            tbExtStage=TbExtStage::Copied;
            const uint64_t done=nowUs(), headUs=done-tbExtSince;
            auto &timing=tbExtPerf;
            timing.headUs+=headUs;
            if(headUs>timing.headMax)timing.headMax=headUs;
            if(headUs*1000U>tbExtPeriodNs())++timing.overBudget;
            // Validation can precede the previous copy. Measure that overlap
            // separately from time with no newly validated frame. Exclude
            // gaps over 100 ms from the active gap mean and report their count.
            if(ticket->accepted && ticket->accepted<=tbExtSince) {
                const uint64_t queued=tbExtSince-ticket->accepted;
                timing.queueUs+=queued;
                if(queued>timing.queueMax)timing.queueMax=queued;
                if(tbExtLastCopy && ticket->accepted<tbExtLastCopy)++timing.overlap;
                else if(tbExtLastCopy) {
                    const uint64_t gap=ticket->accepted-tbExtLastCopy;
                    if(gap>100000U)++timing.idle;
                    else {
                        timing.gapUs+=gap;++timing.gapSamples;
                        timing.parts.add(tbExtDelivery,tbExtStreamEpoch,tbExtLastCopy,ticket->accepted);
                        if(gap>timing.gapMax)timing.gapMax=gap;
                    }
                }
            }
            tbExtLastCopy=done;
            tbExtDelivery={done,0,0,tbExtStreamEpoch};
            if(++tbExtFrames==1 || tbExtFrames==120)
                IOLog("BALDUR-EXTDISP: %ux%u@%u copied=%u blank=%u retries=%u drops=%u\n",
                      tbExtWidth,tbExtHeight,tbExtHz,tbExtFrames,!f.memory?1u:0u,tbExtRetries,tbExtDrops);
            if(!(tbExtFrames%120U)) {
                const auto &p=tbExtPerf;
                IOLog("BALDUR-EXTDISP: batch=%u avg_us head=%u flush=%u copy=%u waits layer=%u fence=%u slot=%u active=%u missed=%u drops=%u wake=%u phase=%u\n",
                      tbExtFrames,unsigned(p.headUs/120U),unsigned(p.flushUs/120U),unsigned(p.copyUs/120U),
                      p.layer,p.fence,p.busy,p.activate,p.missed,tbExtDrops,p.wakes,p.phased);
                IOLog("BALDUR-EXTDISP: pace=%u armed=%u short=%u over=%u head_max=%llu queue_avg=%llu queue_max=%llu gap_n=%u gap_avg=%llu gap_max=%llu overlap=%u idle=%u def_rel=%u reuse=%u\n",
                      tbExtFrames,p.armed,p.shortRetries,p.overBudget,p.headMax,p.queueUs/120U,
                      p.queueMax,p.gapSamples,p.gapSamples?p.gapUs/p.gapSamples:0ULL,p.gapMax,p.overlap,p.idle,
                      p.zcDefRel,p.zcEarlyReuse);
                IOLog("BALDUR-EXTDISP: waits=%u gpu_frames=%u gpu_us=%u gpu_max=%u depth=%u unavailable=%u slot_frames=%u slot_us=%u slot_max=%u\n",
                      tbExtFrames,p.gpuFrames,p.gpuUs,p.gpuMax,p.depthMax,p.unavailable,
                      p.slotFrames,p.slotUs,p.slotMax);
                IOLog("BALDUR-EXTDISP: flush=%u jobs=%u shared=%u canceled=%u helper_avg_kib=%u max_us=%u\n",
                      tbExtFrames,p.flushJobs,p.flushShared,p.flushCanceled,
                      p.flushJobs?p.flushHelperKiB/p.flushJobs:0U,p.flushMax);
                if(p.physical || p.physFallback)
                    IOLog("BALDUR-EXTDISP: pinned=%u frames=%u pages=%u ranges=%u fallback=%u avg_us=%u\n",
                          tbExtFrames,p.physical,p.physPages,p.physRanges,p.physFallback,
                          p.physical?unsigned(p.physUs/p.physical):0U);
                const auto &g=p.parts;
                IOLog("BALDUR-EXTDISP: delivery=%u paired=%u missing=%u early=%u before_us=%llu parent_us=%llu after_us=%llu parent_max=%llu after_max=%llu\n",
                      tbExtFrames,g.paired,g.missing,g.beforeReturn,g.beforeUs,g.parentUs,g.afterUs,
                      g.maxParentUs,g.maxAfterUs);
                if(p.samples)
                    IOLog("BALDUR-EXTDISP: fences=%u samples=%u trim=%u writer=%u clear=%u unknown=%u busy=%u hit=%u miss=%u fail=%u avg_us=%u max_us=%u\n",
                          tbExtFrames,p.samples,p.trimmed,p.writer,p.clear,p.unknown,p.contended,
                          p.pagesHit,p.pagesMiss,p.pagesFailed,p.sampleUs/p.samples,p.sampleMax);
                tbExtPerf={};
            }
        } else if(nowUs()-tbExtSince<250000u){
            if(tbExtStage==TbExtStage::Fence || tbExtStage==TbExtStage::New)++tbExtPerf.fence;
            ++tbExtRetries;
            return;
        }
        else tbExtStage=TbExtStage::Dropped;
        if(tbExtStage==TbExtStage::Dropped && ++tbExtDrops<=3)
            IOLog("BALDUR-EXTDISP: withdrawing swap after %u us\n",unsigned(nowUs()-tbExtSince));
    }
    if(tbExtHeldZc) {
        // A dropped swap never queued a replacement frame. Submit a static black
        // frame so DMA2/3 switches off the live zero-copy IOSurface before relbuf.
        if(tbExtStage==TbExtStage::Dropped && !tbExtWaitLatchSeq && tbExtConnected && !tbExtDraining) {
            if(baldur_dp_external_present(nullptr,0,0,tbExtWidth,tbExtHeight)) {
                tbExtLastWasZc=false;
                tbExtWaitLatchSeq=&baldur_dp_external_submit_seq ? baldur_dp_external_submit_seq() : 0ULL;
            }
            return;
        }
        if(!tbExtCanRetireHeldZc())return;
    }
    if(!tbExtComplete(request))++tbExtPerf.activate;
}
void tbExtDrain() {
    if(!tbExternal || tbExtDraining)return;
    tbExtDraining=true;
    tbExtFlushDeferredRelbuf(true);
    tbExtRetireHeldZc(false);
    for(unsigned i=0;i<16;++i) {
        const auto *r=pendingSwapRequest();
        if(!r || !tbExtComplete(r))break;
    }
    // Mode changes can reenter while the family is retiring the old head.
    // Do not let those old surfaces through when the next display comes up.
    const bool retry=!tbExtDrainPending;
    tbExtDrainPending=pendingSwapRequest()!=nullptr;
    if(retry && tbExtDrainPending && tbExtTimer && !tbExtTicking)
        tbExtTimer->setTimeoutUS(1000);
    tbExtForgetPending();
    tbExtNext=tbExtAnchor=0;tbExtRate=0;
    tbExtFrames=tbExtRetries=tbExtDrops=tbExtRejects=tbExtScales=0;
    tbExtProbeFrame=0;
    tbExtPerf={};
    tbExtSignals={};
    tbExtClearPages();
    tbClearSources();
    tbExtDraining=false;
}

// Keep the nominal display clock independent of queue progress. A kick
// signals a new head or a layer completion. Wake on the workloop even if
// a future vsync is already armed. A reentrant kick is covered by the tail
// check below. Never copy from inside the family's kick callback.
void tbExtKick() {
    if(!tbExternal || !tbExtConnected || !tbExtTimer || tbExtTicking || tbExtDraining || tbExtDrainPending)return;
    tbExtTimer->setTimeoutUS(1);
}
// A completed flip is an observation of the scan clock. Keep one deadline
// even when the compositor is idle or a sample is missed. Steer that
// deadline toward the nearest physical edge without issuing a second tick.
void tbExtAlign(uint64_t now,uint64_t edge) {
    if(edge>now)edge=0;
    if(!tbExtNext) {
        tbExtAdjusted=false;
        tbExtNext=edge?now-(now-edge)%tbExtInterval:now;
    }
    if(!edge || edge==tbExtAnchor)return;
    tbExtAnchor=edge;
    ++tbExtPerf.phased;
    // Two slot releases can straddle the same pending deadline.
    if(tbExtAdjusted)return;
    const int64_t period=int64_t(tbExtInterval);
    int64_t error=(int64_t(edge)-int64_t(tbExtNext))%period;
    if(error>period/2)error-=period;
    if(error<-period/2)error+=period;
    // Ignore sub-line/timestamp jitter. Limit a correction to 1/16 frame.
    if(error>=-period/256 && error<=period/256)return;
    const int64_t limit=period/16;
    if(error>limit)error=limit;
    if(error<-limit)error=-limit;
    tbExtAdjusted=true;
    tbExtNext=uint64_t(int64_t(tbExtNext)+error);
}
// Treat start/stop as a hint to query DP now. The locked DP state
// decides whether this is a detach or an ordinary desktop modeset.
void tbExtPollConnection() {
    const bool draining=tbExtDrainPending;
    if(draining)tbExtDrain();
    const uint32_t epoch=baldur_gop_external_epoch();
    if(epoch==tbExtStreamEpoch && !(draining && !tbExtDrainPending) &&
       mach_absolute_time()<tbExtPoll)return;
    tbExtStreamEpoch=epoch;
    const bool connected=tbExtConnected;
    tbExtHotplug();
    // One early recheck if both edges arrived while we were blocked.
    // A persistent detach or blocked current slot keeps the normal poll.
    const bool retry=(connected && !tbExtConnected) || (!draining && tbExtDrainPending);
    uint64_t span=0;
    nanoseconds_to_absolutetime(retry?1000000ull:tbExtConnected?100000000ull:200000000ull,&span);
    tbExtPoll=mach_absolute_time()+span;
}
void tbExtTick(IOTimerEventSource *timer,bool latched=false) {
    if(!timer || timer!=tbExtTimer || tbExtTicking || tbExtDraining)return;
    tbExtTicking=true;
    tbExtPollConnection();
    uint64_t wake=tbExtPoll;
    if(tbExtConnected && !tbExtAsleep && !tbExtDrainPending && tbExtMode() && timer==tbExtTimer) {
        if(tbExtRate!=tbExtHz) {
            tbExtRate=tbExtHz;
            nanoseconds_to_absolutetime(tbExtPeriodNs(),&tbExtInterval);
            tbExtNext=tbExtAnchor=0;
        }
        if(latched)++tbExtPerf.wakes;
        tbExtFlushDeferredRelbuf(false);
        bool advanced=false;
        if(vsyncWanted()) {
            const uint64_t edge=tbExtWake && (latched || !tbExtNext) ?
                baldur_gop_external_phase(tbExtModes[tbExtSelected].pclk_khz) : 0;
            uint64_t now=mach_absolute_time();
            tbExtAlign(now,edge);
            if(tbExtEdgeMode==1 && tbExtWidth==3840 && tbExtHeight==2160 &&
               tbExtHz==120 && now>=tbExtNext && tbExtHeldZc && tbExtRelbuf &&
               &baldur_dp_external_latched_seq && &baldur_dp_external_slot_ready &&
               baldur_gop_relbuf_client(this)) {
                const auto *r=pendingSwapRequest();
                const auto epoch=tbExtStreamEpoch;
                const auto due=tbExtNext;
                const uint64_t seen=baldur_dp_external_latched_seq();
                const bool ready=r && isValidated(r) && seen==tbExtWaitLatchSeq &&
                    baldur_dp_external_slot_ready() && tbExtDelivery.epoch==epoch &&
                    baldur_gop_external_epoch()==epoch;
                const auto result=tbExtBeforeVbl(r,seen,ready);
                if(result!=TbEdge::Pass) {
                    if(result==TbEdge::Restart || timer!=tbExtTimer || !tbExtConnected ||
                       tbExtAsleep || tbExtDrainPending || tbExtDraining ||
                       tbExtNext!=due || tbExtHeldZc!=r || !vsyncWanted() ||
                       epoch!=baldur_gop_external_epoch()) {
                        tbExtTicking=false;
                        if(timer==tbExtTimer)timer->setTimeoutUS(1);
                        return;
                    }
                    advanced=true;
                    now=mach_absolute_time();
                }
            }
            if(now>=tbExtNext) {
                const uint64_t skipped=(now-tbExtNext)/tbExtInterval;
                tbExtPerf.missed+=unsigned(skipped);
                const uint64_t stamp=tbExtNext+skipped*tbExtInterval;
                tbExtNext=stamp+tbExtInterval;
                tbExtAdjusted=false;
                if(baldur_gop_send_vsync(this,stamp,mach_continuous_time()-(now-stamp),tbExtInterval))
                    ++tbExtSignals.vsync;
                else ++tbExtSignals.vsyncFailed;
            }
        } else {
            tbExtNext=0;
            static int tbExtVblCached=-1;
            int extVbl=__atomic_load_n(&tbExtVblCached,__ATOMIC_ACQUIRE);
            if(extVbl<0) {
                unsigned v=1U;
                (void)PE_parse_boot_argn("tb-ext-vbl",&v,sizeof(v));
                extVbl=v!=0U?1:0;
                __atomic_store_n(&tbExtVblCached,extVbl,__ATOMIC_RELEASE);
            }
            if(extVbl && tbExtWake && latched) {
                const uint64_t edge=baldur_gop_external_phase(tbExtModes[tbExtSelected].pclk_khz);
                const uint64_t now=mach_absolute_time();
                if(edge && edge<=now && edge!=tbExtAnchor) {
                    tbExtAnchor=edge;
                    ++tbExtPerf.phased;
                }
            } else if(!extVbl) {
                tbExtAnchor=0;
            }
        }
        // Bounded 2-step attempt per wake: if the first step retires a held ZC
        // swap and activates R_N, immediately advance into R_{N+1} on this same
        // workloop turn instead of eating an extra 1 us timer hop every frame.
        if(tbExtConnected && !tbExtDrainPending && timer==tbExtTimer) {
            const auto *before=pendingSwapRequest();
            tbExtSubmit();
            const auto *after=pendingSwapRequest();
            if(!advanced && after && after!=before && isValidated(after) &&
               tbExtConnected && !tbExtDrainPending && timer==tbExtTimer) {
                tbExtSubmit();
            }
        }
        if(tbExtFrames && tbExtProbeFrame!=tbExtFrames && (tbExtFrames==1U || !(tbExtFrames%120U))) {
            tbExtProbeFrame=tbExtFrames;
            baldur_gop_probe_vsync_queues(this,"ext");
        }
        if(tbExtNext && tbExtNext<wake)wake=tbExtNext;
        const auto *head=pendingSwapRequest();
        if(tbExtConnected && !tbExtDrainPending && head && isValidated(head)) {
            const bool same=head==tbExtHead;
            uint64_t retry=0;
            if(same && tbExtStage==TbExtStage::Fence) {
                // Check retirement on every wake. Consume a short retry only
                // when scheduling a new deadline for the same pending writer.
                const uint64_t elapsed=tbExtPace.left?nowUs()-tbExtFenceStart:0;
                retry=tbExtPace.deadline(mach_absolute_time(),elapsed,tbExtFirstRetry,
                                         tbExtPerf.shortRetries);
                tbExtFirstRetry=false;
            } else {
                // A released slot wakes us immediately. Keep the existing
                // fallback poll, and give a new head a fresh workloop turn.
                const bool slot=tbExtStage==TbExtStage::Flushed || tbExtStage==TbExtStage::CleanedZc;
                const bool busy=slot || tbExtStage==TbExtStage::Copied ||
                                (tbExtHeldZc && tbExtStage==TbExtStage::Dropped);
                uint64_t delay=0;
                if(same && busy && tbExtWake)delay=tbExtInterval/2;
                else nanoseconds_to_absolutetime(!same?1000ULL:busy?900000ULL:500000ULL,&delay);
                retry=mach_absolute_time()+delay;
            }
            if(retry<wake)wake=retry;
        }
    } else tbExtNext=0;
    tbExtTicking=false;
    if(timer==tbExtTimer)timer->wakeAtTime(wake);
}
static void tbExtSlotFired(OSObject *owner,IOInterruptEventSource *source,int) {
    // Already on this external display's gated work loop. No DP lock is held.
    auto *d=static_cast<NativeLegacyDisplay *>(owner);
    if(source==d->tbExtWake)d->tbExtTick(d->tbExtTimer,true);
}
static void tbExtFired(OSObject *owner,IOTimerEventSource *timer) {
    auto *d=static_cast<NativeLegacyDisplay *>(owner);
    if(IOWorkLoop *loop=d->getWorkLoop())
        loop->runAction([](OSObject *o,void *source,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(o)->tbExtTick(static_cast<IOTimerEventSource *>(source));
            return kIOReturnSuccess;
        },d,timer);
}
bool tbExtStartTimer() {
    if(!tbExternal || !&baldur_dp_external_present)return false;
    if(tbExtTimer)return true;
    IOWorkLoop *loop=getWorkLoop();
    if(!loop)return false;
    tbExtTimer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::tbExtFired);
    if(!tbExtTimer)return false;
    if(loop->addEventSource(tbExtTimer)!=kIOReturnSuccess){OSSafeReleaseNULL(tbExtTimer);return false;}
    tbExtWake=IOInterruptEventSource::interruptEventSource(this,&NativeLegacyDisplay::tbExtSlotFired);
    if(tbExtWake && loop->addEventSource(tbExtWake)==kIOReturnSuccess) {
        if(baldur_gop_external_wake(tbExtWake,true))tbExtWake->enable();
        else {loop->removeEventSource(tbExtWake);OSSafeReleaseNULL(tbExtWake);}
    } else OSSafeReleaseNULL(tbExtWake);
    // The initial connection is announced by start(). Leave the first poll
    // until after that announcement. A swap or vsync registration wakes us.
    uint64_t span=0;
    nanoseconds_to_absolutetime(100000000ull,&span);
    tbExtNext=tbExtRate=0;
    tbExtPoll=mach_absolute_time()+span;
    tbExtTimer->wakeAtTime(tbExtPoll);
    return true;
}
void tbExtStopTimer() {
    auto *timer=tbExtTimer;
    if(!timer)return;
    tbExtTimer=nullptr;
    timer->cancelTimeout();
    if(tbExtWake) {
        baldur_gop_external_wake(tbExtWake,false);
        tbExtWake->disable();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(tbExtWake);
        OSSafeReleaseNULL(tbExtWake);
    }
    if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(timer);
    timer->release();
    tbExtClearPages();
}
