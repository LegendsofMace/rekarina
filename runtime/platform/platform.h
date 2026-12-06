// Platform layer: threads, time, locks, atomics, files. Runtime code calls this instead of the OS; one implementation
// per OS (win32.c, linux.c). The FP control register lives in the per-architecture fp_*.h headers, inline, because
// lifted FP code touches it on every operation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#if defined(__x86_64__) || defined(_M_X64)
#include "fp_x86.h"
#include <immintrin.h>
#endif

// ---- threads
typedef struct PlatThread PlatThread;
typedef void (*PlatThreadFn)(void *arg);

// Starts fn(arg) on a new thread named name (shown in debuggers and profilers; may be NULL). NULL on failure.
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name);
// The same with the stack size given: stack bytes reserved for the thread (0: PLAT_STACK_DEFAULT). The default is the
// same on every OS, so a thread that fits on Windows fits elsewhere.
#define PLAT_STACK_DEFAULT (16u << 20)
PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack);
// Starts a thread nobody joins (plat_thread_new_ex + plat_thread_detach). 1 on success.
int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack);
void plat_thread_join(PlatThread *t);     // waits for fn to return, then frees t
// Waits at most ns for fn to return: 1 when it did (t is freed), 0 when it still runs (t stays valid).
int plat_thread_join_ns(PlatThread *t, uint64_t ns);
void plat_thread_detach(PlatThread *t);   // frees t; the thread runs on
// Restricts t (NULL: the calling thread) to the logical processors in mask (bit n = processor n of the first group).
// Returns the previous mask, 0 on failure.
uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask);
uint32_t plat_cpu_count(void);            // logical processors of the machine (system info)
uint32_t plat_cpu_usable(void);           // the ones this process may run on (its affinity mask): size thread pools by it
int plat_cpu_cycles(uint64_t *idle, uint64_t *proc, uint64_t *tsc, int *ncpu);   // DEBUG-STALLWATCH (win32.c)
int plat_cpu_dpc(uint64_t *dpc, uint64_t *intr, int max);   // DEBUG-CPUWATCH: per processor, ns so far (win32.c)
uint64_t plat_thread_cpu_ns(uint32_t tid);  // CPU time of the thread with id tid (plat_thread_id) so far; 0 unknown
// The logical processors the process may use (bit n = processor n, the first 64), into *all, and the lowest of each
// physical core among them into *first; returns the number of physical cores, 0 when unknown.
int plat_cpu_cores(uint64_t *all, uint64_t *first);
// The logical processors on the processor's fastest cores; *slow (may be NULL): those on slower cores. A processor
// with one kind of core has none slow. Intel's hybrid processors (performance and efficient cores) and AMD's with
// compact cores have: a pool of threads that all do the same heavy work is sized with plat_cpu_weighted, where a slow
// one counts half, so a 4 + 8 core laptop chip is not taken for a 12-core desktop one.
uint32_t plat_cpu_fast(uint32_t *slow);
uint32_t plat_cpu_weighted(void);         // fast + slow / 2, at most plat_cpu_usable
// DEBUG-HEAPCHECK: 1 when the process heap (the C runtime's malloc) is consistent. 0 when not: *at is then the end of
// the last entry a walk of the heap read before the break (the broken header lies there), *n the entries walked.
int plat_heap_check(uint64_t *at, uint64_t *n);
// The calling thread's CPU time so far in ticks of the cycle counter (Windows: QueryThreadCycleTime); 0: unknown.
uint64_t plat_thread_cycles(void);
// The calling thread does work nobody waits for (a reader in the background): on a processor with slower cores the
// system may keep it on those and at low clock (Windows: the thread's EcoQoS), away from the cores the frame needs.
// Does nothing on a processor with one kind of core.
void plat_thread_background(void);
// How many pause instructions make as long a spin as `ref` of them on the machine the spin lengths were tuned on
// (12.3 ns each, a Zen 5 core). The pause of Intel's cores since Skylake is two to three times longer, so a spin
// counted in pauses was that much longer there, and a waiter held its core that much longer before it slept.
uint32_t plat_spin_count(uint32_t ref);
// The calling thread gets a physical core to itself within the process: it runs on that core's logical processors and
// the process's other threads on the rest. Returns the core's index, or -1 where the system has no such placement
// (one core, or no CPU sets).
int plat_thread_own_core(void);
// On a processor with slower cores (platform.h plat_cpu_fast): 1 when the calling thread runs on one of them now, 0 on
// a fast one; -1 where it cannot tell (one kind of core, no way to ask). REKARINA_CPU_SLOW fakes the slow ones as well.
int plat_thread_on_slow_core(void);
// The calling thread keeps to the fastest cores from now on (Windows: its selected CPU sets; the process's other
// threads go on as before). 1 when placed, 0 where there is nothing to do or no way.
int plat_thread_fast_cores(void);
// The logical processors (of group 0, inside the process's affinity) under the largest level 3 cache, where that cache
// is at least two and a half times the smallest and serves 8 or more of them: a Ryzen X3D with two CCDs, the 3D V-Cache
// on one (96 MB against 32 MB). Not a laptop chip whose compact cores have half the cache of the others (16 MB against
// 8 MB, 4 cores under the larger), nor two CCDs of one size. 0 everywhere else. Read once.
uint64_t plat_cpu_cache_cores(void);
// The calling thread keeps to those processors from now on (Windows: its selected CPU sets; Linux: its affinity).
// 1 when placed, 0 where there is no such cache or no way.
int plat_thread_cache_cores(void);
int plat_process_affinity(uint64_t mask);   // every thread of the process to the processors in mask; 1 on success

