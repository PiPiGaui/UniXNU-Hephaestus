#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the real BO allocator on a POSIX host with synthetic VM/cache hooks."""
import argparse
from pathlib import Path
import subprocess
import tempfile

CORE = Path(__file__).resolve().parents[1] / "package/BaldurA840/BaldurA840Core.c"
HOST = r"""
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define MIN(a,b) ((a)<(b)?(a):(b))
#define lck_mtx_lock pthread_mutex_lock
#define lck_mtx_unlock pthread_mutex_unlock
#define proc_selfname(buf,n) ((buf)[0]=0)
#define kalloc_data(n,flags) malloc(n)
#define kfree_data(p,n) free(p)
static unsigned transferred, disposed, refs_released;
static void baldur_a840_io_free_data(void *p, uint32_t n) {
    assert(n>=sizeof(uint64_t) && (n%sizeof(uint64_t))==0 && *(uint64_t*)p==4096);
    __atomic_fetch_add(&disposed, 1u, __ATOMIC_RELAXED);
    free(p);
}
static void baldur_a840_release_ref(void *r, bool s) {
    if (r) {
        assert(!s);
        __atomic_fetch_add(&refs_released, 1u, __ATOMIC_RELAXED);
    }
}
static int smmu_unmap_expect;
static int smmu_unmap_fail;
static unsigned smmu_unmap_calls;
static bool smmu_unmap(void *ctx, uint64_t iova, uint64_t n) {
    (void)ctx; (void)iova; (void)n;
    if (!smmu_unmap_expect) abort();
    ++smmu_unmap_calls;
    return !smmu_unmap_fail;
}
static uint64_t gpu_stat_tlb_quarantined;
static struct { struct { int input_bits; } tcfg; } gpu_smmu = {{39}};
static int gpu_ready = 1;
static uint32_t gpu_seqno;
static _Thread_local uint64_t clock_tick;
#define mach_absolute_time() (++clock_tick)
#define baldur_a840_ready() gpu_ready
#define absolutetime_to_nanoseconds(v,p) (*(p)=(v))
#define lck_mtx_try_lock(m) (pthread_mutex_trylock(m)==0)
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, char *req)
#define SYSCTL_PROC(...)
#define SYSCTL_OUT(p,t,n) (memcpy(p,t,n),0)
static pthread_mutex_t gpu_lock = PTHREAD_MUTEX_INITIALIZER;
typedef uintptr_t vm_offset_t;
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#define PAGE_SIZE (1ULL << PAGE_SHIFT)
#define PAGE_MASK (PAGE_SIZE - 1ULL)
enum { PAGE = 4096, WINDOW = 4 << 20, POOL = 256 << 20 };
static unsigned char *pool;
static _Thread_local int fail, maps, unmaps, gate;
static _Thread_local uint64_t synced;
static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t notify = PTHREAD_COND_INITIALIZER;
static int stage;
static vm_offset_t gpu_pool_map(uint64_t off, uint64_t n) {
    assert(off+n <= POOL);
    return ++maps == fail ? 0 : (uintptr_t)(pool+off);
}
static void gpu_pool_unmap(vm_offset_t addr, uint64_t off, uint64_t n) {
    assert(addr == (uintptr_t)(pool+off) && n && n<=WINDOW);
    unmaps++;
}
static void gpu_pool_sync(uint64_t off, uint64_t n, bool inv) {
    assert(inv && n && off+n<=POOL);
    synced += n;
    if (!gate) return;
    pthread_mutex_lock(&control);
    stage=1;
    pthread_cond_signal(&notify);
    while (stage==1) pthread_cond_wait(&notify,&control);
    pthread_mutex_unlock(&control);
}
"""
TEST = r"""
static int import_page(uint64_t *h) {
    uint64_t *page=malloc(sizeof(*page));
    assert(page);
    *page=4096;
    int err=baldur_a840_bo_import(1,page,1,NULL,false,false,h);
    if(err) free(page);
    else {
        ++transferred;
        assert(gpu_bo_get(1,*h)->pages==page);
    }
    return err;
}
static void empty(void) {
    assert(transferred==disposed);
    assert(gpu_next==1 && !gpu_ext_off[0] && gpu_ext_len[0]==POOL);
    for (unsigned i=0; i<GPU_MAX_BOS; i++) assert(!gpu_bos[i].used && !gpu_bos[i].preparing);
}
static void drop(int c, uint64_t h) {
    pthread_mutex_lock(&gpu_lock);
    struct gpu_bo *b=gpu_bo_get(c,h);
    assert(b && !b->preparing);
    gpu_bo_release(b);
    assert(!gpu_bo_get(c,h));
    pthread_mutex_unlock(&gpu_lock);
}
static void fault(void) {
    gpu_pool_carved=true;
    const size_t n=2*WINDOW+PAGE;
    for (int at=1; at<=3; at++) {
        maps=unmaps=synced=0;
        fail=at;
        uint64_t h=123;
        uint32_t gen=gpu_bo_gen, count=gpu_clients[0].allocs;
        memset(pool,0x5a,n);
        assert(baldur_a840_bo_alloc(0,n,12,&h)==ENOMEM);
        assert(h==123 && gen==gpu_bo_gen && count==gpu_clients[0].allocs);
        assert(maps==at && unmaps==at-1 && synced==(at-1)*WINDOW);
        assert(pool[synced]==0x5a);
        empty();
        fail=0;
        assert(!baldur_a840_bo_alloc(0,n,12,&h));
        const size_t rounded = (n + PAGE_MASK) & ~PAGE_MASK;
        for (size_t i=0;i<rounded;i++) assert(pool[i]==0);
        drop(0,h);
        empty();
    }
    gpu_pool_carved=false;
}
struct request { uint64_t bytes, h; int result; };
static void *allocate(void *arg) {
    struct request *r=arg;
    gate=1;
    r->result=baldur_a840_bo_alloc(0,r->bytes,12,&r->h);
    const uint64_t expected_sync = (r->bytes + PAGE_MASK) & ~PAGE_MASK;
    assert(synced==expected_sync && maps==unmaps);
    return NULL;
}
static void race(int action) {
    /* Rendezvous before cache sync returns, without relying on scheduling delays. */
    struct request r={action==0 ? 15*PAGE : 16*PAGE, 123, -1};
    pthread_t th;
    unsigned i=gpu_bo_cursor;
    uint32_t gen=gpu_bo_gen;
    stage=0;
    assert(!pthread_create(&th,NULL,allocate,&r));
    pthread_mutex_lock(&control);
    while (!stage) pthread_cond_wait(&notify,&control);
    pthread_mutex_unlock(&control);
    int busy=pthread_mutex_trylock(&gpu_lock);
    if (!action) assert(busy==EBUSY);
    else {
        assert(!busy && gpu_bos[i].preparing && !gpu_bos[i].used && gen==gpu_bo_gen);
        assert(!gpu_bo_get(0,((uint64_t)(gen+1)<<32)|(i+1)));
        gpu_seqno++; /* a completed submission while zero is in progress */
        gpu_bo_cursor=i; /* force import to try the reserved slot */
        pthread_mutex_unlock(&gpu_lock);
        uint64_t h=0, other=0;
        assert(!import_page(&h) && (uint32_t)h!=i+1);
        gpu_bo_cursor=i;
        assert(!baldur_a840_bo_alloc(1,PAGE,12,&other) && (uint32_t)other!=i+1);
        assert(gpu_bo_get(1,other)->off>=r.bytes);
        drop(1,h);
        drop(1,other);
        pthread_mutex_lock(&gpu_lock);
        if (action>=2) gpu_clients[0].closing=true;
        if (action>=3) assert(!gpu_client_release_locked(0));
        pthread_mutex_unlock(&gpu_lock);
        if (action==4) assert(baldur_a840_open()==0);
    }
    pthread_mutex_lock(&control);
    stage=2;
    pthread_cond_signal(&notify);
    pthread_mutex_unlock(&control);
    assert(!pthread_join(th,NULL));
    if (action<2) {
        assert(!r.result && (uint32_t)r.h==i+1);
        drop(0,r.h);
    } else {
        assert(r.result==ENXIO && r.h==123);
        if (action==2) assert(!gpu_client_release_locked(0));
        if (action!=4) assert(baldur_a840_open()==0);
        assert(!gpu_clients[0].allocs);
    }
    empty();
}
static void saturation(void) {
    uint64_t h;
    for (unsigned i=1;i<GPU_MAX_BOS;i++)
        assert(!import_page(&h));
    struct request r={WINDOW,123,-1};
    pthread_t th;
    stage=0;
    assert(!pthread_create(&th,NULL,allocate,&r));
    pthread_mutex_lock(&control);
    while (!stage) pthread_cond_wait(&notify,&control);
    pthread_mutex_unlock(&control);
    assert(import_page(&h)==ENOMEM);
    assert(baldur_a840_bo_alloc(1,PAGE,12,&h)==ENOMEM);
    assert(!gpu_client_release_locked(0) && baldur_a840_open()==0);
    assert(gpu_client_release_locked(1)==GPU_MAX_BOS-1 && baldur_a840_open()==1);
    pthread_mutex_lock(&control);
    stage=2;
    pthread_cond_signal(&notify);
    pthread_mutex_unlock(&control);
    assert(!pthread_join(th,NULL) && r.result==ENXIO && r.h==123);
    empty();
}
static void fragments(void) {
    /* 4096 aligned objects with a gap before each and a trailing range. */
    uint64_t saved[GPU_MAX_BOS];
    assert(gpu_pool_alloc(PAGE,PAGE)==0);
    for (unsigned i=0;i<GPU_MAX_BOS;i++) {
        saved[i]=gpu_pool_alloc(PAGE,2*PAGE);
        assert(saved[i]==(i+1)*2*PAGE);
    }
    assert(gpu_next==GPU_MAX_BOS+1);
    for (unsigned i=0;i<GPU_MAX_BOS;i++) gpu_pool_free(saved[(i*17)%GPU_MAX_BOS],PAGE);
    gpu_pool_free(0,PAGE);
    empty();
}
static void quarantine(void) {
    /* Simulate an SMMU TLBSYNC timeout on unmap: pages must NOT return to pool or VM. */
    uint64_t h_pool = 0, h_imp = 0, h_paged = 0;
    assert(!baldur_a840_bo_alloc(0, PAGE, 12, &h_pool));
    assert(!import_page(&h_imp));
    uint64_t *pp = malloc(2 * sizeof(*pp));
    assert(pp);
    pp[0] = 4096; pp[1] = 8192;
    assert(!baldur_a840_bo_alloc_paged(0, pp, 2, (void*)0xbeef, &h_paged));
    ++transferred;
    const uint64_t before_q = gpu_stat_tlb_quarantined;
    const unsigned before_disp = disposed, before_refs = refs_released;
    smmu_unmap_expect = 1;
    smmu_unmap_fail = 1;
    smmu_unmap_calls = 0;
    pthread_mutex_lock(&gpu_lock);
    struct gpu_bo *bp = gpu_bo_get(0, h_pool);
    struct gpu_bo *bi = gpu_bo_get(1, h_imp);
    struct gpu_bo *bg = gpu_bo_get(0, h_paged);
    assert(bp && bi && bg && bg->owned_paged);
    uint64_t off_pool = bp->off;
    uint64_t *imp_pages = bi->pages;
    uint64_t *paged_pages = bg->pages;
    bp->iova = 0x10000000ULL;
    bi->iova = 0x20000000ULL;
    bg->iova = 0x30000000ULL;
    gpu_bo_release(bp);
    gpu_bo_release(bi);
    gpu_bo_release(bg);
    assert(!gpu_bo_get(0, h_pool) && !gpu_bo_get(1, h_imp) && !gpu_bo_get(0, h_paged));
    pthread_mutex_unlock(&gpu_lock);
    smmu_unmap_expect = 0;
    smmu_unmap_fail = 0;
    assert(smmu_unmap_calls == 3);
    assert(gpu_stat_tlb_quarantined == before_q + 3);
    assert(disposed == before_disp && refs_released == before_refs);
    assert(gpu_paged_live == 0 && gpu_paged_bytes == 0);
    char qinfo[1280];
    assert(!gpu_pool_read(NULL,NULL,0,qinfo));
    assert(strstr(qinfo,"tlb_quarantined=3"));
    /* Reclaim intentionally quarantined synthetic allocations so empty() & ASan stay clean. */
    gpu_pool_free(off_pool, PAGE_SIZE);
    free(imp_pages);
    free(paged_pages);
    disposed += 2;
    gpu_stat_tlb_quarantined = before_q;
    empty();
}
static void paged_bo(void) {
    /* Verify kernel-owned paged BO lifecycle, CPU map pinning, unmap race & stats. */
    uint64_t h_imp = 0, h_paged = 0;
    uint32_t tok = 0, leases = 0;
    uint64_t pa = 99, bytes = 0;
    void *backing = NULL;
    assert(!import_page(&h_imp));
    assert(baldur_a840_bo_lease(1, h_imp, 1, &tok, &bytes, &leases) == EINVAL);
    drop(1, h_imp);

    uint64_t *pages = malloc(4 * sizeof(*pages));
    assert(pages);
    for (unsigned k = 0; k < 4; ++k) pages[k] = 4096ULL * (k + 1);
    const unsigned refs_before = refs_released;
    assert(baldur_a840_bo_has_slot());
    assert(!baldur_a840_bo_alloc_paged(0, pages, 4, (void*)0x1234, &h_paged));
    ++transferred;
    assert(gpu_paged_live == 1 && gpu_paged_bytes == 4 * PAGE);

    assert(!baldur_a840_bo_lease(0, h_paged, 1, &tok, &bytes, &leases));
    assert(tok >= 1 && tok <= GPU_MAX_BOS && bytes == 4 * PAGE && leases == 1);
    assert(baldur_a840_token_phys(0, tok, &pa, &bytes) == EINVAL);
    assert(!baldur_a840_token_begin(0, tok, &pa, &bytes, &backing));
    assert(pa == 0 && bytes == 4 * PAGE && backing == (void*)0x1234);
    assert(gpu_bos[tok - 1].map_pins == 1);
    bool still = false;
    baldur_a840_token_end(0, tok, &still);
    assert(still && gpu_bos[tok - 1].map_pins == 0);

    /* Simulate concurrent BoCpuUnmap while clientMemoryForType holds map_pins. */
    assert(!baldur_a840_token_begin(0, tok, &pa, &bytes, &backing));
    uint32_t utok = 0, uleases = 99;
    assert(!baldur_a840_bo_unmap_lease(0, h_paged, tok, &utok, &uleases));
    assert(utok == tok && uleases == 0);
    assert(gpu_bos[tok - 1].map_pins == 1);
    baldur_a840_token_end(0, tok, &still);
    assert(!still && gpu_bos[tok - 1].map_pins == 0);

    char pinfo[1280];
    assert(!gpu_pool_read(NULL,NULL,0,pinfo));
    assert(strstr(pinfo, "paged_allocs=1 paged_live=1 paged_bytes=16384 paged_fail=0"));
    assert(strstr(pinfo, "bos_live=1/16384 input_bits=39"));
    drop(0, h_paged);
    assert(refs_released == refs_before + 1);
    assert(gpu_paged_live == 0 && gpu_paged_bytes == 0);
    baldur_a840_bo_paged_fail();
    assert(!gpu_pool_read(NULL,NULL,0,pinfo));
    assert(strstr(pinfo, "paged_allocs=1 paged_live=0 paged_bytes=0 paged_fail=1"));
    gpu_paged_allocs = 0;
    gpu_paged_fail = 0;
    empty();
}
static void va_windows(void) {
    /* Verify 39-bit (512 GiB) layout: clients 0..3 = 16 GiB, clients 4..47 = 8 GiB, non-overlapping. */
    gpu_smmu.tcfg.input_bits = 39;
    uint64_t prev_end = 4ull << 30;
    for (unsigned c = 0; c < GPU_MAX_CLIENTS; ++c) {
        uint64_t st = 0, sz = 0;
        gpu_window_of(c, &st, &sz);
        assert(st == prev_end);
        assert(sz == (c < 4 ? (16ull << 30) : (8ull << 30)));
        prev_end = st + sz;
    }
    assert(prev_end == (420ull << 30) && prev_end <= (1ull << 39));
    /* Verify 36-bit (64 GiB) rollback layout: clients 0..3 = 4 GiB, clients 4..47 = 1 GiB. */
    gpu_smmu.tcfg.input_bits = 36;
    prev_end = 4ull << 30;
    for (unsigned c = 0; c < GPU_MAX_CLIENTS; ++c) {
        uint64_t st = 0, sz = 0;
        gpu_window_of(c, &st, &sz);
        assert(st == prev_end);
        assert(sz == (c < 4 ? (4ull << 30) : (1ull << 30)));
        prev_end = st + sz;
    }
    assert(prev_end == (64ull << 30));
    gpu_smmu.tcfg.input_bits = 39;
}
enum { THREADS=8, RUNS=2048 };
static void *stress(void *id) {
    int c=(int)(intptr_t)id;
    for (unsigned i=0;i<RUNS;i++) {
        unsigned align=12+(i+c)%13;
        uint64_t n=(1+(i*71+c*97)%129)*PAGE, h=0;
        synced=0;
        assert(!baldur_a840_bo_alloc(c,n,align,&h));
        pthread_mutex_lock(&gpu_lock);
        struct gpu_bo *b=gpu_bo_get(c,h);
        assert(b && b->bytes==n && !b->preparing && !(b->off%((uint64_t)1<<align)));
        unsigned char *p=pool+b->off;
        pthread_mutex_unlock(&gpu_lock);
        const uint64_t expected_sync = (n + PAGE_MASK) & ~PAGE_MASK;
        assert(synced==expected_sync && !p[0] && !p[expected_sync-1]);
        memset(p,1+c,n);
        drop(c,h);
    }
    return NULL;
}
int main(void) {
    alarm(120);
    pool=malloc(POOL);
    assert(pool);
    memset(pool,0x55,POOL);
    gpu_pool_ready(POOL);
    gpu_client_limit=GPU_MAX_CLIENTS;
    for (int i=0;i<THREADS;i++) assert(baldur_a840_open()==i);
    fault();
    fragments();
    for (int i=0;i<5;i++) race(i);
    saturation();
    uint64_t large;
    assert(!baldur_a840_bo_alloc(0,1u<<20,12,&large));
    drop(0,large);
    char info[1280];
    pthread_mutex_lock(&gpu_lock);
    assert(gpu_pool_read(NULL,NULL,0,info)==EBUSY);
    pthread_mutex_unlock(&gpu_lock);
    assert(!gpu_pool_read(NULL,NULL,0,info));
    assert(strstr(info,"failed=3 cancelled=4 tlb_quarantined=0 n0=5 "));
    assert(strstr(info,"n1=1 bytes1=65536 zero_ns1=1 relock_ns1=1 overlap1=1 "));
    assert(strstr(info,"n2=1 bytes2=1048576 zero_ns2=1 relock_ns2=1 overlap2=0"));
    assert(strstr(info, PAGE_SHIFT == 14
        ? "n3=3 bytes3=25214976 zero_ns3=3 relock_ns3=0 overlap3=0"
        : "n3=3 bytes3=25178112 zero_ns3=3 relock_ns3=0 overlap3=0"));
    va_windows();
    paged_bo();
    quarantine();
    pthread_t th[THREADS];
    for (int i=0;i<THREADS;i++)
        assert(!pthread_create(&th[i],NULL,stress,(void *)(intptr_t)i));
    for (int i=0;i<THREADS;i++) assert(!pthread_join(th[i],NULL));
    empty();
    uint64_t total=0;
    for (unsigned i=0;i<4;i++) total+=gpu_clear_stats[i].count;
    assert(total==THREADS*RUNS+11);
    /* VM16K isolation check: 4 KiB logical BOs stay PAGE_SIZE isolated in pool
     * while preserving exact 4 KiB b->bytes for 4 KiB GPU SMMU mappings. */
    {
        uint64_t ha=0, hb=0;
        assert(!baldur_a840_bo_alloc(0, PAGE, 12, &ha));
        assert(!baldur_a840_bo_alloc(1, PAGE, 12, &hb));
        pthread_mutex_lock(&gpu_lock);
        struct gpu_bo *ba = gpu_bo_get(0, ha), *bb = gpu_bo_get(1, hb);
        assert(ba && bb && ba->bytes == PAGE && bb->bytes == PAGE);
        assert(ba->pool_bytes == PAGE_SIZE && bb->pool_bytes == PAGE_SIZE);
        assert((ba->off & PAGE_MASK) == 0 && (bb->off & PAGE_MASK) == 0);
        assert(bb->off >= ba->off + PAGE_SIZE || ba->off >= bb->off + PAGE_SIZE);
        pthread_mutex_unlock(&gpu_lock);
        drop(0, ha);
        drop(1, hb);
        empty();
    }
    free(pool);
    printf("OK (PAGE_SHIFT=%d): 3 mapping faults, 16385 extents, 39-bit VA windows (48 clients), paged BO, TLB quarantine, 5 handoffs, slot saturation, 16384 concurrent allocations\n", (int)PAGE_SHIFT);
}
"""


