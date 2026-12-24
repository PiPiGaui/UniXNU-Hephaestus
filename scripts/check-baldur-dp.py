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
// Simulate the serial worker's polling, stopping before its first write.
// The supplied samples may cross a frame, miss the deadline, or see HPD low.
namespace dpMirror {
static uint64_t now;
static uint64_t nowUs() { return now; }
}
struct Cut {
    struct Sample { unsigned frame, row, us=0; };
    baldurVideo::Mode mode = baldurVideo::modes[baldurVideo::UHD120Desktop];
    bool external=true, connected=true, cancel=false;
    unsigned generation=1, link=0, ready=1;
    unsigned chose=~0U, limitUsed=~0U, reads=0;
    const baldurVideo::Mode &video() const { return mode; }
    bool current() const { return connected; }
    bool canScan() const { return current(); }
    unsigned rd32(unsigned, unsigned) { return ready; }
    void IOSleep(unsigned ms) { dpMirror::now+=1000U*ms; }
    void IODelay(unsigned us) { dpMirror::now+=us; }
    bool baldur_dpu_dp_position(uint32_t *frame, uint32_t *row) {
        *frame=1; *row=0; return true;
    }
    bool run(std::initializer_list<Sample> input, bool cold=false) {
        auto it=input.begin();
        dpMirror::now=0;
        auto baldur_dpu_dp_sample = [&](uint32_t *frame, uint32_t *row) {
            assert(++reads<3000);
            if (it==input.end()) {
                *frame=9; *row=500;
            } else {
                *frame=it->frame; *row=it->row; dpMirror::now+=it->us;
                ++it;
                if (cancel && it==input.end()) connected=false;
            }
            return true;
        };
        @window@
        limitUsed=late;
        chose=line<=early && lead>32U ? line : confirmed;
        return true;
    }
};

static void checkCut() {
    for (unsigned row : {2U,3U,16U}) {
        Cut c;
        assert(c.run({{1,0},{2,row}}) && c.reads==2 && c.chose==row && c.limitUsed==61);
    }
    unsigned cases=0;
    for (unsigned row=17;row<=127;++row) for (unsigned after=0;after<=127;++after) {
        if (row>61 && after<row) continue; // No confirmation after an out-of-range sample.
        Cut c;
        bool accepted=c.run({{2,18},{3,row},{3,after},{4,400}});
        assert(accepted==(after>=row && after<=61));
        ++cases;
    }
    Cut retry;
    assert(retry.run({{2,42},{3,36},{4,38},{5,33},{5,44}}) && retry.chose==44);
    Cut late;
    assert(!late.run({{2,42},{3,36},{3,38,60000}}));
    Cut stopped; stopped.cancel=true;
    assert(!stopped.run({{2,42},{3,36},{3,38}}));
    Cut asleep; asleep.ready=0;
    assert(!asleep.run({{2,5}}));
    Cut cold;
    assert(!cold.run({{2,42},{3,36},{3,38}},true));
    Cut small;
    small.mode=baldurVideo::modes[baldurVideo::FHD];
    small.mode.t.v_front_porch=36; small.mode.t.v_back_porch=4;
    assert(small.mode.y()==9 && small.mode.vt()==1125);
    assert(small.run({{2,15},{3,3},{3,6},{4,2},{4,4}}) && small.chose==4);
    for (unsigned id:baldurVideo::DesktopModes) {
        Cut c;
        c.mode=baldurVideo::modes[id];
        assert(c.run({{2,1},{2,2}}));
        if (id!=baldurVideo::UHD120Desktop) assert(c.limitUsed<=16);
    }
    printf("PASS blanking, deadline, cancellation and %u high-rate row pairs\n",cases);
}

// Replay interruptions at the lock boundary inside the real mode setter.
constexpr unsigned NSEC_PER_MSEC=1000000, THREAD_UNINT=0, THREAD_TIMED_OUT=1;
static void IOLockWakeup(IOLock *, bool *, bool) {}
static void clock_interval_to_deadline(unsigned ms, unsigned, uint64_t *dl) { *dl=ms; }
enum class During { Retire, Probe, Rollback, Success, Replug, Replaced, SameIndexAfterHPD };
static During during;
static unsigned IOLockSleepDeadline(IOLock *, bool *, uint64_t dl, unsigned) {
    DpState *s=gDp;
    assert(dl==(s->plan(s->wantMode).splitDesktop()?8500U:5000U));
    switch (during) {
        case During::Retire: break;
        case During::Probe: s->online=false; s->videoMode=s->wantMode; break;
        case During::Rollback:
            s->online=false; s->wantMode=s->shownMode; s->reconnect=true; break;
        case During::Success:
            s->changing=false; s->shownMode=s->wantMode; break;
        case During::Replug: ++s->generation; break;
        case During::Replaced: ++s->changeID; break;
        case During::SameIndexAfterHPD:
            ++s->generation; s->changing=false; s->shownMode=s->wantMode; break;
    }
    return THREAD_TIMED_OUT; // the lock can be reacquired after a successful wake
}
@control@
@continued@
static unsigned startQueued(DpState *st, unsigned pending) {
    @revoke@
    return pending;
}

