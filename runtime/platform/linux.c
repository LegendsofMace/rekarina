// Linux implementation of platform.h: pthreads, CLOCK_MONOTONIC, futex locks and condition variables, POSIX files,
// /proc and sysfs for the load counters, posix_spawn for child processes.
#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <link.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/userfaultfd.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <SDL3/SDL_clipboard.h>

#include "platform.h"

// The write-watch ABI of Linux 6.7 (uapi linux/fs.h and linux/userfaultfd.h), for headers older than it: the release
// builds against the Steam Runtime's 5.10 headers and runs on newer kernels. The kernel refuses what it lacks at run time.
#ifndef PAGEMAP_SCAN
struct page_region {
    __u64 start;
    __u64 end;
    __u64 categories;
};
struct pm_scan_arg {
    __u64 size;
    __u64 flags;
    __u64 start;
    __u64 end;
    __u64 walk_end;
    __u64 vec;
    __u64 vec_len;
    __u64 max_pages;
    __u64 category_inverted;
    __u64 category_mask;
    __u64 category_anyof_mask;
    __u64 return_mask;
};
#define PAGEMAP_SCAN _IOWR('f', 16, struct pm_scan_arg)
#define PAGE_IS_WRITTEN (1 << 1)
#define PAGE_IS_PRESENT (1 << 3)
#define PAGE_IS_SWAPPED (1 << 4)
#define PAGE_IS_PFNZERO (1 << 5)
#define PM_SCAN_WP_MATCHING (1 << 0)
#define PM_SCAN_CHECK_WPASYNC (1 << 1)
#endif
#ifndef UFFD_FEATURE_WP_ASYNC
#define UFFD_FEATURE_WP_UNPOPULATED (1 << 13)
#define UFFD_FEATURE_WP_ASYNC (1 << 15)
#endif
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif

extern char **environ;

// ---- threads

struct PlatThread {
    pthread_t t;
    PlatThreadFn fn;
    void *arg;
    volatile int32_t tid;   // the kernel's id once the thread runs, for plat_thread_set_priority
    char name[16];          // the kernel keeps 15 characters
};

// A signal stack for the calling thread, so the fault and crash handlers still run when its own stack is exhausted.
// Never freed: threads that end are few, and a stack freed while a handler might run on it would be worse.
static void alt_stack(void) {
    stack_t cur;
    if (!sigaltstack(NULL, &cur) && !(cur.ss_flags & SS_DISABLE)) return;
    size_t size = 64 << 10;   // a signal frame with the AVX-512 state takes several KiB
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return;
    stack_t ss = {.ss_sp = p, .ss_size = size};
    sigaltstack(&ss, NULL);
}

static void *thread_main(void *p) {
    PlatThread *t = p;
    alt_stack();
    __atomic_store_n(&t->tid, (int32_t)syscall(SYS_gettid), __ATOMIC_RELEASE);
    if (t->name[0]) pthread_setname_np(pthread_self(), t->name);
    t->fn(t->arg);
    return NULL;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    return plat_thread_new_ex(fn, arg, name, 0);
}

// glibc carves a thread's static TLS (every loaded object's PT_TLS block) out of the stack it is given, and refuses with
// EINVAL a stack too small to hold it. The game's TLS is about 3 MiB (the build of 2026-11-19: memsz 0x2d68c0), so on
// Linux every thread asked with a smaller stack never started: the update check at every start, the problem report from
// the menu (made on the menu's thread instead), the warp report, frame generation's capture writer, and every compute
// pipeline built in play (built on the replay thread instead: "a compute pipeline in play ... build 27.4 ms", a Steam
// Deck's log, 2026-12-01). A size asked for is the stack the thread's own code gets; the TLS comes on top.
static int tls_sum(struct dl_phdr_info *i, size_t n, void *d) {
    (void)n;
    for (int k = 0; k < i->dlpi_phnum; k++)
        if (i->dlpi_phdr[k].p_type == PT_TLS) *(size_t *)d += i->dlpi_phdr[k].p_memsz + i->dlpi_phdr[k].p_align;
    return 0;
}
static size_t tls_static_bytes(void) {
    static size_t bytes;
    static int done;
    if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) {   // the same answer from any thread: a race only repeats the walk
        size_t s = 0;
        dl_iterate_phdr(tls_sum, &s);
        __atomic_store_n(&bytes, s, __ATOMIC_RELAXED);
        __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    }
    return __atomic_load_n(&bytes, __ATOMIC_RELAXED);
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    if (name) snprintf(t->name, sizeof t->name, "%s", name);
    pthread_attr_t a;
    pthread_attr_init(&a);
    // The stack is mapped lazily, as Windows reserves it: only the pages a thread touches cost memory. The static TLS
    // and the thread's own bookkeeping come on top of the size asked for (tls_static_bytes).
    size_t want = (stack ? stack : PLAT_STACK_DEFAULT) + tls_static_bytes() + (64u << 10);
    want = (want + 0xffff) & ~(size_t)0xffff;
    pthread_attr_setstacksize(&a, want);
    int e = pthread_create(&t->t, &a, thread_main, t);
    pthread_attr_destroy(&a);
    if (e) { free(t); errno = e; return NULL; }   // the reason, for the caller's log
    return t;
}

static int read_u64_file(const char *path, uint64_t *v);

// The physical core of each logical processor is in /sys/devices/system/cpu/cpu<n>/topology/core_id together with its
// package; the lowest-numbered processor of each (package, core) pair is the core's first.
int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    cpu_set_t set;
    *all = *first = 0;
    if (sched_getaffinity(0, sizeof set, &set)) return 0;
    int cores = 0;
    uint64_t seen[64][2];
    for (int i = 0; i < 64; i++) {
        if (!CPU_ISSET(i, &set)) continue;
        *all |= 1ull << i;
        uint64_t core = 0, pkg = 0;
        char path[96];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_id", i);
        if (!read_u64_file(path, &core)) core = (uint64_t)i;
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/physical_package_id", i);
        read_u64_file(path, &pkg);
        int k = 0;
        while (k < cores && (seen[k][0] != core || seen[k][1] != pkg)) k++;
        if (k == cores) seen[cores][0] = core, seen[cores][1] = pkg, cores++, *first |= 1ull << i;
    }
    return cores;
}

// Linux has no process-wide affinity: each thread of /proc/self/task gets the mask, and threads started later inherit
// it from the thread that starts them.
int plat_thread_own_core(void) { return -1; }
int plat_thread_on_slow_core(void) { return -1; }   // not asked: the scheduler places by load (plat_thread_background)
int plat_thread_fast_cores(void) { return 0; }

int plat_process_affinity(uint64_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    DIR *d = opendir("/proc/self/task");
    if (!d) return 0;
    int ok = 1;
    for (struct dirent *e; (e = readdir(d));)
        if (e->d_name[0] != '.' && sched_setaffinity((pid_t)atoi(e->d_name), sizeof set, &set)) ok = 0;
    closedir(d);
    return ok;
}

// DEBUG-STALLWATCH: not on Linux (win32.c plat_cpu_cycles)
int plat_cpu_cycles(uint64_t *idle, uint64_t *proc, uint64_t *tsc, int *ncpu) {
    *idle = *proc = *tsc = 0;
    *ncpu = 0;
    return 0;
}

// DEBUG-CPUWATCH: not on Linux (win32.c plat_cpu_dpc)
int plat_cpu_dpc(uint64_t *dpc, uint64_t *intr, int max) {
    (void)dpc, (void)intr, (void)max;
    return 0;
}

// The first field of /proc/self/task/<tid>/schedstat is the time the thread has run, in ns.
uint64_t plat_thread_cpu_ns(uint32_t tid) {
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%u/schedstat", tid);
    FILE *f = fopen(path, "r");
    unsigned long long ns = 0;
    if (f) {
        if (fscanf(f, "%llu", &ns) != 1) ns = 0;
        fclose(f);
    }
    return ns;
}

// ---- thread interruption: a signal handshake in place of Windows' SuspendThread / Get/SetThreadContext.
// The caller moves the handle from IDLE to REQ and signals the thread. The thread's handler stores where it was and
// moves REQ to STOPPED, then spins until the caller moves it on to GO (with the redirect in to), changes its own
// return context, and goes back to IDLE. A caller that sees no STOPPED within INTR_WAIT_NS (the thread is blocked in
// the kernel and runs no handler) takes REQ back to IDLE; a handler that then finds IDLE returns at once.
enum { INTR_IDLE, INTR_REQ, INTR_STOPPED, INTR_GO };
#define INTR_WAIT_NS 200000u

struct PlatIntr {
    pthread_t pt;
    volatile int32_t state;
    uint64_t rip, rsp, to;
};

static __thread PlatIntr *intr_me;
static int intr_sig;

static void intr_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig, (void)si;
    PlatIntr *t = intr_me;
    ucontext_t *u = uc;
    if (!t) return;
    t->rip = (uint64_t)u->uc_mcontext.gregs[REG_RIP];
    t->rsp = (uint64_t)u->uc_mcontext.gregs[REG_RSP];
    int32_t req = INTR_REQ;
    if (!__atomic_compare_exchange_n(&t->state, &req, INTR_STOPPED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_GO) plat_pause();
    if (t->to) u->uc_mcontext.gregs[REG_RIP] = (greg_t)t->to;
    __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
}