IMPORT = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>
using IOByteCount = uint64_t;
constexpr int kIOMemoryMapperNone=1;
constexpr uint64_t BALDUR_SPLASH_FB_PA=64ULL<<20;
constexpr uint64_t kPanelBytes=7616ULL*3040, kPanelSpan4=(kPanelBytes+4095)&~4095ULL, kPanelSpan16=(kPanelBytes+16383)&~16383ULL;

struct IOMemoryDescriptor {
    std::vector<uint64_t> addr;
    uint64_t limit, base;
    unsigned calls=0, maxRun=65536;
    uint64_t getPhysicalSegment(uint64_t offset, uint64_t *length, int options) {
        assert(options==kIOMemoryMapperNone && offset>=base && !((offset-base)&4095));
        uint64_t pos=offset-base;
        unsigned i=pos>>12;
        ++calls;
        if(pos>=limit || i>=addr.size())return 0;
        unsigned j=i+1;
        while(j<addr.size() && j-i<maxRun && addr[j]==addr[j-1]+4096)++j;
        uint64_t span=uint64_t(j-i)<<12;
        *length=span<limit-pos ? span : limit-pos;
        return addr[i];
    }
};
// IMPORT_BODY
int main() {
    std::mt19937 rng(96);
    unsigned tests=0;
    auto check=[&](IOMemoryDescriptor &m, bool panel, bool want){
        std::vector<uint64_t> pages(m.addr.size());
        m.calls=0;
        bool ok=baldur_import_pages(&m,m.base,panel,pages.data(),(uint32_t)pages.size());
        assert(ok==want && (!ok || pages==m.addr));
        ++tests;
    };
    for(unsigned n:{1u,64u,5653u,8100u,65536u}) {
        IOMemoryDescriptor m{std::vector<uint64_t>(n),uint64_t(n)<<12,3*4096};
        for(unsigned i=0;i<n;++i)m.addr[i]=0x100000000ULL+4096ULL*i;
        for(unsigned span:{1u,3u,32u,512u,65536u}) {
            m.maxRun=span;
            check(m,false,true);
            assert(m.calls==(n+span-1)/span);
        }
        ++m.limit;
        check(m,false,true);
        m.limit-=2;
        check(m,false,false);
    }
    for(unsigned i=0;i<4096;++i) {
        unsigned n=2+rng()%511;
        IOMemoryDescriptor m{std::vector<uint64_t>(n),uint64_t(n)<<12,uint64_t(rng()%96)<<12};
        for(unsigned k=0;k<n;++k)m.addr[k]=k && rng()%8 ? m.addr[k-1]+4096 : (1+rng()%32)*4096ULL;
        check(m,false,true);
        m.addr[rng()%n]=i&1?0:0x1001;
        check(m,false,false);
    }
    for(uint64_t panelSpan : {kPanelSpan4, kPanelSpan16}) {
        IOMemoryDescriptor p{std::vector<uint64_t>(panelSpan>>12),kPanelBytes,0};
        for(unsigned i=0;i<p.addr.size();++i)p.addr[i]=BALDUR_SPLASH_FB_PA+4096ULL*i;
        const unsigned visiblePages = (unsigned)(kPanelSpan4 >> 12);
        for(unsigned span:{1u,2u,512u,65536u}) {
            p.maxRun=span;
            check(p,true,true);
            assert(p.calls==(visiblePages+span-1)/span);
            check(p,false,false);
            --p.limit;
            check(p,true,false);
            ++p.limit;
            for(unsigned i:{0u,37u,visiblePages-1}){
                p.addr[i]+=4096;
                check(p,true,false);
                p.addr[i]-=4096;
            }
        }
        p.base=4096;
        check(p,true,false);
    }
    printf("contiguous and fragmented imports %u, panel tails %llu/%llu bytes OK\n",tests,
           (unsigned long long)(kPanelSpan4-kPanelBytes),(unsigned long long)(kPanelSpan16-kPanelBytes));
}
"""


def import_source():
    s = CORE.with_name("BaldurA840Uc.cpp").read_text(encoding="utf-8")
    a = s.index("static bool\nbaldur_import_pages(")
    return IMPORT.replace("// IMPORT_BODY", s[a:s.index("\n}\n",a)+3])


def source():
    s = CORE.read_text(encoding="utf-8")

    def part(start, stop="\n}\n"):
        a = s.index(start)
        b = s.index(stop, a)
        return s[a:b + (3 if stop == "\n}\n" else 0)] + "\n"

    return "".join((
        HOST,
        part("static uint64_t gpu_pool_pa,", "static void\ngpu_pool_sync("),
        part("#define GPU_POOL_WINDOW", "static vm_offset_t\ngpu_pool_map("),
        part("static bool\ngpu_pool_zero(", "void\nbaldur_a840_pool_reserve("),
        part("static uint64_t\ngpu_pool_alloc(", "static vm_offset_t\ngpu_pool_take("),
        part("#define GPU_WIDE_CLIENTS", "static uint32_t gpu_chip_id"),
        part("static struct gpu_bo *\ngpu_bo_get("),
        part("int\nbaldur_a840_open("),
        part("static unsigned\ngpu_client_release_locked("),
        part("static unsigned gpu_bo_cursor;", "int\nbaldur_a840_bo_map("),
        part("int\nbaldur_a840_bo_lease(", "int\nbaldur_a840_bo_import("),
        part("int\nbaldur_a840_bo_import("),
        part("int\nbaldur_a840_token_phys(", "void\nbaldur_a840_flush_pages("),
        TEST,
    ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", choices=["thread", "address,undefined"])
    args = parser.parse_args()
    flags = ["-fsanitize="+args.sanitize, "-fno-sanitize-recover=all"] if args.sanitize else []
    with tempfile.TemporaryDirectory() as d:
        for shift in (12, 14):
            binary = Path(d) / f"pool_{shift}"
            subprocess.run(["cc", "-std=gnu11", "-O1", "-g", "-pthread", f"-DPAGE_SHIFT={shift}", *flags,
                            "-x", "c", "-", "-o", binary], input=source(), text=True, check=True)
            subprocess.run([binary], check=True)
        binary = Path(d) / "imports"
        subprocess.run(["c++", "-std=c++17", "-O1", "-g", *flags,
                        "-x", "c++", "-", "-o", binary], input=import_source(), text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