// Interrupting a thread (kernel.c's asynchronous preemption). A thread makes its own handle; another thread stops it
// wherever it runs, reads where it is, may send it elsewhere, and lets it go on. While it is stopped the caller must not
// wait for anything the stopped thread could hold.
typedef struct PlatIntr PlatIntr;
PlatIntr *plat_intr_self(void);           // NULL on failure
void plat_intr_free(PlatIntr *t);
// Stops t and reads its instruction and stack pointers: 1 when stopped, 0 when it did not stop in time (a thread
// blocked in the OS); t then runs on untouched.
int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp);
// Lets a stopped t go on: at to when to is nonzero, else where it stopped. 0 when the redirection failed (t then goes
// on where it stopped).
int plat_intr_resume(PlatIntr *t, uint64_t to);

// Fibers: execution contexts with stacks of their own that threads switch between; a fiber may resume on another
// thread. Each switch keeps the callee-saved registers and the floating-point control state.
typedef struct PlatFiber PlatFiber;
PlatFiber *plat_fiber_self(void);         // the calling thread's own context as a fiber, once before its first switch
void plat_fiber_unself(void);             // the calling thread stops being a fiber (it is on its own context again)
// A fiber that runs fn(arg) on a stack of stack bytes (reserved, committed as it grows); fn never returns.
PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg);
void plat_fiber_switch(PlatFiber *to);    // from the fiber the calling thread runs
void plat_fiber_free(PlatFiber *f);       // a fiber nobody runs

// A jump back to a point saved earlier on the same thread, without unwinding the frames in between (no SEH, no C++
// cleanups): the kernel's ExitThread leaves the lifted frames this way. plat_jmp_save returns 0 when it saves and 1
// when plat_jmp_go comes back to it; the function that called it must still be running. It keeps the callee-saved
// registers and the floating-point control state. On Windows this is not the C runtime's setjmp: a non-unwinding
// setjmp leaves the buffer's frame 0, and the C runtime's longjmp ends the process with 0xc0000409 (fast fail 13) on
// such a buffer when Control Flow Guard is on for the process, which Exploit protection can force on any program.
#ifdef _WIN32
typedef struct { uint64_t gpr[10]; uint32_t mxcsr, fpcw; uint64_t pad; uint8_t xmm[160]; } PlatJmp;
int plat_jmp_save(PlatJmp *j) __attribute__((returns_twice, nothrow));
_Noreturn void plat_jmp_go(PlatJmp *j);
#else
#include <setjmp.h>
typedef struct { jmp_buf b; } PlatJmp;
#define plat_jmp_save(j) setjmp((j)->b)
#define plat_jmp_go(j) longjmp((j)->b, 1)
#endif
// Scheduling priority, Windows' seven levels: of the calling thread, or of t. On Linux a thread lowered without the
// right to raise its priority again (CAP_SYS_NICE, or an RLIMIT_NICE of 20) could never return to normal, and the
// runtime lowers threads that later take shared locks at normal priority; without that right every change is skipped
// and threads keep the normal priority. Levels above normal need the same right.
enum { PLAT_PRIO_IDLE = -15, PLAT_PRIO_LOWEST = -2, PLAT_PRIO_BELOW_NORMAL = -1, PLAT_PRIO_NORMAL = 0,
       PLAT_PRIO_ABOVE_NORMAL = 1, PLAT_PRIO_HIGHEST = 2, PLAT_PRIO_TIME_CRITICAL = 15 };
void plat_thread_priority(int prio);
void plat_process_priority(int level);    // the process's priority class: 0 normal, 1 above normal, 2 high
void plat_thread_set_priority(PlatThread *t, int prio);
int plat_thread_priority_get(void);       // the calling thread's level
void plat_yield(void);                    // gives the rest of the time slice to another ready thread
static inline void plat_pause(void) {     // spin-wait hint
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#endif
}

// ---- time
uint64_t plat_now_ns(void);               // monotonic, high resolution, arbitrary epoch
uint64_t plat_counter(void);              // the OS's raw monotonic counter (QPC on Windows), plat_counter_hz per second
uint64_t plat_counter_hz(void);
int plat_power_full(void);                // opts out of power throttling; 0 when the OS has no such control
// A minimum for the process's working set of mb MiB; 1 when set, 0 when refused or the OS has no such control (*err: the
// system's error code, 0 if none). Soft (hard 0; Windows: trimmed below it when memory runs short) or hard (never
// trimmed below it: the system takes other pages first).
int plat_ws_floor(uint64_t mb, int hard, unsigned long *err);
// Cold memory (memory.c "Cold memory given back"). plat_mem_resident: for each of n page addresses whether the page is
// in the process's working set (out[i] 1 or 0); 0 when that cannot be asked (Linux). plat_mem_trim: the committed
// pages of [addr, addr + n) leave the working set: they keep their contents and come back at their next use, from
// memory while the system has not given the page to something else; 1 when the range was taken whole, 0 when it has
// a page that is not committed (nothing is taken then) or the platform has no such call.
int plat_mem_resident(const uint64_t *pages, uint32_t n, uint8_t *out);
int plat_mem_trim(uint64_t addr, uint64_t n);
// One pass over the executable's file pages (its code and constants: its mappings that are not writable): each page the
// page cache holds is read once, so the system counts it as in use and takes other memory first when it runs short.
// *kept: the pages read, *mapped: the bytes looked at. 0 where the platform has no such pass (Windows: the working
// set's minimum, plat_ws_floor, keeps the game's pages).
int plat_code_touch(uint64_t *kept, uint64_t *mapped);
void plat_timer_1ms(void);                // asks the OS for timed waits accurate to 1 ms or better (call before threads)
// t * num / den for a fixed num / den without a 128-bit division per call (__udivti3 took 5% of the game's running
// samples through plat_now_ns and rt_ticks): t * q + (t * f >> 64) with q = num / den and f = (num % den) * 2^64 / den.
// Monotonic in t and at most one below the exact quotient while t * (num % den) / den fits 64 bits.
typedef struct { uint64_t q, f; } PlatScale;
static inline PlatScale plat_scale(uint64_t num, uint64_t den) {
    return (PlatScale){num / den, (uint64_t)(((unsigned __int128)(num % den) << 64) / den)};
}
static inline uint64_t plat_scaled(PlatScale s, uint64_t t) {
    return t * s.q + (uint64_t)(((unsigned __int128)t * s.f) >> 64);
}
void plat_sleep_ns(uint64_t ns);          // returns no earlier than ns later; overshoot well under 1 ms
// Sleeps about ns on the OS's high-resolution timer without spinning: wakes up to PLAT_WAIT_LATE_NS late, never early.
void plat_wait_ns(uint64_t ns);
#ifdef _WIN32
#define PLAT_WAIT_LATE_NS 500000u   // high-resolution waitable timer
#else
#define PLAT_WAIT_LATE_NS 60000u    // clock_nanosleep with a 1 us timer slack (plat_timer_1ms), scheduler wakeup
#endif
static inline uint64_t plat_now_ms(void) { return plat_now_ns() / 1000000u; }
void plat_sleep_ms(uint32_t ms);          // coarse sleep: the scheduler's granularity, no spinning