PlatIntr *plat_intr_self(void) {
    static PlatMutex install = PLAT_MUTEX_INIT;
    if (!__atomic_load_n(&intr_sig, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&install);
        if (!intr_sig) {
            int sig = SIGRTMIN + 4;   // glibc keeps the first real-time signals for itself; SIGRTMIN skips them
            struct sigaction sa = {.sa_sigaction = intr_handler, .sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK};
            sigemptyset(&sa.sa_mask);
            if (!sigaction(sig, &sa, NULL)) __atomic_store_n(&intr_sig, sig, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&install);
    }
    if (!intr_sig) return NULL;
    PlatIntr *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->pt = pthread_self();
    intr_me = t;
    return t;
}

// Called by the thread itself as it ends, or by another once the thread no longer runs.
void plat_intr_free(PlatIntr *t) {
    if (!t) return;
    if (intr_me == t) intr_me = NULL;
    free(t);
}

int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    int32_t idle = INTR_IDLE;
    if (!__atomic_compare_exchange_n(&t->state, &idle, INTR_REQ, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    if (pthread_kill(t->pt, intr_sig)) {
        __atomic_store_n(&t->state, INTR_IDLE, __ATOMIC_RELEASE);
        return 0;
    }
    uint64_t end = plat_now_ns() + INTR_WAIT_NS;
    while (__atomic_load_n(&t->state, __ATOMIC_ACQUIRE) != INTR_STOPPED) {
        if (plat_now_ns() < end) {
            plat_pause();
            continue;
        }
        int32_t req = INTR_REQ;
        if (__atomic_compare_exchange_n(&t->state, &req, INTR_IDLE, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    }
    *rip = t->rip;
    *rsp = t->rsp;
    return 1;
}

int plat_intr_resume(PlatIntr *t, uint64_t to) {
    t->to = to;
    __atomic_store_n(&t->state, INTR_GO, __ATOMIC_RELEASE);
    return 1;
}

// ---- fibers: a stack switch of our own. glibc's swapcontext saves and restores the signal mask with a system call
// on every switch, and the game switches fibers often. fiber_swap saves the callee-saved registers, the MXCSR and the
// x87 control word on the current stack, stores the stack pointer in *save and loads the other one. A new fiber's
// stack is laid out as fiber_swap leaves one, returning into fiber_entry, which calls fn(arg) (r12 and r13).
struct PlatFiber {
    void *sp;
    void *stack;   // mapped stack (NULL for a thread's own context)
    size_t size;
};

void plat_fiber_swap(void **save, void *load);
void plat_fiber_entry(void);
__asm__(".text\n"
        ".globl plat_fiber_swap\n"
        ".type plat_fiber_swap, @function\n"
        ".p2align 4\n"
        "plat_fiber_swap:\n"
        "    .cfi_startproc\n"
        "    pushq %rbp\n"
        "    pushq %rbx\n"
        "    pushq %r12\n"
        "    pushq %r13\n"
        "    pushq %r14\n"
        "    pushq %r15\n"
        "    subq $16, %rsp\n"
        "    stmxcsr 8(%rsp)\n"
        "    fnstcw (%rsp)\n"
        "    movq %rsp, (%rdi)\n"
        "    movq %rsi, %rsp\n"
        "    fldcw (%rsp)\n"
        "    ldmxcsr 8(%rsp)\n"
        "    addq $16, %rsp\n"
        "    popq %r15\n"
        "    popq %r14\n"
        "    popq %r13\n"
        "    popq %r12\n"
        "    popq %rbx\n"
        "    popq %rbp\n"
        "    ret\n"
        "    .cfi_endproc\n"
        ".size plat_fiber_swap, .-plat_fiber_swap\n"
        ".globl plat_fiber_entry\n"
        ".type plat_fiber_entry, @function\n"
        ".p2align 4\n"
        "plat_fiber_entry:\n"
        "    movq %r13, %rdi\n"
        "    callq *%r12\n"
        "    ud2\n"
        ".size plat_fiber_entry, .-plat_fiber_entry\n");

static __thread PlatFiber *fiber_cur;
static __thread PlatFiber fiber_own;

PlatFiber *plat_fiber_self(void) {
    fiber_own = (PlatFiber){0};
    fiber_cur = &fiber_own;
    return &fiber_own;
}

void plat_fiber_unself(void) { fiber_cur = NULL; }

PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg) {
    PlatFiber *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    // Reserved, not committed; the lowest page stays inaccessible, so an overflow faults instead of corrupting.
    void *m = mmap(NULL, stack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
    if (m == MAP_FAILED) {
        free(f);
        return NULL;
    }
    mprotect(m, 4096, PROT_NONE);
    f->stack = m, f->size = stack;
    uint64_t *top = (uint64_t *)(((uintptr_t)m + stack) & ~(uintptr_t)15);
    // fpu state (2 words), r15, r14, r13, r12, rbx, rbp, return address, padding. fiber_swap's `ret` into fiber_entry
    // leaves rsp at &sp[9], which must be 16-aligned for its `call` (the System V ABI: rsp + 8 aligned at a function's
    // first instruction). With 10 words it was 8 off, and the first SSE spill of an aligned slot inside fn faulted
    // (a general protection fault, reported as a read of address 0 in libc): every Linux run stopped at the game's
    // first SwitchToFiber (found in WSL, 2026-11-16).
    uint64_t *sp = top - 11;
    sp[0] = 0x037f;            // x87 control word: the default
    sp[1] = 0x1f80;            // MXCSR: the default
    sp[2] = sp[3] = 0;         // r15, r14
    sp[4] = (uint64_t)(uintptr_t)arg;   // r13
    sp[5] = (uint64_t)(uintptr_t)fn;    // r12
    sp[6] = sp[7] = 0;         // rbx, rbp
    sp[8] = (uint64_t)(uintptr_t)plat_fiber_entry;
    sp[9] = sp[10] = 0;
    f->sp = sp;
    return f;
}

void plat_fiber_switch(PlatFiber *to) {
    PlatFiber *from = fiber_cur;
    fiber_cur = to;   // on this thread; the switch back into from sets it on whichever thread that is
    plat_fiber_swap(&from->sp, to->sp);
}

void plat_fiber_free(PlatFiber *f) {
    if (!f) return;
    if (f->stack) munmap(f->stack, f->size);
    free(f);
}

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) plat_thread_detach(t);
    return t != NULL;
}

void plat_thread_join(PlatThread *t) {
    pthread_join(t->t, NULL);
    free(t);
}

int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    struct timespec at;
    clock_gettime(CLOCK_REALTIME, &at);   // pthread_timedjoin_np takes a CLOCK_REALTIME deadline
    uint64_t end = (uint64_t)at.tv_sec * 1000000000u + (uint64_t)at.tv_nsec + ns;
    at.tv_sec = (time_t)(end / 1000000000u), at.tv_nsec = (long)(end % 1000000000u);
    if (pthread_timedjoin_np(t->t, NULL, &at)) return 0;
    free(t);
    return 1;
}

// The thread keeps using t->fn and t->arg, so the struct stays allocated (a few bytes per detached thread).
void plat_thread_detach(PlatThread *t) { pthread_detach(t->t); }

uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {
    pthread_t th = t ? t->t : pthread_self();
    cpu_set_t old, set;
    if (pthread_getaffinity_np(th, sizeof old, &old)) return 0;
    CPU_ZERO(&set);
    for (int i = 0; i < 64; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    if (pthread_setaffinity_np(th, sizeof set, &set)) return 0;
    uint64_t prev = 0;
    for (int i = 0; i < 64; i++)
        if (CPU_ISSET(i, &old)) prev |= 1ull << i;
    return prev;
}

// The level 3 caches from sysfs (/sys/devices/system/cpu/cpuN/cache/indexK: level, size such as "98304K",
// shared_cpu_list such as "0-7,16-23"), for the first 64 logical processors.
static uint64_t cpu_list_mask(const char *s) {
    uint64_t m = 0;
    while (*s) {
        char *end;
        long a = strtol(s, &end, 10), b = a;
        if (end == s) break;
        if (*end == '-') b = strtol(end + 1, &end, 10);
        for (long i = a; i <= b && i < 64; i++)
            if (i >= 0) m |= 1ull << i;
        s = *end == ',' ? end + 1 : end;
        if (*s == '\n') break;
    }
    return m;
}

uint64_t plat_cpu_cache_cores(void) {
    static volatile int known;
    static uint64_t mask;
    if (__atomic_load_n(&known, __ATOMIC_ACQUIRE)) return mask;
    cpu_set_t aff;
    uint64_t proc = 0, m = 0;
    if (!sched_getaffinity(0, sizeof aff, &aff))
        for (int i = 0; i < 64; i++)
            if (CPU_ISSET(i, &aff)) proc |= 1ull << i;
    unsigned long long big = 0, small = ~0ull;
    for (int cpu = 0; cpu < 64; cpu++)
        for (int k = 0; k < 8; k++) {
            char p[128], v[256];
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, k);
            FILE *f = fopen(p, "r");
            if (!f) break;
            int level = fgets(v, sizeof v, f) ? atoi(v) : 0;
            fclose(f);
            if (level != 3) continue;
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, k);
            unsigned long long sz = 0;
            if ((f = fopen(p, "r"))) {
                if (fgets(v, sizeof v, f)) {
                    char *e;
                    sz = strtoull(v, &e, 10);
                    if (*e == 'K') sz <<= 10;
                    else if (*e == 'M') sz <<= 20;
                }
                fclose(f);
            }
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, k);
            uint64_t share = 0;
            if ((f = fopen(p, "r"))) {
                if (fgets(v, sizeof v, f)) share = cpu_list_mask(v);
                fclose(f);
            }
            if (!sz || !share) continue;
            if (sz < small) small = sz;
            if (sz > big) big = sz, m = share & proc;
        }
    if (!(small != ~0ull && big * 2 >= small * 5 && __builtin_popcountll(m) >= 8)) m = 0;
    const char *fake = getenv("REKARINA_CACHE_CORES_FAKE");   // DEBUG-CACHEFAKE (as win32.c)
    if (fake && *fake) m = strtoull(fake, NULL, 0) & proc;
    mask = m;
    __atomic_store_n(&known, 1, __ATOMIC_RELEASE);
    return mask;
}

int plat_thread_cache_cores(void) {
    uint64_t m = plat_cpu_cache_cores();
    return m && plat_thread_affinity(NULL, m) ? 1 : 0;
}

uint64_t plat_thread_cycles(void) { return 0; }   // the sections' off-CPU split is Windows only
int plat_heap_check(uint64_t *at, uint64_t *n) { *at = 0, *n = 0; return 1; }   // DEBUG-HEAPCHECK: not checked here

uint32_t plat_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (uint32_t)n : 1;
}

// By each processor's highest clock (cpufreq): the ones within a tenth of the best are the fast cores.
uint32_t plat_cpu_fast(uint32_t *slow) {
    static uint32_t fast, rest, known;
    if (!known) {
        uint32_t n = plat_cpu_count(), f = 0, r = 0;
        long top = 0, khz[256];
        if (n > 256) n = 256;
        for (uint32_t i = 0; i < n; i++) {
            char path[96];
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", i);
            FILE *fp = fopen(path, "r");
            khz[i] = 0;
            if (fp) {
                if (fscanf(fp, "%ld", &khz[i]) != 1) khz[i] = 0;
                fclose(fp);
            }
            if (khz[i] > top) top = khz[i];
        }
        for (uint32_t i = 0; i < n; i++) top && khz[i] && khz[i] < top - top / 10 ? r++ : f++;
        fast = f ? f : plat_cpu_count(), rest = f ? r : 0, known = 1;
    }
    if (slow) *slow = rest;
    return fast;
}

void plat_thread_background(void) {}   // the scheduler places by load; nothing asked

// The processors of the process's affinity mask (taskset, a launcher's CPU set), every online one when it is unknown.
uint32_t plat_cpu_usable(void) {
    cpu_set_t set;
    if (!sched_getaffinity(0, sizeof set, &set) && CPU_COUNT(&set) > 0) return (uint32_t)CPU_COUNT(&set);
    return plat_cpu_count();
}

// Windows' levels map to nice values: IDLE 19, LOWEST 4, BELOW_NORMAL 2, NORMAL 0, ABOVE_NORMAL -2, HIGHEST -5,
// TIME_CRITICAL -10. Applied only when the process may lower a nice value again (platform.h says why).
static int nice_of(int prio) {
    return prio <= PLAT_PRIO_IDLE ? 19 : prio == PLAT_PRIO_LOWEST ? 4 : prio == PLAT_PRIO_BELOW_NORMAL ? 2
         : prio == PLAT_PRIO_NORMAL ? 0 : prio == PLAT_PRIO_ABOVE_NORMAL ? -2 : prio == PLAT_PRIO_HIGHEST ? -5 : -10;
}

static int may_renice(int nice) {
    static int lowest = 100;   // the lowest nice value this process may set; 100 until probed
    if (lowest == 100) {
        struct rlimit r;
        int l = !getrlimit(RLIMIT_NICE, &r) && r.rlim_cur != RLIM_INFINITY ? 20 - (int)r.rlim_cur : -20;
        // CAP_SYS_NICE shows as being allowed to set a nice value below the limit's
        pid_t tid = (pid_t)syscall(SYS_gettid);
        errno = 0;
        int cur = getpriority(PRIO_PROCESS, (id_t)tid);
        if (!errno && l > cur - 1 && !setpriority(PRIO_PROCESS, (id_t)tid, cur - 1)) {
            setpriority(PRIO_PROCESS, (id_t)tid, cur);
            l = -20;
        }
        __atomic_store_n(&lowest, l, __ATOMIC_RELAXED);
    }
    return lowest <= 0 && nice >= lowest;
}

static void renice(pid_t tid, int prio) {
    int nice = nice_of(prio);
    if (tid > 0 && may_renice(nice)) setpriority(PRIO_PROCESS, (id_t)tid, nice);
}

void plat_thread_priority(int prio) { renice((pid_t)syscall(SYS_gettid), prio); }
void plat_process_priority(int level) { (void)level; }   // raising a process needs a right players do not have

void plat_thread_set_priority(PlatThread *t, int prio) { renice(__atomic_load_n(&t->tid, __ATOMIC_ACQUIRE), prio); }

int plat_thread_priority_get(void) {
    errno = 0;
    int nice = getpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid));
    if (errno) return PLAT_PRIO_NORMAL;
    return nice >= 19 ? PLAT_PRIO_IDLE : nice >= 4 ? PLAT_PRIO_LOWEST : nice >= 2 ? PLAT_PRIO_BELOW_NORMAL
         : nice >= 0 ? PLAT_PRIO_NORMAL : nice >= -2 ? PLAT_PRIO_ABOVE_NORMAL : nice >= -5 ? PLAT_PRIO_HIGHEST
         : PLAT_PRIO_TIME_CRITICAL;
}

void plat_yield(void) { sched_yield(); }

// ---- time

uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

uint64_t plat_counter(void) { return plat_now_ns(); }
uint64_t plat_counter_hz(void) { return 1000000000u; }

// The timer slack (50 us by default) is how late the kernel may wake a sleeping thread to batch wakeups. New threads
// inherit it from the thread that creates them.
void plat_timer_1ms(void) { prctl(PR_SET_TIMERSLACK, 1000ul, 0, 0, 0); }
int plat_power_full(void) { return 0; }
int plat_ws_floor(uint64_t mb, int hard, unsigned long *err) { (void)mb, (void)hard, *err = 0; return 0; }   // Linux has no such control
int plat_mem_resident(const uint64_t *pages, uint32_t n, uint8_t *out) { (void)pages, (void)n, (void)out; return 0; }
int plat_mem_trim(uint64_t addr, uint64_t n) { (void)addr, (void)n; return 0; }

// The executable's mappings that are not writable (its code and constants), found once in /proc/self/maps by the file's
// inode and path; then each pass asks mincore which of their pages the page cache holds, 2 MiB at a time, and reads a
// byte of each such page. Pages the cache let go are left to the game's own faults, so the pass reads nothing from the
// disk except a page dropped between the look and the read. The mappings stay for the process's life, so the reads
// cannot fault on an unmapped page; maps is read once because reading it takes the address space lock the game's
// memory calls need.
int plat_code_touch(uint64_t *kept, uint64_t *mapped) {
    enum { CHUNK = 2 << 20, MAXR = 64 };
    static struct { uint64_t lo, hi; } r[MAXR];
    static int nr = -1;
    static long page;
    static unsigned char *vec;
    *kept = *mapped = 0;
    if (nr < 0) {
        nr = 0;
        char exe[PATH_MAX];
        struct stat st;
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        page = sysconf(_SC_PAGESIZE);
        if (n <= 0 || page <= 0 || stat("/proc/self/exe", &st)) return 0;
        exe[n] = 0;
        vec = malloc((size_t)(CHUNK + page - 1) / (size_t)page);
        FILE *f = vec ? fopen("/proc/self/maps", "re") : NULL;
        if (!f) return 0;
        char line[PATH_MAX + 256];
        while (nr < MAXR && fgets(line, sizeof line, f)) {
            unsigned long long lo, hi, off, ino;
            unsigned maj, mnr;
            char perm[8];
            if (sscanf(line, "%llx-%llx %7s %llx %x:%x %llu", &lo, &hi, perm, &off, &maj, &mnr, &ino) == 7 &&
                hi > lo && ino == (unsigned long long)st.st_ino && perm[0] == 'r' && perm[1] != 'w' && strstr(line, exe))
                r[nr].lo = lo, r[nr].hi = hi, nr++;
        }
        fclose(f);
    }
    if (!nr) return 0;
    for (int i = 0; i < nr; i++) {
        *mapped += r[i].hi - r[i].lo;
        for (uint64_t at = r[i].lo; at < r[i].hi; at += CHUNK) {
            uint64_t len = r[i].hi - at < CHUNK ? r[i].hi - at : CHUNK, n = (len + (uint64_t)page - 1) / (uint64_t)page;
            if (mincore((void *)(uintptr_t)at, len, vec)) continue;
            for (uint64_t k = 0; k < n; k++)
                if (vec[k] & 1) (void)*(volatile const unsigned char *)(uintptr_t)(at + k * (uint64_t)page), ++*kept;
        }
    }
    return 1;
}

// clock_nanosleep wakes within the timer slack (50 us by default) of its deadline; the last PLAT_SPIN_NS are spent
// yielding so the deadline is met closely, as on Windows.
#define PLAT_SPIN_NS 100000u

void plat_sleep_ns(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    if (ns > PLAT_SPIN_NS) {
        uint64_t at = end - PLAT_SPIN_NS;
        struct timespec ts = {(time_t)(at / 1000000000u), (long)(at % 1000000000u)};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    }
    while (plat_now_ns() < end) sched_yield();
}