static void checkModeset(DpState input) {
    using namespace baldurVideo;
    unsigned cases=0;
    for (unsigned old : {unsigned(FHD),unsigned(UHD60Desktop)}) {
        const unsigned target=old==FHD?UHD60Desktop:FHD;
        for (During d : {During::Retire,During::Probe,During::Rollback,During::Success,
                         During::Replug,During::Replaced,During::SameIndexAfterHPD}) {
            DpState s=input; gDp=&s; during=d;
            s.shownMode=s.videoMode=old;
            assert(baldur_dp_is_ready());
            bool ok=baldur_dp_set_mode(&s.plan(target).t,false);
            assert(ok==(d==During::Success));
            ++cases;
            if (d==During::Replug || d==During::Replaced || d==During::SameIndexAfterHPD ||
                d==During::Success) {
                assert(s.wantMode==target && !s.reconnect);
                continue;
            }
            assert(s.changing && s.wantMode==old && s.reconnect);
            assert(!baldur_dp_is_ready() && !baldur_dp_is_ready());
            if (d==During::Rollback) {
                // Failed restoration is terminal. Do not loop on this index.
                continueModesetLocked(&s,old,false,false);
                assert(!s.dirty);
                continue;
            }
            if (d==During::Probe) {
                DpState cold=s;
                assert(startQueued(&cold,11)==0 && cold.videoMode==old);
                assert(startQueued(&cold,11)==11);
            }
            s.online=false;
            continueModesetLocked(&s,s.videoMode,d==During::Retire,false);
            assert(s.dirty && s.videoMode==old && !s.starved[target]);
            s.changing=s.dirty=false; s.online=true;
            assert(!baldur_dp_is_ready());
            assert(baldur_dp_is_ready() && baldur_dp_is_ready());
        }
        for (bool rejected : {false,true}) for (bool timeout : {false,true}) {
            DpState s=input;
            s.shownMode=old; s.wantMode=target;
            s.online=false; s.changing=true;
            continueModesetLocked(&s,old,true,false);
            assert(s.dirty && s.videoMode==target && !s.reconnect);
            s.dirty=false;
            if (timeout) { s.wantMode=old; s.reconnect=true; }
            continueModesetLocked(&s,target,false,rejected);
            assert(s.dirty && s.videoMode==old && s.reconnect && s.starved[target]==rejected);
            s.dirty=false;
            continueModesetLocked(&s,old,false,false);
            assert(!s.dirty);
            ++cases;
        }
        DpState blocked=input;
        blocked.shownMode=blocked.wantMode=old;
        blocked.starved[old]=true;
        continueModesetLocked(&blocked,old,true,false);
        assert(!blocked.dirty); ++cases;
    }
    gDp=nullptr;
    printf("PASS %u modeset timeout, completion, recovery, replacement and HPD cases\n",cases);
}

int main(int argc,char **argv) {
    checkCut();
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
    checkModeset(s);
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

    train = (DP / "BaldurDpTrain.inc").read_text()
    start = train.index("const unsigned lead = video().y();")
    end = train.index("if (!cold) disablePattern();", start)
    text = HOST.replace("@window@", train[start:end])
    for name, snippet in {
        "state": section("struct DpRxCaps {", "// A single call") + section("struct DpState {", "// The lower BootShim"),
        "filter": section("static bool desktopSupported(", "DpState *volatile gDp"),
        "parse": section("void parseEdidModes(", "// Called with the DP lock"),
        "continued": section("static void continueModesetLocked(", "void dpWorkerThread("),
        "revoke": section("if (st->desktop && st->changing && st->videoMode", "probe.modeIndex = st->videoMode;"),
        "control": section('extern "C" bool baldur_dp_is_ready(', 'extern "C" bool baldur_dp_set_external_flush('),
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