// ---- locks and condition variables. A PlatMutex is a reader-writer lock taken exclusively (plat_mutex_lock) or
// shared (plat_mutex_lock_shared), not recursive, like Windows' SRW lock it is on Windows. Zero-initialised storage is
// a valid unlocked lock and an empty condition variable (PLAT_MUTEX_INIT / PLAT_COND_INIT spell it).
typedef struct { void *p; } PlatMutex;
typedef struct { void *p; } PlatCond;
#define PLAT_MUTEX_INIT {0}
#define PLAT_COND_INIT {0}
void plat_mutex_init(PlatMutex *m);
void plat_mutex_lock(PlatMutex *m);
int plat_mutex_trylock(PlatMutex *m);     // 1 when acquired
void plat_mutex_unlock(PlatMutex *m);
void plat_mutex_lock_shared(PlatMutex *m);
int plat_mutex_trylock_shared(PlatMutex *m);   // 1 when acquired
void plat_mutex_unlock_shared(PlatMutex *m);
void plat_cond_init(PlatCond *c);
void plat_cond_wait(PlatCond *c, PlatMutex *m);   // m held exclusively
int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns);   // 0 on timeout (spurious wakeups return 1 too)
static inline int plat_cond_wait_ms(PlatCond *c, PlatMutex *m, uint32_t ms) {
    return plat_cond_wait_ns(c, m, (uint64_t)ms * 1000000u);
}
void plat_cond_signal(PlatCond *c);
void plat_cond_broadcast(PlatCond *c);
// A wait on a 32-bit word: returns at once when *w differs from expect, else sleeps until plat_addr_wake_all(w), the
// timeout (Windows counts whole milliseconds, rounded up) or a spurious wake; the caller looks at the word again.
// 0 when the system has no such wait (the caller then waits its own way).
int plat_addr_wait(uint32_t *w, uint32_t expect, uint64_t timeout_ns);
void plat_addr_wake_all(uint32_t *w);
// A loaded module's import of fn from dll (names; dll's case ignored) pointed at hook; *orig gets what it called before.
// 1 when the module is loaded and imports fn by name, else 0 (always 0 on Linux). For a test's diagnostics.
int plat_hook_import(const char *module, const char *dll, const char *fn, void *hook, void **orig);

// A mutex the thread that holds it may take again; unlocked as many times as locked. Zero-initialised is unlocked.
typedef struct { PlatMutex m; uint32_t owner, depth; } PlatRMutex;
#define PLAT_RMUTEX_INIT {PLAT_MUTEX_INIT, 0, 0}
void plat_rmutex_lock(PlatRMutex *m);
void plat_rmutex_unlock(PlatRMutex *m);
int plat_rmutex_trylock(PlatRMutex *m);   // 1 when acquired (or already this thread's)

// One-time initialisation: the first caller runs fn(arg), every other caller waits until it returned. Zero-initialised
// (PLAT_ONCE_INIT) has not run.
typedef struct { volatile int32_t state; } PlatOnce;
#define PLAT_ONCE_INIT {0}
void plat_once(PlatOnce *o, void (*fn)(void *arg), void *arg);

// An event: set wakes its waiters; an auto-reset event lets one waiter through and clears itself, a manual-reset one
// stays set until reset.
typedef struct { PlatMutex m; PlatCond c; int set, manual; } PlatEvent;
void plat_event_init(PlatEvent *e, int manual, int initially_set);
void plat_event_set(PlatEvent *e);
void plat_event_reset(PlatEvent *e);
void plat_event_wait(PlatEvent *e);
int plat_event_wait_ns(PlatEvent *e, uint64_t ns);   // 1 when the event was set, 0 on timeout