void plat_wait_ns(uint64_t ns) {
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

void plat_sleep_ms(uint32_t ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
}

// ---- locks: a reader-writer lock in one 32-bit word, zero when free.
// bit 31: a writer holds it; bit 30: some thread sleeps on the word; bits 0-29: readers holding it.
// A thread that cannot take the lock sets the sleeper bit and waits on the futex; every release that finds the bit
// clears it and wakes all sleepers, which retry (and set it again if they still cannot get in). Readers do not enter
// while the sleeper bit is set, so a waiting writer is not starved by a stream of readers.

#define LK_W 0x80000000u
#define LK_S 0x40000000u
#define LK_R 0x3fffffffu
#define LK_SPINS 64

static long futex(volatile uint32_t *w, int op, uint32_t val, const struct timespec *ts) {
    return syscall(SYS_futex, w, op | FUTEX_PRIVATE_FLAG, val, ts, NULL, 0);
}

static inline volatile uint32_t *lk(PlatMutex *m) { return (volatile uint32_t *)&m->p; }

// Sets the sleeper bit on s and sleeps while the word still equals the result.
static void lk_sleep(volatile uint32_t *w, uint32_t s) {
    if (!(s & LK_S) && !__atomic_compare_exchange_n(w, &s, s | LK_S, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    futex(w, FUTEX_WAIT, s | LK_S, NULL);
}

static void lk_wake(volatile uint32_t *w) {
    __atomic_fetch_and(w, ~LK_S, __ATOMIC_RELAXED);
    futex(w, FUTEX_WAKE, INT_MAX, NULL);
}

void plat_mutex_init(PlatMutex *m) { m->p = 0; }

int plat_mutex_trylock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_R)))
        if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_R))) {
            if (__atomic_compare_exchange_n(w, &s, s | LK_W, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_unlock(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_fetch_and(w, ~LK_W, __ATOMIC_RELEASE);
    if (s & LK_S) lk_wake(w);
}

int plat_mutex_trylock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
    while (!(s & (LK_W | LK_S)))
        if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 1;
    return 0;
}

void plat_mutex_lock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    for (int spin = 0;; spin++) {
        uint32_t s = __atomic_load_n(w, __ATOMIC_RELAXED);
        if (!(s & (LK_W | LK_S))) {
            if (__atomic_compare_exchange_n(w, &s, s + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
            continue;
        }
        if (spin < LK_SPINS) plat_pause();
        else lk_sleep(w, s);
    }
}

void plat_mutex_unlock_shared(PlatMutex *m) {
    volatile uint32_t *w = lk(m);
    uint32_t s = __atomic_sub_fetch(w, 1, __ATOMIC_RELEASE);
    if (!(s & LK_R) && (s & LK_S)) lk_wake(w);
}

// ---- condition variables: a sequence number in the first 32 bits. A waiter reads it before releasing the lock and
// sleeps only while it is unchanged, so a signal between the release and the sleep is not lost.

static inline volatile uint32_t *cv(PlatCond *c) { return (volatile uint32_t *)&c->p; }

void plat_cond_init(PlatCond *c) { c->p = 0; }

void plat_cond_wait(PlatCond *c, PlatMutex *m) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    plat_mutex_unlock(m);
    futex(cv(c), FUTEX_WAIT, seq, NULL);
    plat_mutex_lock(m);
}

int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    uint32_t seq = __atomic_load_n(cv(c), __ATOMIC_RELAXED);
    struct timespec ts = {(time_t)(ns / 1000000000u), (long)(ns % 1000000000u)};
    plat_mutex_unlock(m);
    long r = futex(cv(c), FUTEX_WAIT, seq, &ts);
    int timed_out = r == -1 && errno == ETIMEDOUT;
    plat_mutex_lock(m);
    return !timed_out;
}

void plat_cond_signal(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    futex(cv(c), FUTEX_WAKE, 1, NULL);
}

void plat_cond_broadcast(PlatCond *c) {
    __atomic_add_fetch(cv(c), 1, __ATOMIC_RELEASE);
    futex(cv(c), FUTEX_WAKE, INT_MAX, NULL);
}

int plat_addr_wait(uint32_t *w, uint32_t expect, uint64_t timeout_ns) {
    struct timespec ts = {(time_t)(timeout_ns / 1000000000u), (long)(timeout_ns % 1000000000u)};
    futex(w, FUTEX_WAIT, expect, &ts);
    return 1;
}

void plat_addr_wake_all(uint32_t *w) { futex(w, FUTEX_WAKE, INT_MAX, NULL); }

int plat_hook_import(const char *module, const char *dll, const char *fn, void *hook, void **orig) {
    (void)module, (void)dll, (void)fn, (void)hook, (void)orig;
    return 0;
}

// ---- files

int plat_file_exists(const char *path) {
    struct stat st;
    return !stat(path, &st) && !S_ISDIR(st.st_mode);
}

int plat_dir_exists(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISDIR(st.st_mode);
}

int plat_dir_each(const char *dir, int (*fn)(const char *name, int is_dir, void *ctx), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return -1;
    int n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[PLAT_PATH_MAX * 2];
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        n++;
        if (fn(e->d_name, plat_dir_exists(p), ctx)) break;
    }
    closedir(d);
    return n;
}

int plat_full_path(const char *path, char *out, size_t cap) {
    if (path[0] == '/') return snprintf(out, cap, "%s", path) < (int)cap;
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) return 0;
    return snprintf(out, cap, "%s/%s", cwd, path) < (int)cap;
}

void plat_file_mkdir_p(const char *path) {
    char tmp[PATH_MAX];
    if (snprintf(tmp, sizeof tmp, "%s", path) >= (int)sizeof tmp) return;
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char c = *p;
            *p = 0;
            mkdir(tmp, 0755);
            *p = c;
        }
    }
    mkdir(tmp, 0755);
}

static int write_all(int fd, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        p += k, n -= (size_t)k;
    }
    return 1;
}

uint8_t *plat_file_read(const char *path, uint64_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *buf = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (1ll << 30)) {
        buf = malloc((size_t)st.st_size + 1);
        size_t got = 0;
        while (buf && got < (size_t)st.st_size) {
            ssize_t k = read(fd, buf + got, (size_t)st.st_size - got);
            if (k < 0 && errno == EINTR) continue;
            if (k <= 0) break;
            got += (size_t)k;
        }
        if (buf && got != (size_t)st.st_size) {
            free(buf);
            buf = NULL;
        }
        if (buf) {
            buf[st.st_size] = 0;
            *size = (uint64_t)st.st_size;
        }
    }
    close(fd);
    return buf;
}

int plat_file_write(const char *path, const void *data, size_t n) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    int ok = write_all(fd, data, n);
    return close(fd) == 0 && ok;
}

// O_APPEND makes each write land whole at the end of the file, from any thread.
PlatAppend *plat_append_open(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND | O_CLOEXEC, 0644);
    return fd < 0 ? NULL : (PlatAppend *)(intptr_t)(fd + 1);
}

PlatAppend *plat_append_shared(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    return fd < 0 ? NULL : (PlatAppend *)(intptr_t)(fd + 1);
}

int plat_append_write(PlatAppend *f, const void *data, size_t n) {
    int fd = (int)(intptr_t)f - 1;
    ssize_t k;
    do k = write(fd, data, n);
    while (k < 0 && errno == EINTR);
    return k == (ssize_t)n;
}

// Flushes the directory holding path, so a rename into it survives a crash.
static void sync_dir_of(const char *path) {
    char dir[PATH_MAX];
    if (snprintf(dir, sizeof dir, "%s", path) >= (int)sizeof dir) return;
    char *slash = strrchr(dir, '/');
    if (slash == dir) slash[1] = 0;
    else if (slash) *slash = 0;
    else strcpy(dir, ".");
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

int plat_file_replace(const char *from, const char *to) {
    if (rename(from, to)) return 0;
    sync_dir_of(to);
    return 1;
}

int plat_file_replace_lazy(const char *from, const char *to) { return rename(from, to) == 0; }

long plat_stdin_read(void *buf, size_t cap) { return (long)read(0, buf, cap); }

// plat_file_write_atomic without fsync (win32.c says when that is right)
int plat_file_write_lazy(const char *path, const void *data, size_t n) {
    if (access(path, W_OK) && errno != ENOENT) return 0;
    char tmp[PATH_MAX + 48];
    int len = snprintf(tmp, sizeof tmp, "%s.%u.%u.tmp", path, plat_process_id(), plat_thread_id());
    if (len < 0 || len >= (int)sizeof tmp) return 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    int ok = write_all(fd, data, n);
    ok = close(fd) == 0 && ok;
    if (ok && !rename(tmp, path)) return 1;
    unlink(tmp);
    return 0;
}

int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    // A rename replaces a read-only file here (only the folder's permission counts) but not on Windows: a file the
    // player made read-only stays as it is on both.
    if (access(path, W_OK) && errno != ENOENT) return 0;
    char tmp[PATH_MAX + 48];
    int len = snprintf(tmp, sizeof tmp, "%s.%u.%u.tmp", path, plat_process_id(), plat_thread_id());
    if (len < 0 || len >= (int)sizeof tmp) return 0;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    int ok = write_all(fd, data, n) && fsync(fd) == 0;
    ok = close(fd) == 0 && ok;
    if (ok && !rename(tmp, path)) {
        sync_dir_of(path);
        return 1;
    }
    unlink(tmp);
    return 0;
}

int plat_file_flush(const char *path) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    int ok = fsync(fd) == 0;
    close(fd);
    return ok;
}

int plat_file_sync(FILE *f) { return !fflush(f) && !fsync(fileno(f)); }

void plat_file_delete(const char *path) { unlink(path); }

int plat_file_truncate(const char *path, uint64_t size) { return truncate(path, (off_t)size) == 0; }

int64_t plat_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) ? -1 : (int64_t)st.st_size;
}

// The birth time from statx where the file system keeps one. The change time is no stand-in for it: the logs' turn at a
// start renames rekarina.log to rekarina.1.log, which sets the change time, so the run before "started" after its last
// line (a Steam Deck's report: "last written -443 s later", 2026-12-01). Without a birth time, the earlier of the two.
int plat_file_times(const char *path, int64_t *created, int64_t *written) {
    *created = *written = 0;
#ifdef STATX_BTIME
    struct statx sx;
    if (!statx(AT_FDCWD, path, 0, STATX_BTIME | STATX_MTIME, &sx) && (sx.stx_mask & STATX_BTIME) && sx.stx_btime.tv_sec) {
        *created = (int64_t)sx.stx_btime.tv_sec, *written = (int64_t)sx.stx_mtime.tv_sec;
        return 1;
    }
#endif
    struct stat st;
    if (stat(path, &st)) return 0;
    *written = (int64_t)st.st_mtime;
    *created = st.st_ctime < st.st_mtime ? (int64_t)st.st_ctime : (int64_t)st.st_mtime;
    return 1;
}

int plat_os_events(int64_t since, const char *exe, char *out, size_t size, int max) {
    (void)since, (void)exe, (void)max;
    if (size) out[0] = 0;
    return 0;
}

// The owner's write permission stands for Windows' read-only attribute.
int plat_file_set_readonly(const char *path, int on) {
    struct stat st;
    if (stat(path, &st)) return 0;
    mode_t m = on ? st.st_mode & ~(mode_t)0222 : st.st_mode | S_IWUSR;
    return chmod(path, m & 07777) == 0;
}

int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    size_t el = strlen(ext);
    for (struct dirent *e; (e = readdir(d));) {
        size_t n = strlen(e->d_name);
        if (n < el || strcmp(e->d_name + n - el, ext) || e->d_name[0] == '.') continue;
        if (!cb(e->d_name, ctx)) break;
    }
    closedir(d);
    return 1;
}

// ---- virtual memory. Reservations are PROT_NONE MAP_NORESERVE mappings; commit is mprotect read-write, decommit
// MADV_DONTNEED (private anonymous pages read zero afterwards) and PROT_NONE. Linux keeps no committed/reserved
// distinction, so a byte per guest page records it (pstate, mapped lazily: only the pages touched cost memory).
//
// Write watch: a userfaultfd in asynchronous write-protect mode (Linux 6.7) over the watched reservations. The kernel
// clears a page's protection on the first write without a round trip to us, and PAGEMAP_SCAN lists the pages whose
// protection was cleared and protects them again. Without it (an older kernel), plat_mem_written reports the ranges as
// untracked and the back end uploads them in full.

#define PG 4096ull
#define PS_LIMIT (1ull << 39)
enum { PS_FREE, PS_RESERVED, PS_NONE, PS_READ, PS_RW };   // PS_NONE.. are committed: PLAT_PROT_* + PS_NONE
static uint8_t *pstate;
static int ww_fd = -1, pm_fd = -1;   // userfaultfd and /proc/self/pagemap; -1 when write watch is unavailable
static PlatMutex vm_lock = PLAT_MUTEX_INIT;

static void ps_set(uint64_t addr, uint64_t n, uint8_t v) {
    if (addr < PS_LIMIT) memset(pstate + addr / PG, v, (size_t)((n + PG - 1) / PG));
}

// Driver-backed pages (plat_mem_back): the kernel's write protection cannot watch a driver's mapping, so a page of one is
// kept read-only while clean; its first write faults, marks its block of pages dirty (PB_DIRTY; bk_block below) and opens
// it, and plat_mem_written reports the dirty pages and, on reset, closes them again. A protection asked for with plat_mem_protect stays in
// pstate ("wanted"); the one the page really has is eff_prot's composition of it with the dirty bit. bk_lock orders
// the fault handler, plat_mem_protect, the written scan and (back/unback) the swap; nothing under it touches guest memory.
enum { PB_BACKED = 1, PB_DIRTY = 2, PB_HOT = 4, PB_COLD = 8 };   // PB_COLD: never hot (plat_mem_dirty_cold)
static uint8_t *pback;                    // PB_* per page, mapped with pstate
static uint8_t *pcount;                   // per page, mapped with pstate: bk_reset_page's count (hot blocks below)
static volatile int64_t nbacked;          // pages with PB_BACKED
static volatile uint32_t bk_lock;
static volatile uint32_t bk_hold;         // a back/unback swap is under way: writes to [bk_lo, bk_hi) wait
static uint64_t bk_lo, bk_hi;

static void bk_spin(void) {
    while (__atomic_exchange_n(&bk_lock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&bk_lock, __ATOMIC_RELAXED)) __builtin_ia32_pause();
    }
}
static void bk_unspin(void) { __atomic_store_n(&bk_lock, 0, __ATOMIC_RELEASE); }

