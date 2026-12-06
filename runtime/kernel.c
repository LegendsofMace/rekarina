// Adapted from MacNativeGames games/totk/runtime/threads.c @ b75be8c (MIT, Copyright (c) 2026 MacNativeGames
// contributors; itself from d2r-mobile dm/host/hle_thread.c), d2r-mobile dm/host/thread.c @ 53e7c5b (MIT, Copyright
// (c) 2026 jhaizhou) and LAS Recomp runtime/kernel.c @ da35b83 (MIT, Copyright (c) 2026 Peiikai); the preemption of
// virtual cores from MacNativeGames threads.c @ 33e8fa8 (MIT, as above).
// Threads, synchronization, virtual cores and fibers of the Horizon kernel.
//
// One guest thread = one Windows thread with a 256 MiB reserved host stack (every guest BL is a host call) and its own
// Cpu. The SDK's nn::os runs as lifted code; only the kernel under it is the host. Every wait hangs on one global lock
// G with one condition variable per thread; wake order is the kernel's: lower priority value first, then first come.
// Semantics follow the public Horizon kernel (KConditionVariable, KAddressArbiter, KSynchronization).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "frame_start.h"
#include "ftrace.h"   // DEBUG-SVCTRACE
#include "host.h"
#include "kernel.h"
#include "nvn_api.h"   // gfx_counters, for the hang dump
#include "platform/platform.h"

#define R_OK 0u
#define R_TIMEOUT KERN_R_TIMEOUT
#define R_CANCELLED KERN_R_CANCELLED
#define R_BAD_HANDLE KERN_R_BAD_HANDLE
#define R_BAD_STATE KERN_R_BAD_STATE
#define R_INVALID_ENUM KERN_R_INVALID_ENUM
#define WAITERS_BIT KERN_WAITERS_BIT
#define H_CUR_THREAD KERN_H_CURRENT_THREAD

#define MAX_H 4096
#ifdef GAME_NS2
#define NCORE 6                          // a Switch 2 game has six application cores (MacNativeGames threads.c)
#else
#define NCORE 3
#endif
#define ALL_CORES ((1ull << NCORE) - 1)  // the process default core mask: 7, or 0x3f on the Switch 2
#define HOST_STACK (256ull << 20)        // reserved, committed on demand
#define TLR_SIZE 0x200
#define THREAD_OBJ_SIZE 0x400            // "current thread object" at TLR+0x1F8 (d2r-mobile thread.c)
#define TLS_SIZE 0x2000
#define MAIN_STACK (1ull << 20)          // main.npdm META+0x1C
#define MAIN_PRIO 44                     // META+0xE
#define MAIN_CORE 0                      // META+0xF
#define FIBER_MAX 1024

enum { O_FREE, O_THREAD, O_EVENT_R, O_EVENT_W, O_SESSION = KERN_SESSION, O_TMEM = KERN_TMEM };
_Static_assert(O_EVENT_W < O_SESSION, "handle kinds");
enum { W_NONE = KERN_WAIT_NONE, W_LOCK = KERN_WAIT_LOCK, W_CONDVAR = KERN_WAIT_CONDVAR, W_ADDRESS = KERN_WAIT_ADDRESS,
       W_SYNC = KERN_WAIT_SYNC };

// Scheduler accounting states (REKARINA_TRACE=sched).
enum { S_OFF, S_RUN, S_CORE, S_HOST, S_SLEEP, S_SYNC, S_CV, S_LOCK, S_ADDR, S_N };
static const char *const s_name[S_N] = {"off", "run", "core", "host", "sleep", "sync", "cv", "lock", "addr"};

typedef struct Event { int signaled, refs; } Event;
typedef struct Fiber Fiber;

struct RtThread {
    int preempt;               // first member: rt_dispatch reads it (host.h kern_preempt_pending)
    int host_depth;            // second member: host calls and SVCs in progress, while kern_host_track (host.h)
    uint32_t handle;
    uint64_t id;
    Cpu *cpu;                  // the thread's own context
    Cpu *cur;                  // the context running now: cpu, or the current fiber's
    uint64_t entry, arg, stack_top;
    int prio, core;
    uint64_t mask;
    int started, exited, closed, cancel, is_main;
    PlatCond cv;
    // current wait
    int wkind, woke;
    uint64_t waddr, wkey;
    uint32_t wtag, wres;
    uint64_t wseq;             // registration order: equal priority wakes first come first
    uint64_t sigw[32];         // the last 32 distinct addresses and keys it signalled (sigr_note), for the event-wait rules
    uint32_t sigw_next;
    RtThread *next;            // wait list
    RtThread *all;             // every thread
    // virtual core
    int cur_core;              // core held while running guest code, -1 while blocked
    uint64_t cseq;
    uint64_t cw_at;            // as a core waiter: when its wait began (REKARINA_YIELD_BUDGET_US only)
    RtThread *cnext;
    int soft;                  // in kern_core_away_soft's host work: its core, while still held, is the host work's slot
    uint8_t *tlr, *tls;
    PlatJmp exit_jmp;          // the thread start; ExitThread jumps back to it
    // fibers
    PlatFiber *base_fiber;     // the host thread as a host fiber, after the first switch
    Fiber *fiber;              // current guest fiber, NULL on the thread's own context
    Fiber *leaving;            // fiber just switched away from, released by whoever resumes next
    int exit_pending;          // ExitThread on a fiber: unwind once back on the thread's own context
    // REKARINA_TRACE=sched accounting (holding G)
    uint32_t tid;              // host thread id
    int st;                    // S_* state since st_since
    uint64_t st_since, st_ns[S_N], nblk, npre, pre_since, cpu_last;
    uint64_t wobj;             // what the current wait is on: owner handle, key, address or first handle
    uint32_t waker;            // the thread whose signal ended the last wait (0: a host thread or a timeout)
    uint64_t wake_at, grant_at;   // when a wait was signalled and a core granted, until the thread runs again
    uint64_t lw_ns, lw_n, lw_max, lg_ns, lg_n, lg_max, sl_n, sl_req, sl_act;   // those latencies; SleepThread asked/took
    uint64_t sp_n, sp_ho, sp_site;   // spin wait passes and core handoffs, the last loop head (the thread writes them)
    int bs_score, bs_skip;     // REKARINA_BLOCK_SPIN_US (holding G): recent spins that ended in time minus those that did not
    uint64_t wt_ns, wt_end;    // kern_wait_meas: time in kernel waits and sleeps so far, and when the last one ended
                               // (core taken back); the thread itself writes them (frame_start.c)
    uint64_t wt_gpu, wt_gpu_end;   // kern_wait_meas, the main thread: of those, the waits the presenting thread ended
                                   // (with REKARINA_FRAME_START_HOSTWAKE=1 also a host thread's), and when the last one ended
    uint32_t waker_tid;        // the host thread id of the thread whose signal ended the last wait (0: a host thread)
    RtThread *target;          // as a core waiter: the owner core_kick asked to give its core up for it (holding G)
    // REKARINA_ASYNC_PREEMPT (holding G)
    PlatIntr *hthr;            // the host thread, for plat_intr_stop / resume; open while it may own a core
    uint64_t ap_rip;           // the interrupted host rip kern_ap_stub returns to
    uint64_t ap_last;          // the last redirect attempt on this owner
    int ap_pending;            // redirected to kern_ap_stub, which has not reached kern_ap_yield yet
    // REKARINA_CORE_DIAG (holding G, except dg_host_end, which only the thread itself writes)
    uint64_t dg_since;         // as a waiter: core wait start
    int dg_cls;                // as a waiter: DG_* class at the start of the wait
    uint64_t dg_kick;          // as an owner: the preempt request
    uint64_t dg_host_end;      // as an owner: the return from the host call or SVC it was in at the request
    uint64_t dg_pc, dg_lr;     // as an owner: guest pc and lr at the checkpoint that gave the core up
    int dg_host_kick;          // as an owner: in a host call or SVC at the request
    uint64_t dg_hpc;           // as an owner: its pc at the request when in a host call (the host function's address)
    uint32_t dg_svc;           // the thread's latest SVC, not necessarily the call it is in now (a host call sets none)
    struct DgRel { uint64_t kick, host_end, pc, lr, hpc; int host, pre, prio; uint32_t h; } dg_rel;   // as a waiter:
                                                                                                      // the owner that
                                                                                                      // released
};

static PlatMutex G = PLAT_MUTEX_INIT;
static struct { int type; void *obj; } g_h[MAX_H];
static _Thread_local RtThread *tcur;
int kern_guest_thread(void) { return tcur != NULL; }
uint64_t kern_guest_tlr(void) { RtThread *t = tcur; return t ? (uint64_t)(uintptr_t)t->tlr : 0; }
static PlatMutex G;
static RtThread *g_all;
int kern_tid_is_guest(uint32_t tid) {   // DEBUG-PROFGUEST (prof_win.c): whether host thread tid runs a guest thread
    int r = 0;
    plat_mutex_lock(&G);
    for (RtThread *t = g_all; t; t = t->all) r |= t->tid == tid;
    plat_mutex_unlock(&G);
    return r;
}
// tcur read fresh: a guest fiber resumes on whichever thread switched to it, and inside one function the compiler
// may keep the TLS block address of the thread the code started on across plat_fiber_switch.
static __attribute__((noinline)) RtThread *tcur_now(void) { return tcur; }
_Static_assert(offsetof(RtThread, preempt) == 0, "host.h kern_preempt_pending reads the first int");
_Static_assert(offsetof(RtThread, host_depth) == sizeof(int), "host.h kern_host_depth reads the second int");
static RtThread *g_all, *g_wait, *g_main;
static uint64_t g_next_id = 0x51, g_wseq, g_created;
static uint64_t g_main_stack;

// Wakes after the lock (REKARINA_KWAKE, on unless 0). A thread that wakes another under G used to signal the other's
// condition variable while still holding G: the woken thread then ran at once into G and slept again until the waker
// left the kernel, so every hand-off of the game's frame (~500 wakes a frame at the Market's square) paid a second
// sleep and wake and the lock was held through a host signal. Now a wake made under G is noted on the waking host
// thread and signalled right after it releases G (unlock), or just before it sleeps on a condition variable itself
// with G (kwait: that sleep releases G without unlock, and a wake held over it could be lost). Safe because every waiter
// re-checks its own flag under G before it sleeps (block_inner, core_take, thread_main). A thread object is never freed
// while kwake is on (thr_free), so a signal sent after the lock never meets freed memory: thread objects are a few
// hundred bytes and the game makes few threads.
static int g_kwake = -1;
static _Thread_local RtThread *kw_pend[32];
static _Thread_local int kw_n;

static int kwake_on(void) {
    if (__builtin_expect(g_kwake < 0, 0)) {
        const char *e = cfg_get("REKARINA_KWAKE");
        g_kwake = !(e && *e == '0');
        if (!g_kwake) rt_log("kernel: wakes are signalled under the kernel lock (REKARINA_KWAKE=0)");
    }
    return g_kwake;
}

// Holding G: wake t's sleep on its condition variable, now or after the lock.
static void kw_signal(RtThread *t) {
    if (kwake_on() && kw_n < (int)(sizeof kw_pend / sizeof kw_pend[0])) {
        for (int i = 0; i < kw_n; i++)
            if (kw_pend[i] == t) return;
        kw_pend[kw_n++] = t;
        return;
    }
    plat_cond_signal(&t->cv);
}

static void kw_flush(void) {
    int n = kw_n;
    kw_n = 0;
    for (int i = 0; i < n; i++) plat_cond_signal(&kw_pend[i]->cv);
}

// DEBUG-GWATCH: REKARINA_STALL_WATCH_G=1 (test runs): G's acquisitions, the ones that found it taken and their wait,
// the time it was held and the condition-variable sleeps, logged once a second (g_watch_main). The counters change
// under G; an acquisition that finds G free costs the same try it did before.
static int g_watch;
static uint64_t g_n, g_waited, g_wait_ns, g_hold_ns, g_t_acq, g_sleeps;
static _Thread_local uint32_t g_tn, g_tw;   // this host thread's acquisitions and waits, for the per-SVC split
static struct { uint64_t n, ns, gn, gw; } svc_st[128];   // kern_svc: per SVC number, calls, time, G taken, G waited
static __attribute__((noinline)) void lock_slow(void) {
    if (!g_watch) {
        plat_mutex_lock(&G);
        return;
    }
    uint64_t t0 = plat_now_ns();
    plat_mutex_lock(&G);
    g_t_acq = plat_now_ns();
    g_waited++, g_wait_ns += g_t_acq - t0;
    g_tn++, g_tw++;
}
static void lock(void) {
    if (!plat_mutex_trylock(&G)) lock_slow();
    else if (g_watch) g_t_acq = plat_now_ns(), g_tn++;
    g_n++;
}
static void unlock(void) {
    if (g_watch) g_hold_ns += plat_now_ns() - g_t_acq;
    plat_mutex_unlock(&G);
    if (kw_n) kw_flush();
}
// Holding G: sleep on t's condition variable (ms 0: until signalled), after signalling the wakes this thread owes.
static void kwait(RtThread *t, uint32_t ms) {
    if (kw_n) kw_flush();
    if (g_watch) g_hold_ns += plat_now_ns() - g_t_acq, g_sleeps++;
    if (ms) plat_cond_wait_ms(&t->cv, &G, ms);
    else plat_cond_wait(&t->cv, &G);
    if (g_watch) g_t_acq = plat_now_ns();
}

uint64_t kern_now_ns(void) { return plat_now_ns(); }

// ---- REKARINA_CRIT=<first>-<last frame> with REKARINA_TRACE=sched: every state change and wake of the guest threads and
// every present over those frames, written to REKARINA_CRIT_OUT (default crit.bin) at the last one, for
// tools/crit_path.py, which walks the chain of waits back from each present (holding G). REKARINA_CRIT=w<lo>-<hi> takes
// world-clock seconds instead (frame_step_world_us): from the first present at or after lo to the first after hi, so a
// session covers the same game time at any frame rate. REKARINA_CRIT=t<lo>-<hi> takes 60 Hz ticks of game time since
// the first present (frame_step_ticks), the clock of the input scripts, so a recording lands on a scripted moment.
typedef struct { uint64_t ts, obj; uint32_t a, b; uint16_t kind, st; uint32_t pad; } CritEv;
enum { CRIT_STATE, CRIT_WAKE, CRIT_FRAME };   // a: thread; b: its waker (STATE), the waker (WAKE); st: new S_* state
#define CRIT_N (1u << 22)                // 128 MiB, about 2000 fight frames
static CritEv *g_crit;
static uint32_t g_crit_n;
static int g_crit_on;
static uint64_t g_crit_lo, g_crit_hi;   // frames; UINT64_MAX in world mode until the world clock fixes them
static int64_t g_crit_wlo, g_crit_whi;  // world mode: the window in microseconds of world clock, else 0
static int g_crit_ticks;                // the window is in ticks of frame_step_ticks (t<lo>-<hi>), not world clock

static void crit_add(int kind, uint32_t a, uint32_t b, int st, uint64_t obj, uint64_t ts) {
    if (g_crit_n < CRIT_N) g_crit[g_crit_n++] = (CritEv){ts, obj, a, b, (uint16_t)kind, (uint16_t)st, 0};
}

// ---- REKARINA_TRACE=sched accounting (holding G)
#define RW_N 32
static RtThread *g_render;                               // the thread that presents (sched trace, core diag)
typedef struct { int st; uint32_t waker; uint64_t obj, ns; } WaitRec;
static WaitRec g_rw[RW_N], g_mw[RW_N];                   // the render and main thread's waits by object and waker
static uint64_t g_pre_req, g_pre_n, g_pre_ns, g_pre_max, g_pre_stale;  // preempt requests; releases after one and their latency
static uint64_t g_sync_calls, g_sync_blocks;              // WaitSynchronization calls and the blocks inside them

static void wait_add(WaitRec *w, int st, uint64_t obj, uint32_t waker, uint64_t ns) {
    for (int i = 0; i < RW_N; i++)
        if (!w[i].ns || (w[i].st == st && w[i].obj == obj && w[i].waker == waker)) {
            w[i].st = st;
            w[i].obj = obj;
            w[i].waker = waker;
            w[i].ns += ns;
            return;
        }
}

// Close the current state's interval and enter st.
static void acct(RtThread *t, int st) {
    if (!(rt_trace & RT_TRACE_SCHED)) return;
    uint64_t now = kern_now_ns();
    if (t->st_since) {
        t->st_ns[t->st] += now - t->st_since;
        if (t->st >= S_HOST && (t == g_render || t->is_main)) {
            uint32_t waker = t->st == S_HOST || t->st == S_SLEEP ? 0 : t->waker;
            wait_add(t == g_render ? g_rw : g_mw, t->st, t->wobj, waker, now - t->st_since);
        }
    }
    if (g_crit_on) crit_add(CRIT_STATE, t->handle, t->waker, st, t->wobj, now);
    t->st = st;
    t->st_since = now;
}

static int st_of(int kind) {
    return kind == W_LOCK ? S_LOCK : kind == W_CONDVAR ? S_CV : kind == W_ADDRESS ? S_ADDR : S_SYNC;
}

// ---- handles (caller holds G)
static uint32_t h_new(int type, void *obj) {
    for (int i = 1; i < MAX_H; i++)
        if (!g_h[i].type) {
            g_h[i].type = type;
            g_h[i].obj = obj;
            return 0x1000 + i;
        }
    rt_fatal("kernel: handle table full (%d handles)", MAX_H);
}

static void *h_peek(uint32_t h, int type) {
    if (h == H_CUR_THREAD && type == O_THREAD) return tcur;
    unsigned i = h - 0x1000;
    if (i == 0 || i >= MAX_H || g_h[i].type != type) return NULL;
    return g_h[i].obj;
}

static void *h_get(uint32_t h, int type) {
    void *o = h_peek(h, type);
    if (!o) rt_log("kernel: invalid handle %#x (want kind %d)", h, type);
    return o;
}

static RtThread *cur(uint32_t svc) {
    if (!tcur) rt_fatal("kernel: svc %#x on a host thread (no guest thread)", svc);
    return tcur;
}

// ---- wait primitives (holding G)
// Threads on the wait list waiting for a guest mutex (W_LOCK). eff_prio, which every prio_of runs while asynchronous
// preemption is on (core_grant and core_kick call it per waiting thread), walks the whole wait list for them; with none
// waiting, which is the usual case, it is the thread's own priority at once.
static int g_nlockw;

// Address waits per address bucket (REKARINA_KSIG_FAST, on unless 0): a WaitForAddress counts itself in its bucket
// BEFORE it reads the word and until it no longer waits; a SignalToAddress that finds the bucket empty skips the kernel
// lock: no thread waits on that address, and one that starts to wait now reads the word after this signal's change, as
// if the signal had come first (the order Horizon allows). A signal that changes the word does so first and looks at
// the bucket after, and takes the locked path to wake should a waiter have counted itself meanwhile. ~420 signals a
// frame went through the lock, most with nobody waiting.
#define AW_BUCKETS 256
static int g_aw[AW_BUCKETS];
static int g_ksig = -1;
static uint64_t g_ksig_fast, g_ksig_slow;
static int *aw_bucket(uint64_t addr) { return &g_aw[(addr >> 2) * 0x9E3779B97F4A7C15ull >> 56]; }
static int ksig_on(void) {
    if (__builtin_expect(g_ksig < 0, 0)) {
        const char *e = cfg_get("REKARINA_KSIG_FAST");
        g_ksig = !(e && *e == '0');
    }
    return g_ksig;
}

static void wait_unlink(RtThread *t) {
    for (RtThread **p = &g_wait; *p; p = &(*p)->next)
        if (*p == t) {
            *p = t->next;
            g_nlockw -= t->wkind == W_LOCK;
            break;
        }
    t->next = NULL;
}

// The waiter to wake in kernel order. Lock waits match by lock address, condvar waits by key, arbiter waits by
// address.
static RtThread *pick(int kind, uint64_t a) {
    RtThread *b = NULL;
    for (RtThread *t = g_wait; t; t = t->next) {
        if (t->wkind != kind || (kind == W_CONDVAR ? t->wkey : t->waddr) != a) continue;
        if (!b || t->prio < b->prio || (t->prio == b->prio && t->wseq < b->wseq)) b = t;
    }
    return b;
}

static void wake(RtThread *t, uint32_t res) {
    wait_unlink(t);
    t->wkind = W_NONE;
    t->woke = 1;
    t->wres = res;
    t->waker = tcur ? tcur->handle : 0;
    t->waker_tid = tcur ? tcur->tid : 0;
    if (rt_trace & RT_TRACE_SCHED) t->wake_at = kern_now_ns();
    if (g_crit_on) crit_add(CRIT_WAKE, t->handle, t->waker, 0, 0, t->wake_at);
    if (__builtin_expect(ftrace_on, 0)) FT(FT_NOTE, 64, t->tid, tcur ? 1 : 0);   // DEBUG-SVCTRACE: this thread wakes host thread b
    kw_signal(t);
}

static void wake_sync_waiters(void) {
    for (RtThread *w = g_wait; w;) {
        RtThread *n = w->next;
        if (w->wkind == W_SYNC) wake(w, (uint32_t)-1);
        w = n;
    }
}

// ---- spinning before a host sleep (REKARINA_BLOCK_SPIN_US=<microseconds>, 0 or unset: off)
// OoT's frame is a chain of short handoffs between its worker threads: about 420 WaitForAddress and as many
// SignalToAddress a frame in the village, in phases of six threads on the six virtual cores (2026-11-10). Each wait
// sleeps on the thread's host condition variable, and a host wake costs the waker's signal, a context switch on a core
// that may have gone idle, and the kernel lock taken again: microseconds to tens of them, paid once per link of the
// chain. With the switch on, a thread that is about to sleep for a wake (block_inner) or for a virtual core (core_take)
// first watches its own wake flag without the kernel lock for up to that long. A thread whose recent spins mostly ran
// out (bs_score) sleeps at once and tries a spin again every BSPIN_PROBE waits, so the long waits (a worker with no
// work, a thread waiting for the next frame) cost one spin in BSPIN_PROBE. The thread holds no virtual core while it
// spins (block gave it up; core_take has none yet), so the guest's scheduling is what it was.
// Not measured: written without a run. Expect the game's own cycle (about 10 ms from a present to the next submit with
// the replay on its own thread) to shorten if the wakes are on its critical path, and nothing otherwise.
#define BSPIN_PROBE 32
static int64_t g_bspin_ns = -1;
static uint64_t g_bs_hit, g_bs_miss, g_bs_slept;

static uint64_t bspin_ns(void) {
    if (g_bspin_ns < 0) {
        const char *e = cfg_get("REKARINA_BLOCK_SPIN_US");
        int64_t us = e && *e ? atoll(e) : 0;
        if (us < 0) us = 0;
        if (us > 2000) us = 2000;
        g_bspin_ns = us * 1000;
        if (us) rt_log("kernel: a thread spins up to %lld us before it sleeps for a wake or a core (REKARINA_BLOCK_SPIN_US)", (long long)us);
    }
    return (uint64_t)g_bspin_ns;
}

// Holding G: whether this wait of t spins first.
static int bspin_try(RtThread *t) {
    if (t->bs_score > -4) return 1;
    if (++t->bs_skip < BSPIN_PROBE) {
        g_bs_slept++;
        return 0;
    }
    t->bs_skip = 0;
    return 1;
}

static void bspin_note(RtThread *t, int in_time) {   // holding G
    if (in_time) {
        g_bs_hit++;
        if (t->bs_score < 8) t->bs_score++;
    } else {
        g_bs_miss++;
        if (t->bs_score > -8) t->bs_score--;
    }
    if (!((g_bs_hit + g_bs_miss) & 0xffff))
        rt_log("kernel: spins before a sleep: %llu ended in time, %llu ran out, %llu waits slept at once",
               (unsigned long long)g_bs_hit, (unsigned long long)g_bs_miss, (unsigned long long)g_bs_slept);
}

// Called and returns holding G, which it drops meanwhile: until *flag differs from idle or limit_ns have passed.
static void bspin(RtThread *t, const int *flag, int idle, uint64_t limit_ns) {
    uint64_t end = kern_now_ns() + limit_ns;
    unlock();
    for (;;) {
        for (int i = 0; i < 16; i++) plat_pause();
        if (__atomic_load_n(flag, __ATOMIC_RELAXED) != idle || kern_now_ns() >= end) break;
    }
    lock();
    bspin_note(t, *flag != idle);
}