// ---- atomics: full barriers, explicit widths (Windows' Interlocked* operate on 32-bit LONG). The value returned is
// noted per function: new for inc/dec/add, previous for xadd/xchg/cas/or.
#define PLAT_SC __ATOMIC_SEQ_CST
static inline int32_t plat_inc32(volatile int32_t *p) { return __atomic_add_fetch(p, 1, PLAT_SC); }
static inline int32_t plat_dec32(volatile int32_t *p) { return __atomic_sub_fetch(p, 1, PLAT_SC); }
static inline int32_t plat_add32(volatile int32_t *p, int32_t v) { return __atomic_add_fetch(p, v, PLAT_SC); }
static inline int32_t plat_xadd32(volatile int32_t *p, int32_t v) { return __atomic_fetch_add(p, v, PLAT_SC); }
static inline int32_t plat_xchg32(volatile int32_t *p, int32_t v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline int32_t plat_cas32(volatile int32_t *p, int32_t xchg, int32_t cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}
static inline int64_t plat_inc64(volatile int64_t *p) { return __atomic_add_fetch(p, 1, PLAT_SC); }
static inline int64_t plat_dec64(volatile int64_t *p) { return __atomic_sub_fetch(p, 1, PLAT_SC); }
static inline int64_t plat_add64(volatile int64_t *p, int64_t v) { return __atomic_add_fetch(p, v, PLAT_SC); }
static inline int64_t plat_xadd64(volatile int64_t *p, int64_t v) { return __atomic_fetch_add(p, v, PLAT_SC); }
static inline int64_t plat_xchg64(volatile int64_t *p, int64_t v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline int64_t plat_or64(volatile int64_t *p, int64_t v) { return __atomic_fetch_or(p, v, PLAT_SC); }
static inline int64_t plat_cas64(volatile int64_t *p, int64_t xchg, int64_t cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}
static inline void *plat_xchgp(void *volatile *p, void *v) { return __atomic_exchange_n(p, v, PLAT_SC); }
static inline void *plat_casp(void *volatile *p, void *xchg, void *cmp) {
    __atomic_compare_exchange_n(p, &cmp, xchg, 0, PLAT_SC, PLAT_SC);
    return cmp;
}

// ---- virtual memory: ranges reserved at fixed addresses below 2^39, their pages committed, decommitted and protected
// at 4 KiB granularity.
enum { PLAT_PROT_NONE, PLAT_PROT_READ, PLAT_PROT_RW };
enum { PLAT_MEM_FREE = -2, PLAT_MEM_RESERVED = -1 };   // plat_mem_state besides PLAT_PROT_* for committed pages
// Reserves [addr, addr + n) inaccessible, exactly there: 0 when any of it is taken. watch: writes to its pages are
// tracked for plat_mem_written.
int plat_mem_reserve(uint64_t addr, uint64_t n, int watch);
// n bytes of read-write memory anywhere, zero, backed only as pages are first written (plat_mem_protect may seal them);
// NULL on failure. Kept until exit.
void *plat_mem_alloc(size_t n);
int plat_mem_commit(uint64_t addr, size_t n);             // read-write pages inside a reserved range; 1 on success
int plat_mem_decommit(uint64_t addr, uint64_t n);          // contents dropped: committed again, the pages read zero
int plat_mem_protect(uint64_t addr, uint64_t n, int prot); // committed pages only; 1 on success
// 1 and protected when every page of the range is committed; 0 and unchanged when one is not. No state walk.
int plat_mem_protect_committed(uint64_t addr, uint64_t n, int prot);
// One committed page: protected to `to` and 1 when it had the protection `from`; left as it was and 0 otherwise. No
// state walk (plat_mem_state measures the whole run of equal pages, milliseconds inside a large read-write run).
int plat_mem_protect_page_from(uint64_t addr, int from, int to);
// The same for up to `pages` pages from addr on with one protection change: how many pages from addr on had `from`
// and now have `to` (0: the first one had another protection or is not committed).
uint32_t plat_mem_protect_run_from(uint64_t addr, uint32_t pages, int from, int to);
// The page at addr: PLAT_PROT_* when committed, else PLAT_MEM_RESERVED or PLAT_MEM_FREE (not reserved by us). *end
// gets the end of the run of pages in the same state, at most limit.
int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end);
// The same for a caller that walks [addr, limit) run by run: *end may come before the run's real end, never after it,
// and the call costs no more than the pages it reports (plat_mem_state on a large run costs its whole length).
int plat_mem_state_walk(uint64_t addr, uint64_t limit, uint64_t *end);
// The pages of a watched reservation written since the last reset, up to max page addresses into pages, in address
// order; reset: those reported start over as unwritten. UINT64_MAX when writes to the range are not tracked.
uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset);
// Driver-backed memory. Replaces the committed, unbacked pages of [addr, addr + n) (both page aligned, inside a watched
// reservation) by memory the caller maps over them, keeping the write watch working: a mapping the kernel's write
// protection cannot cover (a GPU driver's) is tracked by a dirty bit per page instead, and plat_mem_written answers from
// it. place(ctx) runs with the pages read-only and every writer to them held; it copies the bytes out of the range, maps
// the new memory over it (mmap MAP_FIXED semantics, as vkMapMemory2 with VK_MEMORY_MAP_PLACED_BIT_EXT) and returns 1.
// Pages the write watch reported written before stay dirty. 0 and nothing changed when place fails, a page is not
// committed or already backed, the write watch is unavailable, or the host cannot do this (Windows).
int plat_mem_back(uint64_t addr, uint64_t n, int (*place)(void *ctx), void *ctx);
// The reverse, for the range of one plat_mem_back call: the writers are held, the bytes go to fresh anonymous memory
// that replaces the range, the write watch covers it again (pages not dirty stay unwritten), and release(ctx) runs
// after the copy and must leave [addr, addr + n) mapped (a placed map's unmap with the reserve bit does). Protections
// set meanwhile (plat_mem_protect) are kept. 0 and unchanged when release fails or a page is not backed.
int plat_mem_unback(uint64_t addr, uint64_t n, int (*release)(void *ctx), void *ctx);
// Linux: driver-backed pages opened by whole runs and closings that failed, both at the process's limit of memory
// mappings (linux.c bk_open_wide). Not on Windows.
void plat_mem_map_limit_events(uint64_t *wide_opens, uint64_t *close_fails);
// Linux: the write watch of driver-backed pages since the last call (linux.c, "Hot blocks" and the ds_ counters): write
// faults and the time in their handler, closing protections and the pages they closed, resets' scans and their time,
// pages reported while kept open, pages that turned hot; and the settings. Not on Windows.
typedef struct {
    uint64_t faults, fault_ns, closes, closed_pages, scans, scan_ns, kept_pages, heated_pages, cooled_pages;
    int hot_after, hot_keep, block_pages;
} PlatDirtyStats;
void plat_mem_dirty_stats(PlatDirtyStats *s);
// Linux: a driver-backed page reported written at `after` resets in a row stays open and reported written for `keep`
// checks (0 after: every reset closes what it reports, as before 2.0.5-rc.8). Not on Windows.
void plat_mem_dirty_hot(int after, int keep);
// Linux: the pages of [addr, addr + n) never turn hot (the storage of a texture the GPU draws into, whose CPU writes
// must count only when they happen). One hot now stays dirty until the next check reports it and closes it. Not on
// Windows.
void plat_mem_dirty_cold(uint64_t addr, uint64_t n);
// A write that faulted on a read-only page at addr goes to fn first; fn returns 1 when it made the page writable and
// the write should run again, 0 to let the fault go on (to the crash handler). One hook per process.
void plat_mem_fault_hook(int (*fn)(uint64_t addr));
// Any access violation (read, write or execute) goes to fn first, with the access kind (0 read, 1 write, 8 execute)
// and the faulting instruction's offset in the executable (~0 outside it); 1 retries the access. Registered last,
// so it runs before the write hook above and the crash handler.
void plat_mem_access_hook(int (*fn)(uint64_t addr, int kind, uint64_t rva));
// A read or write that faulted at addr goes to fn (a page left reserved to be committed at its first use); fn returns 1
// when it committed the page and the access should run again. Registered after the write hook, so it runs before that
// one and the crash handler; an access hook registered later runs first and passes a reserved page on. 1 when the
// platform installed it, 0 when it has no such hook (the caller then commits up front). One hook per process.
int plat_mem_commit_hook(int (*fn)(uint64_t addr));
// Starts this program again with the same arguments and ends this process with the new one's exit code (Windows), or
// replaces this process with it (Linux). Environment changes made before the call are passed on.
_Noreturn void plat_reexec(void);