// The protection page `pg` has under the wanted state `st` (a committed state, PS_NONE or above).
static int eff_prot(uint64_t pg, uint8_t st) {
    if (st == PS_NONE) return PROT_NONE;
    if (st == PS_READ) return PROT_READ;
    int held = bk_hold && pg * PG >= bk_lo && pg * PG < bk_hi;
    int clean = pback && (pback[pg] & (PB_BACKED | PB_DIRTY)) == PB_BACKED;
    return held || clean ? PROT_READ : PROT_READ | PROT_WRITE;
}

// bk_lock held: mprotect [addr, addr + n) page by page to the composed protection, in runs of equal ones. Pages that are
// not committed are left alone.
static int bk_apply(uint64_t addr, uint64_t n) {
    int ok = 1;
    for (uint64_t a = addr, end = addr + n; a < end;) {
        uint8_t st = pstate[a / PG];
        if (st < PS_NONE) { a += PG; continue; }
        int pr = eff_prot(a / PG, st);
        uint64_t b = a + PG;
        while (b < end && pstate[b / PG] >= PS_NONE && eff_prot(b / PG, pstate[b / PG]) == pr) b += PG;
        if (mprotect((void *)(uintptr_t)a, b - a, pr)) ok = 0;
        a = b;
    }
    return ok;
}

// The process's limit of memory mappings (vm.max_map_count). A driver's mapping is a special one the kernel never merges
// again, so every page this code opens or closes alone stays a mapping of its own: the count grows with the pages ever
// written, and at the limit a protection that splits a mapping fails (ENOMEM). A tester's NVIDIA PC (Fedora, a limit of
// about a million) then ended in a failed thaw, and with freezes off froze: a page marked dirty whose opening had failed
// was taken for open, so its write faulted forever. Now an opening that fails opens the whole run of closed pages around
// the page, whose ends are mapping boundaries already (the protection changes there), so nothing is split; a closing
// that fails leaves the page open and dirty. Both are counted (plat_mem_map_limit_events) and said once on stderr.
static volatile int64_t bk_wide_opens, bk_close_fails;

// Dirty blocks: a write into a clean driver-backed page opens and marks its whole aligned block of bk_block pages, and a
// reset closes the reported pages in runs, so the mappings split at block boundaries, not at every page. Per page a
// tester's NVIDIA PC reached 1,036,365 mappings against its limit of 1,048,576 (Fedora) going into the castle, about one
// per backed page; with blocks of 16 pages (64 KiB) the count stays near the backed memory over 64 KiB, under the 65,530
// that older systems allow. The cost: a write reports its block's pages as written (a mirror copies 64 KiB, not 4).
// REKARINA_DIRTY_BLOCK_KB (environment; a power of two from 4, per page as before, to 2048) sets the size.
static uint64_t bk_block = 16;

static void bk_block_init(void) {   // not in the fault handler: getenv
    static int done;
    if (done) return;
    done = 1;
    const char *e = getenv("REKARINA_DIRTY_BLOCK_KB");
    long kb = e && *e ? strtol(e, NULL, 0) : 64;
    if (kb < 4) kb = 4;
    if (kb > 2048) kb = 2048;
    uint64_t pages = (uint64_t)kb / 4, p2 = 1;
    while (p2 * 2 <= pages) p2 *= 2;
    bk_block = p2;
}

// Hot blocks. A block the game writes between every two checks of it paid a fault (a signal, an mprotect and its TLB
// flush on every core running the process) and a closing mprotect at every check, and its bytes are reported written
// anyway. A page reported written at bk_hot_after resets in a row is left open and marked PB_HOT: every check reports
// it written (it stays PB_DIRTY) and nothing closes it, so its writes cost nothing; after bk_hot_keep checks it is
// closed again like any other, so a block that went quiet is watched by faults once more (bk_hot_after resets later it
// is hot again if it is still written each time). A page kept open is reported whether or not it was written: the
// consumers (the mirrors, the texture checks) read its bytes again, 4 KiB a page, which costs less than the fault and
// the two protections it saves. The count per page (pcount) is the resets in a row that found it written while it is
// not hot, the checks it was kept open through while it is. 0 bk_hot_after: off. plat_mem_dirty_hot sets both.
// Cold pages (PB_COLD, plat_mem_dirty_cold) never turn hot: the storage of a texture the GPU draws into, where a
// page reported written at every check made each render look overwritten by the CPU at once (vk_texture.c
// storage_rewritten), so a new image at that address was filled from the stale storage instead of the render: the
// black shadowed sides of rocks on an RX 9070 XT under Linux, 2.0.5. The mark outlives back and unback.
static int bk_hot_after = 3, bk_hot_keep = 60;

// What the write watch of driver-backed pages costs (plat_mem_dirty_stats): the write faults and the time spent
// handling them (the signal's own delivery and return are not in it), the closing protections of a reset and the pages
// they closed, the resets' scans with their time (closings included), the pages reported while kept open, and the
// pages that turned hot.
static volatile uint64_t ds_faults, ds_fault_ns, ds_closes, ds_closed, ds_scans, ds_scan_ns, ds_kept, ds_heated,
    ds_cooled;

