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
#define baldur_a840_release_ref(r,s) ((void)0)
#define smmu_unmap(ctx,iova,n) abort()
static struct { struct { int input_bits; } tcfg; } gpu_smmu = {{36}};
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
enum { PAGE = 4096, WINDOW = 4 << 20, POOL = 128 << 20 };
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
static void empty(void) {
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
        for (size_t i=0;i<n;i++) assert(pool[i]==0);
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
    assert(synced==r->bytes && maps==unmaps);
    return NULL;
}
static void race(int action) {
    /* Rendezvous before cache sync returns, without relying on scheduling delays. */
    struct request r={action==0 ? 63*PAGE : 64*PAGE, 123, -1};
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
        uint64_t page=1, h=0, other=0;
        assert(!baldur_a840_bo_import(1,&page,1,NULL,false,false,&h) && (uint32_t)h!=i+1);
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
    uint64_t page=1,h;
    for (unsigned i=1;i<GPU_MAX_BOS;i++)
        assert(!baldur_a840_bo_import(1,&page,1,NULL,false,false,&h));
    struct request r={WINDOW,123,-1};
    pthread_t th;
    stage=0;
    assert(!pthread_create(&th,NULL,allocate,&r));
    pthread_mutex_lock(&control);
    while (!stage) pthread_cond_wait(&notify,&control);
    pthread_mutex_unlock(&control);
    assert(baldur_a840_bo_import(1,&page,1,NULL,false,false,&h)==ENOMEM);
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
        assert(synced==n && !p[0] && !p[n-1]);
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
    char info[960];
    pthread_mutex_lock(&gpu_lock);
    assert(gpu_pool_read(NULL,NULL,0,info)==EBUSY);
    pthread_mutex_unlock(&gpu_lock);
    assert(!gpu_pool_read(NULL,NULL,0,info));
    assert(strstr(info,"failed=3 cancelled=4 n0=5 "));
    assert(strstr(info,"n1=1 bytes1=262144 zero_ns1=1 relock_ns1=1 overlap1=1 "));
    assert(strstr(info,"n2=1 bytes2=1048576 zero_ns2=1 relock_ns2=1 overlap2=0"));
    assert(strstr(info,"n3=3 bytes3=25178112 zero_ns3=3 relock_ns3=0 overlap3=0"));
    pthread_t th[THREADS];
    for (int i=0;i<THREADS;i++)
        assert(!pthread_create(&th[i],NULL,stress,(void *)(intptr_t)i));
    for (int i=0;i<THREADS;i++) assert(!pthread_join(th[i],NULL));
    empty();
    uint64_t total=0;
    for (unsigned i=0;i<4;i++) total+=gpu_clear_stats[i].count;
    assert(total==THREADS*RUNS+10);
    free(pool);
    puts("OK: 3 mapping faults, 4097 extents, 5 handoffs, slot saturation, 16384 concurrent allocations");
}
"""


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
        part("int\nbaldur_a840_bo_import("),
        TEST,
    ))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", choices=["thread", "address,undefined"])
    args = parser.parse_args()
    flags = ["-fsanitize="+args.sanitize, "-fno-sanitize-recover=all"] if args.sanitize else []
    with tempfile.TemporaryDirectory() as d:
        binary = Path(d) / "pool"
        subprocess.run(["cc", "-std=gnu11", "-O1", "-g", "-pthread", *flags,
                        "-x", "c", "-", "-o", binary], input=source(), text=True, check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()