// A crash goes to fn, which reports it and must end the process. The write-fault hook above runs first.
// - A fault in this executable's own code (an access violation, an illegal instruction, a division by zero, a stack
//   overflow) is reported as it happens.
// - A fault in another module (a GPU driver, a system library) is reported only when nothing handles it: on Windows
//   from the unhandled-exception filter, with the return addresses in this executable on the faulting thread's stack,
//   so the report shows which host call ran into the driver; on Linux from the signal handler, without frames. Drivers
//   that raise and catch their own exceptions never reach fn.
// - On Windows abort() (a failed assert, std::terminate) and an invalid parameter to a C runtime function go there
//   too, with the host frames in this executable: the C runtime ends the process for both with 0xc0000409 and no
//   exception.
typedef struct {
    const char *what;          // "access violation", "illegal instruction", ...
    uint32_t code;             // the Windows exception code or the signal number
    uintptr_t rip, offset;     // the faulting instruction, and its offset in its module
    int access;                // the data access that faulted: 0 read, 1 write, 8 execute; -1 when not an access
    uint64_t addr;             // its address when access >= 0
    int nframes;               // return addresses in this executable, innermost first: for abort and invalid parameter
    uintptr_t frames[16];      // (rip is frames[0]) and for a fault in another module; 0 for a fault in this one
    const char *module;        // the module holding rip: NULL for this executable, "" for none (a jump to address 0)
    uint64_t sp, stack_lo, stack_hi;   // the faulting thread's stack pointer and its stack's reservation; 0 when unknown
} PlatCrash;
void plat_crash_hook(void (*fn)(const PlatCrash *c));
int plat_mem_read(uint64_t addr, void *out, size_t n);    // copies n bytes, 0 instead of faulting on unmapped memory
int plat_mem_readable(uint64_t addr, uint64_t n);         // every page of [addr, addr + n) can be read; no fault
void *plat_aligned_alloc(size_t size, size_t align);      // free with plat_aligned_free; NULL on failure
void plat_aligned_free(void *p);

// ---- process
_Noreturn void plat_exit(int code);       // ends the process at once: other threads stop, no atexit handlers run
// A function plat_exit and plat_terminate call first (at most 8; each once, in the order given): what must be undone at
// every orderly end, the crash handler's plat_exit(71) included (a process that dies without one leaves it undone).
void plat_on_exit(void (*fn)(void));
void plat_exit_hooks(void);
// ends the process from any thread without the libraries' own ends (DLL detach): what plat_exit runs may wait on a
// thread that never comes back (TerminateProcess on Windows, _exit on Linux)
_Noreturn void plat_terminate(int code);
int plat_setenv(const char *name, const char *value);    // value NULL removes it; 1 on success
uint32_t plat_process_id(void);
// CPU time of the process since it started (user and kernel), and wall time since it started, in ns; 0 when unknown.
uint64_t plat_process_cpu_ns(void);
uint64_t plat_process_uptime_ns(void);
// When the machine last started, in seconds since 1970 (the wall clock less the time since boot, sleep included); 0
// when unknown. Two reads in one boot agree within a few seconds unless the clock was set in between.
int64_t plat_boot_time_s(void);
uint64_t plat_unix_time_ns(void);         // wall clock, ns since 1970
void plat_local_time(struct tm *out);      // the wall clock now in the local time zone
int plat_localtime(int64_t unix_s, struct tm *out);   // a POSIX time in the local time zone; 0 out of range
int plat_gmtime(int64_t unix_s, struct tm *out);      // the same in UTC
long plat_tz_west(void);                  // the local zone's standard offset, seconds west of UTC (UTC-5: 18000)