static uint64_t ds_now(void) {   // CLOCK_MONOTONIC through the vDSO: safe in the signal handler
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void plat_mem_dirty_hot(int after, int keep) {
    bk_hot_after = after < 0 ? 0 : after > 200 ? 200 : after;
    bk_hot_keep = keep < 1 ? 1 : keep > 250 ? 250 : keep;
}

void plat_mem_dirty_stats(PlatDirtyStats *s) {
    s->faults = __atomic_exchange_n(&ds_faults, 0, __ATOMIC_RELAXED);
    s->fault_ns = __atomic_exchange_n(&ds_fault_ns, 0, __ATOMIC_RELAXED);
    s->closes = __atomic_exchange_n(&ds_closes, 0, __ATOMIC_RELAXED);
    s->closed_pages = __atomic_exchange_n(&ds_closed, 0, __ATOMIC_RELAXED);
    s->scans = __atomic_exchange_n(&ds_scans, 0, __ATOMIC_RELAXED);
    s->scan_ns = __atomic_exchange_n(&ds_scan_ns, 0, __ATOMIC_RELAXED);
    s->kept_pages = __atomic_exchange_n(&ds_kept, 0, __ATOMIC_RELAXED);
    s->heated_pages = __atomic_exchange_n(&ds_heated, 0, __ATOMIC_RELAXED);
    s->cooled_pages = __atomic_exchange_n(&ds_cooled, 0, __ATOMIC_RELAXED);
    s->hot_after = bk_hot_after, s->hot_keep = bk_hot_keep, s->block_pages = (int)bk_block;
}

void plat_mem_dirty_cold(uint64_t addr, uint64_t n) {
    if (!pback || !n || addr >= PS_LIMIT) return;
    uint64_t p0 = addr / PG, p1 = (addr + n + PG - 1) / PG, cooled = 0;
    if (p1 > PS_LIMIT / PG) p1 = PS_LIMIT / PG;
    bk_spin();
    for (uint64_t p = p0; p < p1; p++) {
        if (pback[p] & PB_COLD) continue;
        if (pback[p] & PB_HOT) cooled++;   // stays PB_DIRTY and open: the next check reports it and closes it
        pback[p] = (uint8_t)((pback[p] & ~PB_HOT) | PB_COLD);
        if (pcount) pcount[p] = 0;
    }
    bk_unspin();
    if (cooled) __atomic_add_fetch(&ds_cooled, cooled, __ATOMIC_RELAXED);
}

// bk_lock held, [lo, hi) backed pages wanted read-write whose opening failed (at the mapping limit): opens them with the
// run of clean backed pages around them in one mprotect and marks them all dirty. 1 when they are open.
static int bk_open_wide(uint64_t lo, uint64_t hi) {
    while (lo > 0 && pstate[lo - 1] == PS_RW && (pback[lo - 1] & (PB_BACKED | PB_DIRTY)) == PB_BACKED) lo--;
    while (hi < PS_LIMIT / PG && pstate[hi] == PS_RW && (pback[hi] & (PB_BACKED | PB_DIRTY)) == PB_BACKED) hi++;
    if (mprotect((void *)(uintptr_t)(lo * PG), (hi - lo) * PG, PROT_READ | PROT_WRITE)) return 0;
    for (uint64_t p = lo; p < hi; p++) pback[p] |= PB_DIRTY;
    if (__atomic_fetch_add(&bk_wide_opens, 1, __ATOMIC_RELAXED) == 0) {
        static const char m[] = "platform: the process is at its limit of memory mappings (vm.max_map_count): driver-backed "
                                "pages are opened by whole runs from now on\n";
        ssize_t w = write(2, m, sizeof m - 1);
        (void)w;
    }
    return 1;
}

// The fault handler's part: 1 when the write should run again.
static int bk_write_fault(uint64_t addr) {
    if (!pback || addr >= PS_LIMIT) return 0;
    if (bk_hold && addr >= bk_lo && addr < bk_hi) {
        while (__atomic_load_n(&bk_hold, __ATOMIC_ACQUIRE)) syscall(SYS_futex, &bk_hold, FUTEX_WAIT_PRIVATE, 1, NULL, NULL, 0);
        return 1;
    }
    uint64_t pg = addr / PG;
    if (!(pback[pg] & PB_BACKED)) return 0;
    int r = 0;
    uint64_t t0 = ds_now();
    bk_spin();
    if (pstate[pg] == PS_RW && (pback[pg] & PB_BACKED)) {
        // The page's block: its backed pages wanted read-write are marked and opened together (bk_apply: one mprotect
        // per run of equal protection). Opened whether or not another thread marked them first: a mark whose opening
        // failed left them closed, and pages already open cost a call that changes nothing (and splits nothing).
        uint64_t b0 = pg & ~(bk_block - 1), b1 = b0 + bk_block, lo = pg, hi = pg + 1;
        for (uint64_t p = b0; p < b1; p++)
            if (pstate[p] == PS_RW && (pback[p] & PB_BACKED)) pback[p] |= PB_DIRTY;
        while (lo > b0 && pstate[lo - 1] == PS_RW && (pback[lo - 1] & PB_BACKED)) lo--;   // the fault's run in the block
        while (hi < b1 && pstate[hi] == PS_RW && (pback[hi] & PB_BACKED)) hi++;
        r = bk_apply(b0 * PG, (b1 - b0) * PG) || bk_open_wide(lo, hi);
    }
    bk_unspin();
    __atomic_add_fetch(&ds_faults, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ds_fault_ns, ds_now() - t0, __ATOMIC_RELAXED);
    return r;
}

void plat_mem_map_limit_events(uint64_t *wide_opens, uint64_t *close_fails) {
    *wide_opens = (uint64_t)__atomic_load_n(&bk_wide_opens, __ATOMIC_RELAXED);
    *close_fails = (uint64_t)__atomic_load_n(&bk_close_fails, __ATOMIC_RELAXED);
}

static void ww_open(void) {
    int fd = (int)syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
    struct uffdio_api api = {.api = UFFD_API,
                             .features = UFFD_FEATURE_WP_ASYNC | UFFD_FEATURE_WP_UNPOPULATED};
    if (fd < 0 || ioctl(fd, UFFDIO_API, &api)) {
        fprintf(stderr, "platform: no asynchronous userfaultfd write protection (%s): written memory is not tracked\n",
                strerror(errno));
        if (fd >= 0) close(fd);
        return;
    }
    pm_fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (pm_fd < 0) {
        close(fd);
        return;
    }
    ww_fd = fd;
}

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    plat_mutex_lock(&vm_lock);
    if (!pstate) {
        void *p = mmap(NULL, PS_LIMIT / PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        pstate = p == MAP_FAILED ? NULL : p;
        p = mmap(NULL, PS_LIMIT / PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        pback = p == MAP_FAILED ? NULL : p;
        p = mmap(NULL, PS_LIMIT / PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        pcount = p == MAP_FAILED ? NULL : p;
    }
    if (watch && ww_fd < 0 && pm_fd < 0) ww_open();
    void *p = pstate && addr + n <= PS_LIMIT
                  ? mmap((void *)(uintptr_t)addr, n, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0)
                  : MAP_FAILED;
    int ok = p == (void *)(uintptr_t)addr;
    if (p != MAP_FAILED && !ok) munmap(p, n);   // a kernel without MAP_FIXED_NOREPLACE put it elsewhere
    if (ok) {
        ps_set(addr, n, PS_RESERVED);
        // Transparent huge pages would populate (and count as written) 2 MiB at the first write of one page; writes are
        // tracked per 4 KiB page, as on Windows.
        if (watch) madvise(p, n, MADV_NOHUGEPAGE);
        struct uffdio_register reg = {.range = {addr, n}, .mode = UFFDIO_REGISTER_MODE_WP};
        if (watch && ww_fd >= 0 && ioctl(ww_fd, UFFDIO_REGISTER, &reg))
            fprintf(stderr, "platform: write watch over %#llx+%#llx failed (%s)\n", (unsigned long long)addr,
                    (unsigned long long)n, strerror(errno));
    }
    plat_mutex_unlock(&vm_lock);
    return ok;
}

void *plat_mem_alloc(size_t n) {
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

int plat_mem_commit(uint64_t addr, size_t n) {
    if (mprotect((void *)(uintptr_t)addr, n, PROT_READ | PROT_WRITE)) return 0;
    ps_set(addr, n, PS_RW);
    return 1;
}

int plat_mem_decommit(uint64_t addr, uint64_t n) {
    if (madvise((void *)(uintptr_t)addr, n, MADV_DONTNEED) || mprotect((void *)(uintptr_t)addr, n, PROT_NONE)) return 0;
    ps_set(addr, n, PS_RESERVED);
    return 1;
}

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    if (nbacked || bk_hold) {   // some of it may be driver memory: the composed protection (bk_apply)
        bk_spin();
        ps_set(addr, n, (uint8_t)(PS_NONE + prot));
        int ok = bk_apply(addr, n);
        bk_unspin();
        return ok;
    }
    int p = prot == PLAT_PROT_RW ? PROT_READ | PROT_WRITE : prot == PLAT_PROT_READ ? PROT_READ : PROT_NONE;
    if (mprotect((void *)(uintptr_t)addr, n, p)) return 0;
    ps_set(addr, n, (uint8_t)(PS_NONE + prot));
    return 1;
}

// mprotect would also open a reserved page, so the state table is read first (a table scan, no system call).
int plat_mem_protect_committed(uint64_t addr, uint64_t n, int prot) {
    for (uint64_t a = addr, b; a < addr + n; a = b)
        if (plat_mem_state(a, addr + n, &b) < PLAT_PROT_NONE) return 0;
    return plat_mem_protect(addr, n, prot);
}

uint32_t plat_mem_protect_run_from(uint64_t addr, uint32_t pages, int from, int to) {
    uint32_t n = 0;
    while (n < pages && plat_mem_protect_page_from(addr + ((uint64_t)n << 12), from, to)) n++;
    return n;
}

int plat_mem_protect_page_from(uint64_t addr, int from, int to) {
    if (!pstate || addr >= PS_LIMIT || pstate[addr / PG] != PS_NONE + from) return 0;
    return plat_mem_protect(addr, PG, to);
}

int plat_mem_state_walk(uint64_t addr, uint64_t limit, uint64_t *end) { return plat_mem_state(addr, limit, end); }

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    if (!pstate || addr >= PS_LIMIT) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t lim = limit < PS_LIMIT ? limit : PS_LIMIT, i = addr / PG;
    uint8_t v = pstate[i];
    while ((i + 1) * PG < lim && pstate[i + 1] == v) i++;
    *end = (i + 1) * PG < lim ? (i + 1) * PG : lim;
    return v == PS_FREE ? PLAT_MEM_FREE : v == PS_RESERVED ? PLAT_MEM_RESERVED : v - PS_NONE;
}

// The kernel's write watch over [at, end): the pages it lists are appended to pages[*got...]. 0 on an error.
static int scan_written(uint64_t at, uint64_t end, uint64_t *pages, uint64_t *got, uint64_t max, int reset) {
    struct page_region r[256];
    while (at < end && *got < max) {
        // Written means: write-protection cleared, on a populated page (present or swapped out) that is not the shared
        // zero page. A page never touched since its commit has no protection marker either and counts as written to
        // the kernel; a read maps the zero page there. Neither is a write, as on Windows.
        struct pm_scan_arg arg = {.size = sizeof arg,
                                  .flags = reset ? PM_SCAN_WP_MATCHING | PM_SCAN_CHECK_WPASYNC : 0,
                                  .start = at, .end = end, .vec = (uint64_t)(uintptr_t)r, .vec_len = 256,
                                  .max_pages = max - *got,
                                  .category_inverted = PAGE_IS_PFNZERO,
                                  .category_mask = PAGE_IS_WRITTEN | PAGE_IS_PFNZERO,
                                  .category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED,
                                  .return_mask = PAGE_IS_WRITTEN};
        long k = ioctl(pm_fd, PAGEMAP_SCAN, &arg);
        if (k < 0) return 0;
        for (long i = 0; i < k; i++)
            for (uint64_t p = r[i].start; p < r[i].end && *got < max; p += PG) pages[(*got)++] = p;
        if (arg.walk_end <= at) break;
        at = arg.walk_end;
    }
    return 1;
}

// The dirty pages of driver-backed [at, end), appended likewise; reset closes them again (bk_apply's composition).
// Closing comes first for a run, then the bit clears: a writer that opened the page before the close wrote before the
// caller reads the bytes, one after it faults and marks the page again.
// bk_lock held: closes the run of pages [p0, p0 + n), all reported and wanted read-write, in one mprotect (a run of
// whole dirty blocks splits nothing inside it). A closing that fails (at the mapping limit, bk_open_wide) leaves the
// pages open: they stay dirty, so their writes are reported again rather than lost.
static void bk_close_run(uint64_t p0, uint64_t n) {
    if (!n) return;
    __atomic_add_fetch(&ds_closes, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&ds_closed, n, __ATOMIC_RELAXED);
    if (!mprotect((void *)(uintptr_t)(p0 * PG), n * PG, PROT_READ)) return;
    for (uint64_t p = p0; p < p0 + n; p++) pback[p] |= PB_DIRTY;
    if (__atomic_fetch_add(&bk_close_fails, 1, __ATOMIC_RELAXED) == 0)
        fprintf(stderr, "platform: driver-backed pages could not be closed again (%s): they stay open and count as "
                        "written\n", strerror(errno));
}

// bk_lock held, a page reported written at a reset and wanted read-write (hot blocks above): 1 when it stays open and
// dirty, 0 when the reset closes it.
static int bk_keep_open(uint64_t pg, uint64_t *kept, uint64_t *heated) {
    unsigned c = pcount[pg] + 1u;
    if (pback[pg] & PB_HOT) {
        if (c >= (unsigned)bk_hot_keep) {   // watched by its faults again from here
            pcount[pg] = 0;
            return 0;
        }
        pcount[pg] = (uint8_t)c;
        ++*kept;
        return 1;
    }
    if (c >= (unsigned)bk_hot_after) {
        pcount[pg] = 0;
        pback[pg] |= PB_HOT;
        ++*heated, ++*kept;
        return 1;
    }
    pcount[pg] = (uint8_t)c;
    return 0;
}

static void scan_dirty(uint64_t at, uint64_t end, uint64_t *pages, uint64_t *got, uint64_t max, int reset) {
    uint64_t t0 = reset ? ds_now() : 0, kept = 0, heated = 0;
    int hot = reset && bk_hot_after > 0 && pcount;
    bk_spin();
    uint64_t r0 = 0, rn = 0;   // the run of reported read-write pages closed together
    for (uint64_t a = at; a < end && *got < max; a += PG) {
        uint64_t pg = a / PG;
        if (!(pback[pg] & PB_DIRTY)) {
            if (hot && pcount[pg]) pcount[pg] = 0;   // not written since the last reset: its run ends (never a hot page)
            bk_close_run(r0, rn), rn = 0;
            continue;
        }
        pages[(*got)++] = a;
        if (!reset) continue;
        if (hot && pstate[pg] == PS_RW && !(pback[pg] & PB_COLD) && bk_keep_open(pg, &kept, &heated)) {   // stays open, dirty
            bk_close_run(r0, rn), rn = 0;
            continue;
        }
        pback[pg] &= (uint8_t)~(PB_DIRTY | PB_HOT);
        if (pstate[pg] != PS_RW) {
            bk_close_run(r0, rn), rn = 0;
        } else if (rn && r0 + rn == pg) {
            rn++;
        } else {
            bk_close_run(r0, rn);
            r0 = pg, rn = 1;
        }
    }
    bk_close_run(r0, rn);
    bk_unspin();
    if (reset) {
        __atomic_add_fetch(&ds_scans, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&ds_scan_ns, ds_now() - t0, __ATOMIC_RELAXED);
        if (kept) __atomic_add_fetch(&ds_kept, kept, __ATOMIC_RELAXED);
        if (heated) __atomic_add_fetch(&ds_heated, heated, __ATOMIC_RELAXED);
    }
}

uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    if (!max || !n) return 0;
    if (ww_fd < 0) return UINT64_MAX;
    uint64_t got = 0;
    for (uint64_t at = addr, end = addr + n; at < end && got < max;) {
        uint64_t stop = end;
        int backed = nbacked && at < PS_LIMIT && (pback[at / PG] & PB_BACKED);
        if (nbacked) {   // the run of pages of one kind from `at`
            uint64_t x = at;
            while (x < end && x < PS_LIMIT && !!(pback[x / PG] & PB_BACKED) == backed) x += PG;
            stop = x;
        }
        if (backed) scan_dirty(at, stop, pages, &got, max, reset);
        else if (!scan_written(at, stop, pages, &got, max, reset)) return UINT64_MAX;
        at = stop;
    }
    return got;
}

// ---- driver-backed memory (platform.h plat_mem_back)
static void fault_install(void);
// A swap holds the writers of the range: bk_hold is set, every page is made read-only whatever it wants, and a write
// fault inside waits in bk_write_fault until the swap ends. The swapping thread only reads the range.
static void bk_release(void) {
    __atomic_store_n(&bk_hold, 0, __ATOMIC_RELEASE);
    syscall(SYS_futex, &bk_hold, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

static int bk_begin(uint64_t addr, uint64_t n, int want_backed) {
    if (!pstate || !pback || ww_fd < 0 || (addr | n) & (PG - 1) || !n || addr + n > PS_LIMIT) return 0;
    for (uint64_t a = addr; a < addr + n; a += PG)
        if (pstate[a / PG] < PS_NONE || !!(pback[a / PG] & PB_BACKED) != want_backed) return 0;
    bk_spin();
    if (bk_hold) {   // one swap at a time
        bk_unspin();
        return 0;
    }
    bk_lo = addr, bk_hi = addr + n;
    __atomic_store_n(&bk_hold, 1, __ATOMIC_RELEASE);
    int ok = !mprotect((void *)(uintptr_t)addr, n, PROT_READ);
    bk_unspin();
    if (!ok) {
        bk_spin();
        bk_apply(addr, n);
        bk_unspin();
        bk_release();
    }
    return ok;
}

static void bk_end(uint64_t addr, uint64_t n) {
    bk_spin();
    __atomic_store_n(&bk_hold, 0, __ATOMIC_RELEASE);
    bk_apply(addr, n);
    bk_unspin();
    bk_release();
}

int plat_mem_back(uint64_t addr, uint64_t n, int (*place)(void *ctx), void *ctx) {
    fault_install();   // the dirty bits are set by the write fault
    bk_block_init();
    plat_mutex_lock(&vm_lock);
    int ok = bk_begin(addr, n, 0);
    if (!ok) {
        plat_mutex_unlock(&vm_lock);
        return 0;
    }
    uint64_t npg = n / PG, got = 0, pages[512];
    uint8_t *seed = calloc(npg, 1);   // the pages the write watch reported written, which stay dirty
    if (seed) {
        for (uint64_t at = addr; at < addr + n && scan_written(at, addr + n, pages, &got, 512, 0);) {
            for (uint64_t i = 0; i < got; i++) seed[(pages[i] - addr) / PG] = 1;
            at = got ? pages[got - 1] + PG : addr + n;
            if (!got) break;
            got = 0;
        }
        // whole dirty blocks (bk_block), so the first protections split the new mapping at block boundaries only; 2
        // marks a page taken in with its block's written page
        uint64_t first = addr / PG;
        for (uint64_t i = 0; bk_block > 1 && i < npg; i++) {
            if (seed[i] != 1) continue;
            uint64_t b0 = (first + i) & ~(bk_block - 1), b1 = b0 + bk_block;
            for (uint64_t p = b0 > first ? b0 : first; p < b1 && p < first + npg; p++)
                if (!seed[p - first]) seed[p - first] = 2;
        }
    }
    ok = seed && place(ctx);
    if (ok) {
        bk_spin();
        for (uint64_t i = 0; i < npg; i++)
            pback[addr / PG + i] = (uint8_t)((pback[addr / PG + i] & PB_COLD) | PB_BACKED | (seed[i] ? PB_DIRTY : 0));
        if (pcount) memset(pcount + addr / PG, 0, npg);
        __atomic_add_fetch(&nbacked, (int64_t)npg, __ATOMIC_RELAXED);
        bk_unspin();
    }
    free(seed);
    bk_end(addr, n);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

int plat_mem_unback(uint64_t addr, uint64_t n, int (*release)(void *ctx), void *ctx) {
    plat_mutex_lock(&vm_lock);
    int ok = bk_begin(addr, n, 1);
    if (!ok) {
        plat_mutex_unlock(&vm_lock);
        return 0;
    }
    uint64_t npg = n / PG;
    uint8_t *tmp = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (tmp == MAP_FAILED) tmp = NULL;
    if (tmp) {
        madvise(tmp, n, MADV_NOHUGEPAGE);
        memcpy(tmp, (void *)(uintptr_t)addr, n);
    }
    ok = tmp && release(ctx);
    if (ok) {
        // Over the released mapping: a move replaces the pages in one step, with no moment when the range is empty.
        void *m = mremap(tmp, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)(uintptr_t)addr);
        if (m == MAP_FAILED) {   // the copy then
            m = mmap((void *)(uintptr_t)addr, n, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
            if (m == MAP_FAILED) {
                fprintf(stderr, "platform: cannot give %#llx+%#llx back to anonymous memory (%s)\n",
                        (unsigned long long)addr, (unsigned long long)n, strerror(errno));
                abort();
            }
            memcpy(m, tmp, n);
            munmap(tmp, n);
        }
        madvise((void *)(uintptr_t)addr, n, MADV_NOHUGEPAGE);
        struct uffdio_register reg = {.range = {addr, n}, .mode = UFFDIO_REGISTER_MODE_WP};
        if (!ioctl(ww_fd, UFFDIO_REGISTER, &reg)) {
            // The copy populated every page, so all of them read as written; the clean ones are protected again.
            for (uint64_t i = 0; i < npg;) {
                if (pback[addr / PG + i] & PB_DIRTY) { i++; continue; }
                uint64_t j = i;
                while (j < npg && !(pback[addr / PG + j] & PB_DIRTY)) j++;
                struct uffdio_writeprotect wp = {.range = {addr + i * PG, (j - i) * PG}, .mode = UFFDIO_WRITEPROTECT_MODE_WP};
                ioctl(ww_fd, UFFDIO_WRITEPROTECT, &wp);
                i = j;
            }
        } else {
            fprintf(stderr, "platform: write watch over %#llx+%#llx failed again (%s)\n", (unsigned long long)addr,
                    (unsigned long long)n, strerror(errno));
        }
        bk_spin();
        for (uint64_t i = 0; i < npg; i++) pback[addr / PG + i] &= PB_COLD;   // the cold mark stays
        if (pcount) memset(pcount + addr / PG, 0, npg);
        __atomic_sub_fetch(&nbacked, (int64_t)npg, __ATOMIC_RELAXED);
        bk_unspin();
    } else if (tmp) {
        munmap(tmp, n);
    }
    bk_end(addr, n);
    plat_mutex_unlock(&vm_lock);
    return ok;
}

// One handler for the synchronous faults. A SIGSEGV whose page-fault error code has the write bit set goes to the
// write-fault hook first (memory.c thaws a frozen region); any other fault, in this executable or in a library (Mesa,
// SDL), then goes to the crash hook (main.c), which reports it and ends the process. Without a crash hook the fault
// gets the default action. Runs on the thread's signal stack.
static int (*fault_hook)(uint64_t addr);
static void (*crash_fn)(const PlatCrash *c);
// The access hook (plat_mem_access_hook): any SIGSEGV goes to it first, as the Windows build's vectored handler does:
// memory.c result_fault opens a page it closed (the GPU result guard, shadow storage's write-back on demand) and says
// so; a page it does not know goes on to the write-fault hook and the crash hook. kind as Windows gives it: 0 a read,
// 1 a write, 8 an instruction fetch (the page-fault error code's bits 1 and 4); rva: the faulting instruction's offset
// in this executable, ~0 outside it (the hook's own diagnostics).
static int (*access_hook)(uint64_t addr, int kind, uint64_t rva);
static uintptr_t exe_lo, exe_hi;
extern char _end[];   // the end of this executable's image (GNU ld and lld both define it)

static void fault_handler(int sig, siginfo_t *si, void *uc) {
    ucontext_t *u = uc;
    long err = u->uc_mcontext.gregs[REG_ERR];
    if (sig == SIGSEGV && (err & 2) && (nbacked || bk_hold) && bk_write_fault((uint64_t)(uintptr_t)si->si_addr)) return;
    if (sig == SIGSEGV && access_hook) {
        uintptr_t ip = (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
        int kind = (err & 16) ? 8 : (err & 2) ? 1 : 0;
        if (access_hook((uint64_t)(uintptr_t)si->si_addr, kind, ip >= exe_lo && ip < exe_hi ? (uint64_t)(ip - exe_lo) : ~0ull))
            return;
    }
    if (sig == SIGSEGV && fault_hook && (err & 2) && fault_hook((uint64_t)(uintptr_t)si->si_addr)) return;
    uintptr_t rip = (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
    Dl_info at, self;
    if (crash_fn) {
        int found = dladdr((void *)rip, &at) && at.dli_fname;
        PlatCrash c = {sig == SIGSEGV ? "access violation" : sig == SIGBUS ? "bus error"
                       : sig == SIGILL ? "illegal instruction" : "arithmetic exception",
                       (uint32_t)sig, rip, found ? rip - (uintptr_t)at.dli_fbase : rip, -1, 0};
        if (!found) {
            c.module = "";
        } else if (!dladdr((void *)plat_crash_hook, &self) || at.dli_fbase != self.dli_fbase) {
            const char *n = strrchr(at.dli_fname, '/');
            c.module = n ? n + 1 : at.dli_fname;
        }
        if (sig == SIGSEGV || sig == SIGBUS)
            c.access = (err & 16) ? 8 : (err & 2) ? 1 : 0, c.addr = (uint64_t)(uintptr_t)si->si_addr;
        crash_fn(&c);
    }
    signal(sig, SIG_DFL);   // returns into the faulting instruction, which faults again with the default action
}

static void fault_install(void) {
    static int done;
    if (done) return;
    done = 1;
    alt_stack();
    struct sigaction sa = {.sa_sigaction = fault_handler, .sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
}

void plat_mem_access_hook(int (*fn)(uint64_t addr, int kind, uint64_t rva)) {
    exe_lo = plat_exe_base(), exe_hi = (uintptr_t)_end;
    access_hook = fn;
    fault_install();
}

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    fault_install();
}

// Linux charges no commit for a read-write mapping until its pages are touched: the guest heap is committed up front.
int plat_mem_commit_hook(int (*fn)(uint64_t addr)) { (void)fn; return 0; }

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    fault_install();
}

void plat_reexec(void) {
    static char args[16384];
    char *argv[256];
    int argc = 0;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t n = f ? fread(args, 1, sizeof args - 1, f) : 0;
    if (f) fclose(f);
    args[n] = 0;
    for (size_t i = 0; i < n && argc < 255; i += strlen(args + i) + 1) argv[argc++] = args + i;
    argv[argc] = NULL;
    fflush(stdout);
    fflush(stderr);
    execv("/proc/self/exe", argv);
    fprintf(stderr, "FATAL: re-running the process failed (%s)\n", strerror(errno));
    _exit(70);
}

// Driver-backed pages (plat_mem_back: the guest pages that driver memory is placed over, the default on AMD and NVIDIA
// since 2.0.5) are VM_IO / VM_PFNMAP mappings of the GPU driver, which the page pinning under process_vm_readv refuses:
// every read of one failed. The texture pool's handle tables live in such pages (vk_texture.c ht_main), so on Linux no
// table ever named a texture, and under video memory pressure the eviction of class 3 (vk_texture.c evictable) took
// the baked lighting that only the tables name, which nothing brought back until the next map: the shaded sides of
// houses went pitch black (an RX 9070 XT under CachyOS, 2.0.6, fine with tex_evict_class = 2). For a range that is all
// driver-backed and readable, the read goes through /proc/self/mem instead, whose path calls the mapping's own access
// hook (TTM's for amdgpu, the NVIDIA driver's): the kernel copies the bytes, and a page unmapped meanwhile fails the
// read as before. Anything else keeps the old answer (a PROT_NONE guest page stays unreadable: /proc/self/mem would
// force it).
static int backed_readable(uint64_t addr, size_t n) {
    if (!__atomic_load_n(&nbacked, __ATOMIC_RELAXED) || !pback || !pstate || addr + n > PS_LIMIT || addr + n < addr) return 0;
    for (uint64_t p = addr / PG; p <= (addr + n - 1) / PG; p++)
        if (!(pback[p] & PB_BACKED) || pstate[p] < PS_READ) return 0;
    return 1;
}

static int backed_read(uint64_t addr, void *out, size_t n) {
    static int memfd = -2;
    int fd = __atomic_load_n(&memfd, __ATOMIC_ACQUIRE);
    if (fd == -2) {
        int f = open("/proc/self/mem", O_RDONLY | O_CLOEXEC), expect = -2;
        if (!__atomic_compare_exchange_n(&memfd, &expect, f < 0 ? -1 : f, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && f >= 0) close(f);
        fd = __atomic_load_n(&memfd, __ATOMIC_ACQUIRE);
        if (fd < 0) fprintf(stderr, "platform: /proc/self/mem does not open (%s): driver-backed pages stay unreadable\n", strerror(errno));
    }
    if (fd < 0) return 0;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread(fd, (uint8_t *)out + got, n - got, (off_t)(addr + got));
        if (r <= 0) return 0;
        got += (size_t)r;
    }
    static int told;
    if (!__atomic_exchange_n(&told, 1, __ATOMIC_RELAXED))
        fprintf(stderr, "platform: reads of driver-backed guest pages go through /proc/self/mem (the driver's mapping refuses "
                        "process_vm_readv)\n");
    return 1;
}

int plat_mem_read(uint64_t addr, void *out, size_t n) {
    struct iovec local = {out, n}, remote = {(void *)(uintptr_t)addr, n};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)n) return 1;
    return n && backed_readable(addr, n) && backed_read(addr, out, n);
}

int plat_mem_readable(uint64_t addr, uint64_t n) {
    uint8_t b;
    uint64_t end = addr + (n ? n : 1);
    for (uint64_t a = addr; a < end; a = (a | 4095) + 1)
        if (!plat_mem_read(a, &b, 1)) return 0;
    return 1;
}

void *plat_aligned_alloc(size_t size, size_t align) {
    void *p = NULL;
    return posix_memalign(&p, align < sizeof(void *) ? sizeof(void *) : align, size) ? NULL : p;
}

void plat_aligned_free(void *p) { free(p); }

// A PlatFile is the descriptor + 1, so descriptor 0 is not NULL.
PlatFile *plat_file_open(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1);
}

PlatFile *plat_file_open_unbuffered(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_DIRECT);
    return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1);
}

