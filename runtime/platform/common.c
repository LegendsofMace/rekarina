// The parts of platform.h built on its locks rather than on the OS: recursive mutexes, one-time initialisation and
// events. Every OS shares them.
#include "platform.h"

// ---- exit hooks (plat_on_exit): run by plat_exit and plat_terminate, and by the crash handler
static void (*exit_fn[8])(void);
static volatile int32_t exit_n, exit_ran;
void plat_on_exit(void (*fn)(void)) {
    int32_t i = __atomic_fetch_add(&exit_n, 1, __ATOMIC_ACQ_REL);
    if (i < 8) __atomic_store_n(&exit_fn[i], fn, __ATOMIC_RELEASE);
}
void plat_exit_hooks(void) {
    if (__atomic_exchange_n(&exit_ran, 1, __ATOMIC_ACQ_REL)) return;
    int32_t n = __atomic_load_n(&exit_n, __ATOMIC_ACQUIRE);
    for (int32_t i = 0; i < n && i < 8; i++) {
        void (*fn)(void) = __atomic_load_n(&exit_fn[i], __ATOMIC_ACQUIRE);
        if (fn) fn();
    }
}

// ---- recursive mutex: owner is the holder's thread id (0 when free); only the holder writes depth.

void plat_rmutex_lock(PlatRMutex *m) {
    uint32_t me = plat_thread_id();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == me) {
        m->depth++;
        return;
    }
    plat_mutex_lock(&m->m);
    __atomic_store_n(&m->owner, me, __ATOMIC_RELAXED);
    m->depth = 1;
}

int plat_rmutex_trylock(PlatRMutex *m) {
    uint32_t me = plat_thread_id();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == me) {
        m->depth++;
        return 1;
    }
    if (!plat_mutex_trylock(&m->m)) return 0;
    __atomic_store_n(&m->owner, me, __ATOMIC_RELAXED);
    m->depth = 1;
    return 1;
}

void plat_rmutex_unlock(PlatRMutex *m) {
    if (--m->depth) return;
    __atomic_store_n(&m->owner, 0, __ATOMIC_RELAXED);
    plat_mutex_unlock(&m->m);
}

// ---- once: state 0 not run, 1 running, 2 done. Waiters for a running initialiser sleep on one process-wide
// condition variable; initialisers are rare and short.

static PlatMutex once_lock = PLAT_MUTEX_INIT;
static PlatCond once_done = PLAT_COND_INIT;

void plat_once(PlatOnce *o, void (*fn)(void *arg), void *arg) {
    if (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) == 2) return;
    int32_t expected = 0;
    if (__atomic_compare_exchange_n(&o->state, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        fn(arg);
        plat_mutex_lock(&once_lock);
        __atomic_store_n(&o->state, 2, __ATOMIC_RELEASE);
        plat_cond_broadcast(&once_done);
        plat_mutex_unlock(&once_lock);
        return;
    }
    plat_mutex_lock(&once_lock);
    while (__atomic_load_n(&o->state, __ATOMIC_ACQUIRE) != 2) plat_cond_wait(&once_done, &once_lock);
    plat_mutex_unlock(&once_lock);
}

// ---- events

void plat_event_init(PlatEvent *e, int manual, int initially_set) {
    plat_mutex_init(&e->m);
    plat_cond_init(&e->c);
    e->manual = manual;
    e->set = initially_set;
}

void plat_event_set(PlatEvent *e) {
    plat_mutex_lock(&e->m);
    e->set = 1;
    if (e->manual) plat_cond_broadcast(&e->c);
    else plat_cond_signal(&e->c);
    plat_mutex_unlock(&e->m);
}

void plat_event_reset(PlatEvent *e) {
    plat_mutex_lock(&e->m);
    e->set = 0;
    plat_mutex_unlock(&e->m);
}

void plat_event_wait(PlatEvent *e) {
    plat_mutex_lock(&e->m);
    while (!e->set) plat_cond_wait(&e->c, &e->m);
    if (!e->manual) e->set = 0;
    plat_mutex_unlock(&e->m);
}

int plat_event_wait_ns(PlatEvent *e, uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    plat_mutex_lock(&e->m);
    while (!e->set) {
        uint64_t now = plat_now_ns();
        if (now >= end) break;
        plat_cond_wait_ns(&e->c, &e->m, end - now);
    }
    int got = e->set;
    if (got && !e->manual) e->set = 0;
    plat_mutex_unlock(&e->m);
    return got;
}

uint32_t plat_cpu_weighted(void) {
    uint32_t slow = 0, fast = plat_cpu_fast(&slow), n = fast + slow / 2, usable = plat_cpu_usable();
    return n < usable ? (n ? n : 1) : usable;
}

uint32_t plat_spin_count(uint32_t ref) {
    static volatile uint32_t ratio_q8;   // this machine's pauses per pause of the reference machine, in 256ths
    uint32_t q = __atomic_load_n(&ratio_q8, __ATOMIC_RELAXED);
    if (!q) {
        uint64_t best = ~0ull;
        for (int r = 0; r < 4; r++) {   // the shortest of four runs: one that was interrupted reads too long
            uint64_t t0 = plat_now_ns();
            for (int i = 0; i < 4096; i++) plat_pause();
            uint64_t dt = plat_now_ns() - t0;
            if (dt < best) best = dt;
        }
        double ns = (double)best / 4096.0;
        if (ns < 1.0) ns = 1.0;
        double k = 12.3 / ns;   // the reference: 12.3 ns a pause
        q = k < 0.125 ? 32 : k > 8.0 ? 2048 : (uint32_t)(k * 256.0 + 0.5);
        __atomic_store_n(&ratio_q8, q, __ATOMIC_RELAXED);
    }
    uint64_t n = (uint64_t)ref * q >> 8;
    return n ? (uint32_t)n : 1;
}
