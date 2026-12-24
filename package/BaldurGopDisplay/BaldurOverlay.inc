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
    bool enabled, active, pulse, testNext, remove, advertised, verified, cursor;
};
static TbPlane &tbPlane() { static TbPlane p={};return p; }
void tbPublishLayers(bool second) {
    auto &p=tbPlane();
    const bool cursor=p.owner==this && p.cursor;
    OSDictionary *layers=OSDictionary::withCapacity(2);
    OSNumber *count=OSNumber::withNumber(second?2ULL:1ULL,32);
    bool ok=layers && count && layers->setObject("MaxNumLayers",count);
    if(second) {
        if(cursor)ok=ok && layers->setObject("FullFrameRequired",kOSBooleanFalse) &&
            setProperty("IOMFBRGBMultiPlaneSupportKey",kOSBooleanTrue) &&
            setProperty("IOMFBRGBSupportsCursorOnSCLregionKey",kOSBooleanTrue);
        ok=ok && setProperty("IOMFBDisableFlip",kOSBooleanTrue) && setProperty("SupportRelbufInfoCb",1ULL,32);
    } else if(p.owner==this) {
        removeProperty("IOMFBDisableFlip");
        if(cursor) {
            removeProperty("IOMFBRGBMultiPlaneSupportKey");
            removeProperty("IOMFBRGBSupportsCursorOnSCLregionKey");
        }
    }
    // Publish the layer count last. Never accept a detached swap on partial setup.
    ok=ok && setProperty("IOMFBNumLayers",layers);
    OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    if(p.owner==this)p.advertised=second && ok;
    if(second && !ok)tbPublishLayers(false);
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
// Run on the display gate before the board registers IOMobileFramebuffer.
// Repeat the R34 split-DMA latch and full route restore with transparent BGRA.
// A latch failure retains the normal fault, timeout and deferred drop paths.
void tbProbeCursor() {
    auto &p=tbPlane();
    if(p.owner!=this || !p.enabled || !p.timer || !logicalPM || p.active || p.pending ||
       gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE) ||
       !baldur_dpu_overlay_ready())return;
    if(!tbPlaneCopy(nullptr,nullptr,true,true) || !baldur_dpu_overlay_present(&p.next)) {
        tbPlaneFault();return;
    }
    p.slot^=1u;p.active=true;tbPlaneDrop();
    if(p.active || !p.enabled || !baldur_dpu_overlay_ready())return;
    p.verified=p.cursor=true;
    tbPublishLayers(true);
    tbPlaneReport(p.advertised?"cursor-ready":"cursor-unavailable");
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
    unsigned mode=0;
    if(wl && p.owner==this && PE_parse_boot_argn("dpu-overlay",&mode,sizeof(mode)) && mode==3)
        wl->runAction([](OSObject *o,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(o)->tbProbeCursor();return kIOReturnSuccess;
        },this);
}
static uint32_t tbPlaneWord(const OriginalLegacySwapRequest *r,unsigned offset) {
    uint32_t v;memcpy(&v,reinterpret_cast<const uint8_t *>(r)+offset,4);return v;
}
static OSObject *tbPlaneSurface(const OriginalLegacySwapRequest *r) {
    OSObject *obj=nullptr;memcpy(&obj,reinterpret_cast<const uint8_t *>(r)+kRequestSurfaces+sizeof(obj),sizeof(obj));return obj;
}
struct TbGeometry { uint32_t src[4],dst[4]; IOMemoryDescriptor *mem; uint64_t base,pitch; bool hidden; };
// A hotspot can put the upper-left corner outside the logical display.
// Clip one-to-one pixels before rotation. Keep source and destination aligned.
static bool tbClipCursor(TbGeometry &g) {
    auto *a=g.src,*d=g.dst;
    if(!d[2] || !d[3]){g.hidden=true;return true;}
    if(!native_legacy_rect_in_bounds(a,16384,16384) || a[2]!=d[2] || a[3]!=d[3])return false;
    for(unsigned i=0;i<2;++i) {
        const int64_t pos=int32_t(d[i]),end=pos+d[i+2];
        const int64_t limit=i?BALDUR_GOP_PANEL_WIDTH:BALDUR_GOP_PANEL_HEIGHT;
        if(end<=0 || pos>=limit){g.hidden=true;return true;}
        const int64_t start=pos<0?0:pos;
        a[i]+=uint32_t(start-pos);d[i]=uint32_t(start);
        a[i+2]=d[i+2]=uint32_t((end>limit?limit:end)-start);
    }
    return true;
}
bool tbPlaneLayout(const OriginalLegacySwapRequest *r,OSObject *s,TbGeometry &g) {
    if(!s || !s->metaCast("IOSurface") || native_legacy_surface_format(s)!=0x42475241 ||
       native_legacy_surface_planes(s)>1 || tbPlaneWord(r,0x268+4)&4U)return false;
    auto *b=reinterpret_cast<const uint8_t *>(r);
    memcpy(g.src,b+kRequestRect0+16,16);memcpy(g.dst,b+kRequestRect1+16,16);
    auto *a=g.src,*d=g.dst;
    if(tbPlane().cursor) {
        if(!tbClipCursor(g))return false;
        if(g.hidden)return true;
    }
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
       (s[0] && !(u&1u) && !(p.cursor && u==2u)) || (s[1] && !(u&2u)) ||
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
bool tbPlaneCopy(const OriginalLegacySwapRequest *r,OSObject *s,bool test,bool transparent=false) {
    auto &p=tbPlane();TbGeometry g={};
    p.remove=false;
    const uint32_t *src=nullptr;
    if(test) {
        g.dst[0]=1328;g.dst[1]=824;g.dst[2]=384;g.dst[3]=256;
    } else {
        if(!tbPlaneLayout(r,s,g))return false;
        if(g.hidden){p.remove=true;return true;}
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
        volatile uint32_t *pixels=dst;
        for(unsigned j=0;j<d[2];j++)for(unsigned i=0;i<d[3];i++)
            pixels[j*(stride/4)+i]=transparent?0u:(j<192?0xff00d0ffu:0xffff8500u);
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
    if(p.pulse || p.submits<=2 || !(p.submits%120)) {
        const bool cursorOnly=p.cursor && tbPlaneWord(r,kRequestMasks)==2u;
        tbPlaneReport(p.pulse?"test":(cursorOnly?"cursor-only":"surface"));
    }
}
bool tbPlaneKick(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();if(p.owner!=this)return false;
    const auto mask=tbPlaneWord(r,kRequestMasks);
    const bool second=mask&2u;
    if(!p.enabled && p.active && (mask&1U)){p.pending=r;p.remove=true;}
    if(p.enabled && p.pending!=r) {
        const unsigned mode=baldur_overlay_take_test();
        if(mode==4 || mode==5)baldur_pacing_set_irq(mode==5);
        if(mode==2 && p.verified && !p.active){tbPublishLayers(true);tbPlaneReport("detach-on");}
        if(mode==3){tbPublishLayers(false);if(p.active)tbPlaneDrop();tbPlaneReport("detach-off");}
        const bool asleep=p.cursor && (gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE));
        OSObject *s=second && p.advertised && !asleep?tbPlaneSurface(r):nullptr;
        const bool test=mode==1 && p.timer && !p.active && !s && !gPanelBlanked && (mask&1u) && !p.advertised;
        if(s || test) {
            if(s && !gpuWrote(r)){transferred=true;return true;}
            if(!tbPlaneCopy(r,s,test))tbPlaneFault();
            else {p.pending=r;p.testNext=test;}
        } else if(p.active && ((second && !p.pulse) || gPanelBlanked)) {
            p.pending=r;p.remove=true;
        }
    }
    // Even a previously validated, now withdrawn cursor must retire exactly
    // once. Never pass its stale desktop ID to the full-frame/blank path.
    if((p.advertised && !(mask&1U) && second) || (p.cursor && mask==2u)) {
        transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
        finishTransfer(r,false,mach_absolute_time());return true;
    }
    return false;
}