// Runs this executable again with the same arguments and env_name=env_value added to its environment, for probes that
// expect the child to stop with a fatal. Its stdout and stderr go into out (NUL-terminated, the rest discarded); waits
// at most timeout_ms (0: no limit) and kills it after that. Returns the exit code, -1 when it could not start.
int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms);

// ---- randomness
int plat_random(void *out, size_t n);     // cryptographically random bytes; 1 on success

// ---- files. Paths are UTF-8 with either separator; each implementation converts to what the OS wants.
int plat_file_exists(const char *path);                   // 1 for a file (not a directory)
int plat_dir_exists(const char *path);                    // 1 for a directory
// Calls fn for each entry of dir but "." and "..", with its UTF-8 name and whether it is a directory, until fn returns
// nonzero; the count of entries passed to fn, -1 when dir cannot be read.
int plat_dir_each(const char *dir, int (*fn)(const char *name, int is_dir, void *ctx), void *ctx);
// path made absolute against the working directory (not resolved further); 0 when it does not fit cap.
int plat_full_path(const char *path, char *out, size_t cap);
void plat_file_mkdir_p(const char *path);                 // creates every missing directory of path, itself included
// Whole file into a malloc'd buffer with a NUL after the last byte; NULL when missing, empty or over 1 GiB.
uint8_t *plat_file_read(const char *path, uint64_t *size);
int plat_file_write(const char *path, const void *data, size_t n);   // create or truncate; 1 when all n bytes landed
int plat_file_replace(const char *from, const char *to);  // rename, replacing to (write-through); 1 on success
int plat_file_replace_lazy(const char *from, const char *to);   // the same without waiting for the disk
int plat_file_write_lazy(const char *path, const void *data, size_t n);   // written whole, then renamed; not flushed
// Writes path.<pid>.<tid>.tmp, flushes it to the disk and renames it over path: a crash leaves the old file or the new
// one, never a torn or zero-filled one. 1 on success.
int plat_file_write_atomic(const char *path, const void *data, size_t n);
int plat_file_flush(const char *path);                   // flushes a written file's data to the disk; 1 on success
int plat_file_sync(FILE *f);                              // fflush, then the file's data to the disk; 1 on success
// fseek and ftell with 64-bit offsets (a long is 32 bits on Windows).
#ifdef _WIN32
static inline int plat_fseek64(FILE *f, int64_t off, int whence) { return _fseeki64(f, off, whence); }
static inline int64_t plat_ftell64(FILE *f) { return _ftelli64(f); }
#else
static inline int plat_fseek64(FILE *f, int64_t off, int whence) { return fseeko(f, (off_t)off, whence); }
static inline int64_t plat_ftell64(FILE *f) { return (int64_t)ftello(f); }
#endif
void plat_file_delete(const char *path);
int plat_file_truncate(const char *path, uint64_t size);  // 1 on success
int64_t plat_file_size(const char *path);                 // bytes of a file, -1 when missing or unreadable
// When the file was made and last written, in seconds since 1970 (UTC); 0 when unknown.
int plat_file_times(const char *path, int64_t *created, int64_t *written);
// What the system recorded from `since` (seconds since 1970, UTC) on that explains a program that stopped without a
// word: on Windows its event logs' application errors and hangs of the exe named exe (Application 1000, 1002), Windows
// Error Reporting's records of them and of kernel events such as a display driver's reset (1001), display driver
// resets (Display 4101, nvlddmkm, amdkmdag), stop errors (BugCheck 1001) and unexpected restarts (Kernel-Power 41,
// EventLog 6008). One line per event into out, at most max of them; returns the count (0 elsewhere or when none).
int plat_os_events(int64_t since, const char *exe, char *out, size_t size, int max);
int plat_file_set_readonly(const char *path, int on);     // sets or clears the read-only attribute; 1 on success
// A file that only grows and other processes may read meanwhile: each write lands whole at its end, from any thread,
// and reaches the file even if the process dies right after (no user-space buffer, no flush to the disk).
typedef struct PlatAppend PlatAppend;
PlatAppend *plat_append_open(const char *path);           // creates or truncates path; NULL on failure
// path for appends, created when missing and kept as it is otherwise; other processes may append to it at the same time
PlatAppend *plat_append_shared(const char *path);
int plat_append_write(PlatAppend *f, const void *data, size_t n);   // 1 when all n bytes landed
// Calls cb(name, ctx) for each file in dir whose name ends in ext (".in"); name has no directory part. cb returns 0 to
// stop. Returns 0 when dir cannot be listed.
int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx);
// Open files for positional reads: any thread, in parallel on one handle, no file pointer.
typedef struct PlatFile PlatFile;
PlatFile *plat_file_open(const char *path);               // read-only; NULL when missing or unreadable
// The same without the OS's file cache (reads go to the disk into the buffer): offsets, sizes and buffers aligned to
// the sector size.
PlatFile *plat_file_open_unbuffered(const char *path);
void plat_file_close(PlatFile *f);
// Bytes read at off (0 at or past the end of the file), -1 on an I/O error, -2 when the OS refused to write into buf
// (a read-only page).
int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off);
// What changes when the file is replaced or written: its volume, file id, size, last write and creation (on Linux,
// status change) times in the OS's units. 0 on failure.
typedef struct { uint64_t volume, file_id, size, write_time, create_time; } PlatFileId;
int plat_file_id(PlatFile *f, PlatFileId *out);
const void *plat_file_map(PlatFile *f);                   // a read-only view of the whole file, kept until exit; NULL
// A large file read or written through a view instead of a buffer of its size: its pages are the file's (the OS may
// drop or write them out under memory pressure) and count against no commit charge. plat_view_open: the whole of an
// existing file, read-only (*data, *size). plat_view_create: a new file of size bytes at path (replaced if there),
// writable. plat_view_close: for a created view, its data to the disk and the file cut to keep bytes (1 on success);
// for an opened one keep is ignored. NULL / 0 on failure.
typedef struct PlatView PlatView;
PlatView *plat_view_open(const char *path, const void **data, uint64_t *size);
PlatView *plat_view_create(const char *path, uint64_t size, void **data);
int plat_view_close(PlatView *v, uint64_t keep);