// SleepConditionVariableSRW counts milliseconds: round up (late is legal, early is not) and re-check the deadline
// against the performance counter, because the wait may also end early.
static uint32_t block_inner(RtThread *t, int kind, int64_t ns) {
    t->wkind = kind;
    t->woke = 0;
    t->wseq = ++g_wseq;
    t->next = g_wait;
    g_wait = t;
    g_nlockw += kind == W_LOCK;
    if (ns == 0) {
        wait_unlink(t);
        t->wkind = W_NONE;
        return R_TIMEOUT;
    }
    uint64_t now = kern_now_ns();
    int forever = ns < 0 || (uint64_t)ns > UINT64_MAX - now;
    uint64_t deadline = forever ? 0 : now + (uint64_t)ns;
    uint64_t spin = bspin_ns();
    if (spin && !t->woke && bspin_try(t)) bspin(t, &t->woke, 0, forever || (uint64_t)ns > spin ? spin : (uint64_t)ns);
    while (!t->woke) {
        if (forever) {
            kwait(t, 0);
            continue;
        }
        now = kern_now_ns();
        if (now >= deadline) {
            wait_unlink(t);
            t->wkind = W_NONE;
            return R_TIMEOUT;
        }
        uint64_t ms = (deadline - now + 999999) / 1000000;
        kwait(t, ms > 0xFFFFFFF0u ? 0xFFFFFFF0u : ms ? (uint32_t)ms : 1);
    }
    if (t->wake_at) {
        uint64_t d = kern_now_ns() - t->wake_at;
        t->lw_ns += d;
        t->lw_n++;
        if (d > t->lw_max) t->lw_max = d;
        t->wake_at = 0;
    }
    return t->wres;
}

// ---- virtual cores
// Horizon runs at most one thread per core, and TotK keys per-core data (allocators, job queues) by the current core
// number without locks. A guest thread therefore holds one of the three application cores while it runs guest code
// and gives it up only where Horizon would switch threads (waits, sleep, yield, exit, blocking host calls); a free
// core goes to the best waiting thread. A waiter better than a holder asks one holder to give its core up (core_kick),
// which it does at its next SVC or indirect call (kern_checkpoint, rt_dispatch), as Horizon runs the better thread at
// once; guest code without either keeps the core until it reaches one.
//
// free_cores = 1 (REKARINA_FREE_CORES) turns the gate off, for experiments only: the game does not run that way. A thread
// that holds no core reports its ideal core to GetCurrentProcessorNumber, so the game's job workers all report core 0
// and run its per-core code at once: on 1.2.1 two of them add the same per-core NVN control memory, which retires the
// command handle the other just recorded, and CallCommands finds no recording at start (#212); 1.4.3 corrupts a heap
// in main+0x82e00 or hangs at the title menu. The start log and every crash report say so (kern_free_cores_note).
static RtThread *g_core_owner[NCORE], *g_core_wait;
static int g_cores_on = -1, g_held_max;

static void diag_init(void);
static void slots_init(void);
static void ap_init(void);

static int cores_enabled(void) {
    if (g_cores_on < 0) {
        g_cores_on = !cfg_bool("REKARINA_FREE_CORES");   // "0" keeps the gate, like unset
        if (!g_cores_on)
            rt_log("kernel: WARNING: free_cores = 1 (REKARINA_FREE_CORES) turns the virtual core gate off. This is an "
                   "experimental mode and the game crashes or hangs in it, usually at start. Set free_cores = 0 in "
                   RT_INI_FILE " to play");
        slots_init();
        diag_init();
        ap_init();
        kern_wait_off_core();   // its start line
    }
    return g_cores_on;
}

void kern_free_cores_note(void) {
    if (!g_cores_on)
        rt_log("fatal: free_cores = 1 was on: the game crashes in this experimental mode; set free_cores = 0 in "
               RT_INI_FILE " before reporting this crash");
}

// ---- fewer virtual cores at once (REKARINA_GUEST_CORES=<n>, 1 to NCORE; unset: as many as the process has processors)
// The gate lets one thread run on each of the console's NCORE application cores, so up to NCORE game threads run at
// once beside the thread that replays the frame and the host's own. On a processor with fewer logical processors than
// that the host's scheduler decides who waits, by its time slices and without the game's priorities: with four
// processors a woken main thread waited up to 33 ms for one while a background thread of the game kept running
// (2026-11-19, the square and the field at 1080p: 1 % low 22-24 fps against 52-70). With n < NCORE at most n threads
// hold a core at once (budget mode below), and everything that decides between threads (core_grant_budget,
// core_kick, the yield, the preemption) goes by the game's priorities as on any core. REKARINA_FOLD_MAP=1 or 0 fold
// the cores onto n slots instead, one thread per slot: a thread may take a slot when its mask names a core of that
// slot, and is told a core of its own mask that folds onto its slot (core_number), so two running threads never report
// the same core, which is what the game's per-core data needs (free_cores above).
// The default is n = the logical processors the process may use, at most NCORE (so nothing changes with six or
// more) and at least two. Measured with the process held to four processors (0x55), four slots against six: the
// square 62.5 against 61.6-64.2 fps with a 1 % low of 38.9 against 20.7-24.1 and 15 frames over 25 ms against 22-33;
// the field 72.7 against 70.6 fps, 1 % low 44.5 against 22.4, frames over 25 / 50 ms 31 / 1 against 107 / 10. Three
// slots: the field better still (5 / 0), the square slower (58.5 fps). Five slots on six processors lost 6 % of the
// square's frame rate for nothing, so six processors keep six.
static int g_slots = NCORE;
// Budget mode (REKARINA_FOLD_MAP=2, the default with fewer than NCORE processors): no folding at all. Every core is its
// own, as with NCORE processors, and at most g_budget of them are held at once. Folded onto fixed slots, two cores
// shared one, so a thread waited for its partner core's thread while another slot stood empty: with four processors
// the game held 2.1 slots on average yet its threads waited 1.5-2.1 thread-seconds a second for one (2026-11-19, the
// field and the village, sched trace). Under the budget a thread waits only while all g_budget cores are held (by
// threads of better or equal priority: a better waiter takes the worst holder's core anywhere, core_kick) or while its
// own core is held, as on the console. With four processors (0x55, 1080p), the budget and the three settings below
// against the release's c % 4 fold: the square 58.8 against 58.1 fps (1 % low 35.2 / 35.1), the village 72.0 against
// 69.8 (42.7 / 40.2, frames over 25 ms 24 / 51), the field 70.1 against 68.6 (43.2 / 41.1, over 50 ms 0 / 5); the
// main thread's wait for a core 8-9 % of the time against 16-17 % (2026-11-19). Against fixed pairs (FOLD_MAP=1): the
// village 62.7 against 57.0 fps (1 % low 33.3 / 25.1), the square 48.5 against 50.0 (both 26.8) on a busier machine.
static int g_budget = NCORE;
// The yield in budget mode (REKARINA_YIELD_BUDGET_US=<us>, 50 by default in budget mode; 0: as before). A yield hands the core to a waiter
// of equal priority whenever that waiter would run if the core came free (waiter_gains), so with the budget also to one
// that waits for another core of its own and only for the budget. The game's job workers yield ~1,700 times a frame
// while they look for work; with four processors (0x55, the Market, 2026-11-24) the workers' cores changed hands about
// 100 times a frame per worker against under once with sixteen, each hand-over a host sleep and wake of both threads
// (the game's threads 50-130 thousand context switches a second, the Windows kernel 30 % of the game's processor
// time). With the switch a yield hands its core to a waiter for that same core at once, as Horizon does, to a better
// waiter at once, and to an equal one that waits only for the budget once that one has waited the given time
// (rt_spin_gate hands a spinning thread's core over after 50 us the same way).
// Measured 2026-11-28 with the process on four processors (0x55, 1080p base, the tour's field and Market, three runs
// each way): 50 us gave the Market 64.9-66.0 fps against 60.8-62.6 and the field 68.8-69.3 against 65.7-67.6, the 1 %
// low the same (34-41); 200 us less (63.2 / 68.8). So 50 us is the budget mode's default.
static uint64_t g_ybudget_ns;
static uint64_t g_y_own, g_y_budget, g_y_young, g_cw_n;   // holding G: yields that gave the core to a waiter for it,
                                                         // to a budget waiter, kept from a younger one; core waits
#define AP_FIRST_NS 250000ull   // a core waiter spins this long before it interrupts the owner (most waits end sooner)
#define AP_FOLD_NS 20000ull     // the same with folded cores, where the spin takes a processor a slot holder needs
// With fewer processors than cores (REKARINA_FOLD_* settings, each 0 off, 1 on; unset: on with fewer, off without):
// g_soft: the replay inside the submit keeps its slot (kern_core_away_soft); g_fold_sleep: short sleeps keep the slot
// while nothing waits for one (sleep_short); g_ap_first_ns: how long a core waiter spins before it interrupts an owner.
static int g_soft, g_fold_sleep;
static uint64_t g_ap_first_ns;
static int g_slot_of[NCORE];          // the slot core c runs in (folded cores)
static uint64_t g_slot_cores[NCORE];  // the cores of slot s

static int fold_knob(const char *name, int folded) {
    const char *e = cfg_get(name);
    return e && *e ? atoi(e) != 0 : folded;
}

static void slots_init(void) {
    const char *e = cfg_env("REKARINA_GUEST_CORES");
    int cpus = (int)plat_cpu_usable();
    int n = e && *e ? atoi(e) : cpus < 2 ? 2 : cpus;
    n = n < 1 || n > NCORE ? NCORE : n;
    int fewer = n != NCORE;
    g_soft = fold_knob("REKARINA_FOLD_SUBMIT_SLOT", fewer);
    g_fold_sleep = fold_knob("REKARINA_FOLD_SLEEP", fewer);
    const char *yb = cfg_get("REKARINA_YIELD_BUDGET_US");
    g_ybudget_ns = yb && *yb ? (atoll(yb) > 0 ? (uint64_t)atoll(yb) * 1000 : 0) : fewer ? 50000 : 0;
    const char *sp = cfg_get("REKARINA_AP_SPIN_US");
    g_ap_first_ns = sp && *sp ? (uint64_t)atoll(sp) * 1000 : fewer && fold_knob("REKARINA_FOLD_AP_SPIN", 1) ? AP_FOLD_NS : AP_FIRST_NS;
    // REKARINA_FOLD_MAP: 2 (default) the budget above; 1 cores 0 and 1 a slot each and the workers' cores 2 and up
    // sharing the rest in turn (OoT keeps its main thread on core 0 and crowds core 1 with a dozen background threads);
    // 0 core c in slot c % n, as releases up to 1.2.2 did.
    const char *fm = cfg_get("REKARINA_FOLD_MAP");
    int mode = !fewer ? 0 : fm && *fm ? atoi(fm) : 2;
    if (mode == 1 && n < 4) mode = 0;
    if (mode == 2) g_budget = n, g_slots = NCORE;
    else g_slots = n;
    int folded = g_slots != NCORE;
    char mapdesc[96];
    int mo = 0;
    for (int s = 0; s < g_slots; s++) g_slot_cores[s] = 0;
    for (int c = 0; c < NCORE; c++) {
        int s = mode != 1 ? c % g_slots : c < 2 ? c : 2 + (c - 2) % (g_slots - 2);
        g_slot_of[c] = s;
        g_slot_cores[s] |= 1ull << c;
    }
    mapdesc[0] = 0;
    for (int s = 0; s < g_slots && folded; s++) {
        mo += snprintf(mapdesc + mo, sizeof mapdesc - (size_t)mo, " {");
        for (int c = 0; c < NCORE; c++)
            if (g_slot_cores[s] >> c & 1) mo += snprintf(mapdesc + mo, sizeof mapdesc - (size_t)mo, "%s%d", mapdesc[mo - 1] == '{' ? "" : ",", c);
        mo += snprintf(mapdesc + mo, sizeof mapdesc - (size_t)mo, "}");
    }
    if (fewer)
        rt_log("kernel: %d logical processors for the game's %d cores: %s%s; the replay keeps its core %s, short sleeps "
               "keep theirs %s, a core waiter spins %llu us before it interrupts (REKARINA_GUEST_CORES, REKARINA_FOLD_MAP, "
               "REKARINA_FOLD_SUBMIT_SLOT, REKARINA_FOLD_SLEEP, REKARINA_AP_SPIN_US)", n, NCORE,
               mode == 2 ? "at most that many of them held at once" : "folded onto as many slots", folded ? mapdesc : "",
               g_soft ? "on" : "off", g_fold_sleep ? "on" : "off", (unsigned long long)(g_ap_first_ns / 1000));
    else if (g_soft || g_fold_sleep || g_ap_first_ns != AP_FIRST_NS)
        rt_log("kernel: the replay keeps its core %s, short sleeps keep theirs %s, a core waiter spins %llu us before it "
               "interrupts (REKARINA_FOLD_SUBMIT_SLOT, REKARINA_FOLD_SLEEP, REKARINA_AP_SPIN_US)", g_soft ? "on" : "off",
               g_fold_sleep ? "on" : "off", (unsigned long long)(g_ap_first_ns / 1000));
    if (g_ybudget_ns)
        rt_log("kernel: a yield hands its core to an equal waiter that waits only for the budget once that one has waited "
               "%llu us (REKARINA_YIELD_BUDGET_US)%s", (unsigned long long)(g_ybudget_ns / 1000),
               mode == 2 ? "" : "; no budget here: no effect");
}

static int cores_held(void) {
    int n = 0;
    for (int i = 0; i < NCORE; i++) n += g_core_owner[i] != NULL;
    return n;
}

static int core_allowed(const RtThread *t, int c) {
    if (g_slots == NCORE) return (int)((t->mask >> c) & 1);
    return c < g_slots && (t->mask & g_slot_cores[c]) != 0;
}

// The core number the game is told for t: the core held, or with folded cores a core of t's mask in the slot held
// (its ideal core when that is one).
static int core_number(const RtThread *t) {
    int s = t->cur_core;
    if (s < 0) return t->core;
    if (g_slots == NCORE) return s;
    if (t->core >= 0 && t->core < NCORE && g_slot_of[t->core] == s && (t->mask >> t->core & 1)) return t->core;
    uint64_t m = t->mask & g_slot_cores[s];
    return m ? __builtin_ctzll(m) : s;
}

// ---- asynchronous preemption (REKARINA_ASYNC_PREEMPT, on unless 0)
// Adapted from MacNativeGames games/totk/runtime/threads.c @ 33e8fa8 (8bf0893, PR #488; MIT, Copyright (c) 2026
// MacNativeGames contributors): Horizon gives a core to a strictly better thread the moment that thread is ready.
// Here a better waiter only marks the owner, which gives the core up at its next SVC or indirect call; an owner in a
// stretch of game code with neither keeps it (REKARINA_CORE_DIAG: 0.5-1.1 ms of thread-time per frame, waits to 16 ms and
// more). With it on, three parts, all of which MacNativeGames found necessary:
// - The waiter interrupts the owner (plat_intr_stop) when it has waited AP_FIRST_NS, then every
//   millisecond: if the owner's host rip is in the lifted modules' code (g_gen_lo..g_gen_hi) and its host depth is 0
//   (not in a host call or SVC, nor in game code a host call made), it holds no host lock, so its rip is moved to
//   kern_ap_stub, which saves every volatile register, gives the core up like a checkpoint (kern_ap_yield) and jumps
//   back. Otherwise it is only marked, as before.
// - Priority inheritance (eff_prio): a thread owning a guest mutex counts at the priority of the best thread blocked on
//   it, for granting, kicking, preempting and yielding. Without it MacNativeGames' game stopped at its first
//   "Continue" (a better thread took the core of the low-priority owner of a mutex it then waited for).
// - Horizon's preemption disable: the SDK's spin locks (1.2.1 sdk f_70051242a8, f_7005124360 and siblings) count
//   TLR+0x100 (disable_count) while they try or hold the lock, and after clearing it call SVC 0x36 when TLR+0x102
//   (interrupt_flag) is set. Such an owner is not preempted, at a checkpoint either: interrupt_flag is set and the
//   switch happens at that SVC. Preempting it anyway hung MacNativeGames' game at "Continue" (the lock holder lost its
//   core to a thread that then spun on that lock).
// REKARINA_ASYNC_PREEMPT=0 keeps the old scheduling exactly: raw priorities, no interruption, no disable_count; =2 keeps
// inheritance and the preemption disable without interrupting owners.
#define AP_GAP_NS 1000000ull    // the waiter interrupts the same owner at most this often
static int g_ap = -1, g_ap_int;   // g_ap_int: interrupt owners (REKARINA_ASYNC_PREEMPT=2: inheritance and disable only)
static int g_ap_log;              // redirects logged so far (AP_LOG_N)
#define AP_LOG_N 40
static uintptr_t g_gen_lo, g_gen_hi;   // host code of the lifted modules: first and last function start
static uint64_t g_ap_sent, g_ap_taken, g_ap_host, g_ap_pc, g_ap_deferred, g_ap_fail, g_ap_spin_ok;
void kern_ap_stub(void);

static void ap_init(void) {
    if (g_ap >= 0) return;
    const char *e = cfg_value("REKARINA_ASYNC_PREEMPT");
    g_ap = strcmp(e, "0") != 0;
    g_ap_int = g_ap && strcmp(e, "2") != 0;
    if (g_ap) {
        RtModule m[16];
        int n = rt_linked_modules(m, 16);
        uintptr_t lo = UINTPTR_MAX, hi = 0;
        for (int i = 0; i < n; i++)
            for (uint64_t k = 0; k < m[i].count; k++) {
                uintptr_t f = (uintptr_t)m[i].fns[k];
                if (f < lo) lo = f;
                if (f > hi) hi = f;
            }
        const uintptr_t host[] = {(uintptr_t)kern_ap_stub, (uintptr_t)kern_checkpoint, (uintptr_t)rt_svc,
                                  (uintptr_t)rt_dispatch, (uintptr_t)rt_call};
        int bad = !n || lo >= hi;
        for (unsigned i = 0; i < sizeof host / sizeof *host; i++) bad |= host[i] >= lo && host[i] <= hi;
        if (bad) {
            rt_log("kernel: asynchronous preemption off: the lifted code range %#llx-%#llx holds host code",
                   (unsigned long long)lo, (unsigned long long)hi);
            g_ap = 0;
        } else {
            g_gen_lo = lo;
            g_gen_hi = hi;
            kern_host_track = 1;
        }
    }
    rt_log("kernel: asynchronous preemption of virtual cores %s, priority inheritance and preemption disable %s; lifted "
           "code exe+%#llx-exe+%#llx", g_ap_int ? "on" : "off", g_ap ? "on (REKARINA_ASYNC_PREEMPT=0 turns all off)" : "off",
           (unsigned long long)(g_gen_lo ? g_gen_lo - plat_exe_base() : 0),
           (unsigned long long)(g_gen_hi ? g_gen_hi - plat_exe_base() : 0));
}

// Horizon's priority inheritance: o counts at the priority of the best thread blocked on a guest mutex it owns (the
// owner is read from the mutex word, so it follows hand-offs). Holding G.
static int eff_prio(const RtThread *o) {
    int p = o->prio;
    if (!g_nlockw) return p;
    for (const RtThread *w = g_wait; w; w = w->next)
        if (w->wkind == W_LOCK && w->prio < p && w->waddr &&
            (__atomic_load_n((const uint32_t *)(uintptr_t)w->waddr, __ATOMIC_RELAXED) & ~WAITERS_BIT) == o->handle)
            p = w->prio;
    return p;
}

// The priority the virtual cores go by: raw with REKARINA_ASYNC_PREEMPT=0, as before.
static int prio_of(const RtThread *t) { return g_ap > 0 ? eff_prio(t) : t->prio; }

// TLR+0x100 disable_count, +0x102 interrupt_flag (any thread may read them; the flag is set from outside as the
// kernel does).
static volatile uint16_t *ap_tlr(const RtThread *t) { return (volatile uint16_t *)(t->tlr + 0x100); }
static int ap_disabled(const RtThread *t) { return g_ap > 0 && ap_tlr(t)[0]; }

// kern_ap_stub: entered in place of the interrupted instruction of top-level game code. It keeps every register the
// game code may have live (volatile GPRs, flags, YMM0-15, MXCSR; the C calls preserve the rest), gives the core up
// in kern_ap_yield and jumps back to kern_ap_rip(), whose value it first stores in the return slot it reserved at
// entry, so a stack walk sees the interrupted function as its caller. No ret: the jump keeps call/return pairs
// balanced. The waiter never writes the owner's stack.
// An x86-64-v2 build (no __AVX__) saves XMM0-15 with SSE moves into the same 32-byte slots instead: its game code
// keeps nothing in the upper YMM halves, and the CPUs it is for have no VEX encoding, so a vmovdqa there faults with
// an illegal instruction the first time a core is interrupted.
#ifdef __AVX__
#define AP_VMOV "vmovdqa"
#define AP_V "%ymm"
#define AP_VZEROUPPER "    vzeroupper\n"
#else
#define AP_VMOV "movdqa"
#define AP_V "%xmm"
#define AP_VZEROUPPER ""
#endif
#ifdef _WIN32
__asm__(".text\n"
        ".globl kern_ap_stub\n"
        ".def kern_ap_stub; .scl 2; .type 32; .endef\n"
        ".p2align 4\n"
        "kern_ap_stub:\n"
        ".seh_proc kern_ap_stub\n"
        "    leaq -8(%rsp), %rsp\n"   // not sub: the flags are still the interrupted code's until pushfq
        ".seh_stackalloc 8\n"
        "    pushfq\n"
        ".seh_stackalloc 8\n"
        "    pushq %rax\n"
        ".seh_pushreg %rax\n"
        "    pushq %rcx\n"
        ".seh_pushreg %rcx\n"
        "    pushq %rdx\n"
        ".seh_pushreg %rdx\n"
        "    pushq %r8\n"
        ".seh_pushreg %r8\n"
        "    pushq %r9\n"
        ".seh_pushreg %r9\n"
        "    pushq %r10\n"
        ".seh_pushreg %r10\n"
        "    pushq %r11\n"
        ".seh_pushreg %r11\n"
        "    pushq %rbp\n"
        ".seh_pushreg %rbp\n"
        "    movq %rsp, %rbp\n"
        ".seh_setframe %rbp, 0\n"
        ".seh_endprologue\n"
        "    andq $-32, %rsp\n"
        "    subq $576, %rsp\n"   // 0: shadow space, 32: MXCSR saved, 36: MXCSR default, 64: YMM0-15 (XMM0-15 without AVX)
        "    " AP_VMOV " " AP_V "0, 64(%rsp)\n"
        "    " AP_VMOV " " AP_V "1, 96(%rsp)\n"
        "    " AP_VMOV " " AP_V "2, 128(%rsp)\n"
        "    " AP_VMOV " " AP_V "3, 160(%rsp)\n"
        "    " AP_VMOV " " AP_V "4, 192(%rsp)\n"
        "    " AP_VMOV " " AP_V "5, 224(%rsp)\n"
        "    " AP_VMOV " " AP_V "6, 256(%rsp)\n"
        "    " AP_VMOV " " AP_V "7, 288(%rsp)\n"
        "    " AP_VMOV " " AP_V "8, 320(%rsp)\n"
        "    " AP_VMOV " " AP_V "9, 352(%rsp)\n"
        "    " AP_VMOV " " AP_V "10, 384(%rsp)\n"
        "    " AP_VMOV " " AP_V "11, 416(%rsp)\n"
        "    " AP_VMOV " " AP_V "12, 448(%rsp)\n"
        "    " AP_VMOV " " AP_V "13, 480(%rsp)\n"
        "    " AP_VMOV " " AP_V "14, 512(%rsp)\n"
        "    " AP_VMOV " " AP_V "15, 544(%rsp)\n"
        "    stmxcsr 32(%rsp)\n"
        "    movl $0x1f80, 36(%rsp)\n"
        "    ldmxcsr 36(%rsp)\n"
        "    cld\n"
        AP_VZEROUPPER
        "    call kern_ap_rip\n"
        "    movq %rax, 72(%rbp)\n"   // the return slot: rbp + 8 pushes + pushfq
        "    call kern_ap_yield\n"
        "    ldmxcsr 32(%rsp)\n"
        "    " AP_VMOV " 64(%rsp), " AP_V "0\n"
        "    " AP_VMOV " 96(%rsp), " AP_V "1\n"
        "    " AP_VMOV " 128(%rsp), " AP_V "2\n"
        "    " AP_VMOV " 160(%rsp), " AP_V "3\n"
        "    " AP_VMOV " 192(%rsp), " AP_V "4\n"
        "    " AP_VMOV " 224(%rsp), " AP_V "5\n"
        "    " AP_VMOV " 256(%rsp), " AP_V "6\n"
        "    " AP_VMOV " 288(%rsp), " AP_V "7\n"
        "    " AP_VMOV " 320(%rsp), " AP_V "8\n"
        "    " AP_VMOV " 352(%rsp), " AP_V "9\n"
        "    " AP_VMOV " 384(%rsp), " AP_V "10\n"
        "    " AP_VMOV " 416(%rsp), " AP_V "11\n"
        "    " AP_VMOV " 448(%rsp), " AP_V "12\n"
        "    " AP_VMOV " 480(%rsp), " AP_V "13\n"
        "    " AP_VMOV " 512(%rsp), " AP_V "14\n"
        "    " AP_VMOV " 544(%rsp), " AP_V "15\n"
        "    movq %rbp, %rsp\n"
        "    popq %rbp\n"
        "    popq %r11\n"
        "    popq %r10\n"
        "    popq %r9\n"
        "    popq %r8\n"
        "    popq %rdx\n"
        "    popq %rcx\n"
        "    popq %rax\n"
        "    popfq\n"
        "    leaq 8(%rsp), %rsp\n"
        "    jmpq *-8(%rsp)\n"
        ".seh_endproc\n");