static int fd_of(PlatFile *f) { return (int)(intptr_t)f - 1; }

void plat_file_close(PlatFile *f) {
    if (f) close(fd_of(f));
}

int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    ssize_t k;
    do k = pread(fd_of(f), buf, n, (off_t)off);
    while (k < 0 && errno == EINTR);
    return k >= 0 ? k : errno == EFAULT ? -2 : -1;
}

int plat_file_id(PlatFile *f, PlatFileId *out) {
    struct stat st;
    if (fstat(fd_of(f), &st)) return 0;
    *out = (PlatFileId){(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size,
                        (uint64_t)st.st_mtim.tv_sec * 1000000000u + (uint64_t)st.st_mtim.tv_nsec,
                        (uint64_t)st.st_ctim.tv_sec * 1000000000u + (uint64_t)st.st_ctim.tv_nsec};
    return 1;
}

const void *plat_file_map(PlatFile *f) {
    struct stat st;
    if (fstat(fd_of(f), &st) || !st.st_size) return NULL;
    void *v = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd_of(f), 0);
    return v == MAP_FAILED ? NULL : v;
}

struct PlatView { int fd; void *data; uint64_t size; int write; };

PlatView *plat_view_open(const char *path, const void **data, uint64_t *size) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    void *v = !fstat(fd, &st) && st.st_size > 0 ? mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0) : MAP_FAILED;
    PlatView *pv = v != MAP_FAILED ? malloc(sizeof *pv) : NULL;
    if (!pv) {
        if (v != MAP_FAILED) munmap(v, (size_t)st.st_size);
        close(fd);
        return NULL;
    }
    *pv = (PlatView){fd, v, (uint64_t)st.st_size, 0};
    *data = v, *size = (uint64_t)st.st_size;
    return pv;
}

PlatView *plat_view_create(const char *path, uint64_t size, void **data) {
    if (!size) return NULL;
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return NULL;
    // blocks reserved now: a full disk fails here, not as a SIGBUS in a write through the view
    void *v = !posix_fallocate(fd, 0, (off_t)size) ? mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
    PlatView *pv = v != MAP_FAILED ? malloc(sizeof *pv) : NULL;
    if (!pv) {
        if (v != MAP_FAILED) munmap(v, (size_t)size);
        close(fd);
        unlink(path);
        return NULL;
    }
    *pv = (PlatView){fd, v, size, 1};
    *data = v;
    return pv;
}

int plat_view_close(PlatView *v, uint64_t keep) {
    if (!v) return 0;
    int ok = 1;
    if (v->write) ok = msync(v->data, (size_t)v->size, MS_SYNC) == 0;
    munmap(v->data, (size_t)v->size);
    if (v->write) ok = ok && !ftruncate(v->fd, (off_t)keep) && !fsync(v->fd);
    close(v->fd);
    free(v);
    return ok;
}

int plat_last_os_error(void) { return errno; }
int plat_fs_os_error(void) { return errno; }

static int fs_err(int e) {
    switch (e) {
    case ENOENT: case ENOTDIR: return PLAT_FS_NOT_FOUND;
    case EEXIST: return PLAT_FS_EXISTS;
    case ENOTEMPTY: return PLAT_FS_NOT_EMPTY;
    case EBUSY: case ETXTBSY: return PLAT_FS_BUSY;
    default: return PLAT_FS_ERROR;
    }
}

int plat_fs_kind(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return PLAT_FS_MISSING;
    return S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
}

int plat_fs_mkdir(const char *path) { return mkdir(path, 0755) ? fs_err(errno) : PLAT_FS_OK; }

int plat_fs_rmdir(const char *path) {
    struct stat st;
    if (!lstat(path, &st) && S_ISLNK(st.st_mode)) return unlink(path) ? fs_err(errno) : PLAT_FS_OK;
    return rmdir(path) ? fs_err(errno) : PLAT_FS_OK;
}

// Deleting needs write access to the directory, not to the file: a read-only file goes as any other.
int plat_fs_unlink(const char *path) { return unlink(path) ? fs_err(errno) : PLAT_FS_OK; }

// RENAME_NOREPLACE keeps Windows' rule that a rename never replaces; a file system without it (EINVAL) gets a check
// first, which another process could race but the save directories are ours.
int plat_fs_rename(const char *from, const char *to, int durable) {
    if (syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, RENAME_NOREPLACE)) {
        if (errno != EINVAL && errno != ENOSYS) return fs_err(errno);
        if (plat_fs_kind(to) != PLAT_FS_MISSING) return PLAT_FS_EXISTS;
        if (rename(from, to)) return fs_err(errno);
    }
    if (durable) {
        sync_dir_of(from);
        sync_dir_of(to);
    }
    return PLAT_FS_OK;
}

int plat_fs_link(const char *existing, const char *path) { return link(existing, path) ? fs_err(errno) : PLAT_FS_OK; }

int plat_fs_links(const char *path) {
    struct stat st;
    return stat(path, &st) ? 0 : (int)st.st_nlink;
}

void plat_fs_sync_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd >= 0) {
        fsync(fd);
        close(fd);
    }
}

// Open files never stop a rename here.
void plat_fs_busy_reason(const char *dir, char *out, size_t cap) {
    (void)dir;
    if (cap) *out = 0;
}

int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return fs_err(errno);
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        struct stat st;
        if (fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW)) continue;
        int kind = S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
        if (!cb(e->d_name, kind, kind == PLAT_FS_FILE ? (uint64_t)st.st_size : 0, ctx)) break;
    }
    closedir(d);
    return PLAT_FS_OK;
}

PlatFile *plat_fs_open(const char *path, int write, int *err) {
    struct stat st;
    int fd = open(path, (write ? O_RDWR : O_RDONLY) | O_CLOEXEC);
    if (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode))) {
        close(fd);
        fd = -1, errno = ENOENT;
    }
    if (fd < 0 && err) *err = fs_err(errno);
    return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1);
}

PlatFile *plat_fs_create(const char *path, int *err) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0 && err) *err = fs_err(errno);
    return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1);
}

