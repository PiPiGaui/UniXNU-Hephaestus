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
    unsigned slot, submits, rejects, retries, flipsLeft, surfaces, cursorOnly;
    bool enabled, active, pulse, testNext, remove, advertised, verified, cursor;
    bool probe, cursorCaps;
};
static TbPlane &tbPlane() { static TbPlane p={};return p; }
bool tbPlaneAsleep() const {
    return gPanelBlanked || __atomic_load_n(&native_legacy_panel_off,__ATOMIC_ACQUIRE);
}
void tbPublishLayers(bool second,bool cursor=false) {
    auto &p=tbPlane();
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
        if(p.cursor) {
            removeProperty("IOMFBRGBMultiPlaneSupportKey");
            removeProperty("IOMFBRGBSupportsCursorOnSCLregionKey");
        }
    }
    // Publish the layer count last. Never accept a detached swap on partial setup.
    ok=ok && setProperty("IOMFBNumLayers",layers);
    OSSafeReleaseNULL(count);OSSafeReleaseNULL(layers);
    if(p.owner==this){p.advertised=second && ok;p.cursorCaps=p.advertised && cursor;}
    if(second && !ok)tbPublishLayers(false);
}
void tbPlaneReport(const char *op) {
    auto &p=tbPlane();char diag[256]={};
    baldur_dpu_format_overlay(diag,sizeof diag);
    printf("BALDUR GopDisplay: plane2 %s latched=%u rejects=%u active=%u surfaces=%u cursor_only=%u %s\n",
           op,p.submits,p.rejects,(unsigned)p.active,p.surfaces,p.cursorOnly,diag);
}
void tbPlaneDrop(bool timerFiring=false,bool hideOnly=false) {
    auto &p=tbPlane();if(p.owner!=this)return;
    p.pending=nullptr;p.flipsLeft=0;
    // Hiding a cursor must not cancel the independent capability timeout.
    const bool keepProbe=hideOnly && p.probe && p.enabled && p.advertised && !tbPlaneAsleep();
    if(!keepProbe) {
        if(p.probe){p.probe=false;tbPublishLayers(false);}
        if(p.timer && !timerFiring)p.timer->cancelTimeout();
    }
    if(p.active && !baldur_dpu_overlay_disable()){
        p.enabled=p.probe=false;tbPublishLayers(false);
        if(p.timer && p.retries++<3)p.timer->setTimeoutMS(50);
        tbPlaneReport("restore-error");return;
    }
    p.active=p.pulse=false;p.retries=0;
}
static void tbEndTest(OSObject *owner,IOTimerEventSource *) {
    auto &p=tbPlane();
    if(p.owner!=owner)return;
    if(p.probe){
        p.owner->tbPlaneDrop(true);
        p.owner->tbPlaneReport("cursor-expired");
        return;
    }
    if(!p.pulse && !p.retries)return;
    const bool testing=p.pulse && p.enabled && !p.owner->tbPlaneAsleep();
    if(testing && p.flipsLeft && !p.pending) {
        if(!p.owner->tbPlaneCopy(nullptr,nullptr,true,false,p.flipsLeft & 1u) ||
           !baldur_dpu_overlay_present(&p.next)) {
            p.owner->tbPlaneFault();return;
        }
        p.slot^=1u;++p.submits;--p.flipsLeft;
        if(!p.flipsLeft)p.owner->tbPlaneReport("flip-complete");
        if(p.timer->setTimeoutMS(400)==kIOReturnSuccess)return;
    }
    const bool complete=testing && !p.flipsLeft;
    p.owner->tbPlaneDrop(true);
    if(!p.active){p.verified=complete;p.owner->tbPlaneReport("disabled");}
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
    tbPublishLayers(true,true);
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
// Classify the two owned slots just as the retirement path does. Clearing
// unused slots or updating the background does not supply a new desktop.
// This does not relax the separate stale-ID check in tbPlaneValidate.
static bool tbPlaneOnlySecond(uint32_t mask) { return (mask&3u)==2u; }
static OSObject *tbPlaneSurface(const OriginalLegacySwapRequest *r) {
    OSObject *obj=nullptr;memcpy(&obj,reinterpret_cast<const uint8_t *>(r)+kRequestSurfaces+sizeof(obj),sizeof(obj));return obj;
}
struct TbGeometry { uint32_t src[4],dst[4],flip; IOMemoryDescriptor *mem; uint64_t base,pitch; bool hidden; };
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
        const int64_t stop=end>limit?limit:end;
        a[i]+=uint32_t((g.flip&(1u<<i))?end-stop:start-pos);d[i]=uint32_t(start);
        a[i+2]=d[i+2]=uint32_t(stop-start);
    }
    return true;
}
bool tbPlaneLayout(const OriginalLegacySwapRequest *r,OSObject *s,TbGeometry &g) {
    if(!s || !s->metaCast("IOSurface") ||
       !nativeBgra(native_legacy_surface_format(s),native_legacy_surface_planes(s)) ||
       tbPlaneWord(r,0x268+4)&4U)return false;
    // Same layer flags as the Caihong IOMFB frontend. Apply X/Y reflection
    // in logical surface coordinates, before panel rotation.
    g.flip=tbPlaneWord(r,0x268+4)&3U;
    auto *b=reinterpret_cast<const uint8_t *>(r);
    memcpy(g.src,b+kRequestRect0+16,16);memcpy(g.dst,b+kRequestRect1+16,16);
    auto *a=g.src,*d=g.dst;
    if(tbPlane().cursorCaps) {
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
       (s[0] && !(u&1u) && !(p.cursorCaps && tbPlaneOnlySecond(u))) ||
       tbPlaneWord(r,kRequestDims)!=BALDUR_GOP_PANEL_HEIGHT || tbPlaneWord(r,kRequestDims+4)!=BALDUR_GOP_PANEL_WIDTH ||
       tbPlaneWord(r,kRequestOptions) || tbPlaneWord(r,kRequestOptions+4) || tbPlaneWord(r,kRequestOptions+8))return false;
    TbGeometry g={};
    // An unchanged slot can contain the previous ID, not an owned IOSurface.
    if(!(u&2u) || !s[1] || tbPlaneLayout(r,s[1],g))return true;
    if(!p.rejects++)printf("BALDUR GopDisplay: plane2 refused fmt=%x mask=%x/%x src=%ux%u dst=%ux%u\n",
        s[1]->metaCast("IOSurface")?native_legacy_surface_format(s[1]):0,u,c,g.src[2],g.src[3],g.dst[2],g.dst[3]);
    // Validation can run ahead of a previous swap's GPU completion. Reject
    // only this request. Withdrawing capabilities here would discard that
    // pending layer at commit, and prevent a later compatible request.
    // Explicit detach, probe expiry and hardware faults own the teardown.
    return false;
}
// Transpose the detached surface only. Flip addresses never alias the active
// DMA slot. The source is no longer read after the swap completes.
bool tbPlaneCopy(const OriginalLegacySwapRequest *r,OSObject *s,bool test,bool transparent=false,bool invert=false) {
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
            pixels[j*(stride/4)+i]=transparent?0u:((j<192)!=invert?0xff00d0ffu:0xffff8500u);
    } else {
        const unsigned pitch=unsigned(g.pitch/4);
        for(unsigned y=0;y<d[3];y+=16)for(unsigned x=0;x<d[2];x+=16) {
            const unsigned w=d[2]-x<16?d[2]-x:16,h=d[3]-y<16?d[3]-y:16;
            for(unsigned i=x;i<x+w;++i) {
                auto *line=dst+(tbFlipped?i:d[2]-1-i)*(stride/4);
                const unsigned sx=(g.flip&1u)?d[2]-1-i:i;
                for(unsigned j=y;j<y+h;++j) {
                    const unsigned sy=(g.flip&2u)?d[3]-1-j:j;
                    line[tbFlipped?d[3]-1-j:j]=src[sy*pitch+sx];
                }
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
    if(tbPlaneAsleep()){tbPlaneDrop();return;}
    if(p.remove || (!p.testNext && !p.advertised)){tbPlaneDrop(false,true);return;}
    if(!baldur_dpu_overlay_present(&p.next)){tbPlaneFault();return;}
    p.slot^=1u;p.active=true;p.pulse=p.testNext;p.submits++;
    const bool cursorOnly=p.cursorCaps && tbPlaneOnlySecond(tbPlaneWord(r,kRequestMasks));
    if(p.pulse) {
        p.verified=false;
        if(p.timer->setTimeoutMS(p.flipsLeft?400:4000)!=kIOReturnSuccess){tbPlaneDrop();return;}
    } else {
        ++p.surfaces;if(cursorOnly)++p.cursorOnly;
    }
    if(p.pulse || p.surfaces<=2 || !(p.surfaces%120) || (cursorOnly && p.cursorOnly==1)) {
        tbPlaneReport(p.pulse?"test":(cursorOnly?"cursor-only":"surface"));
    }
}
bool tbPlaneKick(const OriginalLegacySwapRequest *r) {
    auto &p=tbPlane();
    const bool owner=p.owner==this;
    // The default DP-capable panel has no overlay owner. Only a live,
    // full-size primary may switch its wait strategy without that owner.
    const bool pace=primary && logicalPM && tbLandscape && !tbHalfSize &&
        (owner || !p.owner) && !tbPlaneAsleep();
    unsigned mode=0;
    if(p.pending!=r && (pace || (owner && p.enabled))) {
        mode=baldur_overlay_take_test();
        if(pace && (mode==4 || mode==5))baldur_pacing_set_irq(mode==5);
    }
    if(!owner)return false;
    const auto mask=tbPlaneWord(r,kRequestMasks);
    const bool second=mask&2u;
    if(!p.enabled && p.active && (mask&1U)){p.pending=r;p.remove=true;}
    if(p.enabled && p.pending!=r) {
        const bool asleep=tbPlaneAsleep();
        if(asleep && p.probe)tbPlaneDrop();
        if(mode==3){tbPublishLayers(false);tbPlaneDrop();tbPlaneReport("detach-off");}
        if((mode==2 || mode==6) && p.verified && !p.active && !p.advertised && !asleep) {
            if(mode==6 && p.timer && p.timer->setTimeoutMS(15000)==kIOReturnSuccess) {
                // Retain the cursor-only request guard until stop: an already
                // validated swap may outlive the advertised capability.
                p.probe=p.cursor=true;
                tbPublishLayers(true,true);
                if(!p.advertised)tbPlaneDrop();
                tbPlaneReport(p.advertised?"cursor-probe":"cursor-unavailable");
            } else if(mode==2) {
                tbPublishLayers(true);tbPlaneReport("detach-on");
            }
        }
        OSObject *s=second && p.advertised && !asleep?tbPlaneSurface(r):nullptr;
        const bool test=(mode==1 || mode==7) && p.timer && !p.active && !s && !asleep && (mask&1u) && !p.advertised;
        if(s || test) {
            if(s && !gpuWrote(r)){transferred=true;return true;}
            if(!tbPlaneCopy(r,s,test))tbPlaneFault();
            else {p.pending=r;p.testNext=test;p.flipsLeft=test && mode==7?9:0;}
        } else if(p.active && (((second || !p.advertised) && !p.pulse) || asleep)) {
            p.pending=r;p.remove=true;
        }
    }
    // Even a previously validated, now withdrawn cursor must retire exactly
    // once. Never pass its stale desktop ID to the full-frame/blank path.
    if(tbPlaneOnlySecond(mask)) {
        transferred=true;stat(8);native_legacy_transfer_observed(kIOReturnSuccess,r,0);
        finishTransfer(r,false,mach_absolute_time());return true;
    }
    return false;
}
