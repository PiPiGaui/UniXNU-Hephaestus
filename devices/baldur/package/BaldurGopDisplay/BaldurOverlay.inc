// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included in NativeLegacyDisplay. One built-in panel, no IOMFB ABI changes.
// An unchanged layer survives an update to the other one. Only the currently
// owned swap request holds an IOSurface. DMA always reads our own panel slot.
struct TbPlane {
    IOMemoryMap *map;
    IOTimerEventSource *timer;
    NativeLegacyDisplay *owner;
    const OriginalLegacySwapRequest *pending;
    baldur_dpu_overlay next;
    unsigned slot, submits, rejects, retries;
    bool enabled, active, pulse, testNext, remove, advertised, verified;
};
static TbPlane &tbPlane() { static TbPlane p={};return p; }
void tbPublishLayers(bool second) {
    if(tbPlane().owner==this)tbPlane().advertised=second;
    OSDictionary *layers=OSDictionary::withCapacity(1);
    OSNumber *count=OSNumber::withNumber(second?2ULL:1ULL,32);
    if(layers && count && layers->setObject("MaxNumLayers",count))setProperty("IOMFBNumLayers",layers);
    if(second) {
        setProperty("IOMFBDisableFlip", kOSBooleanTrue);
        setProperty("SupportRelbufInfoCb",1ULL,32);
    } else if(tbPlane().owner==this) removeProperty("IOMFBDisableFlip");
    OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
}
void tbPlaneReport(const char *op) {
    auto &p=tbPlane();char diag[256]={};
    baldur_dpu_format_overlay(diag,sizeof diag);
    printf("BALDUR GopDisplay: plane2 %s latched=%u rejects=%u active=%u %s\n",op,p.submits,p.rejects,(unsigned)p.active,diag);
}
void tbPlaneDrop(bool timerFiring=false) {
    auto &p=tbPlane();if(p.owner!=this)return;
    p.pending=nullptr;
    if(p.timer && !timerFiring)p.timer->cancelTimeout();
    if(p.active && !baldur_dpu_overlay_disable()){
        p.enabled=false;tbPublishLayers(false);
        if(p.timer && p.retries++<3)p.timer->setTimeoutMS(50);
        tbPlaneReport("restore-error");return;
    }
    p.active=p.pulse=false;p.retries=0;
}
static void tbEndTest(OSObject *owner,IOTimerEventSource *) {
    auto &p=tbPlane();
    if(p.owner==owner && (p.pulse || p.retries)){
        const bool test=p.pulse;
        printf("BALDUR GopDisplay: plane2 timer begin\n");
        p.owner->tbPlaneDrop(true);
        if(!p.active){p.verified=test && p.enabled;p.owner->tbPlaneReport("disabled");}
    }
}
void tbPlaneStop() {
    auto &p=tbPlane();if(p.owner!=this)return;
    tbPlaneDrop();
    if(p.timer){if(auto *w=getWorkLoop())w->removeEventSource(p.timer);OSSafeReleaseNULL(p.timer);}
    OSSafeReleaseNULL(p.map);p={};
}
void tbPlaneStart() {
    static_assert(BALDUR_DPU_OVERLAY_FIRST>=BALDUR_GOP_FB_PHYS+BALDUR_GOP_PANEL_HEIGHT*BALDUR_GOP_PANEL_STRIDE,"GOP overlap");
    static_assert(BALDUR_DPU_OVERLAY_FIRST+2*BALDUR_DPU_OVERLAY_SLOT_BYTES<=BALDUR_GOP_FB_PHYS+BALDUR_GOP_FB_APERTURE,"outside splash");
    auto &p=tbPlane();auto *wl=getWorkLoop();
    if(!p.owner && wl && primary && tbLandscape && !tbHalfSize && fenceTimer && !tbGopConsoleKeep() && baldur_dpu_overlay_ready()){
        const unsigned length=2*BALDUR_DPU_OVERLAY_SLOT_BYTES;
        auto *m=IOMemoryDescriptor::withPhysicalAddress(BALDUR_DPU_OVERLAY_FIRST,length,kIODirectionInOut);
        if(m){p.map=m->map(kIOMapAnywhere|kIOMapWriteCombineCache);m->release();}
        if(p.map && p.map->getVirtualAddress() && p.map->getLength()>=length && p.map->getPhysicalAddress()==BALDUR_DPU_OVERLAY_FIRST) {
            p.owner=this;p.enabled=true;
            p.timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::tbEndTest);
            if(p.timer && wl->addEventSource(p.timer)!=kIOReturnSuccess)OSSafeReleaseNULL(p.timer);
        } else OSSafeReleaseNULL(p.map);
    }
    // Boot as a single surface. Enable detach only after a real latch and
    // detach cycle has succeeded on this panel and an explicit mode request.
    tbPublishLayers(false);
    if(primary)tbPlaneReport(p.enabled?"ready":"single");
}
static uint32_t tbPlaneWord(const OriginalLegacySwapRequest *r,unsigned offset) {
    uint32_t v;memcpy(&v,reinterpret_cast<const uint8_t *>(r)+offset,4);return v;
}
static OSObject *tbPlaneSurface(const OriginalLegacySwapRequest *r) {
    OSObject *obj=nullptr;memcpy(&obj,reinterpret_cast<const uint8_t *>(r)+kRequestSurfaces+sizeof(obj),sizeof(obj));return obj;
}
struct TbGeometry { uint32_t src[4],dst[4]; IOMemoryDescriptor *mem; uint64_t base,pitch; };
bool tbPlaneLayout(const OriginalLegacySwapRequest *r,OSObject *s,TbGeometry &g) {
    if(!s || !s->metaCast("IOSurface") || native_legacy_surface_format(s)!=0x42475241 ||
       native_legacy_surface_planes(s)>1 || tbPlaneWord(r,0x268+4)&4U)return false;
    auto *b=reinterpret_cast<const uint8_t *>(r);
    memcpy(g.src,b+kRequestRect0+16,16);memcpy(g.dst,b+kRequestRect1+16,16);
    auto *a=g.src,*d=g.dst;
    if(!native_legacy_rect_in_bounds(a,16384,16384) ||
       !native_legacy_rect_in_bounds(a,native_legacy_surface_width(s),native_legacy_surface_height(s)) ||
       !native_legacy_rect_in_bounds(d,BALDUR_GOP_PANEL_HEIGHT,BALDUR_GOP_PANEL_WIDTH) ||
       a[2]!=d[2] || a[3]!=d[3] || ((d[3]*4u+63u)&~63u)*d[2]>BALDUR_DPU_OVERLAY_SLOT_BYTES)return false;
    g.mem=native_legacy_surface_descriptor(s);g.pitch=native_legacy_surface_stride(s);g.base=native_legacy_surface_base_offset(s);
    return g.mem && g.mem->metaCast("IOMemoryDescriptor") && !((g.base|g.pitch)&3u) && g.pitch<=0x40000 &&
        native_legacy_surface_bounds_bpp(a[0]+a[2],a[1]+a[3],4,g.pitch,native_legacy_surface_allocation(s),g.mem->getLength()) &&
        baldur_gop_plane_span(g.base,g.pitch,a[1]+a[3],g.mem->getLength(),nullptr,nullptr);
}
// IOMFB +4 is the completion mask, NOT a reliable disable bit.
// Bits 2/3 may be explicitly cleared by the compositor in an all-slot reset.
bool tbPlaneValidate(const OriginalLegacySwapRequest *r,OSObject **s) {
    auto &p=tbPlane();
    const uint32_t u=tbPlaneWord(r,kRequestMasks),c=tbPlaneWord(r,kRequestMasks+4);
    if(!p.advertised || !p.enabled || p.owner!=this || !tbLandscape || tbHalfSize || s[2] || s[3] ||
       ((u&0x80000000U) ? tbPlaneWord(r,kRequestMasks+8)!=0xff000000U : tbPlaneWord(r,kRequestMasks+8)!=0U) ||
       ((u|c)&~0x8000000fu) || (c&~u) || ((u&12u)&~c) || !(u&3u) ||
       (s[0] && !(u&1u)) || (s[1] && !(u&2u)) ||
       tbPlaneWord(r,kRequestDims)!=BALDUR_GOP_PANEL_HEIGHT || tbPlaneWord(r,kRequestDims+4)!=BALDUR_GOP_PANEL_WIDTH ||
       tbPlaneWord(r,kRequestOptions) || tbPlaneWord(r,kRequestOptions+4) || tbPlaneWord(r,kRequestOptions+8))return false;
    TbGeometry g={};
    if(!s[1] || tbPlaneLayout(r,s[1],g))return true;
    if(!p.rejects++)printf("BALDUR GopDisplay: plane2 refused fmt=%x mask=%x/%x src=%ux%u dst=%ux%u\n",
        s[1]->metaCast("IOSurface")?native_legacy_surface_format(s[1]):0,u,c,g.src[2],g.src[3],g.dst[2],g.dst[3]);
    // Reject this shape before accepting ownership. Future requests should
    // be composed to the primary. Keep the last good image until replaced.
    p.enabled=false;tbPublishLayers(false);
    return false;
}
// Transpose the detached surface only. Flip addresses never alias the active
// DMA slot. The source is no longer read after the swap completes.
bool tbPlaneCopy(const OriginalLegacySwapRequest *r,OSObject *s,bool test) {
    auto &p=tbPlane();TbGeometry g={};
    const uint32_t *src=nullptr;
    if(test) {
        g.dst[0]=1328;g.dst[1]=824;g.dst[2]=384;g.dst[3]=256;
    } else {
        if(!tbPlaneLayout(r,s,g))return false;
        auto *m=tbMapSource(g.mem);
        if(!m || !m->getVirtualAddress() || m->getLength()<g.mem->getLength())return false;
        auto base=(uintptr_t)m->getVirtualAddress()+g.base+g.pitch*g.src[1];
        flush_dcache64((addr64_t)base,(unsigned)(g.pitch*g.src[3]),false);
        src=reinterpret_cast<const uint32_t *>(base)+g.src[0];
    }
    auto *d=g.dst;
    const unsigned stride=(d[3]*4+63)&~63u,offset=(p.slot^1u)*BALDUR_DPU_OVERLAY_SLOT_BYTES;
    uint32_t *dst=reinterpret_cast<uint32_t *>(p.map->getVirtualAddress()+offset);
    if(test) {
        for(unsigned j=0;j<d[2];j++)for(unsigned i=0;i<d[3];i++)
            dst[j*(stride/4)+i]=(j<192?0xff00d0ffu:0xffff8500u);
    } else {
        const unsigned pitch=unsigned(g.pitch/4);
        for(unsigned y=0;y<d[3];y+=16)for(unsigned x=0;x<d[2];x+=16) {
            const unsigned w=d[2]-x<16?d[2]-x:16,h=d[3]-y<16?d[3]-y:16;
            for(unsigned i=x;i<x+w;++i) {
                auto *line=dst+(tbFlipped?i:d[2]-1-i)*(stride/4);
                for(unsigned j=y;j<y+h;++j)line[tbFlipped?d[3]-1-j:j]=src[j*pitch+i];
            }
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    p.next={uint32_t(BALDUR_DPU_OVERLAY_FIRST+offset),stride,0,0,
            tbFlipped?BALDUR_GOP_PANEL_WIDTH-d[1]-d[3]:d[1],
            tbFlipped?d[0]:BALDUR_GOP_PANEL_HEIGHT-d[0]-d[2],d[3],d[2]};
    return true;
}
void tbPlaneFault() {
    auto &p=tbPlane();p.pending=nullptr;p.enabled=false;
    tbPlaneReport("fallback");p.active=true;tbPlaneDrop();tbPublishLayers(false);
}
void tbPlaneCommit(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();if(p.pending!=r || p.owner!=this)return;
    p.pending=nullptr;
    if(p.remove){tbPlaneDrop();return;}
    if(!baldur_dpu_overlay_present(&p.next)){tbPlaneFault();return;}
    p.slot^=1u;p.active=true;p.pulse=p.testNext;p.submits++;
    if(p.pulse)p.timer->setTimeoutMS(4000);else if(p.timer)p.timer->cancelTimeout();
    if(p.pulse || p.submits<=2 || !(p.submits%120))tbPlaneReport(p.pulse?"test":"surface");
}
bool tbPlaneKick(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();if(p.owner!=this)return false;
    const auto mask=tbPlaneWord(r,kRequestMasks);
    const bool second=mask&2u;
    if(!p.enabled && p.active && (mask&1U)){p.pending=r;p.remove=true;}
    if(p.enabled && p.pending!=r) {
        OSObject *s=second && p.advertised?tbPlaneSurface(r):nullptr;
        const unsigned mode=baldur_overlay_take_test();
        if(mode==4 || mode==5)baldur_pacing_set_irq(mode==5);
        if(mode==2 && p.verified && !p.active){tbPublishLayers(true);tbPlaneReport("detach-on");}
        if(mode==3){tbPublishLayers(false);if(p.active)tbPlaneDrop();tbPlaneReport("detach-off");}
        const bool test=mode==1 && p.timer && !p.active && !s && !gPanelBlanked && (mask&1u) && !p.advertised;
        if(s || test) {
            if(s && !gpuWrote(r)){transferred=true;return true;}
            if(!tbPlaneCopy(r,s,test))tbPlaneFault();
            else {p.pending=r;p.remove=false;p.testNext=test;}
        } else if(p.active && ((second && !p.pulse) || gPanelBlanked)) {
            p.pending=r;p.remove=true;
        }
    }
    if(p.advertised && !(mask&1U) && second) {
        transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
        finishTransfer(r,false,mach_absolute_time());return true;
    }
    return false;
}