// An advisory lock (flock) stands for Windows' share mode: every writer of these files takes it, readers do not.
PlatFile *plat_fs_open_sole(const char *path, int *err) {
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB)) {
        int e = errno;
        close(fd);
        fd = -1, errno = e == EWOULDBLOCK ? EBUSY : e;
    }
    if (fd < 0 && err) *err = fs_err(errno);
    return fd < 0 ? NULL : (PlatFile *)(intptr_t)(fd + 1);
}

int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off) {
    ssize_t k;
    do k = pwrite(fd_of(f), buf, n, (off_t)off);
    while (k < 0 && errno == EINTR);
    return k;
}

int plat_file_set_size(PlatFile *f, uint64_t size) { return ftruncate(fd_of(f), (off_t)size) ? fs_err(errno) : 0; }

int plat_file_fsync(PlatFile *f) { return fsync(fd_of(f)) == 0; }

int plat_temp_dir(char *out, size_t cap) {
    const char *t = getenv("TMPDIR");
    if (!t || !*t) t = "/tmp";
    size_t n = strlen(t);
    while (n > 1 && t[n - 1] == '/') n--;
    return snprintf(out, cap, "%.*s", (int)n, t) < (int)cap;
}

uintptr_t plat_exe_base(void) {
    Dl_info d;
    return dladdr((void *)plat_exe_base, &d) ? (uintptr_t)d.dli_fbase : 0;
}

int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    Dl_info d;
    if (!dladdr((void *)addr, &d) || !d.dli_fname) return 0;
    const char *n = strrchr(d.dli_fname, '/');
    *base = (uintptr_t)d.dli_fbase;
    return snprintf(name, cap, "%s", n ? n + 1 : d.dli_fname) < (int)cap;
}

int plat_exe_path(char *out, size_t cap) {
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n <= 0 || (size_t)n >= cap - 1) return 0;
    out[n] = 0;
    return 1;
}

size_t plat_getenv(const char *name, char *out, size_t cap) {
    const char *v = getenv(name);
    size_t n = v ? strlen(v) : 0;
    if (!n || n >= cap) return 0;
    memcpy(out, v, n + 1);
    return n;
}

// Cached per thread: plat_rmutex_lock asks on every acquire, hundreds of thousands of times a second in play, and
// gettid is a full syscall on Linux (Windows reads GetCurrentThreadId from the TEB). A thread's id never changes, and
// the runtime starts child processes with posix_spawn only, so no forked copy inherits a stale id. noinline: a fiber
// may resume on another thread (platform.h), and a caller that inlined this could keep the address of tid it computed
// before a plat_fiber_switch; as a call it reads the slot of the thread it runs on.
__attribute__((noinline)) uint32_t plat_thread_id(void) {
    static __thread uint32_t tid;
    if (!tid) tid = (uint32_t)syscall(SYS_gettid);
    return tid;
}

// The first set variable of names ("ru_RU.UTF-8") as a BCP-47 tag ("ru-RU") into tag; "" for C and POSIX.
static void locale_tag(const char *const *names, int n, char *tag, size_t cap) {
    const char *v = NULL;
    for (int i = 0; i < n && !(v && *v); i++) v = getenv(names[i]);
    size_t k = 0;
    if (v && strcmp(v, "C") && strncmp(v, "C.", 2) && strcmp(v, "POSIX"))
        for (; v[k] && v[k] != '.' && v[k] != '@' && k < cap - 1; k++) tag[k] = v[k] == '_' ? '-' : v[k];
    tag[k] = 0;
}

const char *plat_ui_language(void) {
    static char tag[32];
    static const char *const names[] = {"LC_ALL", "LC_MESSAGES", "LANG"};
    if (!tag[0]) locale_tag(names, 3, tag, sizeof tag);
    return tag;
}

const char *plat_user_locale(void) {
    static char tag[32];
    static const char *const names[] = {"LC_ALL", "LC_TIME", "LANG"};
    if (!tag[0]) locale_tag(names, 3, tag, sizeof tag);
    return tag;
}

// Noto CJK as the common distributions and SteamOS install it; one collection covers every CJK language.
int plat_font_path(const char *lang, char *out, size_t cap) {
    static const char *files[] = {
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc",
    };
    if (strcmp(lang, "ja") && strcmp(lang, "ko") && strcmp(lang, "zh-Hans") && strcmp(lang, "zh-Hant")) return 0;
    for (size_t i = 0; i < sizeof files / sizeof *files; i++)
        if (plat_file_exists(files[i])) return snprintf(out, cap, "%s", files[i]) < (int)cap;
    return 0;
}

// PRETTY_NAME of /etc/os-release and the kernel release: "SteamOS (Linux 6.16.12-valve)".
int plat_os_version(char *out, size_t cap) {
    char name[128] = "Linux";
    FILE *f = fopen("/etc/os-release", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "PRETTY_NAME=", 12)) {
                char *v = line + 12, *e;
                if (*v == '"') v++;
                if ((e = strpbrk(v, "\"\n"))) *e = 0;
                snprintf(name, sizeof name, "%s", v);
                break;
            }
        fclose(f);
    }
    struct utsname u;
    if (uname(&u)) return snprintf(out, cap, "%s", name) < (int)cap;
    return snprintf(out, cap, "%s (Linux %s)", name, u.release) < (int)cap;
}

int plat_is_wine(void) { return 0; }

int plat_gpu_scheduling(void) { return -1; }   // a Windows setting
const char *plat_gpu_scheduling_words(void) { return ""; }

int plat_machine_name(char *out, size_t cap) {
    FILE *f = fopen("/sys/class/dmi/id/product_name", "r");
    if (!f || !cap) return f ? fclose(f), 0 : 0;
    int ok = fgets(out, (int)cap, f) != NULL;
    fclose(f);
    if (ok) out[strcspn(out, "\r\n")] = 0;
    return ok && *out;
}

int plat_console_release(void) { return 0; }   // a terminal is never made for the game here

int plat_stderr_path(char *out, size_t cap) {
    struct stat st;
    if (fstat(2, &st) || !S_ISREG(st.st_mode)) return 0;
    ssize_t n = readlink("/proc/self/fd/2", out, cap - 1);
    if (n <= 0 || (size_t)n >= cap - 1) return 0;
    out[n] = 0;
    return 1;
}

// ---- process

#ifdef REKARINA_PGO_GEN
// compiler-rt's profile runtime (an instrumented build, tools/build_game.py --pgo gen). It writes its counters from an
// atexit handler, which _exit skips; __llvm_profile_dump writes them once and makes later writes no-ops.
int __llvm_profile_dump(void);
#endif

void plat_exit(int code) {
    plat_exit_hooks();
#ifdef REKARINA_PGO_GEN
    __llvm_profile_dump();
#endif
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

void plat_terminate(int code) {
    plat_exit_hooks();
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

int plat_setenv(const char *name, const char *value) {
    return (value ? setenv(name, value, 1) : unsetenv(name)) == 0;
}

uint32_t plat_process_id(void) { return (uint32_t)getpid(); }

uint64_t plat_process_cpu_ns(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t)) return 0;
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

// Field 22 of /proc/self/stat is the start time in clock ticks after boot; CLOCK_BOOTTIME is now after boot.
uint64_t plat_process_uptime_ns(void) {
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return 0;
    char buf[1024];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strrchr(buf, ')');   // the command name may hold spaces
    unsigned long long start = 0;
    if (!p || sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
                     &start) != 1)
        return 0;
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    uint64_t now = (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
    uint64_t at = start * (1000000000u / (uint64_t)sysconf(_SC_CLK_TCK));
    return now > at ? now - at : 0;
}

int64_t plat_boot_time_s(void) {   // CLOCK_BOOTTIME counts suspend too: one value for the whole boot
    struct timespec t;
    if (clock_gettime(CLOCK_BOOTTIME, &t)) return 0;
    return (int64_t)(plat_unix_time_ns() / 1000000000u) - (int64_t)t.tv_sec;
}

uint64_t plat_unix_time_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

void plat_local_time(struct tm *out) {
    time_t t = time(NULL);
    localtime_r(&t, out);
}

// The range of the Windows CRT's localtime_s and gmtime_s (1970 to 3000), which glibc exceeds: the game's time
// service reports times outside it as invalid on both hosts.
#define PLAT_TIME_MAX 32535215999ll

int plat_localtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && localtime_r(&t, out) != NULL;
}

int plat_gmtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return unix_s >= 0 && unix_s <= PLAT_TIME_MAX && gmtime_r(&t, out) != NULL;
}

long plat_tz_west(void) {
    tzset();
    return timezone;
}

int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms) {
    // the arguments, NUL-separated, from /proc/self/cmdline
    static char args[16384];
    char *argv[256];
    int argc = 0;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t n = f ? fread(args, 1, sizeof args - 1, f) : 0;
    if (f) fclose(f);
    args[n] = 0;
    for (size_t i = 0; i < n && argc < 255; i += strlen(args + i) + 1) argv[argc++] = args + i;
    argv[argc] = NULL;
    char exe[PATH_MAX];
    if (!argc || !plat_exe_path(exe, sizeof exe)) return -1;
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return -1;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, p[1], 1);
    posix_spawn_file_actions_adddup2(&fa, p[1], 2);
    setenv(env_name, env_value, 1);
    pid_t pid;
    int e = posix_spawn(&pid, exe, &fa, NULL, argv, environ);
    unsetenv(env_name);
    posix_spawn_file_actions_destroy(&fa);
    close(p[1]);
    if (e) {
        close(p[0]);
        return -1;
    }
    size_t len = 0;
    char sink[512];
    ssize_t k;
    while (len + 1 < cap && (k = read(p[0], out + len, cap - 1 - len)) != 0)
        if (k > 0) len += (size_t)k;
        else if (errno != EINTR) break;
    if (cap) out[len] = 0;
    while ((k = read(p[0], sink, sizeof sink)) > 0 || (k < 0 && errno == EINTR)) {}
    close(p[0]);
    int status = 0;
    uint64_t end = plat_now_ns() + (uint64_t)timeout_ms * 1000000u;
    while (waitpid(pid, &status, timeout_ms ? WNOHANG : 0) == 0) {
        if (plat_now_ns() >= end) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            break;
        }
        plat_sleep_ms(10);
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
}

int plat_random(void *out, size_t n) {
    uint8_t *p = out;
    while (n) {
        ssize_t k = getrandom(p, n, 0);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        p += k, n -= (size_t)k;
    }
    return 1;
}

// ---- desktop

int plat_clipboard_set(const char *utf8) { return SDL_SetClipboardText(utf8); }

static void reap_main(void *arg) {
    waitpid((pid_t)(intptr_t)arg, NULL, 0);
}

// xdg-open picks the desktop's file manager; it runs detached, so a slow answer does not hold up the caller, and a
// thread of its own reaps it so it does not stay a zombie.
int plat_message_box(const char *title, const char *text) { (void)title, (void)text; return 0; }

int plat_open_folder(const char *path) {
    struct stat st;
    if (stat(path, &st) || !S_ISDIR(st.st_mode)) return 0;
    posix_spawnattr_t a;
    posix_spawnattr_init(&a);
    posix_spawnattr_setflags(&a, POSIX_SPAWN_SETSID);
    char *argv[] = {"xdg-open", (char *)path, NULL};
    pid_t pid;
    int e = posix_spawnp(&pid, "xdg-open", NULL, &a, argv, environ);
    posix_spawnattr_destroy(&a);
    if (e) return 0;
    plat_thread_spawn(reap_main, (void *)(intptr_t)pid, "reap", 64 << 10);
    return 1;
}

// ---- dynamic libraries

void *plat_lib_open(const char *name) { return dlopen(name, RTLD_NOW | RTLD_LOCAL); }
void *plat_lib_sym(void *lib, const char *name) { return lib ? dlsym(lib, name) : NULL; }

void *plat_lib_open_beside(const char *name, int *missing) {
    char path[PATH_MAX];
    if (missing) *missing = 0;
    if (!plat_exe_path(path, sizeof path)) return NULL;
    char *end = strrchr(path, '/');
    if (!end || (size_t)(end + 1 - path) + strlen(name) + 1 > sizeof path) return NULL;
    strcpy(end + 1, name);
    if (access(path, F_OK)) {
        if (missing) *missing = 1;
        return NULL;
    }
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}

int plat_audio_out_volume(const char *const *names, int n, float *volume, int *muted, char *found, size_t cap) {
    (void)names, (void)n, (void)volume, (void)muted, (void)found, (void)cap;
    return 0;   // (PipeWire / PulseAudio volumes are not read: the cable path is Windows' for now)
}

// ---- machine load: /proc/stat and /proc/self/stat for the CPU, hwmon for the temperature, the amdgpu sysfs files of
// the render device for the GPU.

struct PlatLoad {
    uint64_t busy, total, proc;   // the previous call's jiffies; total 0 before the first
    uint64_t proc_ns;
    char gpu[256];                // /sys/class/drm/cardN/device of the GPU in use; empty when unknown
    char temp[256];               // the CPU's hwmon temp1_input; empty when unknown
};

static int read_u64_file(const char *path, uint64_t *v) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    unsigned long long x;
    int ok = fscanf(f, "%llu", &x) == 1;
    fclose(f);
    if (ok) *v = x;
    return ok;
}

// The hwmon device of the CPU package: k10temp (AMD), coretemp (Intel), or the first that has a temp1_input.
static void find_cpu_temp(char *out, size_t cap) {
    out[0] = 0;
    DIR *d = opendir("/sys/class/hwmon");
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (e->d_name[0] == '.') continue;
        char path[256], name[64] = "";
        snprintf(path, sizeof path, "/sys/class/hwmon/%s/name", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (!fgets(name, sizeof name, f)) name[0] = 0;
        fclose(f);
        name[strcspn(name, "\n")] = 0;
        int cpu = !strcmp(name, "k10temp") || !strcmp(name, "coretemp") || !strcmp(name, "zenpower");
        snprintf(path, sizeof path, "/sys/class/hwmon/%s/temp1_input", e->d_name);
        if ((cpu || !out[0]) && plat_file_exists(path)) snprintf(out, cap, "%s", path);
        if (cpu && out[0]) break;
    }
    closedir(d);
}