// ---- the host file system under the game's save data (fs_host.c). Calls that can fail return PLAT_FS_OK (0) or the
// reason; other processes may open the same files meanwhile.
enum { PLAT_FS_OK, PLAT_FS_NOT_FOUND, PLAT_FS_EXISTS, PLAT_FS_NOT_EMPTY, PLAT_FS_BUSY, PLAT_FS_ERROR };
enum { PLAT_FS_MISSING = -1, PLAT_FS_FILE, PLAT_FS_DIR, PLAT_FS_LINK };   // plat_fs_kind; LINK: a symbolic link or
                                                                         // reparse point, never followed
int plat_fs_kind(const char *path);
int plat_fs_os_error(void);   // the OS error code (GetLastError, errno) of this thread's last failed plat_fs_* call
int plat_last_os_error(void);   // GetLastError / errno now: right after a failed call of this thread, its reason
int plat_fs_mkdir(const char *path);                      // PLAT_FS_EXISTS when something is there
int plat_fs_rmdir(const char *path);                      // an empty directory (a read-only one too), or a link to one
int plat_fs_unlink(const char *path);                     // a file or a link; a read-only one too
// Renames a file or directory; never replaces (PLAT_FS_EXISTS). durable: the change is on the disk at return.
int plat_fs_rename(const char *from, const char *to, int durable);
int plat_fs_link(const char *existing, const char *path); // a hard link
int plat_fs_links(const char *path);                      // the file's hard link count, 0 when unknown
void plat_fs_sync_dir(const char *path);                  // a directory's entries to the disk, as far as the FS allows
// Why dir could not be renamed, for the log: into out "no permission to rename it" when this process may not delete
// it, else the programs holding a file under it ("explorer.exe 1234, ..."), else an empty string. Windows refuses to
// rename a directory with any file open under it; elsewhere out is always empty.
void plat_fs_busy_reason(const char *dir, char *out, size_t cap);
// cb(name, kind, size, ctx) for each entry of dir but "." and ".."; cb returns 0 to stop. The listing's error.
int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx);
// An existing file for reading and, with write, writing; *err (may be NULL) gets the reason on failure.
PlatFile *plat_fs_open(const char *path, int write, int *err);
PlatFile *plat_fs_create(const char *path, int *err);     // a new file for writing; PLAT_FS_EXISTS when there
// A file for reading and writing that no other process may write while this handle is open (others may read it),
// created when missing; PLAT_FS_BUSY when another process has it open for writing (on Linux: holds its lock).
PlatFile *plat_fs_open_sole(const char *path, int *err);
int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off);   // bytes written, -1 on error
int plat_file_set_size(PlatFile *f, uint64_t size);       // PLAT_FS_*
int plat_file_fsync(PlatFile *f);                         // the file's data to the disk; 1 on success
int plat_temp_dir(char *out, size_t cap);                 // the user's temporary directory, no trailing separator
int plat_exe_path(char *out, size_t cap);                 // path of the running executable; 0 on failure
uintptr_t plat_exe_base(void);                            // where the executable is loaded
// The module (executable or library) holding code address addr: its file name without directories into name, its load
// address into *base. 0 when none.
int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base);
#define PLAT_PATH_MAX 1024   // path buffers of the runtime
#ifdef _WIN32
#define PLAT_EXE_SUFFIX ".exe"   // of the programs the runtime starts (totk_xlate)
#else
#define PLAT_EXE_SUFFIX ""
#endif
// The last directory separator in path ('/' or '\\'), NULL when there is none.
static inline char *plat_last_sep(const char *path) {
    char *last = NULL;
    for (const char *p = path; *p; p++)
        if (*p == '/' || *p == '\\') last = (char *)p;
    return last;
}
// Environment variable as UTF-8 into out; its length, or 0 when unset, empty or too long for cap.
size_t plat_getenv(const char *name, char *out, size_t cap);
// The user's UI language as a BCP-47 tag ("ru-RU", "en-US"); "" when the system gives none. Valid for the process.
const char *plat_ui_language(void);
// The user's regional format (locale) as a BCP-47 tag; "" when the system gives none. Valid for the process.
const char *plat_user_locale(void);
uint32_t plat_thread_id(void);                            // id of the calling thread, for unique file names
// A system font file with the glyphs of a catalog language ("ja", "ko", "zh-Hans", "zh-Hant"): the menu shows each
// language's name in its own script. Copies the UTF-8 path into out; 0 when the system has none.
int plat_font_path(const char *lang, char *out, size_t cap);
// The operating system and its build ("Windows 10.0.28000") into out; 0 when unknown.
int plat_os_version(char *out, size_t cap);
int plat_gpu_scheduling(void);   // Windows' hardware-accelerated GPU scheduling: 1 on, 0 off, -2 the driver cannot, -1 unknown
const char *plat_gpu_scheduling_words(void);   // that answer for the log (", hardware-accelerated GPU scheduling on"), or ""
int plat_machine_name(char *out, size_t cap);            // the firmware's product name (SMBIOS, DMI); 0: unknown
int plat_is_wine(void);                                   // 1 when the Windows build runs under Wine; 0 elsewhere
// The file the process's stderr (the log) goes to, as a UTF-8 path; 0 when stderr is not a file (a console, a pipe).
int plat_stderr_path(char *out, size_t cap);
// Lets go of a console that this process alone is attached to: the one Windows makes for a console program opened from
// Explorer or a shortcut, which showed the log beside the game's window. A console shared with the shell that started
// the game (cmd, PowerShell, a script) stays. 1 when it let one go; 0 elsewhere.
int plat_console_release(void);