#else
// The System V version: rsi and rdi are volatile there too, and the interrupted code may keep data in the 128 bytes
// below its stack pointer (the red zone), so the return slot and the saves go below that. Without a red zone in the
// way the slot is at entry - 136; the exit restores rsp to the entry value and jumps through the slot.
__asm__(".text\n"
        ".globl kern_ap_stub\n"
        ".type kern_ap_stub, @function\n"
        ".p2align 4\n"
        "kern_ap_stub:\n"
        "    .cfi_startproc\n"
        "    leaq -136(%rsp), %rsp\n"   // not sub: the flags are still the interrupted code's until pushfq
        "    pushfq\n"
        "    pushq %rax\n"
        "    pushq %rcx\n"
        "    pushq %rdx\n"
        "    pushq %rsi\n"
        "    pushq %rdi\n"
        "    pushq %r8\n"
        "    pushq %r9\n"
        "    pushq %r10\n"
        "    pushq %r11\n"
        "    pushq %rbp\n"
        "    movq %rsp, %rbp\n"
        "    andq $-32, %rsp\n"
        "    subq $576, %rsp\n"   // 32: MXCSR saved, 36: MXCSR default, 64: YMM0-15 (XMM0-15 without AVX)
        "    " AP_VMOV " " AP_V "0, 64(%rsp)\n"
        "    " AP_VMOV " " AP_V "1, 96(%rsp)\n"
        "    " AP_VMOV " " AP_V "2, 128(%rsp)\n"
        "    " AP_VMOV " " AP_V "3, 160(%rsp)\n"
        "    " AP_VMOV " " AP_V "4, 192(%rsp)\n"
        "    " AP_VMOV " " AP_V "5, 224(%rsp)\n"
        "    " AP_VMOV " " AP_V "6, 256(%rsp)\n"
        "    " AP_VMOV " " AP_V "7, 288(%rsp)\n"
        "    " AP_VMOV " " AP_V "8, 320(%rsp)\n"
        "    " AP_VMOV " " AP_V "9, 352(%rsp)\n"
        "    " AP_VMOV " " AP_V "10, 384(%rsp)\n"
        "    " AP_VMOV " " AP_V "11, 416(%rsp)\n"
        "    " AP_VMOV " " AP_V "12, 448(%rsp)\n"
        "    " AP_VMOV " " AP_V "13, 480(%rsp)\n"
        "    " AP_VMOV " " AP_V "14, 512(%rsp)\n"
        "    " AP_VMOV " " AP_V "15, 544(%rsp)\n"
        "    stmxcsr 32(%rsp)\n"
        "    movl $0x1f80, 36(%rsp)\n"
        "    ldmxcsr 36(%rsp)\n"
        "    cld\n"
        AP_VZEROUPPER
        "    call kern_ap_rip\n"
        "    movq %rax, 88(%rbp)\n"   // the return slot: rbp + 10 pushes + pushfq
        "    call kern_ap_yield\n"
        "    ldmxcsr 32(%rsp)\n"
        "    " AP_VMOV " 64(%rsp), " AP_V "0\n"
        "    " AP_VMOV " 96(%rsp), " AP_V "1\n"
        "    " AP_VMOV " 128(%rsp), " AP_V "2\n"
        "    " AP_VMOV " 160(%rsp), " AP_V "3\n"
        "    " AP_VMOV " 192(%rsp), " AP_V "4\n"
        "    " AP_VMOV " 224(%rsp), " AP_V "5\n"
        "    " AP_VMOV " 256(%rsp), " AP_V "6\n"
        "    " AP_VMOV " 288(%rsp), " AP_V "7\n"
        "    " AP_VMOV " 320(%rsp), " AP_V "8\n"
        "    " AP_VMOV " 352(%rsp), " AP_V "9\n"
        "    " AP_VMOV " 384(%rsp), " AP_V "10\n"
        "    " AP_VMOV " 416(%rsp), " AP_V "11\n"
        "    " AP_VMOV " 448(%rsp), " AP_V "12\n"
        "    " AP_VMOV " 480(%rsp), " AP_V "13\n"
        "    " AP_VMOV " 512(%rsp), " AP_V "14\n"
        "    " AP_VMOV " 544(%rsp), " AP_V "15\n"
        "    movq %rbp, %rsp\n"
        "    popq %rbp\n"
        "    popq %r11\n"
        "    popq %r10\n"
        "    popq %r9\n"
        "    popq %r8\n"
        "    popq %rdi\n"
        "    popq %rsi\n"
        "    popq %rdx\n"
        "    popq %rcx\n"
        "    popq %rax\n"
        "    popfq\n"
        "    leaq 136(%rsp), %rsp\n"
        "    jmpq *-136(%rsp)\n"
        "    .cfi_endproc\n"
        ".size kern_ap_stub, .-kern_ap_stub\n");
#endif

enum { AP_NONE, AP_RETRY, AP_SENT };

// The waiter w interrupts its target owner if that runs top-level game code (holding G; the owner is stopped only
// between plat_intr_stop and plat_intr_resume, during which nothing here takes a lock).
static int ap_try(RtThread *w) {
    RtThread *o = w->target;
    if (!o || o->cur_core < 0 || !o->preempt) return AP_NONE;
    if (!o->hthr || o->ap_pending) return AP_RETRY;
#ifdef GAME_NS2
    // An owner running on a guest fiber (a host fiber with its own stack and TEB fiber data) is not redirected: SDK 22's
    // nn::async runs its tasks on fibers, and interrupted ones crashed now and then (OoT). It still gives
    // its core up at its next SVC or indirect call.
    if (o->fiber) return AP_RETRY;
#endif
    volatile uint16_t *tl = ap_tlr(o);
    if (__atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0) {
        g_ap_host++;
        return AP_RETRY;
    }
    if (tl[0]) {   // preemption disabled: SVC 0x36 switches
        tl[1] = 1;
        g_ap_deferred++;
        return AP_RETRY;
    }
    uint64_t now = kern_now_ns();
    if (o->ap_last && now - o->ap_last < AP_GAP_NS) return AP_RETRY;
    o->ap_last = now;
    uint64_t rip, rsp;
    if (!plat_intr_stop(o->hthr, &rip, &rsp)) {
        g_ap_fail++;
        return AP_RETRY;
    }
    int r = AP_RETRY;
    uint64_t to = 0;
    if (rip < g_gen_lo || rip > g_gen_hi)
        g_ap_pc++;
    else if (__atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0)
        g_ap_host++;
    else if (tl[0]) {
        tl[1] = 1;
        g_ap_deferred++;
    } else {
        o->ap_rip = rip;
        o->ap_pending = 1;
        to = (uint64_t)(uintptr_t)kern_ap_stub;
    }
    if (!plat_intr_resume(o->hthr, to)) {
        o->ap_pending = 0;
        g_ap_fail++;
    } else if (to) {
        g_ap_sent++;
        r = AP_SENT;
    }
    if (r == AP_SENT && g_ap_log < AP_LOG_N) {
        g_ap_log++;
        rt_log("kernel: interrupt %#x p%d at exe+%#llx rsp %#llx for %#x p%d", o->handle, o->prio,
               (unsigned long long)(o->ap_rip - plat_exe_base()), (unsigned long long)rsp, w->handle, w->prio);
    }
    return r;
}

// ---- host waits off the virtual core (REKARINA_WAIT_OFF_CORE, on unless 0)
// Horizon runs another thread on a core whose thread blocks, so a host call that waits for another host thread holds
// no virtual core meanwhile (NVN_BLOCKING and the other kern_core_away callers). Some calls wait only now and then and
// kept their core: the front end's texture registration and release take the back end's texture lock, which the
// texture pool's update holds for its time budget during a submission's replay (vk_texpool.c update: 4 ms, 50 ms with
// a large backlog), and the synchronous release waits for the present thread too. In live play (2026-11-17,
// REKARINA_CORE_DIAG) a priority-55 thread that registers textures held its core through that wait in 316 of the 385
// long core waits, while the game's job workers pinned to that core (priority 44) waited 2 to 50 ms for it, in most of
// the frames of 25 ms or more; the game's other texture registrars did the same. The "last svc 0x34" of those samples
// was the thread's previous SVC: SVC waits give the core up (block, SleepThread).
// kern_lock_off_core: try the lock, poll it for OFF_CORE_SPIN_NS (most holds end within microseconds, and a core handed
// over costs two passes through G and a host wake), then give the core up, wait until the lock is free, take a core
// back holding no host lock and try again. A thread never waits for a core while holding the lock: the replay, which
// needs it, would wait for a low-priority thread's turn on a core, and a core owner that blocks on it with its core
// would never let that turn come. After OFF_CORE_TRIES rounds the caller takes the lock as before (core kept). Callers
// hold no other host lock (a thread that waits for a core holding one could stop its holders' owners the same way).
// REKARINA_WAIT_OFF_CORE=0: the old behaviour, the core kept through every such wait.
#define OFF_CORE_SPIN_NS 20000ull
#define OFF_CORE_TRIES 4
static int g_woc = -1;
static uint64_t g_woc_n, g_woc_ns, g_woc_spin, g_woc_fall;   // waits off the core, their time; ended in the spin; fell back

int kern_wait_off_core(void) {
    if (__builtin_expect(g_woc < 0, 0)) {
        const char *e = cfg_get("REKARINA_WAIT_OFF_CORE");
        int on = !(e && !strcmp(e, "0"));
        if (__atomic_exchange_n(&g_woc, on, __ATOMIC_RELAXED) < 0)
            rt_log("kernel: a host call that finds the texture lock or the present thread busy waits without its virtual "
                   "core: %s (REKARINA_WAIT_OFF_CORE=0 keeps the core)", on ? "on" : "off");
    }
    return g_woc;
}

// ---- REKARINA_CORE_DIAG=1: why ready threads wait for a virtual core, and for how long
// Each core wait is split into classes: the owner asked to give the core up ran game code (DG_GAME, the part an
// asynchronous preemption would remove), was in a host call or SVC that kept the core (DG_HOST), every owner the waiter
// may displace was of better or equal priority (DG_EQ: Horizon waits too), or the worse owners were claimed by better
// waiters (DG_NOCORE). Per 60 presents: time per frame and a wait-length histogram per class, the owners that cost
// most; a line per present over 25 ms; a line per wait with over 2 ms of DG_GAME (where the owner reached its
// checkpoint), and one host RIP sample of the owner per such wait (exe RVA, for rekarina.map). The DG_HOST time is also
// summed by the host function the owner was in when it was asked (its pc then: a host call runs with the Cpu's pc at
// the function's synthetic address), and a wait of over 4 ms of DG_EQ samples the owner of the waiter's core too: an
// owner of equal priority that waits in a host call holds the core as a worse one does.
enum { DG_GAME, DG_HOST, DG_EQ, DG_NOCORE, DG_N };
static const char *const dg_name[DG_N] = {"game", "host", "eq", "nocore"};
#define DG_NB 8   // wait lengths: < 0.05, 0.25, 1, 2, 4, 8, 16 ms, longer
static const uint64_t dg_edge[DG_NB - 1] = {50000, 250000, 1000000, 2000000, 4000000, 8000000, 16000000};
#define DG_LONG_LINES 400
#define DG_SAMPLES 600
#define DG_OWN 32
#define DG_HF 16
int kern_host_track;
static int g_diag = -1;
typedef struct {
    uint64_t ns[DG_N], n[DG_N], hist[DG_N][DG_NB];                    // this window
    struct { uint32_t h; int prio, cls; uint64_t ns; } own[DG_OWN];   // this window: owners by class
    struct { uint64_t pc, ns; } hf[DG_HF];                            // this window: DG_HOST time by the owner's pc
    uint64_t long_frames, long_game_frames;
} DgWindow;
static DgWindow g_dgw;
static uint64_t g_dgf[DG_N], g_dgfr[DG_N];   // this frame: all threads, the render thread
static uint64_t g_dg_samples, g_dg_eq_samples, g_dg_lines, g_sync36, g_sync36_flag;

static void diag_init(void) {
    if (g_diag >= 0) return;
    const char *e = cfg_get("REKARINA_CORE_DIAG");
    g_diag = e && *e && strcmp(e, "0");
    if (g_diag) {
        kern_host_track = 1;
        rt_log("core-diag: on (REKARINA_CORE_DIAG)");
    }
}

int kern_core_diag_on(void) { return g_diag > 0; }

// A tracked host call or SVC returned to depth 0 with a preempt request pending (host.h); on the thread itself.
void kern_host_left(void *thread) {
    RtThread *t = thread;
    if (g_diag > 0 && t->dg_kick && t->dg_host_kick && !t->dg_host_end) t->dg_host_end = kern_now_ns();
}

static int dg_in_host(const RtThread *o) { return __atomic_load_n(&o->host_depth, __ATOMIC_RELAXED) > 0; }

static void dg_add(const RtThread *w, int cls, uint64_t ns, uint32_t oh, int oprio) {
    if (!ns) return;
    g_dgw.ns[cls] += ns;
    g_dgf[cls] += ns;
    if (w == g_render) g_dgfr[cls] += ns;
    if (!oh) return;
    int i = 0;
    for (; i < DG_OWN && g_dgw.own[i].ns; i++)
        if (g_dgw.own[i].h == oh && g_dgw.own[i].cls == cls) break;
    if (i == DG_OWN) return;
    g_dgw.own[i].h = oh;
    g_dgw.own[i].prio = oprio;
    g_dgw.own[i].cls = cls;
    g_dgw.own[i].ns += ns;
}

// The waiter's class at the start of its wait, after core_kick claimed (or did not claim) an owner for it.
static int dg_class0(const RtThread *t) {
    if (t->target) return dg_in_host(t->target) ? DG_HOST : DG_GAME;
    for (int i = 0; i < NCORE; i++)
        if (core_allowed(t, i) && g_core_owner[i] && g_core_owner[i]->prio > t->prio) return DG_NOCORE;
    return DG_EQ;
}

// The waiter got a core: split [dg_since, now] by what the owner that released it did after its preempt request.
static void dg_done(RtThread *t) {
    uint64_t now = kern_now_ns(), t0 = t->dg_since, w = now - t0;
    t->dg_since = 0;
    if (!t0) return;
    const struct DgRel *r = &t->dg_rel;
    uint64_t part[DG_N] = {0};
    uint32_t oh = t->target ? t->target->handle : r->h;
    int oprio = t->target ? t->target->prio : r->prio;
    if (r->pre && r->kick) {
        uint64_t k = r->kick > t0 ? (r->kick < now ? r->kick : now) : t0;
        part[t->dg_cls] += k - t0;
        if (r->host) {
            uint64_t he = r->host_end > k && r->host_end < now ? r->host_end : now;
            part[DG_HOST] += he - k;
            part[DG_GAME] += now - he;
        } else
            part[DG_GAME] += now - k;
        oh = r->h;
        oprio = r->prio;
    } else
        part[t->dg_cls] += w;
    int top = 0;
    for (int c = 0; c < DG_N; c++) {
        dg_add(t, c, part[c], oh, oprio);
        if (part[c] > part[top]) top = c;
    }
    if (part[DG_HOST]) {   // by the host function the releasing owner was in (0: not known)
        uint64_t pc = r->pre ? r->hpc : 0;
        for (int i = 0; i < DG_HF; i++)
            if (!g_dgw.hf[i].ns || g_dgw.hf[i].pc == pc) {
                g_dgw.hf[i].pc = pc;
                g_dgw.hf[i].ns += part[DG_HOST];
                break;
            }
    }
    int b = 0;
    while (b < DG_NB - 1 && w >= dg_edge[b]) b++;
    g_dgw.n[top]++;
    g_dgw.hist[top][b]++;
    if ((part[DG_GAME] >= 2000000 || part[DG_HOST] >= 2000000) && g_dg_lines < DG_LONG_LINES) {
        g_dg_lines++;
        char a[128], l[128], hf[128];
        rt_log("core-diag: wait %.2f ms (game %.2f host %.2f): %#x p%d mask %llx; released by %#x p%d%s at %s lr %s; "
               "asked in %s", w / 1e6, part[DG_GAME] / 1e6, part[DG_HOST] / 1e6, t->handle, t->prio,
               (unsigned long long)t->mask, r->h, r->prio, r->pre ? " (preempted)" : "",
               r->pc ? ldr_describe(r->pc, a, sizeof a) : "-", r->lr ? ldr_describe(r->lr, l, sizeof l) : "-",
               r->pre && r->hpc ? ldr_describe(r->hpc, hf, sizeof hf) : "game code");
    }
    t->target = NULL;
    memset(&t->dg_rel, 0, sizeof t->dg_rel);
}

// The SDK's name and thread function of t, from its nn::os ThreadType (TLR+0x1F8): the name pointer at +0x1A0 (what
// the sdk's nn::os::GetThreadNamePointer reads), the function at +0x68, trusted only when the handle field at +0x1B0
// (ipc.c) is t's own, so a layout that differs reads nothing. Returns the function, 0 if unknown; name "?" then. A
// diagnostic: every guest thread enters at the SDK's trampoline, so the kernel's entry point does not tell the threads
// apart (and the game's threads all run through one function of its own).
static uint64_t dg_thread_name(const RtThread *t, char *name, int n) {
    snprintf(name, (size_t)n, "?");
    uint64_t tt = *(const uint64_t *)(t->tlr + 0x1F8);
    if (!tt || tt == (uint64_t)(uintptr_t)(t->tlr + TLR_SIZE) || (tt & 7)) return 0;
    if (*(const uint32_t *)(uintptr_t)(tt + 0x1B0) != t->handle) return 0;
    const char *p = *(const char *const *)(uintptr_t)(tt + 0x1A0);
    if (p) {
        int i = 0;
        for (; i < n - 1 && p[i] >= 0x20 && p[i] < 0x7f; i++) name[i] = p[i];
        name[i] = 0;
    }
    return *(const uint64_t *)(uintptr_t)(tt + 0x68);
}

// The calling guest thread's name ("?" unknown, "" on a host thread): DEBUG-PADCENSUS (frame_start.c).
void kern_self_name(char *name, int n) {
    RtThread *t = tcur_now();
    if (t) dg_thread_name(t, name, n);
    else if (n > 0) name[0] = 0;
}

// Once per long DG_GAME or DG_HOST wait: where the owner's host thread runs (module and offset), its latest SVC and
// its guest lr. Holding G; the owner is resumed before anything that could take a lock it holds.
static void dg_sample(RtThread *t) {
    RtThread *o = t->target;
    if (!o)   // DG_EQ: the worst owner of a core the waiter may run on (its own core's when pinned)
        for (int i = 0; i < NCORE; i++)
            if (core_allowed(t, i) && g_core_owner[i] && (!o || g_core_owner[i]->prio > o->prio)) o = g_core_owner[i];
    uint64_t *cnt = t->dg_cls == DG_EQ ? &g_dg_eq_samples : &g_dg_samples;   // each class its own share of lines
    if (!o || o->cur_core < 0 || !o->hthr || *cnt >= DG_SAMPLES) return;
    uint64_t rip, rsp;
    if (!plat_intr_stop(o->hthr, &rip, &rsp)) return;
    int depth = __atomic_load_n(&o->host_depth, __ATOMIC_RELAXED);
    uint64_t pc = o->cur ? o->cur->pc : 0, glr = o->cur ? o->cur->x[30] : 0;
    plat_intr_resume(o->hthr, 0);
    (*cnt)++;
    char mn[256] = "?";
    uintptr_t m = 0;
    plat_module_of((uintptr_t)rip, mn, sizeof mn, &m);
    char lr[128], in[128], en[128], nm[40];
    uint64_t fn = dg_thread_name(o, nm, sizeof nm);
    rt_log("core-diag: sample owner %#x p%d mask %llx \"%s\" depth %d rip %s+%#llx, in %s, last svc %#x, guest lr %s, "
           "function %s (waiter %#x p%d, %s, %.2f ms)", o->handle, o->prio, (unsigned long long)o->mask, nm, depth, mn,
           (unsigned long long)(rip - m), pc ? ldr_describe(pc, in, sizeof in) : "-", o->dg_svc,
           glr ? ldr_describe(glr, lr, sizeof lr) : "-", fn ? ldr_describe(fn, en, sizeof en) : "-", t->handle, t->prio,
           dg_name[t->dg_cls], (kern_now_ns() - t->dg_since) / 1e6);
}


