#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay the board's desktop selection and publication code without a display."""
import argparse
from pathlib import Path
import subprocess
import tempfile

DP = Path(__file__).resolve().parents[1] / "package/BaldurUsbDp"
HOST = r"""
#include <cassert>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include "BaldurDpVideo.h"
#include "BaldurDpModes.inc"
using IOLock = int;
using IOMemoryMap = int;
using IOMemoryDescriptor = int;
struct DesktopFlush {};
struct MmioWin {};
static void IOLockLock(IOLock*) {}
static void IOLockUnlock(IOLock*) {}
static void baldur_boot_log(const char *,...) {}
@state@
static_assert(sizeof(DpRxCaps)==23);
static DpState *volatile gDp;
@filter@
@parse@
@snapshot@
struct Probe {
    DpState *st;
    bool external=true, quad;
    unsigned modeIndex, directRequest=0;
    const baldurVideo::Mode &video() const { return st->plan(modeIndex); }
    uint8_t caps[16]{}, extended[16]{};
    int transfer(bool, bool, unsigned reg, uint8_t *out, unsigned n) {
        assert(reg==0x2200 && n==16); memcpy(out,extended,16); return 0;
    }
    void readFec(bool) {}
    bool dpcd(bool,unsigned,uint8_t*,unsigned) { return false; }
    @receiver@
    @read@
};

static bool probeOnce(DpState *st, const uint8_t *edid, unsigned bytes, bool pinC) {
    bool reinit=false;
    st->dirty=false;
    Probe probe{};
    probe.st=st;
    probe.modeIndex=st->videoMode;
    probe.quad=probe.video().wide();
    probe.caps[0]=0x12; probe.caps[1]=0x14; probe.caps[2]=0x84; probe.caps[14]=0x80;
    probe.extended[0]=0x14; probe.extended[1]=0x1e; probe.extended[2]=0x84; probe.extended[3]=0x80;
    probe.readReceiver();
    @choose@
    assert(st->dirty==reinit);
    if (!reinit) {
        assert(probe.modeIndex==st->videoMode);
        assert(probe.quad==probe.video().wide());
        if (probe.quad) assert(!memcmp(probe.caps,probe.extended,16));
    }
    return reinit;
}

static DpState makeState() {
    static IOMemoryMap slot;
    DpState s{};
    s.desktop=s.shared=s.testPattern=s.alt.connected=true;
    s.generation=1; s.alt.pin_assign=3; s.alt.mux_mode=2; s.desktopSlots=&slot;
    return s;
}
static BaldurDpTiming rows[BALDUR_DP_MAX_MODES];
static unsigned snapshot(DpState &s, unsigned index) {
    unsigned active=~0U, bytes=0;
    uint8_t edid[512]{};
    s.shownMode=index; s.online=true;
    gDp=&s;
    const unsigned n=baldur_dp_desktop_snapshot(rows,&active,edid,&bytes);
    gDp=nullptr;
    if (!n) return 0;
    assert(bytes==s.edidLen && !memcmp(edid,s.edid,bytes));
    assert(n<=BALDUR_DP_MAX_MODES && active<n && s.plan(index).matches(rows[active]));
    for (unsigned i=0;i<n;++i) {
        bool found=false;
        for (unsigned k=0;k<s.modeCount;++k)
            if (!memcmp(rows+i,s.modes+k,sizeof(*rows))) found=true;
        assert(found);
        for (unsigned k=0;k<i;++k)
            assert(rows[k].width!=rows[i].width || rows[k].height!=rows[i].height ||
                   rows[k].refresh_hz!=rows[i].refresh_hz);
    }
    return n;
}
static void checksum(uint8_t *p) {
    p[127]=0;
    for(unsigned i=0;i<127;++i) p[127]-=p[i];
}
int main(int argc,char **argv) {
    using namespace baldurVideo;
    // Reduced blanking DTD and CTA VIC 97, both 3840 x 2160 at nominal 60 Hz.
    uint8_t edid[256]={0,255,255,255,255,255,255,0};
    edid[18]=1; edid[19]=4; edid[126]=1;
    const uint8_t rb[]={0x4d,0xd0,0,0xa0,0xf0,0x70,0x3e,0x80,0x30,0x20,0x35,0,0,0,0,0,0,0x1a};
    memcpy(edid+54,rb,sizeof(rb));
    const uint8_t cta[]={2,3,6,0,0x41,97};
    memcpy(edid+128,cta,sizeof(cta)); checksum(edid); checksum(edid+128);
    DpState s=makeState();
    assert(probeOnce(&s,edid,256,true) && s.videoMode==UHD60RB);
    assert(!probeOnce(&s,edid,256,true) && s.modeCount==2);
    assert(snapshot(s,UHD60RB)==1 && rows[0].pclk_khz==533250);
    assert(snapshot(s,UHD60Desktop)==1 && rows[0].pclk_khz==594000);
    s.starved[UHD60RB]=true;
    assert(!snapshot(s,UHD60RB));
    assert(snapshot(s,UHD60Desktop)==1);
    edid[130]=7; edid[132]=0x42; edid[134]=16; checksum(edid+128);
    s=makeState();
    assert(!probeOnce(&s,edid,256,true) && s.videoMode==FHD);
    assert(snapshot(s,FHD)==2 && rows[1].pclk_khz==594000);
    assert(snapshot(s,UHD60RB)==2 && rows[1].pclk_khz==533250);
    s.alt.pin_assign=4; s.alt.mux_mode=3;
    assert(snapshot(s,FHD)==1 && !snapshot(s,UHD60RB));
    s.alt.connected=false;
    assert(!snapshot(s,FHD));
    unsigned checked=0;
    for (unsigned rev : {0x11u,0x12u,0x14u})
    for (unsigned rate : {10u,20u,30u})
    for (unsigned lanes : {1u,2u,4u})
    for (unsigned pin : {3u,4u,5u,6u})
    for (unsigned flags=0;flags<16;++flags) {
        Probe p{};
        p.quad=flags&1;
        p.caps[0]=rev; p.caps[1]=rate; p.caps[2]=lanes;
        p.caps[3]=(flags&2)?0x80:0; p.caps[14]=(flags&4)?0x80:0;
        p.extended[0]=0x14; p.extended[1]=30; p.extended[2]=4;
        p.extended[3]=(flags&8)?0x80:0;
        p.readReceiver();
        s=makeState(); s.alt.pin_assign=pin; s.alt.mux_mode=pin&1?2:3;
        s.receiver=p.receiver; s.dualHbr2=p.dualHbr2; s.quadTps4=p.quadTps4;
        const bool pair=rev>=0x12 && rate>=20 && lanes>=2;
        const bool quad=pin==3 && ((flags&4) || (pair && lanes==4));
        const bool fast=quad && ((flags&4)?(flags&8):(rev>=0x14 && rate==30 && (flags&2)));
        for (unsigned id:DesktopModes) {
            const auto &m=modes[id];
            assert(desktopSupported(&s,id)==(!m.wide()?pair:m.rate()==30?fast:quad));
            ++checked;
        }
    }
    printf("PASS duplicate timing, reprobe, HPD, dock, %u link decisions\n",checked);
    for (int i=1;i<argc;++i) {
        uint8_t buf[513]{};
        FILE *f=fopen(argv[i],"rb"); assert(f);
        unsigned n=fread(buf,1,sizeof(buf),f); fclose(f);
        assert(n>=128 && n<=512 && !(n%128));
        s=makeState();
        if (probeOnce(&s,buf,n,true)) assert(!probeOnce(&s,buf,n,true));
        const unsigned high=snapshot(s,s.videoMode);
        s.quadTps4=false;
        const unsigned slow=snapshot(s,s.videoMode);
        printf("capture %d timings=%u initial=%u x4_hbr3=%u no_tps4=%u\n",
               i,s.modeCount,s.videoMode,high,slow);
    }
}
"""


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("edid", nargs="*", type=Path, help="optional private EDID captures")
    cli.add_argument("--sanitize", action="store_true")
    args = cli.parse_args()
    src = (DP / "BaldurDp.cpp").read_text()

    def section(start, end):
        pos = src.index(start)
        return src[pos:src.index(end, pos)]

    text = HOST
    for name, snippet in {
        "state": section("struct DpRxCaps {", "// A single call") + section("struct DpState {", "// The lower BootShim"),
        "filter": section("static bool desktopSupported(", "DpState *volatile gDp"),
        "parse": section("void parseEdidModes(", "void dpWorkerThread("),
        "snapshot": section('extern "C" unsigned baldur_dp_desktop_snapshot(', 'extern "C" bool baldur_dp_get_active_mode('),
        "receiver": section("DpRxCaps receiver;\n\tbool dualHbr2, quadTps4;\n\tvoid readFec", "void readFec"),
        "read": section("void readReceiver()", "\n\tDpState *st;"),
        "choose": section("memcpy(st->edid, edid, bytes);", 'reportSink(st, "edid-valid")'),
    }.items():
        text = text.replace("@" + name + "@", snippet)
    with tempfile.TemporaryDirectory() as tmp:
        out = Path(tmp) / "check"
        opts = ["-fsanitize=address,undefined", "-g"] if args.sanitize else []
        subprocess.run(["clang++", "-std=c++17", "-O1", *opts, "-I", DP, "-x", "c++", "-", "-o", out],
                       text=True, input=text, check=True)
        subprocess.run([out, *args.edid], check=True)


if __name__ == "__main__":
    main()