// The DRM card with gpu_busy_percent (amdgpu) on PCI bus bus, the game's device. With bus -1 (no VK_EXT_pci_bus_info):
// of several, the one with the most VRAM in use. None when the game's GPU has no such file (NVIDIA): the overlay then
// takes its load and VRAM from NVML, not from an idle integrated GPU.
static void find_gpu(char *out, size_t cap, int bus) {
    out[0] = 0;
    uint64_t best = 0;
    DIR *d = opendir("/sys/class/drm");
    if (!d) return;
    for (struct dirent *e; (e = readdir(d));) {
        if (strncmp(e->d_name, "card", 4) || strchr(e->d_name, '-')) continue;
        char dev[256], path[300];
        snprintf(dev, sizeof dev, "/sys/class/drm/%s/device", e->d_name);
        snprintf(path, sizeof path, "%s/gpu_busy_percent", dev);
        uint64_t v, used = 0;
        if (!read_u64_file(path, &v)) continue;
        if (bus >= 0) {   // device links to the PCI function, "0000:03:00.0": domain, bus, device, function
            char real[PATH_MAX];
            unsigned dom, b;
            const char *base = realpath(dev, real) ? strrchr(real, '/') : NULL;
            if (!base || sscanf(base + 1, "%x:%x:", &dom, &b) != 2 || (int)b != bus) continue;
        }
        snprintf(path, sizeof path, "%s/mem_info_vram_used", dev);
        read_u64_file(path, &used);
        if (!out[0] || used > best) snprintf(out, cap, "%s", dev), best = used;
    }
    closedir(d);
}

PlatLoad *plat_load_open(const uint8_t *gpu_luid, int pci_bus) {
    (void)gpu_luid;   // Linux has no adapter LUIDs; the PCI bus names the card
    PlatLoad *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    find_cpu_temp(l->temp, sizeof l->temp);
    find_gpu(l->gpu, sizeof l->gpu, pci_bus);
    return l;
}

void plat_load_close(PlatLoad *l) { free(l); }

void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c) {
    *total_pct = *proc_pct = *temp_c = -1;
    if (!l) return;
    FILE *f = fopen("/proc/stat", "r");
    unsigned long long v[10] = {0};
    int n = f ? fscanf(f, "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1], &v[2], &v[3], &v[4],
                       &v[5], &v[6], &v[7], &v[8], &v[9])
              : 0;
    if (f) fclose(f);
    uint64_t pns = plat_process_cpu_ns();
    if (n >= 8) {
        uint64_t idle = v[3] + v[4], total = 0;
        for (int i = 0; i < 8; i++) total += v[i];   // guest time is already inside user time
        uint64_t busy = total - idle;
        if (l->total && total > l->total) {
            uint64_t dt = total - l->total;
            *total_pct = 100.0f * (float)(busy - l->busy) / (float)dt;
            // the process time is in ns, the machine's in jiffies summed over every CPU
            double dt_ns = (double)dt * 1e9 / (double)sysconf(_SC_CLK_TCK);
            *proc_pct = (float)(100.0 * (double)(pns - l->proc_ns) / dt_ns);
        }
        l->busy = busy, l->total = total, l->proc_ns = pns;
    }
    uint64_t mc;
    if (l->temp[0] && read_u64_file(l->temp, &mc)) *temp_c = (float)mc / 1000.0f;
}

void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb) {
    *load_pct = *vram_used_mb = -1;
    if (!l || !l->gpu[0]) return;
    char path[300];
    uint64_t v;
    snprintf(path, sizeof path, "%s/gpu_busy_percent", l->gpu);
    if (read_u64_file(path, &v)) *load_pct = (float)v;
    snprintf(path, sizeof path, "%s/mem_info_vram_used", l->gpu);
    if (read_u64_file(path, &v)) *vram_used_mb = (float)(v >> 20);
}

void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb) {
    *used_mb = *total_mb = *proc_mb = -1;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[128];
        unsigned long long total = 0, avail = 0, k;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemTotal: %llu kB", &k) == 1) total = k;
            else if (sscanf(line, "MemAvailable: %llu kB", &k) == 1) avail = k;
        }
        fclose(f);
        if (total) *total_mb = (float)(total >> 10), *used_mb = (float)((total - avail) >> 10);
    }
    f = fopen("/proc/self/statm", "r");
    unsigned long long size, resident;
    if (f && fscanf(f, "%llu %llu", &size, &resident) == 2) *proc_mb = (float)(resident * (uint64_t)sysconf(_SC_PAGESIZE) >> 20);
    if (f) fclose(f);
}

void plat_process_memory(uint64_t *resident, uint64_t *private_bytes) {
    *resident = *private_bytes = 0;
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return;
    char line[128];
    unsigned long long k;
    while (fgets(line, sizeof line, f)) {
        if (sscanf(line, "VmRSS: %llu kB", &k) == 1) *resident = (uint64_t)k << 10;
        else if (sscanf(line, "RssAnon: %llu kB", &k) == 1) *private_bytes = (uint64_t)k << 10;
    }
    fclose(f);
}

// Linux overcommits by default, so CommitLimit binds only with vm.overcommit_memory = 2; Committed_AS is what the
// system has promised. The process's share is its resident anonymous memory, the nearest to Windows' private bytes.
// Without the strict mode Committed_AS passes CommitLimit on PCs with no shortage at all (players' logs: 36.4 of 33.0
// GB, 42.8 and 44.9 of 46.7 GB, none of them with the memory nearly full), and every rule of a short commit ran for
// them all session (vk_memory.c vk_mem_commit_tight: released images dropped, the left map's textures evicted behind
// each loading screen, no idle staging block kept, the texture stream's staging cap a quarter). There the limit is the
// memory itself and what is in use is all of it but MemAvailable, the memory the kernel gives without swapping out.
void plat_commit_info(double *proc_mb, double *used_mb, double *limit_mb) {
    *proc_mb = *used_mb = *limit_mb = -1;
    static int strict = -1;   // vm.overcommit_memory = 2
    if (strict < 0) {
        FILE *o = fopen("/proc/sys/vm/overcommit_memory", "r");
        int m = 0;
        strict = o && fscanf(o, "%d", &m) == 1 && m == 2;
        if (o) fclose(o);
    }
    char line[128];
    unsigned long long k, total = 0, avail = 0;
    int have_avail = 0;
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "CommitLimit: %llu kB", &k) == 1) { if (strict) *limit_mb = (double)(k >> 10); }
            else if (sscanf(line, "Committed_AS: %llu kB", &k) == 1) { if (strict) *used_mb = (double)(k >> 10); }
            else if (sscanf(line, "MemTotal: %llu kB", &k) == 1) total = k;
            else if (sscanf(line, "MemAvailable: %llu kB", &k) == 1) avail = k, have_avail = 1;
        }
        fclose(f);
    }
    if (!strict && total && have_avail)
        *limit_mb = (double)(total >> 10), *used_mb = (double)((total > avail ? total - avail : 0) >> 10);
    uint64_t resident, private_bytes;
    plat_process_memory(&resident, &private_bytes);
    if (private_bytes) *proc_mb = (double)(private_bytes >> 20);
}

// ---- child processes

struct PlatChild {
    pid_t pid;
    int in, out;   // in: our write end, out: our read end
};

PlatChild *plat_child_start(const char *exe, const char *arg, uint32_t *err) {
    if (err) *err = 0;
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC)) return NULL;
    if (pipe2(out, O_CLOEXEC)) {
        close(in[0]), close(in[1]);
        return NULL;
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    char *argv[] = {(char *)exe, (char *)arg, NULL};
    pid_t pid;
    int e = posix_spawn(&pid, exe, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(in[0]);
    close(out[1]);
    if (e) {
        close(in[1]), close(out[0]);
        if (err) *err = (uint32_t)e;
        return NULL;
    }
    PlatChild *c = malloc(sizeof *c);
    if (!c) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(in[1]), close(out[0]);
        return NULL;
    }
    c->pid = pid, c->in = in[1], c->out = out[0];
    return c;
}

void plat_child_stop(PlatChild *c) {
    if (!c) return;
    close(c->in);
    close(c->out);
    kill(c->pid, SIGKILL);
    waitpid(c->pid, NULL, 0);
    free(c);
}

// A child that died makes the write fail with EPIPE; SIGPIPE is ignored for the process (main.c), as Windows has none.
int plat_child_write(PlatChild *c, const void *data, size_t n) { return write_all(c->in, data, n); }

long plat_child_read(PlatChild *c, void *buf, size_t cap) {
    ssize_t k;
    do k = read(c->out, buf, cap);
    while (k < 0 && errno == EINTR);
    return (long)k;
}

// ---- local IPC (platform.h): Discord's Rich Presence Unix domain socket
struct PlatIpc { int fd; };

PlatIpc *plat_ipc_connect(const char *name) {
    const char *dirs[] = {getenv("DISCORD_IPC_PATH"), getenv("XDG_RUNTIME_DIR"), getenv("TMPDIR"), "/tmp"};
    for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++) {
        if (!dirs[d] || !*dirs[d]) continue;
        char path[sizeof ((struct sockaddr_un *)0)->sun_path];
        if ((size_t)snprintf(path, sizeof path, "%s/%s", dirs[d], name) >= sizeof path) continue;
        int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (fd < 0) return NULL;
        struct sockaddr_un sa = {0};
        sa.sun_family = AF_UNIX;
        strcpy(sa.sun_path, path);
        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
            PlatIpc *p = malloc(sizeof *p);
            if (!p) {
                close(fd);
                return NULL;
            }
            p->fd = fd;
            return p;
        }
        close(fd);   // nothing listens at this path: the next directory may have it
    }
    return NULL;
}

int plat_ipc_read(PlatIpc *p, void *buf, size_t n, uint32_t ms) {
    struct pollfd pf = {.fd = p->fd, .events = POLLIN};
    int r = poll(&pf, 1, (int)ms);
    if (r <= 0) return r < 0 && errno != EINTR ? -1 : 0;
    ssize_t got = recv(p->fd, buf, n, 0);
    return got > 0 ? (int)got : -1;   // 0 bytes: the peer closed the socket
}

int plat_ipc_write(PlatIpc *p, const void *buf, size_t n) {
    const uint8_t *at = buf;
    while (n) {
        ssize_t put = send(p->fd, at, n, MSG_NOSIGNAL);   // a closed peer is an error, not a SIG_PIPE
        if (put <= 0) {
            if (put < 0 && errno == EINTR) continue;
            return 0;
        }
        at += put, n -= put;
    }
    return 1;
}

void plat_ipc_close(PlatIpc *p) {
    if (!p) return;
    close(p->fd);
    free(p);
}


// ---- restart
// REKARINA_RESTART_WAIT names the process that called plat_restart, as its id and start time (field 22 of /proc/<pid>/stat,
// clock ticks after boot): a process that has only reused the id is not waited for. Waiting keeps the new process off
// the old one's files (the log it moves at start, the saves) until the old one is gone. The new process gets no
// descriptor past stderr (glibc 2.34's closefrom file action), and the default signal mask and dispositions, whatever
// the calling thread had.
#define RESTART_WAIT "REKARINA_RESTART_WAIT"

// The start time of process pid (field 22 of its /proc stat line), 0 when it is gone.
static unsigned long long process_start(int pid) {
    char path[64], buf[1024];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strrchr(buf, ')');   // the command name may hold spaces
    unsigned long long start = 0;
    if (!p || sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %*u %*u %*d %*d %*d %*d %*d %*d %llu",
                     &start) != 1)
        return 0;
    return start;
}

// glibc 2.34 added posix_spawn_file_actions_addclosefrom_np, and the release links against the Steam Runtime's 2.31: a
// weak reference, used when the running glibc has it. Without it the child inherits the open descriptors.
extern int posix_spawn_file_actions_addclosefrom_np(posix_spawn_file_actions_t *fa, int from) __attribute__((weak));

static void spawn_close_from(posix_spawn_file_actions_t *fa, int from) {
    if (posix_spawn_file_actions_addclosefrom_np) posix_spawn_file_actions_addclosefrom_np(fa, from);
}

int plat_restart(void) {
    // the arguments, NUL-separated, from /proc/self/cmdline
    static char args[16384];
    char *argv[256];
    int argc = 0;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    size_t n = f ? fread(args, 1, sizeof args - 1, f) : 0;
    if (f) fclose(f);
    args[n] = 0;
    for (size_t i = 0; i < n && argc < 255; i += strlen(args + i) + 1) argv[argc++] = args + i;
    argv[argc] = NULL;
    char exe[PATH_MAX], wait[64];
    if (!argc || !plat_exe_path(exe, sizeof exe)) return 0;
    snprintf(wait, sizeof wait, "%d.%llu", (int)getpid(), process_start((int)getpid()));
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    spawn_close_from(&fa, 3);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setsigdefault(&at, &all);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    setenv(RESTART_WAIT, wait, 1);
    pid_t pid;
    int e = posix_spawn(&pid, exe, &fa, &at, argv, environ);
    unsetenv(RESTART_WAIT);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return e == 0;
}

int plat_spawn(const char *const *argv, const char *cwd) {
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    spawn_close_from(&fa, 3);
    posix_spawn_file_actions_addchdir_np(&fa, cwd);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    sigset_t none, all;
    sigemptyset(&none);
    sigfillset(&all);
    posix_spawnattr_setsigmask(&at, &none);
    posix_spawnattr_setsigdefault(&at, &all);
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID);
    pid_t pid;
    int e = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return e == 0;
}

int plat_restart_wait(uint32_t timeout_ms) {
    const char *v = getenv(RESTART_WAIT);
    if (!v) return 0;
    int pid = 0;
    unsigned long long start = 0;
    int ok = sscanf(v, "%d.%llu", &pid, &start) == 2 && pid > 0 && start;
    unsetenv(RESTART_WAIT);   // the processes this one starts do not wait again
    if (!ok) return 0;
    // The descriptor is taken first: a start time that still matches then proves it is that process, not a new one with
    // the id. It reads as ready once the process has exited, reaped or not.
    int fd = (int)syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) return 0;   // already gone
    int r = 0;
    if (process_start(pid) == start) {
        struct pollfd p = {fd, POLLIN, 0};
        do r = poll(&p, 1, (int)timeout_ms);
        while (r < 0 && errno == EINTR);
        r = r > 0 ? 1 : -1;
    }
    close(fd);
    return r;
}