// DEBUG-SLEEPSITES: REKARINA_SLEEP_SITES=1 counts SleepThread calls by the guest's return address (x30) with the time
// asked and the time taken, and every 600 presents logs the 16 sites with the most sleep time a frame. Which of the
// game's polling loops (the job barriers among them) sleep on the frame's path, for an early wake at their mask words.
#define SLS_N 256
static struct { uint64_t lr, n, ask, took; } g_sls[SLS_N];
static int g_sls_on = -1;
static int sls_on(void) {
    if (g_sls_on < 0) g_sls_on = cfg_get("REKARINA_SLEEP_SITES") && *cfg_get("REKARINA_SLEEP_SITES") == '1';
    return g_sls_on;
}
static void sls_note(uint64_t lr, int64_t ask, uint64_t took) {
    uint32_t h = (uint32_t)((lr >> 2) * 0x9E3779B1u) % SLS_N;
    for (int k = 0; k < SLS_N; k++, h = (h + 1) % SLS_N) {
        uint64_t cur = __atomic_load_n(&g_sls[h].lr, __ATOMIC_RELAXED);
        if (!cur) {
            uint64_t z = 0;
            if (!__atomic_compare_exchange_n(&g_sls[h].lr, &z, lr, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && z != lr) continue;
        } else if (cur != lr) continue;
        __atomic_add_fetch(&g_sls[h].n, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_sls[h].ask, (uint64_t)(ask > 0 ? ask : 0), __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_sls[h].took, took, __ATOMIC_RELAXED);
        return;
    }
}
static void sls_log(uint64_t frame) {
    static uint64_t last_n[SLS_N], last_took[SLS_N], last_ask[SLS_N];
    int idx[SLS_N], m = 0;
    double took[SLS_N];
    for (int i = 0; i < SLS_N; i++) {
        if (!__atomic_load_n(&g_sls[i].lr, __ATOMIC_RELAXED)) { took[i] = 0; continue; }
        took[i] = (double)(__atomic_load_n(&g_sls[i].took, __ATOMIC_RELAXED) - last_took[i]);
        idx[m++] = i;
    }
    for (int a = 0; a < m; a++)   // the 16 largest first (a short selection sort)
        for (int b = a + 1; b < m && a < 16; b++)
            if (took[idx[b]] > took[idx[a]]) { int t = idx[a]; idx[a] = idx[b]; idx[b] = t; }
    char line[2048];
    size_t o = (size_t)snprintf(line, sizeof line, "kernel: frame %llu: sleeps by site, last 600 frames (count/frame, asked us, took ms/frame):",
                                (unsigned long long)frame);
    for (int a = 0; a < m && a < 16 && o < sizeof line; a++) {
        int i = idx[a];
        uint64_t n = __atomic_load_n(&g_sls[i].n, __ATOMIC_RELAXED), ask = __atomic_load_n(&g_sls[i].ask, __ATOMIC_RELAXED);
        uint64_t dn = n - last_n[i], da = ask - last_ask[i];
        o += (size_t)snprintf(line + o, sizeof line - o, " main+%#llx %.1f/%.0f/%.3f", (unsigned long long)(g_sls[i].lr - 0x7000000000ull),
                              dn / 600.0, dn ? da / 1e3 / (double)dn : 0.0, took[i] / 1e6 / 600.0);
    }
    for (int i = 0; i < SLS_N; i++)
        last_n[i] = g_sls[i].n, last_took[i] = g_sls[i].took, last_ask[i] = g_sls[i].ask;
    rt_log("%s", line);
}

// perf_present, every present: a line for a present over 25 ms, the 60-present summary.
void kern_core_diag_frame(uint64_t frame, uint64_t interval_ns) {
    if (sls_on() && frame && frame % 600 == 0) sls_log(frame);
    if (g_ap > 0 && frame && frame % 600 == 0) {   // REKARINA_ASYNC_PREEMPT counters since the start
        lock();
        uint64_t v[8] = {g_ap_sent, g_ap_taken, g_ap_host, g_ap_pc, g_ap_deferred, g_ap_fail, g_ap_spin_ok, g_sync36};
        unlock();
        rt_log("kernel: frame %llu: asynchronous preemption: %llu interrupted, %llu cores given up there; refused: "
               "%llu in a host call, %llu outside game code, %llu preemption disabled, %llu failed; %llu waits ended "
               "in the first spin; SVC 0x36 %llu",
               (unsigned long long)frame, (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2],
               (unsigned long long)v[3], (unsigned long long)v[4], (unsigned long long)v[5], (unsigned long long)v[6],
               (unsigned long long)v[7]);
    }
    if (g_woc > 0 && frame && frame % 600 == 0)   // REKARINA_WAIT_OFF_CORE counters since the start
        rt_log("kernel: frame %llu: %llu host waits without the virtual core (%.1f ms of lock waits), %llu locks taken in "
               "the first spin, %llu waits kept the core after %d rounds", (unsigned long long)frame,
               (unsigned long long)__atomic_load_n(&g_woc_n, __ATOMIC_RELAXED),
               __atomic_load_n(&g_woc_ns, __ATOMIC_RELAXED) / 1e6,
               (unsigned long long)__atomic_load_n(&g_woc_spin, __ATOMIC_RELAXED),
               (unsigned long long)__atomic_load_n(&g_woc_fall, __ATOMIC_RELAXED), OFF_CORE_TRIES);
    if (g_budget < NCORE && frame && frame % 600 == 0) {   // the budget's hand-overs, the last 600 frames
        static uint64_t last[4];
        lock();
        uint64_t v[4] = {g_cw_n, g_y_own, g_y_budget, g_y_young};
        unlock();
        double d[4];
        for (int i = 0; i < 4; i++) d[i] = (double)(v[i] - last[i]) / 600, last[i] = v[i];
        rt_log("kernel: frame %llu: %.1f core waits a frame; yields that handed the core over: %.1f a frame to a waiter for "
               "that core, %.1f to one waiting for the budget; %.1f kept from a budget waiter that had waited under %llu us "
               "(REKARINA_YIELD_BUDGET_US)", (unsigned long long)frame, d[0], d[1], d[2], d[3],
               (unsigned long long)(g_ybudget_ns / 1000));
    }
    if (g_diag <= 0) return;
    DgWindow w;
    uint64_t f[DG_N], fr[DG_N], s36, s36f;
    lock();
    g_render = tcur;
    memcpy(f, g_dgf, sizeof f);
    memcpy(fr, g_dgfr, sizeof fr);
    memset(g_dgf, 0, sizeof g_dgf);
    memset(g_dgfr, 0, sizeof g_dgfr);
    int lng = interval_ns > 25000000ull;
    if (lng) {
        g_dgw.long_frames++;
        if (f[DG_GAME] > 1000000) g_dgw.long_game_frames++;
    }
    int rep = frame && frame % 60 == 0;
    if (rep) {
        w = g_dgw;
        memset(&g_dgw, 0, sizeof g_dgw);
    }
    s36 = g_sync36;
    s36f = g_sync36_flag;
    unlock();
    if (lng)
        rt_log("core-diag: frame %llu: %.1f ms; core wait game %.2f host %.2f eq %.2f nocore %.2f ms; render thread game "
               "%.2f host %.2f eq %.2f nocore %.2f ms",
               (unsigned long long)frame, interval_ns / 1e6, f[0] / 1e6, f[1] / 1e6, f[2] / 1e6, f[3] / 1e6,
               fr[0] / 1e6, fr[1] / 1e6, fr[2] / 1e6, fr[3] / 1e6);
    if (!rep) return;
    char s[1024];
    int o = 0;
    for (int c = 0; c < DG_N; c++) {
        o += snprintf(s + o, sizeof s - o, "%s %.3f ms/frame %llu waits [", dg_name[c], w.ns[c] / 60e6,
                      (unsigned long long)w.n[c]);
        for (int b = 0; b < DG_NB; b++)
            o += snprintf(s + o, sizeof s - o, "%s%llu", b ? " " : "", (unsigned long long)w.hist[c][b]);
        o += snprintf(s + o, sizeof s - o, "]%s", c < DG_N - 1 ? "; " : "");
    }
    rt_log("core-diag: frames %llu-%llu: %s; long frames %llu (game wait > 1 ms in %llu); SVC 0x36 %llu (flag set %llu)",
           (unsigned long long)frame - 59, (unsigned long long)frame, s, (unsigned long long)w.long_frames,
           (unsigned long long)w.long_game_frames, (unsigned long long)s36, (unsigned long long)s36f);
    o = 0;
    for (int k = 0; k < 6; k++) {
        int bi = -1;
        for (int i = 0; i < DG_OWN; i++)
            if (w.own[i].ns && (bi < 0 || w.own[i].ns > w.own[bi].ns)) bi = i;
        if (bi < 0) break;
        o += snprintf(s + o, sizeof s - o, " %#x p%d %s %.3f;", w.own[bi].h, w.own[bi].prio, dg_name[w.own[bi].cls],
                      w.own[bi].ns / 60e6);
        w.own[bi].ns = 0;
    }
    if (o) rt_log("core-diag: owners (ms/frame):%s", s);
    o = 0;
    for (int k = 0; k < 4; k++) {
        int bi = -1;
        for (int i = 0; i < DG_HF; i++)
            if (w.hf[i].ns && (bi < 0 || w.hf[i].ns > w.hf[bi].ns)) bi = i;
        if (bi < 0) break;
        char d[128];
        o += snprintf(s + o, sizeof s - o, " %s %.3f;", w.hf[bi].pc ? ldr_describe(w.hf[bi].pc, d, sizeof d) : "?",
                      w.hf[bi].ns / 60e6);
        w.hf[bi].ns = 0;
    }
    if (o) rt_log("core-diag: host waits by the owner's call (ms/frame):%s", s);
}

static void core_count(void) {
    int n = 0;
    for (int i = 0; i < NCORE; i++) n += g_core_owner[i] != NULL;
    if (n > g_held_max) g_held_max = n;
}

static struct DgRel g_dg_rel;   // REKARINA_CORE_DIAG: the owner core_put is releasing, for core_grant

// A core free for t: its ideal core (or that core's slot) first; -1 when every core it may run on is held.
static int free_core_of(const RtThread *t) {
    int ideal = t->core >= 0 && t->core < NCORE ? g_slot_of[t->core] : -1;
    if (ideal >= 0 && core_allowed(t, ideal) && !g_core_owner[ideal]) return ideal;
    for (int i = 0; i < NCORE; i++)
        if (core_allowed(t, i) && !g_core_owner[i]) return i;
    return -1;
}

// Whether waiter w would run if the holder of core c gave it up: c is a core of its mask, or (budget mode) another
// of its cores is free and only the budget holds it back.
static int waiter_gains(const RtThread *w, int c) {
    return core_allowed(w, c) || (g_budget < NCORE && free_core_of(w) >= 0);
}

static void grant_to(RtThread *b, RtThread **bp, int c);

static void core_grant(int c) {
    RtThread *b = NULL, **bp = NULL;
    int bpri = 0;
    for (RtThread **p = &g_core_wait; *p; p = &(*p)->cnext) {
        if (!core_allowed(*p, c)) continue;
        int pr = prio_of(*p);
        if (!b || pr < bpri || (pr == bpri && (*p)->cseq < b->cseq)) {
            b = *p;
            bp = p;
            bpri = pr;
        }
    }
    if (b) grant_to(b, bp, c);
}

// Budget mode: a core came free, and with it the budget. The best waiter that has a free core of its mask takes one
// (its ideal core first), which need not be the core given up.
static void core_grant_budget(void) {
    if (cores_held() >= g_budget) return;
    RtThread *b = NULL, **bp = NULL;
    int bpri = 0, bc = -1;
    for (RtThread **p = &g_core_wait; *p; p = &(*p)->cnext) {
        int pr = prio_of(*p);
        if (b && (pr > bpri || (pr == bpri && (*p)->cseq > b->cseq))) continue;
        int c = free_core_of(*p);
        if (c < 0) continue;
        b = *p, bp = p, bpri = pr, bc = c;
    }
    if (b) grant_to(b, bp, bc);
}

// Core c was given up: to the waiter it goes to.
static void core_regrant(int c) {
    if (g_budget < NCORE) core_grant_budget();
    else core_grant(c);
}

// The cores a yield could hand to a waiter (0x0B): with every core its own and no budget, the cores of the core
// waiters' masks; otherwise all cores while anyone waits (a budget waiter gains from any core, a folded one from its
// slot's). Changed holding G whenever g_core_wait changes; the yield reads it without G. In the Market a thread of
// the game's at priority 50 waits for core 1 most of the time, so every yield of the job workers on the other
// cores took G (~115,000 times a second, a fifth of them waiting for it) to find nothing to hand over
// (2026-12-03, REKARINA_STALL_WATCH_G).
static uint64_t g_cw_cores;
static void cw_cores_update(void) {
    uint64_t m = 0;
    for (const RtThread *w = g_core_wait; w; w = w->cnext) m |= w->mask;
    if (g_core_wait && (g_budget < NCORE || g_slots != NCORE)) m = ~0ull;
    __atomic_store_n(&g_cw_cores, m, __ATOMIC_RELAXED);
}

static void grant_to(RtThread *b, RtThread **bp, int c) {
    *bp = b->cnext;
    b->cnext = NULL;
    cw_cores_update();
    b->cur_core = c;
    g_core_owner[c] = b;
    core_count();
    if (g_diag > 0) b->dg_rel = g_dg_rel;
    if (rt_trace & RT_TRACE_SCHED) b->grant_at = kern_now_ns();
    kw_signal(b);
}

static void core_put(RtThread *t) {
    if (t->cur_core < 0) return;
    int c = t->cur_core;
    if (t->preempt && t->pre_since) {   // sched trace: time from the preempt request to this release
        uint64_t d = kern_now_ns() - t->pre_since;
        g_pre_n++;
        g_pre_ns += d;
        if (d > g_pre_max) g_pre_max = d;
        t->npre++;
    }
    t->pre_since = 0;
    if (g_diag > 0) {
        g_dg_rel = (struct DgRel){.kick = t->dg_kick, .host_end = t->dg_host_end, .pc = t->dg_pc, .lr = t->dg_lr,
                                  .hpc = t->dg_hpc, .host = t->dg_host_kick, .pre = t->preempt, .prio = t->prio,
                                  .h = t->handle};
        t->dg_kick = t->dg_host_end = t->dg_pc = t->dg_lr = t->dg_hpc = 0;
        t->dg_host_kick = 0;
    }
    t->cur_core = -1;
    t->preempt = 0;
    g_core_owner[c] = NULL;
    core_regrant(c);
}

// Whether a waiter better than t would run if t gave core c up.
static int core_better_waiter(const RtThread *t, int c) {
    int tp = prio_of(t);
    for (const RtThread *w = g_core_wait; w; w = w->cnext)
        if (waiter_gains(w, c) && prio_of(w) < tp) return 1;
    return 0;
}

// ---- host work that keeps its slot (kern_core_away_soft; folded cores, REKARINA_FOLD_SUBMIT_SLOT)
// The presenting thread replays each submission inside QueueSubmitCommands (vk_exec.c): 7-15 ms of host work a frame,
// made without the virtual core, as the console's thread waits in IPC there. With the cores folded onto as many slots
// as the process has processors, that is one busy thread more than processors whenever every slot is held, and the
// host's scheduler takes a processor from the replay or from a slot holder for a time slice (four processors at the
// square: the replay off its processor 1.35 ms a frame against 0.25 with sixteen, 2026-11-19). Kept, the slot stands
// for the replay's processor: a game thread of better priority than the presenting thread takes it at once, without
// the replay's cooperation (it needs no slot for its host work); a worse one waits as for a slot that runs game code.
// Holding G: o's kept slot goes to the best thread that waits for it.
static void soft_drop(RtThread *o) {
    int c = o->cur_core;
    if (c < 0) return;
    o->cur_core = -1;
    o->preempt = 0;
    o->pre_since = 0;
    g_core_owner[c] = NULL;
    core_regrant(c);
}

// Asks holders to give their cores up, one holder per waiter: waiters best first, each claims the worst holder worse
// than itself on a core it may run on that no better waiter claimed (a request already pending is reused). Asking
// every worse holder made several drop their cores for one waiter; the spare cores went to worse waiters, which asked
// again. Budget mode: a waiter that has a free core of its own and waits for the budget claims the worst holder on any
// core, as any core given up frees the budget.
static void core_kick(void) {
    RtThread *w[64];
    int wp[64], op[NCORE], n = 0, claimed = 0;
    for (int i = 0; i < NCORE; i++) op[i] = g_core_owner[i] ? prio_of(g_core_owner[i]) : 0;
    for (RtThread *p = g_core_wait; p && n < 64; p = p->cnext) {
        int i = n++, pp = prio_of(p);
        for (; i > 0 && (wp[i - 1] > pp || (wp[i - 1] == pp && w[i - 1]->cseq > p->cseq)); i--) {
            w[i] = w[i - 1];
            wp[i] = wp[i - 1];
        }
        w[i] = p;
        wp[i] = pp;
    }
    for (int k = 0; k < n && claimed != (1 << NCORE) - 1; k++) {
        if (w[k]->cur_core >= 0) continue;   // granted a slot kept by host work (soft_drop below)
        int v = -1, any = g_budget < NCORE && free_core_of(w[k]) >= 0;
        for (int i = 0; i < NCORE; i++) {
            RtThread *o = g_core_owner[i];
            if ((claimed >> i & 1) || !(any || core_allowed(w[k], i)) || !o || op[i] <= wp[k]) continue;
            RtThread *b = v < 0 ? NULL : g_core_owner[v];
            // a slot kept by host work first: taking it stops no game code
            if (!b || (o->soft && !b->soft) ||
                (o->soft == b->soft && (op[i] > op[v] || (op[i] == op[v] && o->preempt && !b->preempt))))
                v = i;
        }
        if (v < 0) continue;
        claimed |= 1 << v;
        RtThread *o = g_core_owner[v];
        if (o->soft) {   // its owner needs no slot for its host work: the slot goes to the best waiter at once
            soft_drop(o);
            continue;
        }
        w[k]->target = o;
        if (o->preempt) continue;
        if (rt_trace & RT_TRACE_SCHED) {
            o->pre_since = kern_now_ns();
            g_pre_req++;
        }
        if (g_diag > 0) {
            o->dg_kick = kern_now_ns();
            o->dg_host_kick = dg_in_host(o);
            o->dg_host_end = 0;
            o->dg_hpc = o->dg_host_kick && o->cur ? o->cur->pc : 0;   // a racy read of a running thread: a diagnostic
        }
        __atomic_store_n(&o->preempt, 1, __ATOMIC_RELEASE);
    }
}

static void core_take(RtThread *t) {
    if (t->cur_core >= 0) return;
    if (!cores_enabled()) {
        acct(t, S_RUN);
        return;
    }
    if (!(t->mask & ((1u << NCORE) - 1)))
        rt_fatal("kernel: thread %#x core mask %#llx has no application core", t->handle, (unsigned long long)t->mask);
    int ideal = t->core >= 0 && t->core < NCORE ? g_slot_of[t->core] : -1;   // its ideal core, or that core's slot
    int c = ideal >= 0 && core_allowed(t, ideal) && !g_core_owner[ideal] ? ideal : -1;
    for (int i = 0; c < 0 && i < NCORE; i++)
        if (core_allowed(t, i) && !g_core_owner[i]) c = i;
    if (c >= 0 && cores_held() < g_budget) {
        t->cur_core = c;
        g_core_owner[c] = t;
        core_count();
        acct(t, S_RUN);
        return;
    }
    acct(t, S_CORE);
    t->cseq = ++g_wseq;
    if (g_ybudget_ns) t->cw_at = kern_now_ns();
    g_cw_n++;
    t->cnext = g_core_wait;
    g_core_wait = t;
    cw_cores_update();
    t->target = NULL;
    if (g_diag > 0) {
        t->dg_since = kern_now_ns();
        memset(&t->dg_rel, 0, sizeof t->dg_rel);
    }
    core_kick();
    if (g_diag > 0) t->dg_cls = dg_class0(t);
    if (g_ap_int && t->target && t->cur_core < 0) {   // most waits end within microseconds: spin before interrupting
        uint64_t end = kern_now_ns() + g_ap_first_ns;
        unlock();
        while (__atomic_load_n(&t->cur_core, __ATOMIC_RELAXED) < 0 && kern_now_ns() < end)
            for (int i = 0; i < 8 && __atomic_load_n(&t->cur_core, __ATOMIC_RELAXED) < 0; i++) plat_pause();
        lock();
        if (t->cur_core >= 0) g_ap_spin_ok++;
    } else if (t->cur_core < 0 && bspin_ns() && bspin_try(t)) {   // no owner to ask: until one gives its core up
        bspin(t, &t->cur_core, -1, bspin_ns());
    }
    int sampled = 0;
    while (t->cur_core < 0) {
        uint32_t ms = 0;   // 0: until signalled
        if (g_ap_int && ap_try(t) != AP_NONE) ms = 1;   // the owner keeps its core: again in a millisecond
        int sample = g_diag > 0 && !sampled && t->dg_cls != DG_NOCORE;
        if (sample && !ms) ms = 2;
        kwait(t, ms);
        if (sample && t->cur_core < 0 && kern_now_ns() - t->dg_since >= (t->dg_cls == DG_EQ ? 4000000u : 2000000u)) {
            sampled = 1;
            dg_sample(t);
        }
    }
    if (g_diag > 0) dg_done(t);
    if (t->grant_at) {
        uint64_t d = kern_now_ns() - t->grant_at;
        t->lg_ns += d;
        t->lg_n++;
        if (d > t->lg_max) t->lg_max = d;
        t->grant_at = 0;
    }
    t->target = NULL;
    acct(t, S_RUN);
}

// frame_start.c: 1 while the frame start or the pacing log reads the main thread's wait times (kern_self_wait_ns): two
// clock reads per kernel wait or sleep of the main thread, and frame_start_kwait after the address waits and signals of
// the main and the presenting thread; the other threads only compare their id.
int kern_wait_meas;
volatile uint32_t kern_fs_main_tid, kern_fs_present_tid;   // frame_start.c: the main and the presenting thread

static uint32_t block(RtThread *t, int kind, int64_t ns) {
    t->waker = 0;
    if (ns == 0) return block_inner(t, kind, ns);
    uint64_t w0 = kern_wait_meas && t->tid == kern_fs_main_tid ? kern_now_ns() : 0;   // frame_start.c: the main thread only
    core_put(t);
    acct(t, st_of(kind));
    t->nblk++;
    uint32_t r = block_inner(t, kind, ns);
    core_take(t);
    if (w0) {
        t->wt_end = kern_now_ns(), t->wt_ns += t->wt_end - w0;
        // Only the presenting thread's wakes count as the frame's wait for the GPU through it; a host thread's wake
        // (the 60 Hz vsync event, the completion thread's signals) is the game pacing itself, as at the title, where
        // counting them gave holds of up to 17 ms (frame_start.c). REKARINA_FRAME_START_HOSTWAKE=1: they count, as before.
        static int hostwake = -1;
        if (hostwake < 0) hostwake = rt_knob("FRAME_START_HOSTWAKE", "0");
        if (r != R_TIMEOUT && t->woke && ((hostwake && !t->waker) || (t->waker && t->waker_tid == kern_fs_present_tid)))
            t->wt_gpu += t->wt_end - w0, t->wt_gpu_end = t->wt_end;
    }
    return r;
}

uint64_t kern_self_wait_ns(uint64_t *last_end) {
    RtThread *t = tcur_now();
    if (last_end) *last_end = t ? t->wt_end : 0;
    return t ? t->wt_ns : 0;
}
uint64_t kern_self_gpu_wait_ns(uint64_t *last_end) {   // the waits a host thread or the presenting thread ended
    RtThread *t = tcur_now();
    if (last_end) *last_end = t ? t->wt_gpu_end : 0;
    return t ? t->wt_gpu : 0;
}

int kern_core_away(void) {
    RtThread *t = tcur;
    if (!t || t->cur_core < 0 || t->soft) return 0;   // inside soft host work: the slot is already the host work's
    lock();
    core_put(t);
    acct(t, S_HOST);
    if (rt_trace & RT_TRACE_SCHED)   // the caller as an exe RVA (rekarina.map)
        t->wobj = (uintptr_t)__builtin_return_address(0) - plat_exe_base();
    unlock();
    return 1;
}

void kern_core_back(int *away) {
    RtThread *t = tcur;
    if (!*away || !t) return;
    lock();
    if (t->soft) {   // kern_core_away_soft: the slot may still be held
        t->soft = 0;
        if (t->cur_core >= 0) acct(t, S_RUN);
    }
    core_take(t);   // returns at once with the slot held
    unlock();
    *away = 0;
}

// kern_core_away for long host work on the calling thread (the replay inside the submit): with g_soft the thread keeps
// its slot for the work's processor and a better waiter takes it at once (soft_drop); kern_core_back ends either.
int kern_core_away_soft(void) {
    RtThread *t = tcur;
    if (!t || t->cur_core < 0 || t->soft) return 0;
    if (!g_soft) return kern_core_away();
    lock();
    t->soft = 1;
    acct(t, S_HOST);
    if (rt_trace & RT_TRACE_SCHED) t->wobj = (uintptr_t)__builtin_return_address(0) - plat_exe_base();
    if (core_better_waiter(t, t->cur_core)) soft_drop(t);   // a better thread waits already
    else t->preempt = 0, t->pre_since = 0;                    // a request for a waiter that got another slot
    unlock();
    return 1;
}

// A host lock taken without keeping the virtual core through a wait for it (the host waits section above).
int kern_lock_off_core(int (*try_lock)(void *), void (*wait_free)(void *), void *m) {
    if (try_lock(m)) return 1;
    RtThread *t = tcur;
    if (!t || t->cur_core < 0 || !kern_wait_off_core()) return 0;
    uint64_t t0 = kern_now_ns(), end = t0 + OFF_CORE_SPIN_NS;
    do {
        for (int i = 0; i < 16; i++) plat_pause();
        if (try_lock(m)) {
            __atomic_fetch_add(&g_woc_spin, 1, __ATOMIC_RELAXED);
            return 1;
        }
    } while (kern_now_ns() < end);
    for (int k = 0; k < OFF_CORE_TRIES; k++) {
        int away = kern_core_away();
        if (!away) return 0;
        uint64_t w0 = kern_now_ns();
        wait_free(m);
        __atomic_fetch_add(&g_woc_n, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&g_woc_ns, kern_now_ns() - w0, __ATOMIC_RELAXED);
        kern_core_back(&away);
        if (try_lock(m)) return 1;
    }
    __atomic_fetch_add(&g_woc_fall, 1, __ATOMIC_RELAXED);
    return 0;
}

int kern_core_away_counted(void) {
    int away = kern_wait_off_core() ? kern_core_away() : 0;
    if (away) __atomic_fetch_add(&g_woc_n, 1, __ATOMIC_RELAXED);
    return away;
}

// ---- spin waits (recomp/patches.py `spin` lines, found by tools/spin_waits.py)
// Adapted from MacNativeGames games/totk/runtime/threads.c runtime_spin_wait @ a038e6b and nxnative dm/host/hle_thread.c
// dm_spin_wait @ 6d34984 (MIT, Copyright (c) 2026 MacNativeGames contributors, Copyright (c) 2026 seedds).
// A pass of a guest loop that polls memory until another thread changes it. On the Switch it fills only its own core,
// where a better thread pinned there preempts it; here it holds a virtual core and a host core, and pollers that take a
// lock on every pass hand its cache line between their host cores so the thread whose item it is rarely gets it
// (nxnative found this in BotW's job queue). Every pass pauses the host core once. A wait is a run of
// passes through the same loop at most SPIN_GAP_NS apart; once one has lasted REKARINA_SPIN_HANDOFF_US (default 50) and a
// thread waits for a virtual core, each pass gives the core to the waiter, whatever its priority, yields the host CPU
// and takes a core again. Shorter waits keep the core: a lock held for a moment would otherwise make the next pass wait
// for another thread's next SVC (MacNativeGames). REKARINA_SPIN=0 keeps the core always (the gate's own cost only).
#define SPIN_GAP_NS 20000ull
static int g_spin_on = -1;
static uint64_t g_spin_handoff_ns;
static _Thread_local uint64_t sw_head, sw_t0, sw_last;

void rt_spin_gate(Cpu *c, uint64_t head) {
    (void)c;
    plat_pause();
    RtThread *t = tcur;
    if (!t) return;
    if (g_spin_on < 0) {
        const char *e = cfg_get("REKARINA_SPIN_HANDOFF_US");
        g_spin_handoff_ns = (uint64_t)(e && *e ? atoll(e) : 50) * 1000;
        g_spin_on = !(cfg_get("REKARINA_SPIN") && !cfg_bool("REKARINA_SPIN"));
    }
    t->sp_n++;
    t->sp_site = head;
    uint64_t now = kern_now_ns();
    if (head != sw_head || now - sw_last > SPIN_GAP_NS) {   // a new wait
        sw_head = head;
        sw_t0 = now;
    }
    sw_last = now;
    if (!g_spin_on || t->cur_core < 0 || now - sw_t0 < g_spin_handoff_ns ||
        !__atomic_load_n(&g_core_wait, __ATOMIC_RELAXED))   // a racy look: a waiter missed now is seen at the next pass
        return;
    t->sp_ho++;
    int away = kern_core_away();
    plat_yield();
    kern_core_back(&away);
    sw_last = kern_now_ns();
}

// A pending preempt request, at an SVC or an indirect call. The core goes over only if a better thread still waits
// for it, so core_put grants it to a waiter better than t; a stale request (that waiter got another core) is dropped.
void kern_checkpoint(void) {
    RtThread *t = tcur;
    if (!t || !__atomic_load_n(&t->preempt, __ATOMIC_RELAXED)) return;
    lock();
    if (g_diag > 0 && t->cur) {
        t->dg_pc = t->cur->pc;
        t->dg_lr = t->cur->x[30];
    }
    int better = t->cur_core >= 0 && core_better_waiter(t, t->cur_core);
    if (better && ap_disabled(t)) {   // preemption disabled: the switch comes at SVC 0x36
        ap_tlr(t)[1] = 1;
        t->preempt = 0;
        g_ap_deferred++;
    } else if (better) {
        core_put(t);   // clears preempt (after the sched trace reads it)
        core_take(t);
    } else {
        t->preempt = 0;
        t->pre_since = 0;
        t->dg_kick = t->dg_host_end = t->dg_hpc = 0;
        t->dg_host_kick = 0;
        g_pre_stale++;
    }
    unlock();
}

// kern_ap_stub, on the interrupted owner: where to jump back to, then the core given up as at a checkpoint.
uint64_t kern_ap_rip(void) { return tcur->ap_rip; }

void kern_ap_yield(void) {
    RtThread *t = tcur;
    lock();
    t->ap_pending = 0;
    if (t->preempt && t->cur_core >= 0 && !ap_disabled(t) && core_better_waiter(t, t->cur_core)) {
        if (g_diag > 0) {
            t->dg_pc = t->cur->pc;
            t->dg_lr = t->cur->x[30];
        }
        g_ap_taken++;
        core_put(t);
        core_take(t);
    }
    unlock();
}

// SVC 0x36 SynchronizePreemptionState: a preemption deferred by disable_count happens here.
static void ap_sync(RtThread *t) {
    lock();
    if (g_ap > 0 && t->cur_core >= 0 && core_better_waiter(t, t->cur_core)) {
        core_put(t);
        core_take(t);
    }
    unlock();
}

void kern_core_stats(int *held_now, int *held_max) {
    lock();
    int n = 0;
    for (int i = 0; i < NCORE; i++) n += g_core_owner[i] != NULL;
    *held_now = n;
    *held_max = g_held_max;
    unlock();
}

void kern_core_stats_reset(void) {
    lock();
    g_held_max = 0;
    core_count();
    unlock();
}

// REKARINA_TRACE=sched: every 120 presents, the time split of the busiest threads (running, waiting for a core, host
// calls) and of the render thread, the render and the main thread's longest waits by object and by the thread whose
// signal ended them, and the preemption latency.
#define REP_N 8
// At each present (holding G): starts recording at REKARINA_CRIT's first frame, stops and writes the file at its last.
// File: "CRIT", thread count, event count (u32 each); per thread handle, priority, flags (1 main, 2 presents), host
// tid (u32 each); then the CritEv records.
static void crit_frame(RtThread *self, uint64_t frame) {
    static int parsed;
    if (!parsed) {
        parsed = 1;
        const char *e = cfg_get("REKARINA_CRIT");
        unsigned long long lo, hi;
        double wl, wh;
        if (e && e[0] == 'w' && sscanf(e + 1, "%lf-%lf", &wl, &wh) == 2 && wl >= 0 && wl < wh &&
            (g_crit = malloc(CRIT_N * sizeof *g_crit))) {
            g_crit_wlo = (int64_t)(wl * 1e6), g_crit_whi = (int64_t)(wh * 1e6);
            g_crit_lo = g_crit_hi = UINT64_MAX;
            rt_log("crit: recording world seconds %g-%g", wl, wh);
        } else if (e && e[0] == 't' && sscanf(e + 1, "%llu-%llu", &lo, &hi) == 2 && lo < hi &&
                   (g_crit = malloc(CRIT_N * sizeof *g_crit))) {
            g_crit_ticks = 1, g_crit_wlo = (int64_t)lo, g_crit_whi = (int64_t)hi;
            g_crit_lo = g_crit_hi = UINT64_MAX;
            rt_log("crit: recording game ticks %llu-%llu", lo, hi);
        } else if (e && sscanf(e, "%llu-%llu", &lo, &hi) == 2 && lo < hi && (g_crit = malloc(CRIT_N * sizeof *g_crit))) {
            g_crit_lo = lo;
            g_crit_hi = hi;
            rt_log("crit: recording frames %llu-%llu", lo, hi);
        }
    }
    if (g_crit && g_crit_whi && g_crit_hi == UINT64_MAX) {   // world mode: fix the frames as the clock passes lo and hi
        int64_t w = g_crit_ticks ? (int64_t)frame_step_ticks() : frame_step_world_us();
        if (g_crit_lo == UINT64_MAX) {
            if (w < g_crit_wlo) return;
            g_crit_lo = frame;
        }
        if (w > g_crit_whi) g_crit_hi = frame;
    }
    if (!g_crit || frame < g_crit_lo || frame > g_crit_hi) return;
    g_crit_on = 1;
    crit_add(CRIT_FRAME, self ? self->handle : 0, 0, 0, frame, kern_now_ns());
    if (frame < g_crit_hi) return;
    g_crit_on = 0;
    const char *path = cfg_get("REKARINA_CRIT_OUT");
    FILE *f = fopen(path && *path ? path : "crit.bin", "wb");
    if (!f) {
        rt_log("crit: cannot write %s", path && *path ? path : "crit.bin");
        return;
    }
    uint32_t nt = 0;
    for (RtThread *t = g_all; t; t = t->all) nt++;
    fwrite("CRIT", 1, 4, f);
    fwrite(&nt, 4, 1, f);
    fwrite(&g_crit_n, 4, 1, f);
    for (RtThread *t = g_all; t; t = t->all) {
        uint32_t row[4] = {t->handle, (uint32_t)t->prio, (uint32_t)(t->is_main | (t == g_render) << 1), t->tid};
        fwrite(row, 4, 4, f);
    }
    fwrite(g_crit, sizeof *g_crit, g_crit_n, f);
    fclose(f);
    rt_log("crit: %u events, %u threads, frames %llu-%llu%s", g_crit_n, nt, (unsigned long long)g_crit_lo,
           (unsigned long long)g_crit_hi, g_crit_n >= CRIT_N ? " (buffer full: the last frames are incomplete)" : "");
}

void kern_sched_report(uint64_t frame) {
    static uint64_t last;
    typedef struct {
        uint32_t h;
        int prio, render;
        uint64_t mask, entry, ns[S_N], nblk, npre, cpu, lw_ns, lw_n, lw_max, lg_ns, lg_n, lg_max, sl_n, sl_req, sl_act;
        uint64_t sp_n, sp_ho, sp_site;
    } Row;
    Row rows[REP_N + 1];
    WaitRec rw[2][4] = {0};   // the render and the main thread's longest waits
    int nr = 0;
    RtThread *self = tcur;
    lock();
    if (g_render != self) {
        g_render = self;
        memset(g_rw, 0, sizeof g_rw);
    }
    crit_frame(self, frame);
    if (frame % 120) {
        unlock();
        return;
    }
    uint64_t now = kern_now_ns(), span = last ? now - last : 0;
    last = now;
    RtThread *top[REP_N + 1] = {0};
    uint64_t busy[REP_N + 1] = {0}, all_run = 0, all_core = 0;
    for (RtThread *t = g_all; t; t = t->all) {
        acct(t, t->st);   // close the open interval
        uint64_t b = t->st_ns[S_RUN] + t->st_ns[S_CORE] + t->st_ns[S_HOST];
        all_run += t->st_ns[S_RUN];
        all_core += t->st_ns[S_CORE];
        if (t == self) continue;
        for (int i = 0; i < REP_N; i++)
            if (!top[i] || b > busy[i]) {
                memmove(top + i + 1, top + i, (REP_N - 1 - i) * sizeof *top);
                memmove(busy + i + 1, busy + i, (REP_N - 1 - i) * sizeof *busy);
                top[i] = t;
                busy[i] = b;
                break;
            }
    }
    if (self) {   // the render thread first
        memmove(top + 1, top, REP_N * sizeof *top);
        top[0] = self;
    }
    for (int i = 0; i <= REP_N && top[i]; i++) {
        RtThread *t = top[i];
        Row *r = &rows[nr++];
        r->h = t->handle;
        r->prio = t->prio;
        r->render = t == self;
        r->mask = t->mask;
        r->entry = t->entry;
        memcpy(r->ns, t->st_ns, sizeof r->ns);
        r->nblk = t->nblk;
        r->npre = t->npre;
        r->lw_ns = t->lw_ns, r->lw_n = t->lw_n, r->lw_max = t->lw_max;
        r->lg_ns = t->lg_ns, r->lg_n = t->lg_n, r->lg_max = t->lg_max;
        r->sl_n = t->sl_n, r->sl_req = t->sl_req, r->sl_act = t->sl_act;
        r->sp_n = t->sp_n, r->sp_ho = t->sp_ho, r->sp_site = t->sp_site;
        r->cpu = 0;
        uint64_t c = t->tid ? plat_thread_cpu_ns(t->tid) : 0;
        if (c) {
            r->cpu = t->cpu_last ? c - t->cpu_last : 0;
            t->cpu_last = c;
        }
    }
    for (int k = 0; k < 2; k++) {
        const WaitRec *src = k ? g_mw : g_rw;
        for (int i = 0; i < RW_N && src[i].ns; i++)
            for (int j = 0; j < 4; j++)
                if (src[i].ns > rw[k][j].ns) {
                    memmove(rw[k] + j + 1, rw[k] + j, (3 - j) * sizeof **rw);
                    rw[k][j] = src[i];
                    break;
                }
    }
    uint64_t pre_stale = g_pre_stale, pre_req = g_pre_req, pre_n = g_pre_n, pre_ns = g_pre_ns, pre_max = g_pre_max;
    uint64_t sc = g_sync_calls, sb = g_sync_blocks;
    for (RtThread *t = g_all; t; t = t->all) {
        memset(t->st_ns, 0, sizeof t->st_ns);
        t->nblk = t->npre = 0;
        t->lw_ns = t->lw_n = t->lw_max = t->lg_ns = t->lg_n = t->lg_max = t->sl_n = t->sl_req = t->sl_act = 0;
        t->sp_n = t->sp_ho = 0;   // racy against the thread's own increments: a few passes may be lost
    }
    memset(g_rw, 0, sizeof g_rw);
    memset(g_mw, 0, sizeof g_mw);
    g_pre_req = g_pre_n = g_pre_ns = g_pre_max = g_pre_stale = 0;
    g_sync_calls = g_sync_blocks = 0;
    unlock();
    if (!span) return;
    rt_log("sched: frame %llu: %.2f s, cores busy %.2f of %d, core wait %.2f thread-s, preempt req %llu released %llu "
           "avg %.2f ms max %.2f ms, WaitSynchronization %llu calls %llu blocks, stale preempt %llu%s",
           (unsigned long long)frame, span / 1e9, (double)all_run / span, NCORE, all_core / 1e9,
           (unsigned long long)pre_req, (unsigned long long)pre_n, pre_n ? pre_ns / 1e6 / pre_n : 0.0, pre_max / 1e6,
           (unsigned long long)sc, (unsigned long long)sb, (unsigned long long)pre_stale, self ? "" : " (render thread is not a guest thread)");
    for (int i = 0; i < nr; i++) {
        Row *r = &rows[i];
        char d[128], s[256];
        int o = 0;
        for (int k = S_RUN; k < S_N; k++)
            o += snprintf(s + o, sizeof s - o, " %s %.0f%%", s_name[k], 100.0 * r->ns[k] / span);
        ldr_describe(r->entry, d, sizeof d);
        rt_log("sched: %s%#x p%d m%llx%s cpu %.0f%% blocks %llu preempted %llu (%s)", r->render ? "render " : "",
               r->h, r->prio, (unsigned long long)r->mask, s, 100.0 * r->cpu / span, (unsigned long long)r->nblk,
               (unsigned long long)r->npre, r->entry ? d : "main");
        rt_log("sched:   %#x wake to run avg %.1f us max %.0f us (%llu), core grant to run avg %.1f us max %.0f us "
               "(%llu), sleep %llu asked avg %.1f us took avg %.1f us", r->h, r->lw_n ? r->lw_ns / 1e3 / r->lw_n : 0.0,
               r->lw_max / 1e3, (unsigned long long)r->lw_n, r->lg_n ? r->lg_ns / 1e3 / r->lg_n : 0.0, r->lg_max / 1e3,
               (unsigned long long)r->lg_n, (unsigned long long)r->sl_n, r->sl_n ? r->sl_req / 1e3 / r->sl_n : 0.0,
               r->sl_n ? r->sl_act / 1e3 / r->sl_n : 0.0);
        if (r->sp_n) {
            ldr_describe(r->sp_site, d, sizeof d);
            rt_log("sched:   %#x spin wait passes %llu, core handoffs %llu, last at %s", r->h,
                   (unsigned long long)r->sp_n, (unsigned long long)r->sp_ho, d);
        }
    }
    for (int k = 0; k < 2; k++)
        for (int j = 0; j < 4 && rw[k][j].ns; j++) {
            char by[32] = "";
            if (rw[k][j].waker) snprintf(by, sizeof by, ", woken by %#x", rw[k][j].waker);
            rt_log("sched: %s wait %d: %s on %s%#llx%s: %.1f%%", k ? "main" : "render", j + 1, s_name[rw[k][j].st],
                   rw[k][j].st == S_HOST ? "exe+" : "", (unsigned long long)rw[k][j].obj, by, 100.0 * rw[k][j].ns / span);
        }
}

// ---- locks: tag word = owner handle | WAITERS_BIT
static inline uint32_t ld32(uint64_t a) { return __atomic_load_n((uint32_t *)(uintptr_t)a, __ATOMIC_SEQ_CST); }
static inline void st32(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t *)(uintptr_t)a, v, __ATOMIC_SEQ_CST); }
static inline int cas32(uint64_t a, uint32_t *exp, uint32_t v) {
    return __atomic_compare_exchange_n((uint32_t *)(uintptr_t)a, exp, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

// Release the lock at addr: hand it to the best waiter, or clear it.
static void lock_handoff(uint64_t addr) {
    RtThread *w = pick(W_LOCK, addr);
    int more = 0;
    if (!w) {
        st32(addr, 0);
        return;
    }
    for (RtThread *t = g_wait; t; t = t->next)
        if (t != w && t->wkind == W_LOCK && t->waddr == addr) {
            more = 1;
            break;
        }
    st32(addr, w->wtag | (more ? WAITERS_BIT : 0));
    wake(w, 0);
}

// A condvar waiter takes its lock: directly if free (and wakes), else it becomes a lock waiter behind the others.
static void lock_acquire_for(RtThread *t, uint64_t addr, uint32_t tag) {
    uint32_t v = ld32(addr);
    for (;;) {
        if (v == 0) {
            if (cas32(addr, &v, tag)) {
                wake(t, 0);
                return;
            }
            continue;
        }
        if (cas32(addr, &v, v | WAITERS_BIT)) break;
    }
    acct(t, S_LOCK);
    t->wobj = v & ~WAITERS_BIT;
    g_nlockw += t->wkind != W_LOCK;   // a condvar waiter, still on the wait list, becomes a lock waiter
    t->wkind = W_LOCK;
    t->waddr = addr;
    t->wtag = tag;
    t->wseq = ++g_wseq;
}

// ---- threads
static RtThread *thr_new(int prio, int core, uint64_t mask) {
    RtThread *t = calloc(1, sizeof *t);
    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    if (!t || !c) rt_fatal("kernel: thread allocation");
    memset(c, 0, sizeof *c);
    plat_cond_init(&t->cv);
    t->prio = prio;
    t->core = core;
    t->mask = mask;
    t->cur_core = -1;
    // TLR (0x200) and the "current thread object" the SDK reads through TLR+0x1F8, in one guest-visible block.
    t->tlr = mem_kernel_alloc(TLR_SIZE + THREAD_OBJ_SIZE, TLR_SIZE);
    *(uint64_t *)(t->tlr + 0x1F8) = (uint64_t)(uintptr_t)(t->tlr + TLR_SIZE);
    t->tls = mem_kernel_alloc(TLS_SIZE, 16);
    c->tpidrro = (uint64_t)(uintptr_t)t->tlr;
    c->tpidr = (uint64_t)(uintptr_t)t->tls;
    c->excl_addr = ~0ull;
    c->thread = t;
    t->cpu = t->cur = c;
    return t;
}

static void thr_link(RtThread *t) {   // holding G
    t->handle = h_new(O_THREAD, t);
    t->id = g_next_id++;
    // The kernel's second ThreadLocalRegion field the SDK reads: since SDK 22 the thread ID at TLR+0x110 (the one
    // GetThreadId answers; never 0). nn::os 22's internal critical section stores it as a mutex's owner and compares it
    // in IsLockedByCurrentThread; left 0, every unlocked mutex read as the caller's and OoT's first heap lock
    // aborted (pthread_mutex_lock). From seedds/nxnative dm/host/thread.c guest_thread_set_id (MIT). Harmless before
    // SDK 22, which never reads it.
    *(uint32_t *)(t->tlr + 0x110) = (uint32_t)t->id;
    t->all = g_all;
    g_all = t;
    g_created++;
}

static void thr_free(RtThread *t) {   // holding G; t has exited and its handle is closed
    for (RtThread **p = &g_all; *p; p = &(*p)->all)
        if (*p == t) {
            *p = t->all;
            break;
        }
    mem_kernel_free(t->tlr, TLR_SIZE + THREAD_OBJ_SIZE);
    mem_kernel_free(t->tls, TLS_SIZE);
    plat_aligned_free(t->cpu);
    if (!kwake_on()) free(t);   // kept with REKARINA_KWAKE: a wake signalled after the lock may still name it
}

// The end of every guest thread, on its own host context after the unwind: give the core up, signal the thread
// object, free it if its handle is already closed. t is not touched after the unlock.
static void thread_finish(RtThread *t) {
    if (t->base_fiber) plat_fiber_unself();
    t->base_fiber = NULL;
    tcur = NULL;
    lock();
    core_put(t);
    acct(t, S_OFF);
    if (t->hthr) plat_intr_free(t->hthr);   // no waiter interrupts a thread without a core
    t->hthr = NULL;
    t->exited = 1;
    wake_sync_waiters();
    if (t->closed) thr_free(t);
    unlock();
}

// ExitThread: back to the thread start with plat_jmp_go, which unwinds nothing: no SEH unwinding through lifted
// frames. (__builtin_setjmp is not usable: on Win64 LLVM saves the frame address, which is not rbp when the frame
// register is offset, and the landing code then reads its locals through the wrong base.)
static __attribute__((noreturn)) void exit_now(RtThread *t) { plat_jmp_go(&t->exit_jmp); }

// The calling host thread, for ap_try (REKARINA_ASYNC_PREEMPT) and dg_sample (REKARINA_CORE_DIAG).
static PlatIntr *ap_open_self(void) {
    if (!cores_enabled() || (!g_ap_int && g_diag <= 0)) return NULL;
    PlatIntr *h = plat_intr_self();
    if (!h) rt_log("kernel: no interruption handle for this thread: it is not preempted asynchronously");
    return h;
}

static void thread_main(void *p) {
    RtThread *t = p;
    tcur = t;
    t->tid = plat_thread_id();
    rt_cache_cores(0);   // perf.c
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    while (!t->started) kwait(t, 0);
    core_take(t);
    unlock();
    Cpu *c = t->cpu;
    c->sp = t->stack_top & ~15ull;
    if (!plat_jmp_save(&t->exit_jmp)) {
        rt_call(c, t->entry, 1, t->arg);
        char d[128];
        rt_fatal("guest thread %#x: entry %s returned (Horizon threads end with ExitThread)", t->handle,
                 ldr_describe(t->entry, d, sizeof d));
    }
    thread_finish(tcur);
    return;
}

uint64_t kern_threads_created(void) {
    lock();
    uint64_t n = g_created;
    unlock();
    return n;
}

Cpu *kern_cpu(void) { return tcur ? tcur->cur : NULL; }

uint32_t kern_main_thread(Cpu **cpu) {
    if (tcur) {
        if (!tcur->is_main) rt_fatal("kern_main_thread on guest thread %#x, not the main thread", tcur->handle);
        *cpu = tcur->cpu;
        return tcur->handle;
    }
    if (g_main) rt_fatal("kern_main_thread: the main thread already runs on another host thread");
    const RtGuestLayout *L = mem_layout();
    uint64_t stack = L->stack.base + L->stack.size - MAIN_STACK;
    if (!plat_mem_commit(stack, MAIN_STACK))
        rt_fatal("kernel: commit the main thread stack at %#llx failed", (unsigned long long)stack);
    RtThread *t = thr_new(MAIN_PRIO, MAIN_CORE, ALL_CORES);
    t->started = 1;
    t->is_main = 1;
    t->stack_top = stack + MAIN_STACK;
    t->cpu->sp = t->stack_top;
    t->tid = plat_thread_id();
    perf_main_thread();
    rt_cache_cores(0);   // perf.c: on a Ryzen X3D with two CCDs, the game's threads on the CCD with the 3D V-Cache
    PlatIntr *self = ap_open_self();
    lock();
    t->hthr = self;
    thr_link(t);
    g_main = t;
    g_main_stack = stack;
    core_take(t);
    unlock();
    tcur = t;
    *cpu = t->cpu;
    return t->handle;
}

void kern_main_stack(uint64_t *base, uint64_t *size) {
    uint64_t b = __atomic_load_n(&g_main_stack, __ATOMIC_ACQUIRE);
    *base = b;
    *size = b ? MAIN_STACK : 0;
}

// ---- REKARINA_HANG_DUMP=<seconds> (DEBUG-HANGDUMP): when the game presents nothing for that long, the log gets every
// guest thread once: what it waits on and its guest call chain (frame records from its x29, as the fatal report walks
// them). For a game that stops without a crash (a wait nothing will end), where only the call chains name the place.
static int hang_read(uint64_t a, uint64_t *v) { return a && !(a & 7) && plat_mem_read(a, v, 8); }

// DEBUG-HANGRT: an intrusive list as OoT's render target cache keeps them (a sentinel at head; each node's link at
// node + off holds {[0], [8]}, and the cache walks [8] from [head + 8] until it meets the head again): its length, or
// where it loops back without meeting the head, and its first nodes with their busy byte (node + 0x13e).
static void hang_walk(const char *what, uint64_t head, int32_t off) {
    enum { SEEN = 4096 };
    static uint64_t seen[SEEN];
    char ln[1400];
    uint64_t link = 0, v = 0;
    int o = snprintf(ln, sizeof ln, "HANGDUMP   %s head %llx link offset %d:", what, (unsigned long long)head, off);
    if (!hang_read(head + 8, &link)) {
        rt_log("%s unreadable", ln);
        return;
    }
    int n = 0;
    for (; n < SEEN && link && link != head; n++) {
        for (int j = 0; j < n; j++)
            if (seen[j] == link) {
                o += snprintf(ln + o, sizeof ln - (size_t)o, " ... LOOP: step %d is node %llx again (step %d), the head never met", n,
                              (unsigned long long)(link - (uint64_t)(int64_t)off), j);
                rt_log("%s", ln);
                return;
            }
        seen[n] = link;
        if (n < 12 && o < 1250) {
            uint64_t node = link - (uint64_t)(int64_t)off, a = 0;
            uint8_t busy = hang_read((node + 0x13e) & ~7ull, &v) ? (uint8_t)(v >> (((node + 0x13e) & 7) * 8)) : 0xff;
            hang_read(link, &a);
            o += snprintf(ln + o, sizeof ln - (size_t)o, " [%llx [0]%llx busy %u]", (unsigned long long)node,
                          (unsigned long long)a, busy);
        }
        if (!hang_read(link + 8, &link)) break;
    }
    o += snprintf(ln + o, sizeof ln - (size_t)o, " ... %d nodes, %s", n, link == head ? "back at the head" : link ? "cut off" : "a null link");
    rt_log("%s", ln);
}

static void hang_dump(void) {
    static const char *const wname[] = {"none", "lock", "condvar", "address", "sync"};
    char d[160];
    lock();
    int n = 0;
    for (RtThread *t = g_all; t && n < 256; t = t->all, n++) {
        Cpu *c = t->cur ? t->cur : t->cpu;
        rt_log("HANGDUMP thread %#x id %llu prio %d%s: %s, wait %s on %#llx (address %#llx), last svc %#x, lr %s",
               t->handle, (unsigned long long)t->id, t->prio, t->is_main ? " (main)" : "", s_name[t->st < S_N ? t->st : 0],
               (unsigned)t->wkind < 5 ? wname[t->wkind] : "?", (unsigned long long)t->wobj, (unsigned long long)t->waddr,
               t->dg_svc, c ? ldr_describe(c->x[30], d, sizeof d) : "-");
        uint64_t fp = c ? c->x[29] : 0, next, lr;
        for (int k = 0; k < 16 && hang_read(fp, &next) && hang_read(fp + 8, &lr); k++) {
            rt_log("HANGDUMP   frame %2d: %s", k, ldr_describe(lr, d, sizeof d));
            if (next <= fp || next - fp > (64u << 20)) break;
            fp = next;
        }
        if (c && t->wkind == 0) {   // DEBUG-HANGREGS: a thread that waits on nothing runs: its registers
            char ln[1200];
            int o = snprintf(ln, sizeof ln, "HANGDUMP   regs:");
            for (int r = 0; r < 31 && o < 1150; r++) o += snprintf(ln + o, sizeof ln - (size_t)o, " x%d=%llx", r, (unsigned long long)c->x[r]);
            rt_log("%s sp=%llx", ln, (unsigned long long)c->sp);
            if (t->hthr) {   // DEBUG-HANGRIP: where its host thread runs (hang_dump's own address for the map)
                o = snprintf(ln, sizeof ln, "HANGDUMP   host rip (hang_dump at %llx):", (unsigned long long)(uintptr_t)&hang_dump);
                for (int s = 0; s < 24 && o < 1150; s++) {
                    uint64_t rip = 0, rsp = 0;
                    if (plat_intr_stop(t->hthr, &rip, &rsp)) {
                        plat_intr_resume(t->hthr, 0);
                        o += snprintf(ln + o, sizeof ln - (size_t)o, " %llx", (unsigned long long)rip);
                    }
                    plat_sleep_ns(2000000ull);
                }
                rt_log("%s", ln);
            }
            const RtLoaded *m = ldr_module(0);
            if (m && c->x[30] == m->base + 0x40308) {
                // DEBUG-HANGRT: OoT's render target cache (main+0x3ed00) walking one bucket after the lock at +0x40304:
                // the bucket's head = x1 + (byte)[[sp+0x28] + 0x15c] * 0x18, the link offset (int32)[head + 0x14], the node in
                // x21, its next link at node + offset + 8; the walk ends at the head. The walk as it stands:
                uint64_t v = 0, first = 0, node = c->x[21], head = 0;
                int32_t off = 0;
                uint32_t idx = 0;
                if (hang_read(c->sp + 0x28, &first) && hang_read((first + 0x15c) & ~7ull, &v)) {
                    idx = (uint8_t)(v >> (((first + 0x15c) & 7) * 8));   // the low byte of the request's hash
                    head = c->x[1] + (uint64_t)idx * 0x18;
                    if (hang_read((head + 0x14) & ~7ull, &v)) off = (int32_t)(v >> (((head + 0x14) & 7) * 8));
                }
                o = snprintf(ln, sizeof ln, "HANGDUMP   target cache %llx bucket %u head %llx link offset %d, from node %llx:",
                             (unsigned long long)c->x[19], idx, (unsigned long long)head, off, (unsigned long long)node);
                for (int k = 0; k < 24 && node && o < 1100; k++) {
                    uint64_t prev = 0, nx = 0;
                    hang_read(node + (uint64_t)(int64_t)off, &prev), hang_read(node + (uint64_t)(int64_t)off + 8, &nx);
                    o += snprintf(ln + o, sizeof ln - (size_t)o, " [%llx p%llx n%llx]", (unsigned long long)node,
                                  (unsigned long long)prev, (unsigned long long)nx);
                    if (nx == head) break;
                    node = nx ? nx - (uint64_t)(int64_t)off : 0;
                }
                rt_log("%s", ln);
                if (head) hang_walk("that bucket", head, off);
                uint64_t fo = 0;
                if (hang_read((c->x[19] + 0x29e4) & ~7ull, &fo))
                    hang_walk("free list", c->x[19] + 0x29d0, (int32_t)(fo >> (((c->x[19] + 0x29e4) & 7) * 8)));
            }
        }
    }
    unlock();
}

// DEBUG-RTHEAP: REKARINA_RTHEAP_LOG=1 (with REKARINA_HANG_DUMP): OoT's render target cache (the pointer at main+0x4e81b80,
// made by main+0xc2a1c0) and the allocator its placement uses (cache + 0xf38): their words, logged each half second
// they change.
static void rtheap_log(void) {
    static int on = -1;
    static uint64_t last[40];
    if (on < 0) on = cfg_env("REKARINA_RTHEAP_LOG") != NULL;
    const RtLoaded *m = on ? ldr_module(0) : NULL;
    uint64_t cache = 0, heap = 0, w[40] = {0};
    if (!m || !hang_read(m->base + 0x4e81b80, &cache) || !cache) return;
    heap = cache + 0xf38;   // the allocator the placement uses (x25 at main+0x3fbcc)
    for (int i = 0; i < 28; i++) hang_read(heap + 8 * (uint64_t)i, &w[i]);
    for (int i = 0; i < 12; i++) hang_read(cache + 0x2a28 + 8 * (uint64_t)i, &w[28 + i]);
    {   // the frame stamp the cache gives a target it hands out (main+0x402a0: [[main+0x4c86db8]] + 0xc), in place of h0
        uint64_t p = 0, q = 0, v = 0;
        if (hang_read(m->base + 0x4c86db8, &p) && p && hang_read(p, &q) && q && hang_read((q + 0xc) & ~7ull, &v))
            w[0] = (uint32_t)(v >> (((q + 0xc) & 7) * 8));
    }
    static uint64_t next_w;
    if (!memcmp(w, last, sizeof w) || plat_now_ns() < next_w) return;
    next_w = plat_now_ns() + 500000000ull;
    memcpy(last, w, sizeof w);
    char ln[1400];
    int o = snprintf(ln, sizeof ln, "RTHEAP frame %llu cache %llx heap %llx:", (unsigned long long)gfx_counters.frames,
                     (unsigned long long)cache, (unsigned long long)heap);
    for (int i = 0; i < 40 && o < 1350; i++)
        o += snprintf(ln + o, sizeof ln - (size_t)o, " %s%x=%llx", i < 28 ? "h" : "c", i < 28 ? i * 8 : 0x2a28 + (i - 28) * 8,
                      (unsigned long long)w[i]);
    rt_log("%s", ln);
}

// DEBUG-RINGLOG: REKARINA_RING_LOG=1 (with REKARINA_HANG_DUMP): OoT's record ring (svc.c Break: [[main+0x4c7e180]],
// capacity +0x630, word +0x640), sampled every 50 ms: once a second the highest next record and the generations seen to
// change (the consumer's swaps).
static void ring_log(void) {
    static int on = -1;
    static uint32_t last_w, hi, gens;
    static uint64_t next_ns;
    if (on < 0) on = cfg_env("REKARINA_RING_LOG") != NULL;
    const RtLoaded *m = on ? ldr_module(0) : NULL;
    uint64_t p = 0, o = 0, cw = 0, ww = 0;
    if (!m || !hang_read(m->base + 0x4c7e180, &p) || !p || !hang_read(p, &o) || !o || !hang_read(o + 0x630, &cw) ||
        !hang_read(o + 0x640, &ww))
        return;
    uint32_t w = (uint32_t)ww, idx = w & 0xfffff;
    if (idx > hi) hi = idx;
    if ((w >> 28) != (last_w >> 28)) gens++;
    last_w = w;
    uint64_t now = plat_now_ns();
    if (now < next_ns) return;
    next_ns = now + 1000000000ull;
    rt_log("RINGLOG frame %llu: ring %llx capacity %u: next record at most %u, generation changes %u; now next %u "
           "generation %u", (unsigned long long)gfx_counters.frames, (unsigned long long)o, (uint32_t)cw, hi, gens, idx,
           w >> 28);
    hi = gens = 0;
}

static void hang_watch(void *arg) {
    double limit = *(double *)arg;
    uint64_t seen = ~0ull, since = plat_now_ns();
    for (;;) {
        for (int k = 0; k < 10; k++) plat_sleep_ns(50000000ull), rtheap_log(), ring_log();
        uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), now = plat_now_ns();
        if (f != seen) { seen = f, since = now; continue; }
        if (f && (now - since) / 1e9 >= limit) {
            rt_log("HANGDUMP no present for %.1f s after present %llu: the guest threads", (now - since) / 1e9,
                   (unsigned long long)f);
            hang_dump();
            since = now + 3600ull * 1000000000ull;   // once an hour at most
        }
    }
}

// DEBUG-STALLWATCH: REKARINA_STALL_WATCH=<ms> (test runs): two time-critical threads wake every 2 ms and log each wake
// that came <ms> or more late, with the process time and the present count. "p" touches nothing; "m" first-writes one
// new page of its own each wake (a demand-zero fault, which takes the process's working set lock). A stall of the whole
// process shows on both, one of the memory manager on "m" alone, and one of the profiler's own sampling on neither.
// The Market's late game frame about once every 1.03 s showed in the profiler as its sampler stopped 9-13 ms whatever
// thread it sampled (2026-12-03).
static void stall_watch(void *arg) {
    int touch = (int)(intptr_t)arg;
    plat_thread_priority(PLAT_PRIO_TIME_CRITICAL);
    double lim = atof(cfg_get("REKARINA_STALL_WATCH")) * 1e6;
    uint8_t *mem = touch ? plat_mem_alloc(512ull << 20) : NULL;
    uint64_t pg = 0, prev = plat_process_uptime_ns();
    int logged = 0, clogged = 0, ncpu = 0;
    // "p" also measures the machine every wake: the share of all processors busy and the share this process used, a
    // line for each 2 ms with 90 % or more busy (a full machine leaves the game's normal-priority threads waiting for
    // a processor, which a time-critical thread does not see as lateness)
    uint64_t pi = 0, pp = 0, pt = 0;
    if (!touch) plat_cpu_cycles(&pi, &pp, &pt, &ncpu);
    // REKARINA_STALL_WATCH_FRAMES=1: a line per present with the processor time this process and the other programs
    // used since the previous one (2 ms resolution): a late game frame with the usual work in it took the same time of
    // ours and waited, one with more work took more
    int per_frame = !touch && rt_knob("STALL_WATCH_FRAMES", "0");
    uint64_t f_last = 0, f_ours = 0, f_busy = 0, f_t0 = prev, t_first = prev, c_first = pt;
    for (;;) {
        plat_sleep_ns(2000000ull);
        if (mem) mem[(pg++ % (128ull << 10)) << 12] = 1;
        uint64_t now = plat_process_uptime_ns();
        double late = (double)(now - prev) - 2e6;
        prev = now;
        uint64_t ci, cp, ct;
        if (!touch && ncpu && plat_cpu_cycles(&ci, &cp, &ct, &ncpu) && ct > pt) {
            double all = (double)(ct - pt) * ncpu, busy = 1.0 - (double)(ci - pi) / all, ours = (double)(cp - pp) / all;
            if (busy >= 0.9 && clogged < 3000) {
                clogged++;
                rt_log("STALLWATCH cpu: busy %.0f %%, ours %.0f %% at %.1f ms, present %llu", busy * 100, ours * 100,
                       now / 1e6, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
            }
            if (per_frame) {
                f_ours += cp - pp;
                f_busy += (ct - pt) * (uint64_t)ncpu - (ci - pi);
                uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
                if (f != f_last && now > t_first) {
                    double per_ms = (double)(ct - c_first) / ((now - t_first) / 1e6);   // counter ticks a millisecond
                    if (f_last)
                        rt_log("STALLWATCH frame %llu: ours %.2f ms, others %.2f ms of processor in %.1f ms",
                               (unsigned long long)f_last, f_ours / per_ms, (f_busy > f_ours ? f_busy - f_ours : 0) / per_ms,
                               (now - f_t0) / 1e6);
                    f_last = f, f_ours = f_busy = 0, f_t0 = now;
                }
            }
            pi = ci, pp = cp, pt = ct;
        }
        if (late >= lim && logged < 600) {
            logged++;
            rt_log("STALLWATCH %s: %.1f ms late at %.1f ms, present %llu", touch ? "m" : "p", late / 1e6, now / 1e6,
                   (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
        }
    }
}

// DEBUG-CPUWATCH: REKARINA_STALL_WATCH_CPUS=<ms> (test runs): a time-critical thread pinned to each logical processor
// wakes every millisecond and logs each wake that came <ms> or more late, and one unpinned thread logs each 2 ms in
// which a processor spent a millisecond or more in DPCs and interrupts. The Market's late game frame, about once every
// 1.03 s, holds one job worker 7-12 ms on the critical path in whatever state it is in: running, woken but not yet
// running, or waiting for a virtual core (tools/crit_path.py over REKARINA_CRIT, 2026-12-03), as if the processor it
// was on stopped. A lateness on one pinned thread alone, at that period, is a processor taken from every thread
// there; the DPC line says whether a driver took it.
static void cpu_watch(void *arg) {
    int cpu = (int)(intptr_t)arg;
    plat_thread_priority(PLAT_PRIO_TIME_CRITICAL);
    double lim = atof(cfg_get("REKARINA_STALL_WATCH_CPUS")) * 1e6;
    if (cpu >= 0) {
        if (!plat_thread_affinity(NULL, 1ull << cpu)) return;
        uint64_t prev = plat_now_ns();
        int logged = 0;
        for (;;) {
            plat_wait_ns(1000000ull);
            uint64_t now = plat_now_ns();
            double late = (double)(now - prev) - 1e6;
            prev = now;
            if (late >= lim && logged < 2000) {
                logged++;
                rt_log("STALLWATCH cpu %d: %.1f ms late at %.1f ms, present %llu", cpu, late / 1e6,
                       plat_process_uptime_ns() / 1e6, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
            }
        }
    }
    enum { M = 64 };
    uint64_t d0[M], i0[M], d1[M], i1[M];
    int n = plat_cpu_dpc(d0, i0, M), logged = 0;
    if (!n) return;
    uint64_t prev = plat_now_ns();
    for (;;) {
        plat_wait_ns(2000000ull);
        uint64_t now = plat_now_ns();
        if (plat_cpu_dpc(d1, i1, M) != n) continue;
        for (int i = 0; i < n; i++) {
            uint64_t dd = d1[i] - d0[i], di = i1[i] - i0[i];
            if (dd + di >= 1000000ull && logged < 4000) {
                logged++;
                rt_log("STALLWATCH dpc cpu %d: %.1f ms in DPCs, %.1f ms in interrupts in %.1f ms at %.1f ms, present %llu",
                       i, dd / 1e6, di / 1e6, (now - prev) / 1e6, plat_process_uptime_ns() / 1e6,
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
            }
        }
        memcpy(d0, d1, sizeof d0), memcpy(i0, i1, sizeof i0);
        prev = now;
    }
}

uint64_t rt_present_count(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

// DEBUG-STALLWATCH: REKARINA_STALL_WATCH_CENSUS=<present>: at that present and every 2000 after, every guest thread
// with its host thread id, handle, priority, core mask, name, entry and processor time so far: the host-side profile
// of a run names the guest threads by host id.
static void stall_census(void *arg) {
    (void)arg;
    const char *e = cfg_get("REKARINA_STALL_WATCH_CENSUS");
    uint64_t at = e ? strtoull(e, NULL, 10) : 0;
    while (at) {
        while (__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) < at) plat_sleep_ms(100);
        enum { N = 256 };
        struct { uint32_t tid, h; int prio; uint64_t mask, fn; char nm[40]; } v[N];
        int n = 0;
        lock();
        for (RtThread *t = g_all; t && n < N; t = t->all, n++) {
            v[n].tid = t->tid, v[n].h = t->handle, v[n].prio = t->prio, v[n].mask = t->mask;
            v[n].fn = dg_thread_name(t, v[n].nm, sizeof v[n].nm);
        }
        unlock();
        for (int i = 0; i < n; i++) {
            char en[128];
            rt_log("STALLWATCH census at present %llu: tid %u handle %#x p%d mask %llx \"%s\" fn %s cpu %.0f ms",
                   (unsigned long long)at, v[i].tid, v[i].h, v[i].prio, (unsigned long long)v[i].mask, v[i].nm,
                   v[i].fn ? ldr_describe(v[i].fn, en, sizeof en) : "-", plat_thread_cpu_ns(v[i].tid) / 1e6);
        }
        at += 2000;
    }
}

// DEBUG-GWATCH (lock): once a second, G's counters since the previous line.
static void g_watch_main(void *arg) {
    (void)arg;
    uint64_t t0 = plat_now_ns();
    for (;;) {
        plat_sleep_ms(1000);
        lock();
        uint64_t n = g_n, w = g_waited, wn = g_wait_ns, h = g_hold_ns, s = g_sleeps;
        g_n = g_waited = g_wait_ns = g_hold_ns = g_sleeps = 0;
        unlock();
        uint64_t now = plat_now_ns();
        rt_log("STALLWATCH G: %llu acquisitions, %llu waited %.2f ms in all, held %.1f ms, %llu sleeps in %.0f ms, "
               "present %llu", (unsigned long long)n, (unsigned long long)w, wn / 1e6, h / 1e6, (unsigned long long)s,
               (now - t0) / 1e6, (unsigned long long)rt_present_count());
        uint64_t in_svc = 0;
        for (int i = 0; i < 128; i++) {
            uint64_t sn = __atomic_exchange_n(&svc_st[i].n, 0, __ATOMIC_RELAXED);
            uint64_t sns = __atomic_exchange_n(&svc_st[i].ns, 0, __ATOMIC_RELAXED);
            uint64_t sgn = __atomic_exchange_n(&svc_st[i].gn, 0, __ATOMIC_RELAXED);
            uint64_t sgw = __atomic_exchange_n(&svc_st[i].gw, 0, __ATOMIC_RELAXED);
            in_svc += sgn;
            if (sn >= 200)
                rt_log("STALLWATCH G svc %#x: %llu calls, %.1f ms in them, G taken %llu, waited %llu", i,
                       (unsigned long long)sn, sns / 1e6, (unsigned long long)sgn, (unsigned long long)sgw);
        }
        rt_log("STALLWATCH G: %llu of the acquisitions inside SVCs", (unsigned long long)in_svc);
        t0 = now;
    }
}

static void stall_watch_start(void) {
    if (cfg_get("REKARINA_STALL_WATCH_CENSUS")) plat_thread_spawn(stall_census, NULL, "stall census", 0);
    {   // DEBUG-CPUWATCH
        const char *c = cfg_get("REKARINA_STALL_WATCH_CPUS");
        if (c && atof(c) > 0) {
            uint32_t n = plat_cpu_count();
            if (n > 64) n = 64;
            for (uint32_t i = 0; i < n; i++) plat_thread_spawn(cpu_watch, (void *)(intptr_t)i, "cpu watch", 0);
            plat_thread_spawn(cpu_watch, (void *)(intptr_t)-1, "dpc watch", 0);
            rt_log("kernel: cpu watch on %u processors: wakes %s ms or more late, 1 ms of DPCs and interrupts in 2 ms", n, c);
        }
    }
    if (rt_knob("STALL_WATCH_G", "0")) {
        g_t_acq = plat_now_ns();
        g_watch = 1;
        plat_thread_spawn(g_watch_main, NULL, "g watch", 0);
    }
    {   // DEBUG-SLOWCALL (ftrace.h)
        const char *s = cfg_get("REKARINA_SLOWCALL_US");
        if (s && atoll(s) > 0) {
            slowcall_ns = atoll(s) * 1000;
            rt_log("kernel: slow calls of %s us or more are logged", s);
        }
    }
    const char *e = cfg_get("REKARINA_STALL_WATCH");
    if (!e || atof(e) <= 0) return;
    plat_thread_spawn(stall_watch, (void *)(intptr_t)0, "stall watch p", 0);
    plat_thread_spawn(stall_watch, (void *)(intptr_t)1, "stall watch m", 0);
    rt_log("kernel: stall watch: wakes %s ms or more late are logged", e);
}

static void hang_watch_start(void) {
    stall_watch_start();
    static double limit;
    const char *e = cfg_get("REKARINA_HANG_DUMP");
    if (!e || !(limit = atof(e)) || limit <= 0) return;
    if (plat_thread_spawn(hang_watch, &limit, "hang watch", 0)) rt_log("kernel: hang dump after %.1f s without a present", limit);
}

static void guest_main(void *p) {
    void (*fn)(Cpu *) = (void (*)(Cpu *))p;
    Cpu *c;
    hang_watch_start();
    kern_main_thread(&c);
    if (!plat_jmp_save(&tcur->exit_jmp)) fn(c);
    thread_finish(tcur);
    return;
}

void kern_run_on_guest_main(void (*fn)(Cpu *c)) {
    PlatThread *h = plat_thread_new_ex(guest_main, (void *)fn, "guest main", HOST_STACK);
    if (!h) rt_fatal("kernel: cannot start the guest main thread");
    plat_thread_join(h);
}

// The OS timer ends a wait late by up to PLAT_WAIT_LATE_NS (Windows' high-resolution waitable timer: 0.3-0.5 ms; the
// SDK's 20 us polling sleeps, main thread and job workers, about 1.5 per frame each, took 460-515 us). Sleeps up to
// twice that spin on the clock instead (1 ms on Windows, 120 us on Linux); the virtual core is already given up.
#define SLEEP_SPIN_NS (2 * PLAT_WAIT_LATE_NS)
// REKARINA_SLEEP_SPIN (read once): pause spins on pauses; yield gives the processor to another ready thread at every
// pass (plat_yield) and comes back at once when none is ready. Unset: yield with at most 12 usable logical processors,
// pause above. Where the game's job workers, its render threads and the replay outnumber the hardware threads (four
// cores, the Steam Deck's eight threads), a spinning worker takes time from the threads with work. Measured 2026-11-28
// (scratch\n28\ys.sh, two runs each, the tour's field and Market): eight logical processors at 720p Market 96.0 / 98.3
// against 95.1 fps (1 % low 66.6 / 71.0 against 64.9), field the same; four at 1080p field 80.9 / 80.7 against 77.8 /
// 81.7 with fewer frames over 25 ms; sixteen at 1440p Market 101.5 / 102.5 against 103.5 / 106.0 and a worse 1 % low,
// hence pause there. Twelve (six cores with both threads, the CPUs of most players with slow busy places), measured
// 2026-12-04 (scratch\n38\afs.sh, ABBA under an affinity mask, the Market's camera turn at 1440p): yield 84.9 / 84.0 fps
// (1 % low 58.0 / 58.0) against pause 81.6 / 80.7 (56.3 / 54.8), so the line moved from 8 to 12.
static int sleep_yield = -1;
static int sleep_yield_on(void) {
    if (sleep_yield < 0) {
        const char *e = cfg_get("REKARINA_SLEEP_SPIN");
        int cpus = (int)plat_cpu_usable();
        sleep_yield = e && *e ? !strcmp(e, "yield") : cpus <= 12;
        rt_log("kernel: short sleeps %s while they wait (%d logical processors; REKARINA_SLEEP_SPIN=pause|yield)",
               sleep_yield ? "yield the processor" : "spin on pauses", cpus);
    }
    return sleep_yield;
}
int kern_sleep_yields(void) { return sleep_yield_on(); }
// REKARINA_GUEST_YIELD (read once): what the game's YieldThread does when no thread waits for its virtual core. os:
// it gives the processor up too (plat_yield, SwitchToThread); core: the virtual core is all the game's yield asks for,
// so the call returns. The game yields after every job and actor callback (~1,700 times a frame); the Longshot project
// measured, on four cores in the Market, its job threads spending about half their CPU time inside SwitchToThread,
// handing the processor over and taking it back. Unset: core from 12 usable logical processors, os below. Measured on
// the dev PC in the Market, 120 s runs, pairs in ABBA order (scratch/n39/bw2.sh, gy2.sh): 12 LP core 1 % low 75.5 and
// 76.9 vs os 72.7 and 71.4, the mean the same; 4 LP os 1 % low 48.8 vs core 46.8, and core had 2 to 7 frames over
// 25 ms where os had none (with four processors the threads the game hands work to need the yielded processor);
// 16 LP equal within noise.
static int guest_yield_os = -1;
static int guest_yield_os_on(void) {
    if (guest_yield_os < 0) {
        const char *e = cfg_get("REKARINA_GUEST_YIELD");
        int cpus = (int)plat_cpu_usable();
        guest_yield_os = e && *e ? strcmp(e, "core") != 0 : cpus < 12;
        rt_log("kernel: the game's yields %s (%d usable logical processors; REKARINA_GUEST_YIELD=os|core)",
               guest_yield_os ? "give the processor up too" : "give up the virtual core only", cpus);
    }
    return guest_yield_os;
}

static void sleep_ns(RtThread *t, int64_t ns) {
    (void)t;
    if (ns <= SLEEP_SPIN_NS) {
        sleep_yield_on();
        // The clock is read once per eight pauses. Read at every pass, it was a tenth of the running time of OoT's
        // threads (RtlQueryPerformanceCounter, 2026-11-11): its job workers poll for work with 20 us sleeps, some
        // 35 a frame each, and a pause leaves the core's other hardware thread more than a clock read does.
        uint64_t end = kern_now_ns() + (uint64_t)ns;
        if (sleep_yield)
            while (kern_now_ns() < end) plat_yield();
        else
            while (kern_now_ns() < end)
                for (int i = 0; i < 8; i++) plat_pause();
        return;
    }
    plat_wait_ns((uint64_t)ns);
}

// Folded cores (g_fold_sleep): a sleep short enough to spin (SLEEP_SPIN_NS) spins holding its slot while no thread
// waits for one, so a sleeper is never one busy thread more than the processors the slots stand for (above, the slot
// is given up first and the spin is extra). Once a thread waits, the slot goes to it and the rest of the sleep yields
// the processor at every pass. Called and returns with the slot held, G not held.
static void sleep_short(RtThread *t, int64_t ns) {
    lock();
    acct(t, S_SLEEP);
    t->wobj = (uint64_t)ns;
    t->nblk++;
    unlock();
    uint64_t t0 = kern_now_ns(), end = t0 + (uint64_t)ns, now = t0;
    int gave = 0;
    while (now < end) {
        if (!gave && __atomic_load_n(&g_core_wait, __ATOMIC_RELAXED)) {   // a racy look, as in rt_spin_gate
            lock();
            core_put(t);
            unlock();
            gave = 1;
        }
        if (gave || sleep_yield_on()) plat_yield();   // REKARINA_SLEEP_SPIN=yield (sleep_ns): the host threads get the processor
        else for (int i = 0; i < 8; i++) plat_pause();
        now = kern_now_ns();
    }
    lock();
    t->sl_n++;
    t->sl_req += (uint64_t)ns;
    t->sl_act += now - t0;
    if (gave) core_take(t);
    else acct(t, S_RUN);
    unlock();
}

// The barrier wait's sleep (host.h): as SleepThread's long path, the virtual core given up for the wait and taken
// again after it, so the thread whose OR ends the wait can run on it.
int kern_wait_word(uint32_t *w, uint32_t expect, uint64_t timeout_ns, uint64_t ask_ns) {
    RtThread *t = cur(0x0B);
    lock();
    core_put(t);
    acct(t, S_SLEEP);
    t->wobj = ask_ns;
    t->nblk++;
    unlock();
    uint64_t t0 = kern_now_ns();
    int ok = plat_addr_wait(w, expect, timeout_ns);
    uint64_t took = kern_now_ns() - t0;
    lock();
    t->sl_n++;
    t->sl_req += ask_ns;
    t->sl_act += took;
    core_take(t);
    unlock();
    if (kern_wait_meas && t->tid == kern_fs_main_tid) t->wt_end = kern_now_ns(), t->wt_ns += t->wt_end - t0;
    return ok;
}

// ---- synchronization objects
static int sig_obj(uint32_t h, int *bad) {   // 1 = signaled (holding G)
    unsigned i = h - 0x1000;
    if (h == H_CUR_THREAD) return 0;
    if (i == 0 || i >= MAX_H) {
        *bad = 1;
        return 0;
    }
    switch (g_h[i].type) {
    case O_THREAD: return ((RtThread *)g_h[i].obj)->exited;
    case O_EVENT_R: return ((Event *)g_h[i].obj)->signaled;
    default: *bad = 1; return 0;
    }
}

int kern_thread_state(uint32_t h) {
    lock();
    RtThread *t = h_peek(h, O_THREAD);
    int r = !t ? -1 : t->exited ? KERN_THREAD_EXITED : t->wkind;
    unlock();
    return r;
}

// The addresses (SignalToAddress) and condition variable keys (SignalProcessWideKey) a thread signalled lately: its
// last 32 distinct words, kept on the thread itself and written only by it (a reader holding G may see one entry
// change under it, which only makes kern_thread_waits_for miss once). OoT's main thread waits for its job threads on
// an address (WaitForAddress) while one of them is in a drain of the asynchronous replay (2026-12-05, ev5: always the
// same word, a different job thread each time); the waiting thread's word names who would wake it. Per thread, not a
// shared table by the word's hash: such a table's entry started again whenever another word took its place, and with
// it went the job threads that had signalled the word (a 1024-word table kept 4 and then 16 threads a word: ev7 and
// ev8, 2026-12-05, 10 and 4 of the give-ups still ran to the drain's 20 ms).
static void sigr_note(uint64_t word) {
    RtThread *t = tcur_now();
    if (!t) return;
    for (int k = 0; k < 32; k++)
        if (t->sigw[k] == word) return;
    __atomic_store_n(&t->sigw[t->sigw_next++ & 31], word, __ATOMIC_RELAXED);
}
// Holding G.
static int sigr_has(uint64_t word, uint64_t thr) {
    RtThread *o = g_all;
    while (o && (uint64_t)(uintptr_t)o->tlr != thr) o = o->all;
    if (!thr || !o) return 0;
    for (int k = 0; k < 32; k++)
        if (__atomic_load_n(&o->sigw[k], __ATOMIC_RELAXED) == word) return 1;
    return 0;
}

// The owner of the guest mutex a lock waiter waits for: read from the mutex word now, as eff_prio does (it follows
// hand-offs), else the owner the wait began with (ArbitrateLock, lock_acquire_for: wobj). Holding G.
static uint32_t lock_owner_handle(const RtThread *t) {
    uint32_t h = t->waddr ? __atomic_load_n((const uint32_t *)(uintptr_t)t->waddr, __ATOMIC_RELAXED) & ~WAITERS_BIT : 0;
    return h ? h : (uint32_t)t->wobj;
}

// The thread a lock word names: the word holds its owner's tag (ArbitrateLock's w2, which lock_handoff stores), a
// handle as Horizon's SDK passes, else the owner's thread id: some of OoT's locks carry ids (the main thread waited
// for a lock "held by handle 0x6d", ev8 2026-12-05, a value no handle has: our ids start at 0x51), which
// the event-wait rules must follow. A handle first. Holding G.
static RtThread *lock_owner_thread(uint32_t tag) {
    RtThread *o = g_all;
    while (o && o->handle != tag) o = o->all;
    if (!o && tag && tag < 0x1000)
        for (o = g_all; o && o->id != tag; o = o->all) {}
    return o;
}

// What the guest thread with this TPIDRRO (kern_guest_tlr) does now, for the log of a long event wait
// (vk_exec_xfer.c ev_tell): its kernel wait and what it is on, or whether it runs guest code or a host call. 0 if there
// is no such thread.
int kern_thread_describe(uint64_t tlr, char *buf, size_t n) {
    lock();
    RtThread *t = g_all;
    while (t && (uint64_t)(uintptr_t)t->tlr != tlr) t = t->all;
    if (t) {
        const char *w = t->exited ? "exited" : t->wkind == W_LOCK ? "waits for a lock" : t->wkind == W_CONDVAR ?
                        "waits on a condition variable" : t->wkind == W_ADDRESS ? "waits on an address" :
                        t->wkind == W_SYNC ? "waits for sync objects" : t->host_depth > 0 ? "is in a host call" :
                        t->cur_core >= 0 ? "runs" : "waits for a core";
        if (t->wkind == W_CONDVAR) snprintf(buf, n, "%s (handle %#x, key %#llx)", w, t->handle, (unsigned long long)t->wkey);
        else if (t->wkind == W_LOCK) {
            uint32_t oh = lock_owner_handle(t);   // the lock word names its owner by its tag
            RtThread *o = lock_owner_thread(oh);
            snprintf(buf, n, "%s (handle %#x, id %#llx, tag %#x, %#llx, held by %#x, %#llx; begun with %#x)", w,
                     t->handle, (unsigned long long)t->id, t->wtag, (unsigned long long)t->waddr, oh,
                     o ? (unsigned long long)(uintptr_t)o->tlr : 0ull, (unsigned)(uint32_t)t->wobj);
        } else if (t->wkind == W_ADDRESS)
            snprintf(buf, n, "%s (handle %#x, %#llx)", w, t->handle, (unsigned long long)t->waddr);
        else snprintf(buf, n, "%s (handle %#x)", w, t->handle);
    }
    unlock();
    return t != NULL;
}

// 1 when the guest thread with TPIDRRO tlr waits for the thread with TPIDRRO owner: for a guest mutex it holds, directly
// or through up to three more threads each waiting for a mutex the next one holds (the lock word names its owner by
// handle: lock_owner_handle), or on an address or a condition variable that owner signalled lately
// (sigr_note) at the end of such a chain. For the asynchronous replay's event waits (vk_exec_xfer.c ev_blocked): a
// signalling thread that waits so for a thread blocked on the replay cannot signal until the replay goes on.
int kern_thread_waits_for(uint64_t tlr, uint64_t owner) {
    int r = 0;
    lock();
    RtThread *t = g_all;
    while (t && (uint64_t)(uintptr_t)t->tlr != tlr) t = t->all;
    for (int hop = 0; t && !r && hop < 4; hop++) {
        if (!t->exited && t->wkind == W_ADDRESS) { r = sigr_has(t->waddr, owner); break; }
        if (!t->exited && t->wkind == W_CONDVAR) { r = sigr_has(t->wkey, owner); break; }
        if (t->exited || t->wkind != W_LOCK) break;
        RtThread *o = lock_owner_thread(lock_owner_handle(t));
        if (!o || o == t) break;
        r = (uint64_t)(uintptr_t)o->tlr == owner;
        t = o;
    }
    unlock();
    return r;
}

// CloseHandle: an event goes with its last end; a thread object once it has also exited.
static uint32_t handle_close(uint32_t h) {
    unsigned i = h - 0x1000;
    int ok = 0, kind = 0;
    void *ipc = NULL;
    lock();
    if (i > 0 && i < MAX_H) {
        int type = g_h[i].type;
        void *o = g_h[i].obj;
        if (type == O_EVENT_R || type == O_EVENT_W) {
            Event *e = o;
            if (--e->refs == 0) free(e);
            ok = 1;
        } else if (type == O_SESSION || type == O_TMEM) {
            kind = type;
            ipc = o;
            ok = 1;
        } else if (type == O_THREAD) {
            RtThread *t = o;
            t->closed = 1;
            if (t->exited) thr_free(t);
            ok = 1;
        }
        if (ok) {
            g_h[i].type = O_FREE;
            g_h[i].obj = NULL;
        }
    }
    unlock();
    if (ipc) ipc_handle_closed(kind, ipc);
    return ok ? R_OK : R_BAD_HANDLE;
}

void kern_handle_close(uint32_t h) {
    if (handle_close(h)) rt_fatal("kern_handle_close(%#x): bad handle", h);
}

// Hooks of the probe's condvar negative control.
volatile int kern_test_cv_old_order;
void (*volatile kern_test_cv_hook)(void);

static void cv_hook(void) {
    void (*h)(void) = kern_test_cv_hook;
    if (h) h();
}

// DEBUG-SVCTRACE: under REKARINA_FTRACE, every kernel call that took 100 us or longer as a NOTE at its end: a = 60 + the
// call's number * 256, b = its length in microseconds, c = the caller's return address. Shows what a guest thread
// waited for inside a frame.
#include "ftrace.h"

// The pause (kern_pause_set): the player's Pause key (KERN_PAUSE_KEY) or the window in the background with the
// setting on (KERN_PAUSE_BG). Every guest thread stops at its next kernel call and waits there until no reason is
// left, as a console stops the whole process of a game that sets focus handling mode 2 while the HOME menu is shown
// (ov_system.c): cutscenes and the game's time stop with it. The window thread sets it, so the game's own threads are
// never needed to take it back. The game's sound stops with its threads (the mixer plays silence when nothing comes);
// the game's clock jumps by the pause on resume, and a long step is cut as any slow frame's (frame_rate.c).
static volatile int32_t pause_bits;
static PlatMutex pause_lk = PLAT_MUTEX_INIT;
static PlatCond pause_cv = PLAT_COND_INIT;
void gfx_window_paused(int on);   // the window's title says it (gfx_window_win.c, gfx_window_sdl.c)
int kern_pause_set(int bit, int on) {
    plat_mutex_lock(&pause_lk);
    int was = pause_bits, now = on ? was | bit : was & ~bit;
    pause_bits = now;
    if (was && !now) plat_cond_broadcast(&pause_cv);
    plat_mutex_unlock(&pause_lk);
    if (!was != !now) {
        rt_log("kernel: the game is %s (%s)", now ? "paused" : "running again",
               (now | was) & KERN_PAUSE_KEY ? "the Pause key" : "the window in the background");
        gfx_window_paused(now != 0);
    }
    return now != 0;
}
int kern_pause_toggle(int bit) { return kern_pause_set(bit, !(pause_bits & bit)); }
int kern_paused(void) { return pause_bits != 0; }
static void __attribute__((noinline, cold)) pause_wait(void) {
    plat_mutex_lock(&pause_lk);
    while (pause_bits) plat_cond_wait(&pause_cv, &pause_lk);
    plat_mutex_unlock(&pause_lk);
}

static int kern_svc_(Cpu *c, uint32_t imm);
int kern_svc(Cpu *c, uint32_t imm) {
    if (__builtin_expect(pause_bits != 0, 0)) pause_wait();
    if (__builtin_expect(!(ftrace_on | (slowcall_ns != 0) | g_watch), 1)) return kern_svc_(c, imm);
    uint64_t lr = c->x[30], t0 = plat_now_ns();
    uint32_t gn0 = g_tn, gw0 = g_tw;
    uint64_t tmo = imm == 0x34 || imm == 0x1c || imm == 0x18 ? c->x[3] : imm == 0x0b ? c->x[0] : 0, key = c->x[0];
    int r = kern_svc_(c, imm);
    uint64_t dt = plat_now_ns() - t0;
    if (g_watch) {   // DEBUG-GWATCH: a fiber that moved to another host thread inside the call counts nothing
        uint32_t gn = g_tn - gn0, gw = g_tw - gw0;
        if (gn < 100000 && gw <= gn) {
            __atomic_fetch_add(&svc_st[imm & 127].n, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&svc_st[imm & 127].ns, dt, __ATOMIC_RELAXED);
            __atomic_fetch_add(&svc_st[imm & 127].gn, gn, __ATOMIC_RELAXED);
            __atomic_fetch_add(&svc_st[imm & 127].gw, gw, __ATOMIC_RELAXED);
        }
    }
    // DEBUG-SLOWCALL (ftrace.h): not the waits (SleepThread, WaitSynchronization, ArbitrateLock,
    // WaitProcessWideKeyAtomic, WaitForAddress)
    if (slowcall_ns && (int64_t)dt >= slowcall_ns && imm != 0x0b && imm != 0x18 && imm != 0x1a && imm != 0x1c &&
        imm != 0x34) {
        static volatile int32_t said;
        if (plat_inc32(&said) <= 4000)
            rt_log("SLOWCALL svc %#x %.2f ms at %.1f ms, present %llu, thread %u, lr %#llx", imm, dt / 1e6,
                   plat_process_uptime_ns() / 1e6, (unsigned long long)rt_present_count(), plat_thread_id(),
                   (unsigned long long)lr);
    }
    if (!ftrace_on) return r;
    // NOTE 61: a wait of 100 us or longer: b = its timeout in microseconds (ffffffff: none), c = the address or key
    if (dt >= 100000 && (imm == 0x34 || imm == 0x1c || imm == 0x18 || imm == 0x0b))
        FT(FT_NOTE, 61 + ((uint64_t)imm << 8), (int64_t)tmo < 0 ? 0xffffffffu : tmo / 1000 > 0xfffffffeu ? 0xfffffffeu : tmo / 1000, key);
    static int64_t min_ns = -1;   // REKARINA_SVCTRACE_US=<us>: the shortest call noted (default 100)
    if (min_ns < 0) { const char *e = cfg_get("REKARINA_SVCTRACE_US"); min_ns = (e ? atoll(e) : 100) * 1000; }
    if ((int64_t)dt >= min_ns) FT(FT_NOTE, 60 + ((uint64_t)imm << 8), dt / 1000, lr);
    return r;
}

static int kern_svc_(Cpu *c, uint32_t imm) {
    uint64_t *x = c->x;
    if (g_diag > 0 && tcur) tcur->dg_svc = imm;
    switch (imm) {
    case 0x08: {   // CreateThread(-> w1 handle; x1 entry, x2 arg, x3 stack top, w4 priority, w5 core)
        int prio = (int)x[4], core = (int)x[5];
        if (!x[1] || !x[3] || prio < 28 || prio > 59 || core < -3 || core >= NCORE) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        RtThread *t = thr_new(prio, core >= 0 ? core : MAIN_CORE, core >= 0 ? 1ull << core : ALL_CORES);
        t->entry = x[1];
        t->arg = x[2];
        t->stack_top = x[3] & ~15ull;
        lock();
        thr_link(t);
        unlock();
        if (!plat_thread_spawn(thread_main, t, "guest", HOST_STACK)) rt_fatal("kernel: cannot start a guest thread");
        if (rt_trace & RT_TRACE_SVC) {
            char d[128];
            rt_log("CreateThread %#x entry %s stack %#llx prio %d core %d", t->handle,
                   ldr_describe(t->entry, d, sizeof d), (unsigned long long)t->stack_top, prio, core);
        }
        x[0] = R_OK;
        x[1] = t->handle;
        return 1;
    }
    case 0x09: {   // StartThread(w0)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->started = 1;
            kw_signal(t);
        }
        unlock();
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x0A: {   // ExitThread
        RtThread *t = cur(imm);
        if (t->fiber) {   // on a guest fiber: unwind from the thread's own context (kern_fiber_switch resumes it)
            t->exit_pending = 1;
            t->leaving = t->fiber;
            t->fiber = NULL;
            t->cur = t->cpu;
            plat_fiber_switch(t->base_fiber);
            rt_fatal("kernel: ExitThread on a fiber came back");
        }
        exit_now(t);
    }
    case 0x0B: {   // SleepThread(x0 ns); 0, -1, -2 yield
        int64_t ns = (int64_t)x[0];
        RtThread *t = cur(imm);
#ifdef GAME_OOT
        // OoT's render thread ends its frame polling an NVN event that its other render thread sets
        // (nvnEventGetValue, main+0x57049c), with SleepThread(1 ms) between polls (the call at main+0x57051c). With the
        // replay inside the submit call the event is always set by the first poll; with the replay on its own thread
        // the first poll comes a moment too early and the sleep costs a millisecond of every frame. That one sleep is
        // cut to 50 us.
        {
            extern int gfx_replay_async(void);
            if (ns >= 500000 && ns <= 2000000 && x[30] == 0x7000570520ull && gfx_replay_async()) ns = 50000;
        }
#endif
        {   // DEBUG-POLLSLEEP: REKARINA_POLL_SLEEP_US=<us> (0 off, read once): the polling sleeps of 10-40 us (the SDK's job
            // workers and the main thread look for work every 20 us: REKARINA_CORE_DIAG "sleep N asked avg 20.0 us") last
            // that long instead; a test of how much of the game's cycle waits in them
            static int ps = -1;
            if (ps < 0) {
                const char *e = cfg_get("REKARINA_POLL_SLEEP_US");
                ps = e && *e ? atoi(e) : 0;
                if (ps > 0) rt_log("kernel: polling sleeps of 10-40 us last %d us (REKARINA_POLL_SLEEP_US)", ps);
            }
            if (ps > 0 && ns >= 10000 && ns <= 40000) ns = (int64_t)ps * 1000;
        }
        if (ns > 0 && ns <= (int64_t)SLEEP_SPIN_NS && g_fold_sleep && t->cur_core >= 0) {
            uint64_t t0 = kern_now_ns();
            sleep_short(t, ns);
            if (__builtin_expect(g_sls_on > 0, 0)) sls_note(x[30], ns, kern_now_ns() - t0);
            if (kern_wait_meas && t->tid == kern_fs_main_tid) t->wt_end = kern_now_ns(), t->wt_ns += t->wt_end - t0;
            return 1;
        }
        if (ns > 0) {
            lock();
            core_put(t);
            acct(t, S_SLEEP);
            t->wobj = (uint64_t)ns;
            t->nblk++;
            unlock();
            uint64_t t0 = kern_now_ns();
            sleep_ns(t, ns);
            uint64_t took = kern_now_ns() - t0;
            if (__builtin_expect(g_sls_on > 0, 0)) sls_note(x[30], ns, took);
            lock();
            t->sl_n++;
            t->sl_req += (uint64_t)ns;
            t->sl_act += took;
            core_take(t);
            unlock();
            if (kern_wait_meas && t->tid == kern_fs_main_tid) t->wt_end = kern_now_ns(), t->wt_ns += t->wt_end - t0;
            return 1;
        }
        // Yield: hand the core to a waiting thread of equal or better priority. With no thread waiting for a core
        // there is nothing to hand over and the kernel lock is left alone: the game's job threads yield ~1,700 times a
        // frame while they look for work, and each took the lock every thread's kernel calls go through. The look is
        // racy as in rt_spin_gate: a waiter missed now is seen at the next yield. Nor when no waiter could take this
        // core (g_cw_cores).
        int yc = t->cur_core;
        if (yc < 0 || !(__atomic_load_n(&g_cw_cores, __ATOMIC_RELAXED) >> yc & 1)) {
            if (guest_yield_os_on()) plat_yield();
            return 1;
        }
        lock();
        int give = 0, young = 0;
        int tp = prio_of(t);
        uint64_t now = g_ybudget_ns && g_budget < NCORE ? kern_now_ns() : 0;
        for (RtThread *w = g_core_wait; w && !give; w = w->cnext) {
            int wp = prio_of(w);
            if (t->cur_core < 0 || wp > tp || !waiter_gains(w, t->cur_core)) continue;
            if (core_allowed(w, t->cur_core)) give = 1;   // it waits for this very core
            else if (!now || wp < tp || now - w->cw_at >= g_ybudget_ns) give = 2;   // only the budget holds it back
            else young = 1;   // REKARINA_YIELD_BUDGET_US: an equal budget waiter that has not waited long enough
        }
        if (give == 1) g_y_own++;
        else if (give == 2) g_y_budget++;
        else if (young) g_y_young++;
        if (give) {
            core_put(t);
            core_take(t);
        }
        unlock();
        if (!give && guest_yield_os_on()) plat_yield();
        return 1;
    }
    case 0x0C: {   // GetThreadPriority(w1 handle -> w1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = (uint64_t)t->prio;
        unlock();
        return 1;
    }
    case 0x0D: {   // SetThreadPriority(w0 handle, w1 priority)
        if ((uint32_t)x[1] < 28 || (uint32_t)x[1] > 59) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) t->prio = (int)x[1];
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        return 1;
    }
    case 0x0E: {   // GetThreadCoreMask(w2 handle -> w1 core, x2 mask)
        lock();
        RtThread *t = h_get((uint32_t)x[2], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) {
            x[1] = (uint64_t)(uint32_t)t->core;
            x[2] = t->mask;
        }
        unlock();
        return 1;
    }
    case 0x0F: {   // SetThreadCoreMask(w0 handle, w1 ideal core, x2 mask): -1 process default, -2/-3 keep the ideal core
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            int core = (int)x[1];
            if (core >= 0) t->core = core;
            else if (core == -1) t->core = MAIN_CORE;
            if (x[2]) t->mask = x[2], cw_cores_update();   // a core waiter's mask may change
            if (t == tcur && t->cur_core >= 0 && !core_allowed(t, t->cur_core)) {   // move off a forbidden core
                core_put(t);
                core_take(t);
            }
        }
        x[0] = t ? R_OK : R_BAD_HANDLE;
        unlock();
        return 1;
    }
    case 0x10: {   // GetCurrentProcessorNumber: the virtual core held
        RtThread *t = cur(imm);
        x[0] = (uint64_t)(uint32_t)core_number(t);
        return 1;
    }
    case 0x36: {   // SynchronizePreemptionState: the SDK's spin locks call it after clearing TLR+0x100 (disable_count)
                   // when TLR+0x102 (interrupt_flag) is set; rt_svc's checkpoint has already honoured a pending preempt
        RtThread *t = cur(imm);
        volatile uint16_t *flag = (volatile uint16_t *)(t->tlr + 0x102);
        __atomic_fetch_add(&g_sync36, 1, __ATOMIC_RELAXED);
        if (*flag) __atomic_fetch_add(&g_sync36_flag, 1, __ATOMIC_RELAXED);
        *flag = 0;
        ap_sync(t);
        x[0] = R_OK;
        return 1;
    }
    case 0x25: {   // GetThreadId(w1 handle -> x1)
        lock();
        RtThread *t = h_get((uint32_t)x[1], O_THREAD);
        x[0] = t ? R_OK : R_BAD_HANDLE;
        if (t) x[1] = t->id;
        unlock();
        return 1;
    }

    case 0x1A: {   // ArbitrateLock(w0 owner handle, x1 address, w2 tag)
        RtThread *t = cur(imm);
        uint64_t addr = x[1];
        uint32_t r = R_OK;
        lock();
        if (ld32(addr) == ((uint32_t)x[0] | WAITERS_BIT)) {
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
            t->wobj = (uint32_t)x[0];
            r = block(t, W_LOCK, -1);
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1B:   // ArbitrateUnlock(x0 address)
        lock();
        lock_handoff(x[0]);
        unlock();
        x[0] = R_OK;
        return 1;
    case 0x1C: {   // WaitProcessWideKeyAtomic(x0 lock, x1 key, w2 tag, x3 timeout)
        // The key is set before the lock is released. The SDK's Signal reads the key in user mode and skips svc 0x1D
        // when it is 0, and user mode takes the lock without G: releasing first lets another thread take the lock,
        // change the condition, read key 0 and wake nobody, after which this thread waits forever (MNG threads.c
        // 439-446). Linking into the wait list happens in block, still holding G, so svc 0x1D cannot come between.
        RtThread *t = cur(imm);
        uint64_t addr = x[0], key = x[1];
        lock();
        if (!kern_test_cv_old_order) {
            st32(key, 1);
            t->wkey = key;
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
            lock_handoff(addr);
            cv_hook();
        } else {   // the probe's negative control: MNG's pre-fix order
            lock_handoff(addr);
            cv_hook();
            st32(key, 1);
            t->wkey = key;
            t->waddr = addr;
            t->wtag = (uint32_t)x[2];
        }
        t->wobj = key;
        uint32_t r = block(t, W_CONDVAR, (int64_t)x[3]);   // on timeout user mode takes the lock itself
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x1D: {   // SignalProcessWideKey(x0 key, w1 count; <= 0 all)
        uint64_t key = x[0];
        int cnt = (int)x[1], n = 0;
        sigr_note(key);
        lock();
        for (RtThread *w; (cnt <= 0 || n < cnt) && (w = pick(W_CONDVAR, key)); n++) lock_acquire_for(w, w->waddr, w->wtag);
        int left = 0;
        for (RtThread *w = g_wait; w && !left; w = w->next) left = w->wkind == W_CONDVAR && w->wkey == key;
        if (!left) st32(key, 0);
        unlock();
        x[0] = R_OK;
        return 1;
    }

    case 0x34: {   // WaitForAddress(x0 address, w1 type, w2 value, x3 timeout): 0 if less, 1 decrement if less, 2 if equal
        RtThread *t = cur(imm);
        uint64_t addr = x[0];
        int type = (int)x[1];
        int32_t val = (int32_t)x[2];
#ifdef GAME_NS2
        // Type 3, WaitIfEqual64 (later Horizon, Switch 2 SDKs): a 64-bit compare, used by nn::os::WaitForAddress
        // behind libc++'s atomic wait (OoT aborted with 0xF001 on it). SignalToAddress type 0 wakes it.
        if (type == 3) {
            int *aw = aw_bucket(addr);
            __atomic_fetch_add(aw, 1, __ATOMIC_SEQ_CST);
            lock();
            uint32_t r = __atomic_load_n((uint64_t *)(uintptr_t)addr, __ATOMIC_SEQ_CST) == x[2] ? 0 : R_BAD_STATE;
            if (!r) {
                t->waddr = addr;
                t->wobj = addr;
                r = block(t, W_ADDRESS, (int64_t)x[3]);
            }
            unlock();
            __atomic_fetch_sub(aw, 1, __ATOMIC_SEQ_CST);
            x[0] = r;
            return 1;
        }
#endif
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        int *aw = aw_bucket(addr);
        __atomic_fetch_add(aw, 1, __ATOMIC_SEQ_CST);
        lock();
        uint32_t r, v = ld32(addr);
        int ok = type == 2 ? (int32_t)v == val : (int32_t)v < val;
        if (ok && type == 1)
            while (!cas32(addr, &v, v - 1))
                if (!((int32_t)v < val)) {
                    ok = 0;
                    break;
                }
        uint64_t wt0 = t->wt_ns;
        if (!ok) r = R_BAD_STATE;
        else {
            t->waddr = addr;
            t->wobj = addr;
            r = block(t, W_ADDRESS, (int64_t)x[3]);
        }
        unlock();
        __atomic_fetch_sub(aw, 1, __ATOMIC_SEQ_CST);
        x[0] = r;
        if (kern_wait_meas && (t->tid == kern_fs_main_tid || t->tid == kern_fs_present_tid))   // frame_start.c: the
            frame_start_kwait(0x34, addr, t->wt_ns - wt0);   // main thread's hand-over may hold here
        return 1;
    }
    case 0x35: {   // SignalToAddress(x0 address, w1 type, w2 value, w3 count): 0 wake, 1 increment if equal,
                   // 2 if equal modify by the number of waiters
        uint64_t addr = x[0];
        int type = (int)x[1], cnt = (int)x[3];
        int32_t val = (int32_t)x[2];
        if (type < 0 || type > 2) {
            x[0] = R_INVALID_ENUM;
            return 1;
        }
        sigr_note(addr);
        if (ksig_on()) {
            int *aw = aw_bucket(addr);
            if (!__atomic_load_n(aw, __ATOMIC_SEQ_CST)) {
                uint32_t r = R_OK;
                if (type != 0) {   // nobody waits: type 2 modifies as with no waiters, type 1 the same
                    uint32_t e = (uint32_t)val;
                    if (!__atomic_compare_exchange_n((uint32_t *)(uintptr_t)addr, &e, (uint32_t)(val + 1), 0,
                                                     __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                        r = R_BAD_STATE;
                }
                if (r || type == 0 || !__atomic_load_n(aw, __ATOMIC_SEQ_CST)) {
                    __atomic_fetch_add(&g_ksig_fast, 1, __ATOMIC_RELAXED);
                    x[0] = r;
                    return 1;
                }
                // the word changed and a waiter counted itself meanwhile: wake as a plain signal, under the lock
                __atomic_fetch_add(&g_ksig_slow, 1, __ATOMIC_RELAXED);
                lock();
                for (int n = 0; cnt <= 0 || n < cnt; n++) {
                    RtThread *w = pick(W_ADDRESS, addr);
                    if (!w) break;
                    wake(w, 0);
                }
                unlock();
                x[0] = R_OK;
                return 1;
            }
        }
        lock();
        int nw = 0;
        for (RtThread *w = g_wait; w; w = w->next) nw += w->wkind == W_ADDRESS && w->waddr == addr;
        uint32_t r = R_OK, woke_tid = 0;
        if (type != 0) {
            int32_t nv = val + 1;
            if (type == 2) {
                // Waking all (count <= 0) with waiters subtracts 2, not 1 (mesosphere
                // KAddressArbiter::SignalAndModifyByWaitingCountIfEqual; yuzu, LAS Recomp and nxnative agree).
                if (cnt <= 0) nv = nw > 0 ? val - 2 : val + 1;
                else nv = nw == 0 ? val + 1 : nw <= cnt ? val - 1 : val;
            }
            uint32_t e = (uint32_t)val;
            if (!cas32(addr, &e, (uint32_t)nv)) r = R_BAD_STATE;
        }
        if (!r)
            for (int n = 0; cnt <= 0 || n < cnt; n++) {
                RtThread *w = pick(W_ADDRESS, addr);
                if (!w) break;
                if (!woke_tid) woke_tid = w->tid;
                wake(w, 0);
            }
        unlock();
        x[0] = r;
        if (kern_wait_meas && tcur && (tcur->tid == kern_fs_main_tid || tcur->tid == kern_fs_present_tid))
            frame_start_kwait(0x35, addr, woke_tid);   // frame_start.c: the main thread's hand-over may hold here
        return 1;
    }

    case 0x45: {   // CreateEvent(-> w1 writable, w2 readable)
        Event *e = calloc(1, sizeof *e);
        if (!e) rt_fatal("kernel: event allocation");
        e->refs = 2;
        lock();
        uint32_t hw = h_new(O_EVENT_W, e), hr = h_new(O_EVENT_R, e);
        unlock();
        x[0] = R_OK;
        x[1] = hw;
        x[2] = hr;
        return 1;
    }
    case 0x11: case 0x12: case 0x17: {   // SignalEvent(writable), ClearEvent(either end), ResetSignal(readable)
        uint32_t h = (uint32_t)x[0];
        uint32_t r = R_OK;
        lock();
        Event *e = imm == 0x11 ? h_peek(h, O_EVENT_W) : imm == 0x17 ? h_peek(h, O_EVENT_R)
                 : h_peek(h, O_EVENT_W) ? h_peek(h, O_EVENT_W) : h_peek(h, O_EVENT_R);
        if (!e) {
            r = imm == 0x17 && h_peek(h, O_THREAD) ? R_BAD_STATE : R_BAD_HANDLE;
            if (r == R_BAD_HANDLE) rt_log("kernel: event svc %#x: invalid handle %#x", imm, h);
        } else if (imm == 0x11) {
            e->signaled = 1;
            wake_sync_waiters();
        } else if (imm == 0x17 && !e->signaled) {
            r = R_BAD_STATE;
        } else {
            e->signaled = 0;
        }
        unlock();
        x[0] = r;
        return 1;
    }
    case 0x18: {   // WaitSynchronization(-> w1 index; x1 handles, w2 count, x3 timeout)
        RtThread *t = cur(imm);
        const uint32_t *hs = (const uint32_t *)(uintptr_t)x[1];
        int n = (int)x[2];
        int64_t ns = (int64_t)x[3];
        if (n < 0 || n > 64 || (!hs && n)) {
            x[0] = R_BAD_STATE;
            return 1;
        }
        uint64_t start = kern_now_ns();
        uint32_t r;
        int idx = -1;
        lock();
        g_sync_calls++;
        // Horizon's order (mesosphere KSynchronizationObject::Wait): a signalled object, then timeout 0, then a pending
        // CancelSynchronization. The cancel is for the next wait that would block: a poll or a wait on a signalled
        // object leaves it pending. A cancel that wakes this wait (CancelSynchronization wakes it with R_CANCELLED; a
        // signal wakes it with -1 to look again) ends it cancelled, signalled objects or not.
        uint32_t woke = 0;
        for (;;) {
            if (woke == R_CANCELLED) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int bad = 0;
            for (int i = 0; i < n && idx < 0; i++)
                if (sig_obj(hs[i], &bad)) idx = i;
            if (bad) {
                r = R_BAD_HANDLE;
                break;
            }
            if (idx >= 0) {
                r = R_OK;
                break;
            }
            if (ns == 0) {
                r = R_TIMEOUT;
                break;
            }
            if (t->cancel) {
                t->cancel = 0;
                r = R_CANCELLED;
                break;
            }
            int64_t left = ns;
            if (ns > 0) {
                uint64_t spent = kern_now_ns() - start;
                if (spent >= (uint64_t)ns) {
                    r = R_TIMEOUT;
                    break;
                }
                left = ns - (int64_t)spent;
            }
            t->wobj = n ? hs[0] | (uint64_t)n << 32 : 0;
            g_sync_blocks++;
            woke = block(t, W_SYNC, left);
            if (woke == R_TIMEOUT) {
                r = R_TIMEOUT;
                break;
            }
        }
        unlock();
        x[0] = r;
        x[1] = idx >= 0 ? (uint64_t)idx : 0;
        return 1;
    }
    case 0x19: {   // CancelSynchronization(w0 thread)
        lock();
        RtThread *t = h_get((uint32_t)x[0], O_THREAD);
        if (t) {
            t->cancel = 1;
            if (t->wkind == W_SYNC) wake(t, R_CANCELLED);
        }
        unlock();
        x[0] = t ? R_OK : R_BAD_HANDLE;
        return 1;
    }
    case 0x16:   // CloseHandle(w0)
        x[0] = handle_close((uint32_t)x[0]);
        return 1;
    }
    return 0;
}

// ---- handles and events for host services (ipc.c and the service overrides)
uint32_t kern_handle_new(int kind, void *obj) {
    if (kind != KERN_SESSION && kind != KERN_TMEM) rt_fatal("kern_handle_new: kind %d", kind);
    lock();
    uint32_t h = h_new(kind, obj);
    unlock();
    return h;
}

void *kern_handle_get(uint32_t h, int kind) {
    lock();
    void *o = h_peek(h, kind);
    unlock();
    return o;
}

uint32_t kern_event_new(void) {
    Event *e = calloc(1, sizeof *e);
    if (!e) rt_fatal("kernel: event allocation");
    e->refs = 1;
    lock();
    uint32_t hw = h_new(O_EVENT_W, e);
    unlock();
    return hw;
}

// Copy-handle transfer of the readable end: each call gives the client its own handle to the same event.
uint32_t kern_event_readable(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_readable: %#x is not a writable event handle", hw);
    e->refs++;
    uint32_t hr = h_new(O_EVENT_R, e);
    unlock();
    return hr;
}

void kern_event_signal(uint32_t hw) {
    lock();
    Event *e = h_peek(hw, O_EVENT_W);
    if (!e) rt_fatal("kern_event_signal: %#x is not a writable event handle", hw);
    e->signaled = 1;
    wake_sync_waiters();
    unlock();
}

// System events of host services: the SDK's own nn::os::CreateSystemEvent creates the kernel event (SVC 0x45) on a
// guest thread; the writable handle is kept, so any thread (host audio tick included) can signal it later.
// The guest may destroy such an event and attach the same SystemEventType again: the game does that with the nfp
// activate and deactivate events before each detection. nn::os::DestroySystemEvent zeroes the state byte at +0x28
// (0 not initialised, 1 event, 2 inter-process event; nn::os::TryWaitSystemEvent aborts on 0) and closes both
// handles, so a kept handle counts only while that byte is nonzero.
#define SE_STATE 0x28
static struct { uint64_t ev; uint32_t wh; } g_se[512];
static int g_nse;
static PlatMutex g_se_lock = PLAT_MUTEX_INIT;

static int se_live(uint64_t ev) {
    return __atomic_load_n((const uint8_t *)(uintptr_t)(ev + SE_STATE), __ATOMIC_RELAXED) != 0;
}

static uint32_t se_find(uint64_t ev) {
    plat_mutex_lock_shared(&g_se_lock);
    uint32_t wh = 0;
    for (int i = 0; i < g_nse && !wh; i++)
        if (g_se[i].ev == ev) wh = g_se[i].wh;
    plat_mutex_unlock_shared(&g_se_lock);
    return wh;
}

// A bound event the guest destroyed since is created again and its table entry takes the new writable handle.
void kern_bind_system_event(Cpu *c, uint64_t ev, int autoclear) {
    if (se_find(ev) && se_live(ev)) return;
    if (!tcur || !c) rt_fatal("kern_bind_system_event(%#llx) on a host thread", (unsigned long long)ev);
    static uint64_t create, getw;
    if (!create) {
        create = ldr_symbol("_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb");
        getw = ldr_symbol("_ZN2nn2os30GetWritableHandleOfSystemEventEPKNS0_15SystemEventTypeE");
        if (!create || !getw) rt_fatal("kern_bind_system_event: the SDK's system event functions are not loaded");
    }
    uint32_t r = (uint32_t)rt_call(c, create, 3, ev, (uint64_t)(autoclear ? 1 : 0), (uint64_t)1);
    if (r) rt_fatal("kern_bind_system_event: CreateSystemEvent(%#llx) failed %#x", (unsigned long long)ev, r);
    uint32_t wh = (uint32_t)rt_call(c, getw, 1, ev);
    plat_mutex_lock(&g_se_lock);
    int i = 0;
    while (i < g_nse && g_se[i].ev != ev) i++;
    if (i == g_nse) {
        if (g_nse == (int)(sizeof g_se / sizeof *g_se)) rt_fatal("kern_bind_system_event: table full");
        g_se[g_nse++].ev = ev;
    }
    g_se[i].wh = wh;
    plat_mutex_unlock(&g_se_lock);
}

// An event not bound yet is bound on the spot with manual clear, which needs a guest thread. A bound event the guest
// destroyed is not signalled: its handles are closed and the kernel hands their numbers to new objects.
void kern_signal_system_event(uint64_t ev) {
    uint32_t wh = se_find(ev);
    if (wh && !se_live(ev)) return;
    if (!wh) {
        kern_bind_system_event(kern_cpu(), ev, 0);
        wh = se_find(ev);
    }
    kern_event_signal(wh);
}

// ---- fibers
// The SDK switches fibers by swapping register context, which breaks "RET = C return". Each guest fiber gets a host
// fiber (own 256 MiB reserved host stack) and its own Cpu, so a suspended fiber's registers and host frames stay
// untouched while others run, and a fiber may resume on another thread. A switch carries the thread state (TLR, TLS
// pointer, FPCR/FPSR) over to the target's Cpu and clears the exclusive monitor.
enum { F_NEW, F_STARTED, F_DONE };
struct Fiber {
    uint64_t addr, func, arg, stack, size;
    Cpu *cpu;
    PlatFiber *host;
    int state;
    volatile int running;
};
static Fiber *g_fibers[FIBER_MAX];
static PlatMutex g_fiber_lock = PLAT_MUTEX_INIT;

static Fiber *fiber_find(uint64_t addr) {
    Fiber *f = NULL;
    plat_mutex_lock_shared(&g_fiber_lock);
    for (int i = 0; i < FIBER_MAX && !f; i++)
        if (g_fibers[i] && g_fibers[i]->addr == addr) f = g_fibers[i];
    plat_mutex_unlock_shared(&g_fiber_lock);
    return f;
}

static void fiber_switch_to(RtThread *t, const Cpu *from, Fiber *to);

#ifdef GAME_NS2
// The SDK's own fiber bookkeeping, which the host's fibers replace and SDK 22's nn::async (FiberTaskCoordinator)
// reads directly (sdk InitializeFiber, SwitchToFiber, the fiber entry at sdk+0x169240): FiberType+0x20 the state
// (1 ready, 2 running, 4 finished), +0x28 function, +0x30 argument, +0x38 / +0x40 stack, +0x48 stack size; the
// current fiber at ThreadType+0x70 (0 on the thread's own context; ThreadType is TLR+0x1F8).
enum { FS_READY = 1, FS_RUNNING = 2, FS_FINISHED = 4 };
static void fiber_state(uint64_t fiber, int state) {
    if (fiber) *(volatile uint8_t *)(uintptr_t)(fiber + 0x20) = (uint8_t)state;
}
static void fiber_current(RtThread *t, uint64_t fiber) {
    uint64_t thread_obj = *(uint64_t *)(t->tlr + 0x1F8);
    if (thread_obj) *(volatile uint64_t *)(uintptr_t)(thread_obj + 0x70) = fiber;
}
#endif

// After a host fiber switch: release the context left behind, and finish an ExitThread issued on a fiber.
static __attribute__((noinline)) void fiber_resumed(void) {
    RtThread *t = tcur_now();
    rt_fpcr_sync(t->cur);   // the host fiber resumes with its own MXCSR (platform.h fibers switch it)
    if (t->leaving) {
        __atomic_store_n(&t->leaving->running, 0, __ATOMIC_RELEASE);
        t->leaving = NULL;
    }
    if (t->exit_pending && !t->fiber) exit_now(t);
}

static void fiber_main(void *p) {
    Fiber *f = p;
    fiber_resumed();
    Cpu *c = f->cpu;
    tcur->host_depth = 0;   // a new fiber starts at the top level; each context restores its own depth on resume
    uint64_t next = rt_call(c, f->func, 1, f->arg);
    f->state = F_DONE;
#ifdef GAME_NS2
    fiber_state(f->addr, FS_FINISHED);
#endif
    Fiber *n = NULL;
    if (next && !(n = fiber_find(next)))
        rt_fatal("fiber %#llx returned %#llx, which is not an initialized fiber", (unsigned long long)f->addr,
                 (unsigned long long)next);
    fiber_switch_to(tcur_now(), c, n);   // NULL: back to the thread's own context (the thread running it now)
    rt_fatal("fiber %#llx resumed after it finished", (unsigned long long)f->addr);
}

static void fiber_switch_to(RtThread *t, const Cpu *from, Fiber *to) {
    if (!t->base_fiber) {
        t->base_fiber = plat_fiber_self();
        if (!t->base_fiber) rt_fatal("kernel: cannot make the thread a fiber");
    }
    Cpu *dst = to ? to->cpu : t->cpu;
    if (to) {
        if (to->state == F_DONE) rt_fatal("SwitchToFiber(%#llx): the fiber has finished", (unsigned long long)to->addr);
        int idle = 0;
        if (!__atomic_compare_exchange_n(&to->running, &idle, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            rt_fatal("SwitchToFiber(%#llx): the fiber is running", (unsigned long long)to->addr);
        if (to->state == F_NEW) {
            dst->sp = (to->stack + to->size) & ~15ull;
            to->state = F_STARTED;
        }
    }
#ifdef GAME_NS2
    if (t->fiber && t->fiber->state != F_DONE) fiber_state(t->fiber->addr, FS_READY);
    if (to) fiber_state(to->addr, FS_RUNNING);
    fiber_current(t, to ? to->addr : 0);
#endif
    dst->tpidr = from->tpidr;
    dst->tpidrro = from->tpidrro;
    dst->fpcr = from->fpcr;
    dst->fpsr = from->fpsr;
    dst->excl_addr = ~0ull;
    dst->thread = t;
    t->leaving = t->fiber;
    t->fiber = to;
    t->cur = dst;
    int depth = t->host_depth;
    plat_fiber_switch(to ? to->host : t->base_fiber);
    // This context may resume on another thread (a fiber switched to from elsewhere): the depth belongs to the
    // context and goes to the thread running it now, not to t.
    tcur_now()->host_depth = depth;
    fiber_resumed();
}

// InitializeFiber(x0 FiberType*, x1 function, x2 argument, x3 stack, x4 stack size, w5 flags)
void kern_fiber_initialize(Cpu *c) {
    uint64_t addr = c->x[0];
    Fiber *f = fiber_find(addr);
    if (getenv("OOT_FIBER_LOG")) {
        char d[128];
        rt_log("fiber init %#llx func %s arg %#llx stack %#llx+%#llx flags %#x thread %#x%s",
               (unsigned long long)addr, ldr_describe(c->x[1], d, sizeof d), (unsigned long long)c->x[2],
               (unsigned long long)c->x[3], (unsigned long long)c->x[4], (unsigned)c->x[5],
               tcur ? tcur->handle : 0, f ? " (again)" : "");
    }
    if (f && f->running) rt_fatal("InitializeFiber(%#llx): the fiber is running", (unsigned long long)addr);
    if (!f) {
        f = calloc(1, sizeof *f);
        Cpu *fc = plat_aligned_alloc(sizeof(Cpu), 64);
        if (!f || !fc) rt_fatal("kernel: fiber allocation");
        f->cpu = fc;
        plat_mutex_lock(&g_fiber_lock);
        int i = 0;
        while (i < FIBER_MAX && g_fibers[i]) i++;
        if (i == FIBER_MAX) rt_fatal("kernel: more than %d fibers", FIBER_MAX);
        g_fibers[i] = f;
        plat_mutex_unlock(&g_fiber_lock);
    } else if (f->host) {
        plat_fiber_free(f->host);
    }
    memset(f->cpu, 0, sizeof *f->cpu);
    f->cpu->excl_addr = ~0ull;
    f->addr = addr;
    f->func = c->x[1];
    f->arg = c->x[2];
    f->stack = c->x[3];
    f->size = c->x[4];
    f->state = F_NEW;
    f->running = 0;
    f->host = plat_fiber_new(HOST_STACK, fiber_main, f);
    if (!f->host) rt_fatal("kernel: cannot create a host fiber");
#ifdef GAME_NS2
    uint8_t *g = (uint8_t *)(uintptr_t)addr;   // the fields the SDK's InitializeFiber writes
    *(uint16_t *)(g + 0x20) = FS_READY;
    *(uint64_t *)(g + 0x28) = f->func;
    *(uint64_t *)(g + 0x30) = f->arg;
    *(uint64_t *)(g + 0x38) = f->stack;
    *(uint64_t *)(g + 0x40) = f->stack;
    *(uint64_t *)(g + 0x48) = f->size;
#endif
}

// FinalizeFiber(x0 FiberType*)
void kern_fiber_finalize(Cpu *c) {
    uint64_t addr = c->x[0];
    plat_mutex_lock(&g_fiber_lock);
    Fiber *f = NULL;
    for (int i = 0; i < FIBER_MAX && !f; i++)
        if (g_fibers[i] && g_fibers[i]->addr == addr) {
            f = g_fibers[i];
            g_fibers[i] = NULL;
        }
    plat_mutex_unlock(&g_fiber_lock);
    if (!f) rt_fatal("FinalizeFiber(%#llx): not an initialized fiber", (unsigned long long)addr);
    if (f->running) rt_fatal("FinalizeFiber(%#llx): the fiber is running", (unsigned long long)addr);
    plat_fiber_free(f->host);
    plat_aligned_free(f->cpu);
    free(f);
}

// SwitchToFiber(x0 FiberType*)
void kern_fiber_switch(Cpu *c) {
    RtThread *t = tcur;
    if (!t) rt_fatal("SwitchToFiber on a host thread");
    if (getenv("OOT_FIBER_LOG"))
        rt_log("fiber switch %#llx -> %#llx thread %#x", (unsigned long long)(t->fiber ? t->fiber->addr : 0),
               (unsigned long long)c->x[0], t->handle);
    if (!c->x[0]) {
        // SwitchToFiber(nullptr): back to the thread's own context (the SDK's own SwitchToFiber takes the record it
        // kept at ThreadType+0x78 on the first switch; SDK 22's nn::async FiberTaskCoordinator yields so)
        if (t->fiber) fiber_switch_to(t, c, NULL);
        return;
    }
    Fiber *to = fiber_find(c->x[0]);
    if (!to) rt_fatal("SwitchToFiber(%#llx): not an initialized fiber", (unsigned long long)c->x[0]);
    if (to == t->fiber) return;
    fiber_switch_to(t, c, to);
}

// GetCurrentFiber() -> x0, NULL on the thread's own context
void kern_fiber_current(Cpu *c) {
    RtThread *t = tcur;
    c->x[0] = t && t->fiber ? t->fiber->addr : 0;
}

HOST_OVERRIDE(KERN_SYM_INITIALIZE_FIBER, kern_fiber_initialize);
HOST_OVERRIDE(KERN_SYM_FINALIZE_FIBER, kern_fiber_finalize);
HOST_OVERRIDE(KERN_SYM_SWITCH_TO_FIBER, kern_fiber_switch);
HOST_OVERRIDE(KERN_SYM_GET_CURRENT_FIBER, kern_fiber_current);