// ---- desktop: the in-game menu's "Copy system info" and "Open log folder"
int plat_clipboard_set(const char *utf8);                 // replaces the clipboard's text; 1 on success
int plat_open_folder(const char *path);                   // shows the folder in the file manager; 1 on success
// A modal message box with an error icon, over every window (UTF-8 title and text); returns when it is closed. Windows
// only: 0 elsewhere (the caller's message is in the log).
int plat_message_box(const char *title, const char *text);

// ---- dynamic libraries: a library some machines lack (a GPU vendor's), loaded at run time. A bare name is searched
// in the system directories only. NULL when missing.
void *plat_lib_open(const char *name);
void *plat_lib_sym(void *lib, const char *name);
// A library beside the executable, by its full path (no other folder is searched for it); on Windows its own imports come
// from its folder and System32, and a file that is no usable DLL fails here without the system's error box. NULL when
// it does not load; *missing (when not NULL) is 1 when the file is not there.
void *plat_lib_open_beside(const char *name, int *missing);

// ---- the volume the system gives a playback device (read only): the first active playback device whose name holds one
// of names[0..n-1], its volume 0..1 and mute, and its name into found. 1 when found and read; 0 elsewhere (not Windows).
int plat_audio_out_volume(const char *const *names, int n, float *volume, int *muted, char *found, size_t cap);

// ---- machine load for the performance overlay (perfmon.c's sampling thread; each call can take milliseconds). A number
// the system does not give is -1.
typedef struct PlatLoad PlatLoad;
// Opens the counters: CPU times, the thermal zones, and the GPU engine and memory counters of the adapter whose LUID is
// gpu_luid (8 bytes, Vulkan's deviceLUID; NULL: the busiest adapter) or, where the system names GPUs by PCI address,
// on PCI bus pci_bus (-1: unknown). Never NULL.
PlatLoad *plat_load_open(const uint8_t *gpu_luid, int pci_bus);
void plat_load_close(PlatLoad *l);
// Since the previous call on l (the first call gives -1): CPU use of the machine and of this process, percent of all
// logical processors, and the hottest ACPI thermal zone in degrees Celsius.
void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c);
// Since the previous call on l: the busiest GPU engine type in percent (as Task Manager shows it), and the adapter's
// dedicated memory in use in MB. Any GPU vendor.
void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb);
// Physical memory in MB: in use and installed on the machine, and this process's working set.
void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb);
// Commit charge in MB: this process's private bytes, the system's commit in use and its limit (RAM plus page files).
// An allocation fails when the system's reaches the limit, however much physical memory is free. -1 when unknown.
void plat_commit_info(double *proc_mb, double *used_mb, double *limit_mb);
// This process's memory in bytes: resident (the working set) and private (Windows: committed private bytes; Linux: the
// resident anonymous pages). 0 when unknown.
void plat_process_memory(uint64_t *resident, uint64_t *private_bytes);

// ---- child processes: a program with stdin and stdout piped to us (stderr discarded), no console window.
typedef struct PlatChild PlatChild;
// Starts "exe" followed by arg (arg may be NULL). NULL on failure; *err (may be NULL) gets the OS error code.
// Children start one at a time so none inherits another pipe ends.
PlatChild *plat_child_start(const char *exe, const char *arg, uint32_t *err);
void plat_child_stop(PlatChild *c);                       // kills the child and frees c
int plat_child_write(PlatChild *c, const void *data, size_t n);   // 1 when all n bytes were written
long plat_child_read(PlatChild *c, void *buf, size_t cap);        // bytes read (at least 1); 0 or negative: pipe broke
long plat_stdin_read(void *buf, size_t cap);              // this process's standard input, raw; 0 or negative at its end

// ---- local IPC: a stream connection to another program of this machine, one listen location per name (Discord's
// Rich Presence, discord_rpc.c). On Windows the named pipe \\.\pipe\<name>; on Linux the Unix domain socket
// <dir>/<name> with <dir> the first of $DISCORD_IPC_PATH, $XDG_RUNTIME_DIR, $TMPDIR and /tmp that has one.
typedef struct PlatIpc PlatIpc;
PlatIpc *plat_ipc_connect(const char *name);   // NULL when nothing listens under that name
// Up to n bytes, waiting at most ms for the first of them: bytes read, 0 none in time, -1 the connection broke.
// The rest of what the peer wrote may still be in its buffer: a caller that needs a whole frame loops.
int plat_ipc_read(PlatIpc *p, void *buf, size_t n, uint32_t ms);
int plat_ipc_write(PlatIpc *p, const void *buf, size_t n);   // 1 when all n bytes were written, 0 the connection broke
void plat_ipc_close(PlatIpc *p);

// ---- restart: this program again, in a new process that starts once this one is gone
// Starts this executable again with the same command line, environment and working folder, and no handle of this
// process. 1 when it started; the caller then exits.
int plat_restart(void);
// Starts argv[0] with the arguments argv[1..] (NULL-terminated, UTF-8) in folder cwd, detached from this process: no
// console, no handle of this one. 1 when it started (the setup window that rebuilds the game, runtime/cheats.c).
int plat_spawn(const char *const *argv, const char *cwd);
// In a process plat_restart started: waits, at most timeout_ms, until the process that started it has exited. 1 after
// the wait, -1 on timeout, 0 when there is nothing to wait for (not started by plat_restart, or that process is gone).
int plat_restart_wait(uint32_t timeout_ms);
