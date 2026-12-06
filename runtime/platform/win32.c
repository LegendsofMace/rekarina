// Windows implementation of platform.h: CreateThread, QueryPerformanceCounter, high-resolution waitable timers,
// SRW locks and condition variables.
#include <io.h>
#include <stdio.h>
#include <windows.h>
#include <bcrypt.h>
#include <endpointvolume.h>
#include <mmdeviceapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <psapi.h>
#include <restartmanager.h>
#include <shellapi.h>
#include <timeapi.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>
#include <errno.h>
#include <time.h>
#include <winevt.h>

#include "../ftrace.h"   // DEBUG-FAULTTRACE
#include "cfg.h"
#include "platform.h"

_Static_assert(sizeof(PlatMutex) == sizeof(SRWLOCK), "PlatMutex holds an SRWLOCK");
_Static_assert(sizeof(PlatCond) == sizeof(CONDITION_VARIABLE), "PlatCond holds a CONDITION_VARIABLE");

// ---- threads

struct PlatThread {
    HANDLE h;
    PlatThreadFn fn;
    void *arg;
};

static DWORD WINAPI thread_main(LPVOID p) {
    PlatThread *t = p;
    t->fn(t->arg);
    return 0;
}

PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    return plat_thread_new_ex(fn, arg, name, 0);
}

PlatThread *plat_thread_new_ex(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->h = CreateThread(NULL, stack ? stack : PLAT_STACK_DEFAULT, thread_main, t,
                        CREATE_SUSPENDED | STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t->h) { free(t); errno = EAGAIN; return NULL; }   // as pthread_create says it on Linux, for the caller's log
    if (name) {
        wchar_t w[64];
        if (MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 64)) SetThreadDescription(t->h, w);
    }
    ResumeThread(t->h);
    return t;
}

void plat_thread_join(PlatThread *t) {
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}

int plat_thread_join_ns(PlatThread *t, uint64_t ns) {
    uint64_t ms = (ns + 999999) / 1000000;
    if (WaitForSingleObject(t->h, ms >= INFINITE ? INFINITE - 1 : (DWORD)ms) != WAIT_OBJECT_0) return 0;
    CloseHandle(t->h);
    free(t);
    return 1;
}

// The thread keeps using t->fn and t->arg, so the struct stays allocated (a few bytes per detached thread).
void plat_thread_detach(PlatThread *t) {
    CloseHandle(t->h);
    t->h = NULL;
}

int plat_cpu_cores(uint64_t *all, uint64_t *first) {
    DWORD_PTR proc, sys;
    *all = *first = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys)) return 0;
    *all = proc;
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *buf = len ? malloc(len) : NULL;
    int cores = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationProcessorCore, buf, &len))
        for (DWORD off = 0; off < len;) {
            SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (void *)((char *)buf + off);
            KAFFINITY m = e->Processor.GroupMask[0].Mask & proc;
            if (e->Processor.GroupMask[0].Group == 0 && m) *first |= m & -m, cores++;   // the lowest of the core's
            off += e->Size;
        }
    free(buf);
    return cores;
}

// CPU sets (Windows 10): unlike an affinity mask, a thread's selected sets need not lie inside the process's default
// sets, so the process takes every core but one and the thread takes that one. Looked up by name: older import
// libraries do not list these.
typedef struct {
    DWORD size, type;
    DWORD id;
    WORD group;
    BYTE lp, core, llc, numa, eff, flags;
    DWORD reserved;
    DWORD64 tag;
} CpuSetInfo;   // SYSTEM_CPU_SET_INFORMATION with its CpuSet member
int plat_thread_own_core(void) {
    HMODULE k = GetModuleHandleA("kernel32.dll");
    BOOL (WINAPI *info)(void *, ULONG, PULONG, HANDLE, ULONG) = (void *)GetProcAddress(k, "GetSystemCpuSetInformation");
    BOOL (WINAPI *proc_sets)(HANDLE, const ULONG *, ULONG) = (void *)GetProcAddress(k, "SetProcessDefaultCpuSets");
    BOOL (WINAPI *thread_sets)(HANDLE, const ULONG *, ULONG) = (void *)GetProcAddress(k, "SetThreadSelectedCpuSets");
    if (!info || !proc_sets || !thread_sets) return -1;
    ULONG len = 0;
    info(NULL, 0, &len, GetCurrentProcess(), 0);
    uint8_t *buf = len ? malloc(len) : NULL;
    if (!buf || !info(buf, len, &len, GetCurrentProcess(), 0)) return free(buf), -1;
    ULONG own[64], rest[1024], nown = 0, nrest = 0;
    int core = -1, group = 0, cores = 0, seen[256] = {0};
    for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {   // the last core of group 0 with the highest efficiency class
        const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
        if (!e->size) break;
        if (e->type == 0 && e->group == 0) {
            if (!seen[e->core]) seen[e->core] = 1, cores++;
            if (core < 0 || e->eff > ((const CpuSetInfo *)(buf + group))->eff ||
                (e->eff == ((const CpuSetInfo *)(buf + group))->eff && e->core >= core))
                core = e->core, group = (int)at;
        }
        at += e->size;
    }
    if (core < 0 || cores < 4) return free(buf), -1;
    for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {
        const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
        if (!e->size) break;
        if (e->type == 0) {
            if (e->group == 0 && e->core == core) { if (nown < 64) own[nown++] = e->id; }
            else if (nrest < 1024) rest[nrest++] = e->id;
        }
        at += e->size;
    }
    free(buf);
    if (!nown || !nrest || !proc_sets(GetCurrentProcess(), rest, nrest)) return -1;
    if (!thread_sets(GetCurrentThread(), own, nown)) return proc_sets(GetCurrentProcess(), NULL, 0), -1;
    return core;
}

int plat_process_affinity(uint64_t mask) { return SetProcessAffinityMask(GetCurrentProcess(), (DWORD_PTR)mask) != 0; }

// Which CPU sets are on slower cores. Normally those below the highest efficiency class. Some hybrid Intel parts report
// every core in one class (a laptop part with 8 cores of two logical processors and 4 of one). That happens on some
// Windows versions and firmware. There a processor with cores of one logical processor beside cores of two is hybrid
// and the one-processor cores are the slower ones: plain processors have the same count on every core, whether SMT is
// on or off. The fallback is SavageWindRecomp's (runtime/platform/windows.c cores_mixed, MIT; written anew here). Only
// group 0 is looked at for it: machines with more than 64 logical processors are not hybrid.
typedef struct { int top, split; uint8_t lps[256]; } CpuRule;
static void cpu_rule(const uint8_t *buf, ULONG len, CpuRule *r) {
    int low = 256, minl = 256, maxl = 0, other_group = 0;
    memset(r, 0, sizeof *r);
    r->top = -1;
    for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {
        const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
        if (!e->size) break;
        if (e->type == 0) {
            if (e->eff > r->top) r->top = e->eff;
            if (e->eff < low) low = e->eff;
            if (e->group) other_group = 1;
            else if (r->lps[e->core] < 255) r->lps[e->core]++;
        }
        at += e->size;
    }
    for (int c = 0; c < 256; c++)
        if (r->lps[c]) minl = r->lps[c] < minl ? r->lps[c] : minl, maxl = r->lps[c] > maxl ? r->lps[c] : maxl;
    r->split = !other_group && low == r->top && minl == 1 && maxl >= 2;
}
static int cpu_set_slow(const CpuSetInfo *e, const CpuRule *r) {
    return r->split ? e->group == 0 && r->lps[e->core] == 1 : e->eff != r->top;
}

// The CPU sets by speed, read once: the ids of the fast cores' sets (cpu_set_slow), and which logical processors of group 0
// are on slower cores. REKARINA_CPU_SLOW=<n> (plat_cpu_fast) calls group 0's last n logical processors slow instead, so
// the paths below run on a machine with one kind of core.
static struct { volatile int known; uint64_t slow_lp; ULONG fast[256]; ULONG nfast; } CS;
static PlatMutex cs_lock = PLAT_MUTEX_INIT;
static void cpu_sets_read(void) {
    if (__atomic_load_n(&CS.known, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&cs_lock);
    if (!CS.known) {
        HMODULE k = GetModuleHandleA("kernel32.dll");
        BOOL (WINAPI *info)(void *, ULONG, PULONG, HANDLE, ULONG) = (void *)GetProcAddress(k, "GetSystemCpuSetInformation");
        ULONG len = 0;
        if (info) info(NULL, 0, &len, GetCurrentProcess(), 0);
        uint8_t *buf = len ? malloc(len) : NULL;
        if (buf && info(buf, len, &len, GetCurrentProcess(), 0)) {
            uint32_t slow = 0, fast = plat_cpu_fast(&slow), n = fast + slow;
            const char *fake = cfg_env("REKARINA_CPU_SLOW");
            int faked = fake && atoi(fake) > 0;
            CpuRule rule;
            cpu_rule(buf, len, &rule);
            for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {
                const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
                if (!e->size) break;
                if (e->type == 0) {
                    int is_slow = faked ? e->group == 0 && e->lp >= n - slow : cpu_set_slow(e, &rule);
                    if (is_slow && e->group == 0 && e->lp < 64) CS.slow_lp |= 1ull << e->lp;
                    else if (!is_slow && CS.nfast < 256) CS.fast[CS.nfast++] = e->id;
                }
                at += e->size;
            }
        }
        free(buf);
        __atomic_store_n(&CS.known, 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&cs_lock);
}

int plat_thread_on_slow_core(void) {
    cpu_sets_read();
    if (!CS.slow_lp) return -1;
    PROCESSOR_NUMBER pn;
    GetCurrentProcessorNumberEx(&pn);
    if (pn.Group != 0 || pn.Number >= 64) return -1;
    return (int)((CS.slow_lp >> pn.Number) & 1);
}

int plat_thread_fast_cores(void) {
    cpu_sets_read();
    if (!CS.slow_lp || !CS.nfast) return 0;
    BOOL (WINAPI *thread_sets)(HANDLE, const ULONG *, ULONG) =
        (void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetThreadSelectedCpuSets");
    return thread_sets && thread_sets(GetCurrentThread(), CS.fast, CS.nfast) ? 1 : 0;
}

uint64_t plat_cpu_cache_cores(void) {
    static volatile int known;
    static uint64_t mask;
    if (__atomic_load_n(&known, __ATOMIC_ACQUIRE)) return mask;
    DWORD_PTR proc = 0, sys = 0;
    GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys);
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, NULL, &len);
    uint8_t *buf = len ? malloc(len) : NULL;
    uint64_t m = 0;
    if (buf && GetLogicalProcessorInformationEx(RelationCache, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)buf, &len)) {
        DWORD big = 0, small = ~0u;
        for (DWORD off = 0; off < len;) {
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = (const void *)(buf + off);
            if (!e->Size) break;
            if (e->Relationship == RelationCache && e->Cache.Level == 3 && e->Cache.GroupMask.Group == 0) {
                DWORD sz = e->Cache.CacheSize;
                if (sz < small) small = sz;
                if (sz > big) big = sz, m = (uint64_t)(e->Cache.GroupMask.Mask & proc);
            }
            off += e->Size;
        }
        if (!(small != ~0u && (uint64_t)big * 2 >= (uint64_t)small * 5 && __builtin_popcountll(m) >= 8)) m = 0;
    }
    free(buf);
    // DEBUG-CACHEFAKE: REKARINA_CACHE_CORES_FAKE=<mask> stands for that cache's processors, to run the placement
    // (perf.c rt_cache_cores) on a processor with one level 3 cache
    const char *fake = cfg_env("REKARINA_CACHE_CORES_FAKE");
    if (fake && *fake) m = strtoull(fake, NULL, 0) & proc;
    mask = m;
    __atomic_store_n(&known, 1, __ATOMIC_RELEASE);
    return mask;
}

int plat_thread_cache_cores(void) {
    uint64_t m = plat_cpu_cache_cores();
    if (!m) return 0;
    HMODULE k = GetModuleHandleA("kernel32.dll");
    BOOL (WINAPI *info)(void *, ULONG, PULONG, HANDLE, ULONG) = (void *)GetProcAddress(k, "GetSystemCpuSetInformation");
    BOOL (WINAPI *thread_sets)(HANDLE, const ULONG *, ULONG) = (void *)GetProcAddress(k, "SetThreadSelectedCpuSets");
    if (!info || !thread_sets) return 0;
    ULONG len = 0;
    info(NULL, 0, &len, GetCurrentProcess(), 0);
    uint8_t *buf = len ? malloc(len) : NULL;
    ULONG ids[64], n = 0;
    if (buf && info(buf, len, &len, GetCurrentProcess(), 0))
        for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {
            const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
            if (!e->size) break;
            if (e->type == 0 && e->group == 0 && e->lp < 64 && (m >> e->lp & 1) && n < 64) ids[n++] = e->id;
            at += e->size;
        }
    free(buf);
    return n && thread_sets(GetCurrentThread(), ids, n) ? 1 : 0;
}

uint32_t plat_cpu_fast(uint32_t *slow) {
    static uint32_t fast, rest, known;
    if (!known) {
        uint32_t f = 0, r = 0;
        HMODULE k = GetModuleHandleA("kernel32.dll");
        BOOL (WINAPI *info)(void *, ULONG, PULONG, HANDLE, ULONG) = (void *)GetProcAddress(k, "GetSystemCpuSetInformation");
        ULONG len = 0;
        if (info) info(NULL, 0, &len, GetCurrentProcess(), 0);
        uint8_t *buf = len ? malloc(len) : NULL;
        if (buf && info(buf, len, &len, GetCurrentProcess(), 0)) {
            CpuRule rule;   // the highest efficiency class is the fastest core's, or the split by logical processors
            cpu_rule(buf, len, &rule);
            for (ULONG at = 0; at + sizeof(CpuSetInfo) <= len;) {
                const CpuSetInfo *e = (const CpuSetInfo *)(buf + at);
                if (!e->size) break;
                if (e->type == 0) cpu_set_slow(e, &rule) ? r++ : f++;
                at += e->size;
            }
        }
        free(buf);
        if (!f) f = plat_cpu_count(), r = 0;   // no answer: one kind of core
        // DEBUG-CPUSLOW: REKARINA_CPU_SLOW=<n> calls n of the processors slow ones, to run the paths a hybrid processor
        // takes (thread counts by plat_cpu_weighted, plat_thread_background) on a machine that has one kind of core
        const char *fake = cfg_env("REKARINA_CPU_SLOW");
        if (fake && atoi(fake) > 0 && (uint32_t)atoi(fake) < f + r) r = (uint32_t)atoi(fake), f = plat_cpu_count() - r;
        fast = f, rest = r, known = 1;
    }
    if (slow) *slow = rest;
    return fast;
}

void plat_thread_background(void) {
    if (!plat_cpu_fast(NULL) || plat_cpu_fast(NULL) == plat_cpu_count()) return;
    // THREAD_POWER_THROTTLING_STATE, version 1, with the execution speed bit (0x1) under control and set; the
    // information class ThreadPowerThrottling is 3. Spelled out: older import headers do not have them.
    struct { ULONG version, control, state; } st = {1, 0x1, 0x1};
    SetThreadInformation(GetCurrentThread(), (THREAD_INFORMATION_CLASS)3, &st, sizeof st);
}

// DEBUG-STALLWATCH (kernel.c stall_watch): the processors' idle cycles summed, this process's cycles and the time
// stamp counter, for the share of the machine busy and ours between two calls; *ncpu the processors. 0 when unknown.
int plat_cpu_cycles(uint64_t *idle, uint64_t *proc, uint64_t *tsc, int *ncpu) {
    static ULONG64 buf[256];
    ULONG size = sizeof buf;
    *idle = *proc = *tsc = 0;
    *ncpu = 0;
    if (!QueryIdleProcessorCycleTime(&size, buf)) return 0;
    int n = (int)(size / sizeof buf[0]);
    for (int i = 0; i < n; i++) *idle += buf[i];
    ULONG64 pc = 0;
    if (!QueryProcessCycleTime(GetCurrentProcess(), &pc)) return 0;
    *proc = pc;
    *tsc = __rdtsc();
    *ncpu = n;
    return 1;
}

// DEBUG-CPUWATCH (kernel.c cpu_watch): each logical processor's time in DPCs and in interrupts so far, in ns
// (NtQuerySystemInformation's SystemProcessorPerformanceInformation, class 8: idle, kernel, user, DPC, interrupt time in
// 100 ns units and an interrupt count; the time is charged a clock tick at a time). Returns the processors filled.
int plat_cpu_dpc(uint64_t *dpc, uint64_t *intr, int max) {
    typedef LONG(NTAPI * QuerySys)(ULONG, PVOID, ULONG, PULONG);
    static QuerySys q;
    static int tried;
    struct Ppi { LARGE_INTEGER idle, kernel, user, dpc, intr; ULONG count; };
    static struct Ppi buf[64];
    if (!tried) tried = 1, q = (QuerySys)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    ULONG got = 0;
    if (!q || q(8, buf, sizeof buf, &got) < 0) return 0;
    int n = (int)(got / sizeof buf[0]);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) dpc[i] = (uint64_t)buf[i].dpc.QuadPart * 100, intr[i] = (uint64_t)buf[i].intr.QuadPart * 100;
    return n;
}

uint64_t plat_thread_cpu_ns(uint32_t tid) {
    HANDLE th = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    FILETIME a, b, k, u;
    uint64_t ns = 0;
    if (th && GetThreadTimes(th, &a, &b, &k, &u))
        ns = (((uint64_t)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((uint64_t)u.dwHighDateTime << 32 | u.dwLowDateTime)) *
             100;
    if (th) CloseHandle(th);
    return ns;
}

// ---- thread interruption: SuspendThread, Get/SetThreadContext, ResumeThread.
struct PlatIntr {
    CONTEXT ctx;   // first: CONTEXT wants 16-byte alignment
    HANDLE h;
};

PlatIntr *plat_intr_self(void) {
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_QUERY_INFORMATION,
                          FALSE, GetCurrentThreadId());
    PlatIntr *t = h ? _aligned_malloc(sizeof *t, 16) : NULL;
    if (!t) {
        if (h) CloseHandle(h);
        return NULL;
    }
    t->h = h;
    return t;
}

void plat_intr_free(PlatIntr *t) {
    if (!t) return;
    CloseHandle(t->h);
    _aligned_free(t);
}

int plat_intr_stop(PlatIntr *t, uint64_t *rip, uint64_t *rsp) {
    if (SuspendThread(t->h) == (DWORD)-1) return 0;
    memset(&t->ctx, 0, sizeof t->ctx);
    t->ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;   // set back whole, so the kernel restores every GPR
    if (!GetThreadContext(t->h, &t->ctx)) {
        ResumeThread(t->h);
        return 0;
    }
    *rip = t->ctx.Rip;
    *rsp = t->ctx.Rsp;
    return 1;
}

int plat_intr_resume(PlatIntr *t, uint64_t to) {
    int ok = 1;
    if (to) {
        t->ctx.Rip = to;
        ok = SetThreadContext(t->h, &t->ctx) != 0;
    }
    ResumeThread(t->h);
    return ok;
}

// ---- fibers: Windows fibers with FIBER_FLAG_FLOAT_SWITCH (the MXCSR and x87 control word switch with them).
struct PlatFiber {
    void *h;
    void (*fn)(void *arg);
    void *arg;
};

static __thread PlatFiber self_fiber;

PlatFiber *plat_fiber_self(void) {
    self_fiber.h = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
    return self_fiber.h ? &self_fiber : NULL;
}

void plat_fiber_unself(void) {
    ConvertFiberToThread();
    self_fiber.h = NULL;
}

static void WINAPI fiber_start(void *p) {
    PlatFiber *f = p;
    f->fn(f->arg);
}

PlatFiber *plat_fiber_new(size_t stack, void (*fn)(void *arg), void *arg) {
    PlatFiber *f = malloc(sizeof *f);
    if (!f) return NULL;
    f->fn = fn, f->arg = arg;
    f->h = CreateFiberEx(0x10000, stack, FIBER_FLAG_FLOAT_SWITCH, fiber_start, f);
    if (!f->h) {
        free(f);
        return NULL;
    }
    return f;
}

void plat_fiber_switch(PlatFiber *to) { SwitchToFiber(to->h); }

void plat_fiber_free(PlatFiber *f) {
    if (!f) return;
    DeleteFiber(f->h);
    free(f);
}

// plat_jmp_save / plat_jmp_go: PlatJmp holds rbx, rbp, rdi, rsi, r12-r15, the caller's rsp and the return address at
// 0..72, MXCSR at 80, the x87 control word at 84 and xmm6-xmm15 from 96, the Win64 callee-saved state. Both are leaf
// code that does not move rsp before it leaves, so they need no unwind data.
_Static_assert(sizeof(PlatJmp) == 256 && __builtin_offsetof(PlatJmp, xmm) == 96, "plat_jmp_save layout");
__asm__(".text\n"
        ".globl plat_jmp_save\n"
        ".def plat_jmp_save; .scl 2; .type 32; .endef\n"
        ".p2align 4\n"
        "plat_jmp_save:\n"
        "    movq %rbx, 0(%rcx)\n"
        "    movq %rbp, 8(%rcx)\n"
        "    movq %rdi, 16(%rcx)\n"
        "    movq %rsi, 24(%rcx)\n"
        "    movq %r12, 32(%rcx)\n"
        "    movq %r13, 40(%rcx)\n"
        "    movq %r14, 48(%rcx)\n"
        "    movq %r15, 56(%rcx)\n"
        "    leaq 8(%rsp), %rdx\n"   // the caller's rsp after this call returns
        "    movq %rdx, 64(%rcx)\n"
        "    movq (%rsp), %rdx\n"
        "    movq %rdx, 72(%rcx)\n"
        "    stmxcsr 80(%rcx)\n"
        "    fnstcw 84(%rcx)\n"
        "    movdqu %xmm6, 96(%rcx)\n"
        "    movdqu %xmm7, 112(%rcx)\n"
        "    movdqu %xmm8, 128(%rcx)\n"
        "    movdqu %xmm9, 144(%rcx)\n"
        "    movdqu %xmm10, 160(%rcx)\n"
        "    movdqu %xmm11, 176(%rcx)\n"
        "    movdqu %xmm12, 192(%rcx)\n"
        "    movdqu %xmm13, 208(%rcx)\n"
        "    movdqu %xmm14, 224(%rcx)\n"
        "    movdqu %xmm15, 240(%rcx)\n"
        "    xorl %eax, %eax\n"
        "    ret\n"
        ".globl plat_jmp_go\n"
        ".def plat_jmp_go; .scl 2; .type 32; .endef\n"
        ".p2align 4\n"
        "plat_jmp_go:\n"
        "    movq 0(%rcx), %rbx\n"
        "    movq 8(%rcx), %rbp\n"
        "    movq 16(%rcx), %rdi\n"
        "    movq 24(%rcx), %rsi\n"
        "    movq 32(%rcx), %r12\n"
        "    movq 40(%rcx), %r13\n"
        "    movq 48(%rcx), %r14\n"
        "    movq 56(%rcx), %r15\n"
        "    ldmxcsr 80(%rcx)\n"
        "    fldcw 84(%rcx)\n"
        "    movdqu 96(%rcx), %xmm6\n"
        "    movdqu 112(%rcx), %xmm7\n"
        "    movdqu 128(%rcx), %xmm8\n"
        "    movdqu 144(%rcx), %xmm9\n"
        "    movdqu 160(%rcx), %xmm10\n"
        "    movdqu 176(%rcx), %xmm11\n"
        "    movdqu 192(%rcx), %xmm12\n"
        "    movdqu 208(%rcx), %xmm13\n"
        "    movdqu 224(%rcx), %xmm14\n"
        "    movdqu 240(%rcx), %xmm15\n"
        "    movq 64(%rcx), %rsp\n"
        "    movl $1, %eax\n"
        "    jmpq *72(%rcx)\n");

int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack) {
    PlatThread *t = plat_thread_new_ex(fn, arg, name, stack);
    if (t) plat_thread_detach(t);
    return t != NULL;
}

uint64_t plat_thread_affinity(PlatThread *t, uint64_t mask) {
    return (uint64_t)SetThreadAffinityMask(t ? t->h : GetCurrentThread(), (DWORD_PTR)mask);
}

uint32_t plat_cpu_count(void) {
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    return n ? (uint32_t)n : 1;
}

// The processors of the process's affinity mask: what `start /affinity`, Task Manager's "Set affinity" or a launcher
// leaves this process. A process that spans processor groups (more than 64 logical processors) gets no mask from
// GetProcessAffinityMask (both masks 0): every active processor counts then.
uint32_t plat_cpu_usable(void) {
    DWORD_PTR proc = 0, sys = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &proc, &sys) && proc && sys) {
        uint32_t n = (uint32_t)__builtin_popcountll((unsigned long long)proc);
        if (n) return n;
    }
    return plat_cpu_count();
}

uint64_t plat_thread_cycles(void) {
    ULONG64 c = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &c) ? (uint64_t)c : 0;
}

// DEBUG-HEAPCHECK (perf.c heap_check). HeapValidate walks every block of the heap under its lock.
int plat_heap_check(uint64_t *at, uint64_t *n) {
    HANDLE h = GetProcessHeap();
    *at = 0, *n = 0;
    if (HeapValidate(h, 0, NULL)) return 1;
    PROCESS_HEAP_ENTRY e = {0};
    if (HeapLock(h)) {
        while (HeapWalk(h, &e)) {
            *at = (uint64_t)(uintptr_t)e.lpData + e.cbData + e.cbOverhead;
            ++*n;
        }
        HeapUnlock(h);
    }
    return 0;
}

// PLAT_PRIO_* are the THREAD_PRIORITY_* values.
void plat_thread_priority(int prio) { SetThreadPriority(GetCurrentThread(), prio); }
void plat_process_priority(int level) {
    SetPriorityClass(GetCurrentProcess(), level >= 2 ? HIGH_PRIORITY_CLASS : level == 1 ? ABOVE_NORMAL_PRIORITY_CLASS
                                                                                     : NORMAL_PRIORITY_CLASS);
}
void plat_thread_set_priority(PlatThread *t, int prio) { SetThreadPriority(t->h, prio); }
int plat_thread_priority_get(void) { return GetThreadPriority(GetCurrentThread()); }

void plat_yield(void) { SwitchToThread(); }

// ---- time

static uint64_t qpc_freq(void) {
    static uint64_t freq;
    if (!freq) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        freq = (uint64_t)f.QuadPart;
    }
    return freq;
}

uint64_t plat_counter(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (uint64_t)t.QuadPart;
}

uint64_t plat_counter_hz(void) { return qpc_freq(); }

// The default timer tick is 15.6 ms; a 1 ms wait would cost a full tick.
void plat_timer_1ms(void) { timeBeginPeriod(1); }

// Windows 11 runs a process whose window is not in front at efficiency speed (EcoQoS) and may ignore its timer
// resolution request, which turns the 1 ms waits that pacing and short sleeps rely on into 15.6 ms ones. Opting out
// keeps full speed and the 1 ms timer. The timer control needs Windows 11; on Windows 10 only execution speed is asked.
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
int plat_power_full(void) {
    PROCESS_POWER_THROTTLING_STATE st = {.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                         .ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED |
                                                        PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION,
                                         .StateMask = 0};
    if (SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st)) return 2;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    return SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st) ? 1 : 0;
}

// The working set's minimum is Windows' default, a few hundred KiB, so when the PC runs short of memory the largest
// process, the game, is trimmed first and furthest: every touch of a trimmed page then faults it back in from the
// page file, and the threads the game's frame waits on stall (Longshot, 2026-11-21: 35-150 ms frames with the renderer
// idle, the working set at 1.1 GB of 20 GB private). A soft minimum (QUOTA_LIMITS_HARDWS_MIN_DISABLE) makes Windows
// trim other processes and the game's pages above it first, and still lets it go below when memory is critically
// short. Raising it needs SeIncreaseWorkingSetPrivilege, which every account holds disabled: it is enabled for the call.
int plat_mem_resident(const uint64_t *pages, uint32_t n, uint8_t *out) {
    static _Thread_local PSAPI_WORKING_SET_EX_INFORMATION ws[1024];
    for (uint32_t at = 0; at < n; at += 1024) {
        uint32_t k = n - at < 1024 ? n - at : 1024;
        for (uint32_t i = 0; i < k; i++) ws[i].VirtualAddress = (PVOID)(uintptr_t)pages[at + i];
        if (!QueryWorkingSetEx(GetCurrentProcess(), ws, (DWORD)(k * sizeof *ws))) return 0;
        for (uint32_t i = 0; i < k; i++) out[at + i] = (uint8_t)ws[i].VirtualAttributes.Valid;
    }
    return 1;
}

// VirtualUnlock of pages that were never locked fails with ERROR_NOT_LOCKED and takes them out of the working set
// (the documented way to do that for a range; the other calls empty the whole process).
int plat_mem_trim(uint64_t addr, uint64_t n) {
    return VirtualUnlock((void *)(uintptr_t)addr, (SIZE_T)n) || GetLastError() == ERROR_NOT_LOCKED;
}

int plat_code_touch(uint64_t *kept, uint64_t *mapped) {   // the working set's minimum does it here (plat_ws_floor)
    *kept = *mapped = 0;
    return 0;
}

int plat_ws_floor(uint64_t mb, int hard, unsigned long *err) {
    *err = 0;
    if (!mb) return 0;
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) {
        TOKEN_PRIVILEGES tp = {.PrivilegeCount = 1};
        if (LookupPrivilegeValueW(NULL, L"SeIncreaseWorkingSetPrivilege", &tp.Privileges[0].Luid)) {
            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
            AdjustTokenPrivileges(tok, FALSE, &tp, 0, NULL, NULL);
        }
        CloseHandle(tok);
    }
    SIZE_T lo = 0, hi = 0;
    DWORD flags = 0;
    if (!GetProcessWorkingSetSizeEx(GetCurrentProcess(), &lo, &hi, &flags)) hi = 0;
    SIZE_T want = (SIZE_T)mb << 20;
    if (hi < want + ((SIZE_T)64 << 20)) hi = want + ((SIZE_T)64 << 20);   // the maximum stays soft, above the minimum
    if (SetProcessWorkingSetSizeEx(GetCurrentProcess(), want, hi,
                                   (hard ? QUOTA_LIMITS_HARDWS_MIN_ENABLE : QUOTA_LIMITS_HARDWS_MIN_DISABLE) |
                                       QUOTA_LIMITS_HARDWS_MAX_DISABLE))
        return 1;
    *err = GetLastError();
    return 0;
}

static PlatScale qpc_ns;   // set before main, so no thread reads it half written

__attribute__((constructor)) static void qpc_ns_init(void) { qpc_ns = plat_scale(1000000000u, qpc_freq()); }

uint64_t plat_now_ns(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return plat_scaled(qpc_ns, (uint64_t)t.QuadPart);
}

// A high-resolution waitable timer per sleeping thread (Windows 10 1803+; one handle per thread, kept until exit)
// wakes within about 0.1-0.5 ms; the last PLAT_SPIN_NS are spent yielding so the deadline is met closely.
// Without that timer kind, Sleep(1) granularity applies.
#define PLAT_SPIN_NS 300000u

static __thread HANDLE sleep_timer;
static __thread int sleep_timer_tried;

void plat_wait_ns(uint64_t ns) {
    if (!sleep_timer_tried) {
        sleep_timer_tried = 1;
        sleep_timer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    }
    LARGE_INTEGER due = {.QuadPart = -(LONGLONG)(ns / 100)};   // relative, 100 ns units
    if (!due.QuadPart) due.QuadPart = -1;
    if (sleep_timer && SetWaitableTimerEx(sleep_timer, &due, 0, NULL, NULL, NULL, 0))
        WaitForSingleObject(sleep_timer, INFINITE);
    else Sleep((DWORD)((ns + 999999) / 1000000));
}

void plat_sleep_ns(uint64_t ns) {
    uint64_t end = plat_now_ns() + ns;
    if (ns > PLAT_SPIN_NS) plat_wait_ns(ns - PLAT_SPIN_NS);
    while (plat_now_ns() < end) SwitchToThread();
}

void plat_sleep_ms(uint32_t ms) { Sleep(ms); }

// ---- locks and condition variables

void plat_mutex_init(PlatMutex *m) { InitializeSRWLock((PSRWLOCK)m); }
void plat_mutex_lock(PlatMutex *m) { AcquireSRWLockExclusive((PSRWLOCK)m); }
int plat_mutex_trylock(PlatMutex *m) { return TryAcquireSRWLockExclusive((PSRWLOCK)m) != 0; }
void plat_mutex_unlock(PlatMutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)m); }

void plat_mutex_lock_shared(PlatMutex *m) { AcquireSRWLockShared((PSRWLOCK)m); }
int plat_mutex_trylock_shared(PlatMutex *m) { return TryAcquireSRWLockShared((PSRWLOCK)m) != 0; }
void plat_mutex_unlock_shared(PlatMutex *m) { ReleaseSRWLockShared((PSRWLOCK)m); }

void plat_cond_init(PlatCond *c) { InitializeConditionVariable((PCONDITION_VARIABLE)c); }
void plat_cond_wait(PlatCond *c, PlatMutex *m) { SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, INFINITE, 0); }

int plat_cond_wait_ns(PlatCond *c, PlatMutex *m, uint64_t ns) {
    uint64_t ms = (ns + 999999) / 1000000;
    DWORD to = ms >= INFINITE ? INFINITE - 1 : (DWORD)ms;
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)c, (PSRWLOCK)m, to, 0) ? 1 : GetLastError() != ERROR_TIMEOUT;
}

void plat_cond_signal(PlatCond *c) { WakeConditionVariable((PCONDITION_VARIABLE)c); }
void plat_cond_broadcast(PlatCond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)c); }

// WaitOnAddress and WakeByAddressAll (Windows 8 and later, kernelbase.dll), looked up once: the import library that
// names them (Synchronization.lib) is not linked.
typedef BOOL(WINAPI *WaitAddrFn)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *WakeAddrFn)(PVOID);
static WaitAddrFn addr_wait_fn;
static WakeAddrFn addr_wake_fn;
static int addr_fns(void) {
    static int state;   // 0 not looked up, 1 present, -1 absent
    int s = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    if (!s) {
        HMODULE k = GetModuleHandleA("kernelbase.dll");
        WaitAddrFn wf = k ? (WaitAddrFn)(void *)GetProcAddress(k, "WaitOnAddress") : NULL;
        WakeAddrFn kf = k ? (WakeAddrFn)(void *)GetProcAddress(k, "WakeByAddressAll") : NULL;
        if (wf && kf) addr_wait_fn = wf, addr_wake_fn = kf;
        s = wf && kf ? 1 : -1;
        __atomic_store_n(&state, s, __ATOMIC_RELEASE);
    }
    return s > 0;
}

int plat_addr_wait(uint32_t *w, uint32_t expect, uint64_t timeout_ns) {
    if (!addr_fns()) return 0;
    uint64_t ms = (timeout_ns + 999999) / 1000000;
    addr_wait_fn(w, &expect, sizeof expect, ms >= INFINITE ? INFINITE - 1 : (DWORD)ms);
    return 1;
}

void plat_addr_wake_all(uint32_t *w) {
    if (addr_fns()) addr_wake_fn(w);
}

int plat_hook_import(const char *module, const char *dll, const char *fn, void *hook, void **orig) {
    HMODULE m = GetModuleHandleA(module);
    if (!m) return 0;
    uint8_t *base = (uint8_t *)m;
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    for (const IMAGE_IMPORT_DESCRIPTOR *d = (const IMAGE_IMPORT_DESCRIPTOR *)(base + dir.VirtualAddress); d->Name; d++) {
        // the names are read from the original thunks; without them the bound slots hold addresses, not names
        if (_stricmp((const char *)(base + d->Name), dll) || !d->OriginalFirstThunk) continue;
        const IMAGE_THUNK_DATA *names = (const IMAGE_THUNK_DATA *)(base + d->OriginalFirstThunk);
        IMAGE_THUNK_DATA *slots = (IMAGE_THUNK_DATA *)(base + d->FirstThunk);
        for (; names->u1.AddressOfData; names++, slots++) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            const IMAGE_IMPORT_BY_NAME *by = (const IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (strcmp((const char *)by->Name, fn)) continue;
            DWORD old;
            if (!VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, PAGE_READWRITE, &old)) return 0;
            *orig = (void *)slots->u1.Function;
            __atomic_store_n(&slots->u1.Function, (ULONG_PTR)hook, __ATOMIC_SEQ_CST);
            VirtualProtect(&slots->u1.Function, sizeof slots->u1.Function, old, &old);
            return 1;
        }
    }
    return 0;
}

// ---- files

static int widen(const char *s, wchar_t *w, int cap) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, w, cap);
    if (!n) w[0] = 0;
    return n;
}

#define WPATH 2048

int plat_file_exists(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

int plat_dir_exists(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    DWORD a = GetFileAttributesW(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

int plat_dir_each(const char *dir, int (*fn)(const char *name, int is_dir, void *ctx), void *ctx) {
    char pat[PLAT_PATH_MAX * 3];
    wchar_t w[WPATH];
    if (snprintf(pat, sizeof pat, "%s/*", dir) >= (int)sizeof pat || !widen(pat, w, WPATH)) return -1;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW(w, &d);
    if (h == INVALID_HANDLE_VALUE) return -1;
    int n = 0;
    do {
        if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
        char name[MAX_PATH * 3];
        if (!WideCharToMultiByte(CP_UTF8, 0, d.cFileName, -1, name, sizeof name, NULL, NULL)) continue;
        n++;
        if (fn(name, (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, ctx)) break;
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return n;
}

int plat_full_path(const char *path, char *out, size_t cap) {
    wchar_t w[WPATH], full[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    DWORD n = GetFullPathNameW(w, WPATH, full, NULL);
    if (!n || n >= WPATH) return 0;
    return WideCharToMultiByte(CP_UTF8, 0, full, -1, out, (int)cap, NULL, NULL) != 0;
}

void plat_file_mkdir_p(const char *path) {
    wchar_t tmp[WPATH];
    if (!widen(path, tmp, WPATH)) return;
    for (wchar_t *p = tmp + 1; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

uint8_t *plat_file_read(const char *path, uint64_t *size) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    uint8_t *buf = NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1ll << 30)) {
        buf = malloc((size_t)sz.QuadPart + 1);
        DWORD got = 0;
        if (buf && (!ReadFile(h, buf, (DWORD)sz.QuadPart, &got, NULL) || got != sz.QuadPart)) {
            free(buf);
            buf = NULL;
        }
        if (buf) {
            buf[sz.QuadPart] = 0;
            *size = (uint64_t)sz.QuadPart;
        }
    }
    CloseHandle(h);
    return buf;
}

int plat_file_write(const char *path, const void *data, size_t n) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD put = 0;
    int ok = WriteFile(h, data, (DWORD)n, &put, NULL) && put == n;
    CloseHandle(h);
    return ok;
}

PlatAppend *plat_append_open(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    return h == INVALID_HANDLE_VALUE ? NULL : (PlatAppend *)h;
}

PlatAppend *plat_append_shared(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return NULL;
    // append access only: every write goes to the end of the file, whichever process wrote last
    HANDLE h = CreateFileW(w, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    return h == INVALID_HANDLE_VALUE ? NULL : (PlatAppend *)h;
}

int plat_append_write(PlatAppend *f, const void *data, size_t n) {
    // Offset and OffsetHigh all ones: WriteFile appends at the end of the file, atomically against other writers.
    OVERLAPPED o = {.Offset = 0xffffffff, .OffsetHigh = 0xffffffff};
    DWORD put = 0;
    return WriteFile((HANDLE)f, data, (DWORD)n, &put, &o) && put == n;
}

int plat_file_replace(const char *from, const char *to) {
    wchar_t a[WPATH], b[WPATH];
    if (!widen(from, a, WPATH) || !widen(to, b, WPATH)) return 0;
    return MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}

int plat_file_replace_lazy(const char *from, const char *to) {
    wchar_t a[WPATH], b[WPATH];
    if (!widen(from, a, WPATH) || !widen(to, b, WPATH)) return 0;
    return MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING) != 0;
}

// plat_file_write_atomic without its FlushFileBuffers and write-through rename: the file appears whole to every
// reader, but a power cut may leave it zero-filled, so only for files whose readers check them (the shader cache).
int plat_file_write_lazy(const char *path, const void *data, size_t n) {
    char tmp[WPATH + 48];
    wchar_t a[WPATH], b[WPATH];
    int len = snprintf(tmp, sizeof tmp, "%s.%u.%u.tmp", path, (unsigned)GetCurrentProcessId(), (unsigned)GetCurrentThreadId());
    if (len < 0 || len >= (int)sizeof tmp || !widen(tmp, a, WPATH) || !widen(path, b, WPATH)) return 0;
    HANDLE h = CreateFileW(a, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD put = 0;
    int ok = WriteFile(h, data, (DWORD)n, &put, NULL) && put == n;
    CloseHandle(h);
    if (ok && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING)) return 1;
    DeleteFileW(a);
    return 0;
}

int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    char tmp[WPATH + 48];
    wchar_t a[WPATH], b[WPATH];
    int len = snprintf(tmp, sizeof tmp, "%s.%u.%u.tmp", path, (unsigned)GetCurrentProcessId(), (unsigned)GetCurrentThreadId());
    if (len < 0 || len >= (int)sizeof tmp || !widen(tmp, a, WPATH) || !widen(path, b, WPATH)) return 0;
    HANDLE h = CreateFileW(a, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD put = 0;
    int ok = WriteFile(h, data, (DWORD)n, &put, NULL) && put == n && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok && MoveFileExW(a, b, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 1;
    DeleteFileW(a);
    return 0;
}

int plat_file_flush(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    return ok;
}

int plat_file_sync(FILE *f) { return !fflush(f) && !_commit(_fileno(f)); }

void plat_file_delete(const char *path) {
    wchar_t w[WPATH];
    if (widen(path, w, WPATH)) DeleteFileW(w);
}

int plat_file_truncate(const char *path, uint64_t size) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    LARGE_INTEGER at = {.QuadPart = (LONGLONG)size};
    int ok = SetFilePointerEx(h, at, NULL, FILE_BEGIN) && SetEndOfFile(h);
    CloseHandle(h);
    return ok;
}

int64_t plat_file_size(const char *path) {
    wchar_t w[WPATH];
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!widen(path, w, WPATH) || !GetFileAttributesExW(w, GetFileExInfoStandard, &d)) return -1;
    return (int64_t)(((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
}

static int64_t filetime_unix(FILETIME t) {
    uint64_t v = ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;   // 100 ns since 1601
    return v ? (int64_t)(v / 10000000ull) - 11644473600ll : 0;
}

int plat_file_times(const char *path, int64_t *created, int64_t *written) {
    wchar_t w[WPATH];
    WIN32_FILE_ATTRIBUTE_DATA d;
    *created = *written = 0;
    if (!widen(path, w, WPATH) || !GetFileAttributesExW(w, GetFileExInfoStandard, &d)) return 0;
    *created = filetime_unix(d.ftCreationTime), *written = filetime_unix(d.ftLastWriteTime);
    return 1;
}

// ---- the system's event logs (plat_os_events), through wevtapi.dll loaded when first asked
typedef EVT_HANDLE(WINAPI *PFN_EvtQuery)(EVT_HANDLE, LPCWSTR, LPCWSTR, DWORD);
typedef BOOL(WINAPI *PFN_EvtNext)(EVT_HANDLE, DWORD, EVT_HANDLE *, DWORD, DWORD, PDWORD);
typedef BOOL(WINAPI *PFN_EvtRender)(EVT_HANDLE, EVT_HANDLE, DWORD, DWORD, PVOID, PDWORD, PDWORD);
typedef BOOL(WINAPI *PFN_EvtClose)(EVT_HANDLE);

// The text between "<tag" ... ">" and "</tag>" (from), or an attribute's value; "" when absent.
static void ev_attr(const char *x, const char *tag, const char *attr, char *o, size_t n) {
    o[0] = 0;
    const char *t = strstr(x, tag);
    if (!t) return;
    const char *end = strchr(t, '>'), *a = strstr(t, attr);
    if (!a || (end && a > end)) return;
    a += strlen(attr);
    if (*a != '=' || (a[1] != '\'' && a[1] != '"')) return;
    char q = a[1];
    a += 2;
    size_t k = 0;
    while (*a && *a != q && k + 1 < n) o[k++] = *a++;
    o[k] = 0;
}

static size_t ev_unescape(const char *s, const char *e, char *o, size_t n) {
    static const struct { const char *ent; char c; } ents[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'},
                                                               {"&apos;", '\''}, {"&quot;", '"'}};
    size_t k = 0;
    while (s < e && k + 1 < n) {
        int hit = 0;
        for (size_t i = 0; i < sizeof ents / sizeof *ents && !hit; i++) {
            size_t l = strlen(ents[i].ent);
            if ((size_t)(e - s) >= l && !strncmp(s, ents[i].ent, l)) o[k++] = ents[i].c, s += l, hit = 1;
        }
        if (!hit) {
            char c = *s++;
            o[k++] = c == '\r' || c == '\n' || c == '\t' ? ' ' : c;
        }
    }
    o[k] = 0;
    return k;
}

// One event, rendered as XML, into a line: channel, id, provider, time and its data values (named ones as name=value).
static int ev_line(const char *channel, const char *x, char *o, size_t n) {
    char prov[96], tm[40], id[16] = "";
    ev_attr(x, "<Provider", "Name", prov, sizeof prov);
    ev_attr(x, "<TimeCreated", "SystemTime", tm, sizeof tm);
    const char *e = strstr(x, "<EventID");
    if (e && (e = strchr(e, '>'))) {
        size_t k = 0;
        for (e++; *e >= '0' && *e <= '9' && k + 1 < sizeof id; e++) id[k++] = *e;
        id[k] = 0;
    }
    if (strlen(tm) > 19) tm[19] = 0;   // to the second
    int k = snprintf(o, n, "%s %s %s %s UTC:", channel, id, prov, tm);
    if (k < 0 || (size_t)k >= n) return 0;
    size_t at = (size_t)k;
    for (const char *d = strstr(x, "<Data"); d && at + 8 < n; d = strstr(d + 5, "<Data")) {
        const char *gt = strchr(d, '>');
        if (!gt) break;
        if (gt[-1] == '/') continue;   // <Data Name='x'/>: empty
        const char *close = strstr(gt, "</Data>");
        if (!close) break;
        char name[64], val[400];
        ev_attr(d, "<Data", "Name", name, sizeof name);
        // Windows Error Reporting's bookkeeping says nothing about the fault: left out
        static const char *const skip[] = {"StorePath", "ReportId", "ReportStatus", "CabGuid", "CabId", "Rechecking",
                                           "Response", "BucketType", "HashedBucket", "AppSessionGuid", "TargetAppId",
                                           "TargetAppVer", "PackageFullName", "PackageRelativeAppId", "IntegratorReportId"};
        int skipped = 0;
        for (size_t i = 0; i < sizeof skip / sizeof *skip && !skipped; i++) skipped = !strcmp(name, skip[i]);
        if (skipped || !ev_unescape(gt + 1, close, val, sizeof val) || !strcmp(val, "aaaaaaaaaaaaaaaa")) continue;
        if (!strcmp(name, "AttachedFiles")) {   // the dump files only, by name (the kernel event's dump names its time)
            char dumps[300] = "";
            size_t dk = 0;
            for (char *s = strstr(val, ".dmp"); s && dk + 40 < sizeof dumps; s = strstr(s + 4, ".dmp")) {
                char *b = s;
                while (b > val && b[-1] != '\\' && b[-1] != ' ') b--;
                int w = snprintf(dumps + dk, sizeof dumps - dk, "%s%.*s", dk ? " " : "", (int)(s + 4 - b), b);
                if (w > 0) dk += (size_t)w;
            }
            if (!dk) continue;
            snprintf(val, sizeof val, "%s", dumps);
        }
        int w = name[0] ? snprintf(o + at, n - at, " %s=%s;", name, val) : snprintf(o + at, n - at, " %s;", val);
        if (w > 0) at += (size_t)w < n - at ? (size_t)w : n - at - 1;
    }
    return 1;
}

static int ev_has(const char *x, const char *s) {   // case-insensitive
    size_t l = strlen(s);
    for (; *x; x++)
        if (!_strnicmp(x, s, l)) return 1;
    return 0;
}

int plat_os_events(int64_t since, const char *exe, char *out, size_t size, int max) {
    if (size) out[0] = 0;
    static HMODULE wev;
    static PFN_EvtQuery q;
    static PFN_EvtNext next;
    static PFN_EvtRender render;
    static PFN_EvtClose close_;
    if (!wev) {
        wev = LoadLibraryExW(L"wevtapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!wev) return 0;
        q = (PFN_EvtQuery)(void *)GetProcAddress(wev, "EvtQuery");
        next = (PFN_EvtNext)(void *)GetProcAddress(wev, "EvtNext");
        render = (PFN_EvtRender)(void *)GetProcAddress(wev, "EvtRender");
        close_ = (PFN_EvtClose)(void *)GetProcAddress(wev, "EvtClose");
    }
    if (!q || !next || !render || !close_) return 0;
    time_t t = (time_t)since;
    struct tm g;
    if (gmtime_s(&g, &t)) return 0;
    struct tm lt;
    char since_local[20] = "";
    if (!localtime_s(&lt, &t))
        snprintf(since_local, sizeof since_local, "%04d%02d%02d-%02d%02d", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                 lt.tm_hour, lt.tm_min);
    wchar_t from[40];
    swprintf(from, 40, L"%04d-%02d-%02dT%02d:%02d:%02d.000Z", g.tm_year + 1900, g.tm_mon + 1, g.tm_mday, g.tm_hour, g.tm_min,
             g.tm_sec);
    static const struct { const wchar_t *path; const char *name; const wchar_t *ids; } chans[] = {
        {L"System", "System", L"EventID=41 or EventID=6008 or EventID=1001 or EventID=4101 or EventID=13 or EventID=14 or EventID=153"},
        {L"Application", "Application", L"EventID=1000 or EventID=1001 or EventID=1002"}};
    int count = 0, ndumps = 0;
    size_t at = 0;
    char *x = malloc(1 << 16), line[1200], dumps_seen[16][14];
    wchar_t *xw = malloc(sizeof(wchar_t) << 16), query[400];
    if (!x || !xw) return free(x), free(xw), 0;
    for (size_t c = 0; c < sizeof chans / sizeof *chans && count < max; c++) {
        swprintf(query, 400, L"*[System[(%ls) and TimeCreated[@SystemTime>='%ls']]]", chans[c].ids, from);
        EVT_HANDLE r = q(NULL, chans[c].path, query, EvtQueryChannelPath | EvtQueryForwardDirection);
        if (!r) continue;
        EVT_HANDLE ev[16];
        DWORD got = 0;
        while (count < max && next(r, 16, ev, 2000, 0, &got) && got) {
            for (DWORD i = 0; i < got; i++) {
                DWORD used = 0, props = 0;
                int ok = render(NULL, ev[i], EvtRenderEventXml, (DWORD)(sizeof(wchar_t) << 16), xw, &used, &props);
                close_(ev[i]);
                if (!ok || count >= max) continue;
                if (!WideCharToMultiByte(CP_UTF8, 0, xw, -1, x, 1 << 16, NULL, NULL)) continue;
                char prov[96];
                ev_attr(x, "<Provider", "Name", prov, sizeof prov);
                int keep;
                if (c == 0)   // System: the resets of display drivers, stop errors and restarts
                    keep = ev_has(prov, "Kernel-Power") || ev_has(prov, "EventLog") || ev_has(prov, "WER-SystemErrorReporting") ||
                           ev_has(prov, "Display") || ev_has(prov, "nvlddmkm") || ev_has(prov, "amdkmdag") || ev_has(prov, "amdwddmg");
                else {        // Application: the game's own errors and hangs, and kernel events Windows reported
                    keep = (exe && *exe && ev_has(x, exe)) || ev_has(x, "LiveKernelEvent") || ev_has(x, "BlueScreen");
                    // Windows Error Reporting sends queued reports again later: a kernel event's dump is named by its
                    // local time (WATCHDOG-YYYYMMDD-HHMM.dmp), and one from before `since` is an older event's
                    const char *dm = strstr(x, "WATCHDOG-");
                    if (keep && dm && strlen(dm) >= 22 && strncmp(dm + 9, since_local, 13) < 0) keep = 0;
                    // and sends one report again and again: each dump once
                    for (int k = 0; keep && dm && strlen(dm) >= 22 && k < ndumps; k++)
                        if (!strncmp(dumps_seen[k], dm + 9, 13)) keep = 0;
                    if (keep && dm && strlen(dm) >= 22 && ndumps < 16) snprintf(dumps_seen[ndumps++], 14, "%.13s", dm + 9);
                }
                if (keep && ev_line(chans[c].name, x, line, sizeof line)) {
                    int w = snprintf(out + at, size - at, "%s%s", at ? "\n" : "", line);
                    if (w > 0 && (size_t)w < size - at) at += (size_t)w, count++;
                }
            }
        }
        close_(r);
    }
    free(x), free(xw);
    return count;
}

int plat_file_set_readonly(const char *path, int on) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) return 0;
    return SetFileAttributesW(w, on ? a | FILE_ATTRIBUTE_READONLY : a & ~(DWORD)FILE_ATTRIBUTE_READONLY) != 0;
}

int plat_file_list(const char *dir, const char *ext, int (*cb)(const char *name, void *ctx), void *ctx) {
    wchar_t wd[WPATH], we[64], pat[WPATH + 64];
    if (!widen(dir, wd, WPATH) || !widen(ext, we, 64)) return 0;
    swprintf(pat, WPATH + 64, L"%ls\\*%ls", wd, we);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        char name[1024];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL)) continue;
        if (!cb(name, ctx)) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return 1;
}

// ---- virtual memory: VirtualAlloc reservations, MEM_WRITE_WATCH for the watched ones.

int plat_mem_reserve(uint64_t addr, uint64_t n, int watch) {
    void *p = VirtualAlloc((void *)(uintptr_t)addr, n, MEM_RESERVE | (watch ? MEM_WRITE_WATCH : 0), PAGE_NOACCESS);
    if (p && p != (void *)(uintptr_t)addr) {
        VirtualFree(p, 0, MEM_RELEASE);
        p = NULL;
    }
    return p != NULL;
}

void *plat_mem_alloc(size_t n) { return VirtualAlloc(NULL, n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }

int plat_mem_commit(uint64_t addr, size_t n) {
    return VirtualAlloc((void *)(uintptr_t)addr, n, MEM_COMMIT, PAGE_READWRITE) != NULL;
}

// Decommitted pages come back zeroed when committed again.
int plat_mem_decommit(uint64_t addr, uint64_t n) { return VirtualFree((void *)(uintptr_t)addr, n, MEM_DECOMMIT) != 0; }

int plat_mem_protect(uint64_t addr, uint64_t n, int prot) {
    DWORD old;
    DWORD p = prot == PLAT_PROT_RW ? PAGE_READWRITE : prot == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    return VirtualProtect((void *)(uintptr_t)addr, n, p, &old) != 0;
}

// VirtualProtect checks that the whole range is committed before it changes a page (ERROR_INVALID_ADDRESS otherwise).
int plat_mem_protect_committed(uint64_t addr, uint64_t n, int prot) { return plat_mem_protect(addr, n, prot); }

// VirtualProtect reports the page's former protection, so a mismatch is put back with a second call.
int plat_mem_protect_page_from(uint64_t addr, int from, int to) {
    DWORD old, was, f = from == PLAT_PROT_RW ? PAGE_READWRITE : from == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD p = to == PLAT_PROT_RW ? PAGE_READWRITE : to == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    if (!VirtualProtect((void *)(uintptr_t)addr, 0x1000, p, &old)) return 0;
    if ((old & 0xff) == f) return 1;
    VirtualProtect((void *)(uintptr_t)addr, 0x1000, old, &was);
    return 0;
}

uint32_t plat_mem_protect_run_from(uint64_t addr, uint32_t pages, int from, int to) {
    DWORD old, f = from == PLAT_PROT_RW ? PAGE_READWRITE : from == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    DWORD p = to == PLAT_PROT_RW ? PAGE_READWRITE : to == PLAT_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    MEMORY_BASIC_INFORMATION mbi;   // the run of pages with the first page's attributes
    if (!pages || !VirtualQuery((void *)(uintptr_t)addr, &mbi, sizeof mbi)) return 0;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & 0xff) != f) return 0;
    uint64_t n = ((uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize - addr) >> 12;
    if (n > pages) n = pages;
    if (!n || !VirtualProtect((void *)(uintptr_t)addr, (SIZE_T)(n << 12), p, &old)) return 0;
    return (uint32_t)n;
}

// The state of the page at addr and where the run of pages in that state ends, at most limit.
// VirtualQuery measures the whole run of equal pages from its address on, however little the caller asks about, and has
// no bounded form: a page in 600 MiB of frozen (read-only) heap took 6 to 11 ms to ask about, under the freeze lock,
// in a write fault of the game's texture compaction thread, and the replay waited for that lock (the Market's and
// The field's frames of 60 to 100 ms, 2026-11-12). QueryWorkingSetEx answers for the pages it is given and nothing
// else, with a resident page's protection, so the walk here costs what the caller asked about: up to STATE_PAGES pages a
// call (a caller that wants more asks again from *end, as they all do). A page that is not resident (never touched,
// trimmed, reserved or free) says nothing there and goes to VirtualQuery, as before.
#define STATE_PAGES 512
static int state_of_protect(DWORD p) {
    p &= 0xff;
    return p == PAGE_READWRITE ? PLAT_PROT_RW : p == PAGE_READONLY ? PLAT_PROT_READ : PLAT_PROT_NONE;
}
static int mem_state_resident(uint64_t addr, uint64_t limit, uint64_t *end) {
    static _Thread_local PSAPI_WORKING_SET_EX_INFORMATION ws[STATE_PAGES];
    uint64_t a = addr & ~0xfffull, n = limit > a ? (limit - a + 0xfff) >> 12 : 1;
    if (n > STATE_PAGES) n = STATE_PAGES;
    for (uint64_t i = 0; i < n; i++) ws[i].VirtualAddress = (PVOID)(uintptr_t)(a + (i << 12));
    if (!QueryWorkingSetEx(GetCurrentProcess(), ws, (DWORD)(n * sizeof *ws)) || !ws[0].VirtualAttributes.Valid) return -1;
    DWORD p = (DWORD)ws[0].VirtualAttributes.Win32Protection;
    // a protection with a modifier (a guard page, no-cache, write-combine) is not one of ours: the full query answers
    if (p & ~0xffu) return -1;
    int st = state_of_protect(p);
    uint64_t k = 1;
    while (k < n && ws[k].VirtualAttributes.Valid && !(ws[k].VirtualAttributes.Win32Protection & ~0xffu) &&
           state_of_protect((DWORD)ws[k].VirtualAttributes.Win32Protection) == st)
        k++;
    uint64_t e = a + (k << 12);
    *end = e < limit ? e : limit;
    return st;
}

int plat_mem_state(uint64_t addr, uint64_t limit, uint64_t *end) {
    MEMORY_BASIC_INFORMATION mbi;
    {
        static int fast = -1;   // REKARINA_MEMSTATE_FAST=0: every query through VirtualQuery, as before
        if (fast < 0) { const char *e = cfg_env("REKARINA_MEMSTATE_FAST"); fast = !e || *e != '0'; }
        // only for a question of STATE_PAGES pages or fewer: a caller that asks about more gets the whole run, as before
        int st = fast && limit > addr && limit - (addr & ~0xfffull) <= (uint64_t)STATE_PAGES << 12 ? mem_state_resident(addr, limit, end) : -1;
        if (st >= 0) return st;
    }
    if (!VirtualQuery((void *)(uintptr_t)addr, &mbi, sizeof mbi)) {
        *end = limit;
        return PLAT_MEM_FREE;
    }
    uint64_t e = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    *end = e < limit ? e : limit;
    if (mbi.State == MEM_RESERVE) return PLAT_MEM_RESERVED;
    if (mbi.State != MEM_COMMIT) return PLAT_MEM_FREE;
    DWORD p = mbi.Protect & 0xff;
    return p == PAGE_READWRITE ? PLAT_PROT_RW : p == PAGE_READONLY ? PLAT_PROT_READ : PLAT_PROT_NONE;
}

// plat_mem_state for a caller that walks a range run by run: *end may come before the run's real end (STATE_PAGES pages
// a call, and a run stops where its pages stop being resident), never after it.
int plat_mem_state_walk(uint64_t addr, uint64_t limit, uint64_t *end) {
    static int fast = -1;
    if (fast < 0) { const char *e = cfg_env("REKARINA_MEMSTATE_FAST"); fast = !e || *e != '0'; }
    int st = fast && limit > addr ? mem_state_resident(addr, limit, end) : -1;
    return st >= 0 ? st : plat_mem_state(addr, limit, end);
}

// Windows imports guest memory into the GPU and watches it with GetWriteWatch: there is nothing to back.
int plat_mem_back(uint64_t addr, uint64_t n, int (*place)(void *ctx), void *ctx) {
    (void)addr, (void)n, (void)place, (void)ctx;
    return 0;
}

int plat_mem_unback(uint64_t addr, uint64_t n, int (*release)(void *ctx), void *ctx) {
    (void)addr, (void)n, (void)release, (void)ctx;
    return 0;
}

// Adapted from LAS Recomp runtime/platform/windows.c:40-63 @ da35b83 (MIT, Copyright (c) 2026 Peiikai): GetWriteWatch
// with the reset flag.
uint64_t plat_mem_written(uint64_t addr, uint64_t n, uint64_t *pages, uint64_t max, int reset) {
    if (!max || !n) return 0;
    ULONG_PTR got = (ULONG_PTR)max;
    DWORD gran;
    _Static_assert(sizeof(PVOID) == sizeof(uint64_t), "page addresses are written straight into a uint64_t array");
    if (GetWriteWatch(reset ? WRITE_WATCH_FLAG_RESET : 0, (void *)(uintptr_t)addr, (SIZE_T)n, (PVOID *)pages, &got,
                      &gran))
        return UINT64_MAX;
    return got;
}

static int (*fault_hook)(uint64_t addr);

// A write access violation (ExceptionInformation[0] == 1) goes to the hook; registered first, before the crash handler.
static LONG CALLBACK fault_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    if (__builtin_expect(ftrace_on, 0)) {   // DEBUG-FAULTTRACE: a write fault's handling: NOTE 62, microseconds, the address
        LARGE_INTEGER a, b2, fq;
        QueryPerformanceCounter(&a);
        int r = fault_hook((uint64_t)er->ExceptionInformation[1]);
        QueryPerformanceCounter(&b2), QueryPerformanceFrequency(&fq);
        ftrace_ev(FT_NOTE, 62, (uint64_t)((b2.QuadPart - a.QuadPart) * 1000000 / fq.QuadPart), (uint64_t)er->ExceptionInformation[1]);
        return r ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
    return fault_hook((uint64_t)er->ExceptionInformation[1]) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

void plat_mem_fault_hook(int (*fn)(uint64_t addr)) {
    fault_hook = fn;
    AddVectoredExceptionHandler(1, fault_veh);
}

static int (*commit_hook)(uint64_t addr);

// A read or write access violation goes to the hook (platform.h plat_mem_commit_hook says where it stands in the order).
static LONG CALLBACK commit_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 || er->ExceptionInformation[0] > 1)
        return EXCEPTION_CONTINUE_SEARCH;
    return commit_hook((uint64_t)er->ExceptionInformation[1]) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

int plat_mem_commit_hook(int (*fn)(uint64_t addr)) {
    commit_hook = fn;
    return AddVectoredExceptionHandler(1, commit_veh) != NULL;
}

static int (*access_hook)(uint64_t addr, int kind, uint64_t rva);
static uintptr_t exe_lo, exe_hi;

static LONG CALLBACK access_veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
    uint64_t rva = rip >= exe_lo && rip < exe_hi ? (uint64_t)(rip - exe_lo) : ~0ull;
    return access_hook((uint64_t)er->ExceptionInformation[1], (int)er->ExceptionInformation[0], rva)
               ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

void plat_mem_access_hook(int (*fn)(uint64_t addr, int kind, uint64_t rva)) {
    MODULEINFO mi;
    if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(NULL), &mi, sizeof mi))
        exe_lo = (uintptr_t)mi.lpBaseOfDll, exe_hi = exe_lo + mi.SizeOfImage;
    access_hook = fn;
    AddVectoredExceptionHandler(1, access_veh);
}

static void (*crash_fn)(const PlatCrash *c);

// The faulting thread's stack for the crash record: a driver that recurses past the end of one of our threads' stacks
// reports a plain access violation a little below stack_lo, which nothing else tells from a wild pointer.
static void crash_stack(PlatCrash *c, const CONTEXT *ctx) {
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    c->sp = ctx->Rsp, c->stack_lo = lo, c->stack_hi = hi;
}

static LONG CALLBACK crash_veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    const char *what = code == EXCEPTION_ACCESS_VIOLATION ? "access violation"
                     : code == EXCEPTION_ILLEGAL_INSTRUCTION ? "illegal instruction"
                     : code == EXCEPTION_INT_DIVIDE_BY_ZERO ? "integer division by zero"
                     : code == EXCEPTION_PRIV_INSTRUCTION ? "privileged instruction"
                     : code == EXCEPTION_STACK_OVERFLOW ? "stack overflow"
                     : code == EXCEPTION_IN_PAGE_ERROR ? "in-page error" : NULL;
    if (!what) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
    MODULEINFO mi;
    if (!GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(NULL), &mi, sizeof mi) ||
        rip - (uintptr_t)mi.lpBaseOfDll >= mi.SizeOfImage)
        return EXCEPTION_CONTINUE_SEARCH;   // not our code: leave it to the handler that expects it
    PlatCrash c = {what, (uint32_t)code, rip, rip - (uintptr_t)mi.lpBaseOfDll, -1, 0};
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2)
        c.access = (int)ep->ExceptionRecord->ExceptionInformation[0], c.addr = ep->ExceptionRecord->ExceptionInformation[1];
    crash_stack(&c, ep->ContextRecord);
    crash_fn(&c);
    return EXCEPTION_CONTINUE_SEARCH;
}

// abort() and an invalid parameter to a C runtime function raise no exception: the C runtime ends the process with
// 0xc0000409 after calling the SIGABRT or invalid-parameter handler. The report names the host frames in this
// executable; the innermost is the caller of abort (assert) or of the C runtime function. Skipped frames: this function
// and the handler that called it.
__attribute__((noinline)) static void crash_from_runtime(const char *what, uint32_t code) {
    PlatCrash c = {what, code, 0, 0, -1, 0};
    void *f[62];
    USHORT n = RtlCaptureStackBackTrace(2, 62, f, NULL);
    MODULEINFO mi;
    if (GetModuleInformation(GetCurrentProcess(), GetModuleHandleW(NULL), &mi, sizeof mi)) {
        uintptr_t base = (uintptr_t)mi.lpBaseOfDll;
        for (USHORT i = 0; i < n && c.nframes < (int)(sizeof c.frames / sizeof *c.frames); i++)
            if ((uintptr_t)f[i] - base < mi.SizeOfImage) c.frames[c.nframes++] = (uintptr_t)f[i];
        if (c.nframes) c.rip = c.frames[0], c.offset = c.rip - base;
    }
    crash_fn(&c);
}

// The name a DLL records for itself in its export directory ("amdvlk64.dll"). Read from its mapped headers, not through
// the loader, whose lock another thread may hold when the process crashes.
static const char *image_name(const char *base) {
    const IMAGE_NT_HEADERS64 *nt = (const void *)(base + ((const IMAGE_DOS_HEADER *)base)->e_lfanew);
    const IMAGE_DATA_DIRECTORY *d = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!d->VirtualAddress || !d->Size) return "unnamed module";
    return base + ((const IMAGE_EXPORT_DIRECTORY *)(base + d->VirtualAddress))->Name;
}

// The return addresses in [lo, lo + size) on the crashed thread's stack, innermost first: unwinds the faulting context
// with the x64 unwind tables; a function without a table entry (a leaf, or address 0 after a call through a null
// pointer) has its return address on top of the stack. The walk stops at return address 0 (the thread's first frame)
// and when the stack pointer leaves the thread's stack, so a damaged stack ends it instead of faulting.
static int frames_in(const CONTEXT *at, uintptr_t lo, uintptr_t size, uintptr_t *out, int max) {
    CONTEXT c = *at;
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    int n = 0;
    for (int i = 0; i < 256 && n < max && (c.Rip || !i) && c.Rsp >= low && c.Rsp + 8 <= high; i++) {
        DWORD64 img;
        RUNTIME_FUNCTION *fe = RtlLookupFunctionEntry(c.Rip, &img, NULL);
        if (fe) {
            void *data;
            DWORD64 frame;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, c.Rip, fe, &c, &data, &frame, NULL);
        } else {
            c.Rip = *(const DWORD64 *)c.Rsp;
            c.Rsp += 8;
        }
        if (c.Rip - lo < size) out[n++] = (uintptr_t)c.Rip;
    }
    return n;
}

// The last-chance filter: an exception no handler took, in any module. crash_veh reports faults in this executable as
// they happen; this one catches the rest, which used to end the process with no line in the log: a fault in a GPU
// driver's own thread or in a driver call (vkQueueSubmit, vkAllocateMemory), a C++ exception a library let escape, a
// call through a null pointer (rip 0, outside every module). Windows calls it only after every handler declined, so
// the exceptions drivers raise and catch themselves never get here; it costs nothing until a crash.
static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    DWORD code = er->ExceptionCode;
    uintptr_t rip = (uintptr_t)ep->ContextRecord->Rip;
    PlatCrash c = {code == EXCEPTION_ACCESS_VIOLATION        ? "access violation"
                   : code == EXCEPTION_ILLEGAL_INSTRUCTION   ? "illegal instruction"
                   : code == EXCEPTION_INT_DIVIDE_BY_ZERO    ? "integer division by zero"
                   : code == EXCEPTION_PRIV_INSTRUCTION      ? "privileged instruction"
                   : code == EXCEPTION_STACK_OVERFLOW        ? "stack overflow"
                   : code == EXCEPTION_IN_PAGE_ERROR         ? "in-page error"
                   : code == EXCEPTION_BREAKPOINT            ? "breakpoint"
                   : code == 0xe06d7363u                     ? "C++ exception"
                   : code == 0xc0000374u                     ? "heap corruption"   // STATUS_HEAP_CORRUPTION
                                                             : "unhandled exception",
                   (uint32_t)code, rip, 0, -1, 0};
    if (code == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
        c.access = (int)er->ExceptionInformation[0], c.addr = er->ExceptionInformation[1];
    crash_stack(&c, ep->ContextRecord);
    void *base = NULL;
    RtlPcToFileHeader((void *)rip, &base);
    MODULEINFO mi;
    uintptr_t exe = (uintptr_t)GetModuleHandleW(NULL);
    c.offset = rip - (uintptr_t)base;
    if (!base) c.module = "";
    else if ((uintptr_t)base != exe) c.module = image_name(base);
    if (c.module && GetModuleInformation(GetCurrentProcess(), (HMODULE)exe, &mi, sizeof mi))
        c.nframes = frames_in(ep->ContextRecord, exe, mi.SizeOfImage, c.frames,
                              (int)(sizeof c.frames / sizeof *c.frames));
    crash_fn(&c);
    return EXCEPTION_CONTINUE_SEARCH;
}

static void abort_signal(int sig) { crash_from_runtime("abort", (uint32_t)sig); }

static void invalid_parameter(const wchar_t *expr, const wchar_t *func, const wchar_t *file, unsigned line,
                              uintptr_t reserved) {
    (void)expr, (void)func, (void)file, (void)line, (void)reserved;   // NULL and 0 in the release C runtime
    crash_from_runtime("invalid parameter to a C runtime function", 0xc0000417u);   // STATUS_INVALID_CRUNTIME_PARAMETER
}

void plat_crash_hook(void (*fn)(const PlatCrash *c)) {
    crash_fn = fn;
    AddVectoredExceptionHandler(0, crash_veh);
    SetUnhandledExceptionFilter(crash_filter);   // replaces the C runtime's filter; crash_fn never returns
    signal(SIGABRT, abort_signal);
    _set_invalid_parameter_handler(invalid_parameter);
}

// A fresh process gets a fresh layout: Windows places DLLs, heaps and thread stacks at random addresses. The parent
// waits and exits with the child's code.
void plat_reexec(void) {
    fflush(stdout);
    fflush(stderr);
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    wchar_t *cmd = _wcsdup(GetCommandLineW());   // CreateProcessW may write its command line
    if (!cmd || !CreateProcessW(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        fprintf(stderr, "FATAL: re-running the process failed (error %lu)\n", GetLastError());
        ExitProcess(70);
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 70;
    GetExitCodeProcess(pi.hProcess, &code);
    ExitProcess(code);
}

int plat_mem_read(uint64_t addr, void *out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), (const void *)(uintptr_t)addr, out, n, &got) && got == n;
}

int plat_mem_readable(uint64_t addr, uint64_t n) {
    for (uint64_t a = addr, end = addr + n; a < end || a == addr;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
        if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return 0;
        a = (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (a >= end) return 1;
    }
    return 1;
}

void *plat_aligned_alloc(size_t size, size_t align) { return _aligned_malloc(size, align); }
void plat_aligned_free(void *p) { _aligned_free(p); }

// ---- process

#ifdef REKARINA_PGO_GEN
// compiler-rt's profile runtime (an instrumented build, tools/build_game.py --pgo gen). It writes its counters from an
// atexit handler, which ExitProcess skips; __llvm_profile_dump writes them once and makes later writes no-ops.
int __llvm_profile_dump(void);
int __llvm_profile_write_file(void);
void __llvm_profile_reset_counters(void);

// A long played session must not lose its counts to a crash or a reboot: every minute the counters are added to the
// .profraw (the file merges, -fprofile-generate's %m) and zeroed. Counts taken between the write and the reset are lost.
static DWORD WINAPI pgo_flush_thread(void *arg) {
    (void)arg;
    for (;;) {
        Sleep(60 * 1000);
        if (__llvm_profile_write_file() == 0) __llvm_profile_reset_counters();
    }
}

__attribute__((constructor)) static void pgo_flush_start(void) {
    HANDLE h = CreateThread(NULL, 0, pgo_flush_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
#endif

void plat_exit(int code) {
    plat_exit_hooks();
#ifdef REKARINA_PGO_GEN
    __llvm_profile_dump();
#endif
    fflush(stdout);
    fflush(stderr);
    ExitProcess((UINT)code);
}

void plat_terminate(int code) {
    plat_exit_hooks();
    fflush(stdout);
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    ExitProcess((UINT)code);   // (not reached: TerminateProcess of the own process does not return)
}

// _putenv_s, not SetEnvironmentVariableA: getenv reads the C runtime's copy of the environment, which only the CRT's
// own calls update. An empty value removes the variable.
int plat_setenv(const char *name, const char *value) { return _putenv_s(name, value ? value : "") == 0; }

uint32_t plat_process_id(void) { return GetCurrentProcessId(); }

static uint64_t ft64(FILETIME f) { return (uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime; }

uint64_t plat_process_cpu_ns(void) {
    FILETIME cr, ex, k, u;
    if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &k, &u)) return 0;
    return (ft64(k) + ft64(u)) * 100;
}

uint64_t plat_process_uptime_ns(void) {
    FILETIME cr, ex, k, u, now;
    if (!GetProcessTimes(GetCurrentProcess(), &cr, &ex, &k, &u)) return 0;
    GetSystemTimeAsFileTime(&now);
    return ft64(now) > ft64(cr) ? (ft64(now) - ft64(cr)) * 100 : 0;
}

int64_t plat_boot_time_s(void) {   // GetTickCount64 counts sleep and hibernation too: one value for the whole boot
    return (int64_t)(plat_unix_time_ns() / 1000000000u) - (int64_t)(GetTickCount64() / 1000u);
}

uint64_t plat_unix_time_ns(void) {
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    return (ft64(now) - 116444736000000000ull) * 100;   // FILETIME counts 100 ns from 1601
}

void plat_local_time(struct tm *out) {
    time_t t = time(NULL);
    localtime_s(out, &t);
}

int plat_localtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return !localtime_s(out, &t);
}

int plat_gmtime(int64_t unix_s, struct tm *out) {
    time_t t = (time_t)unix_s;
    return !gmtime_s(out, &t);
}

long plat_tz_west(void) {
    long west = 0;
    _tzset();
    _get_timezone(&west);
    return west;
}

int plat_run_self(const char *env_name, const char *env_value, char *out, size_t cap, uint32_t timeout_ms) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return -1;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = GetStdHandle(STD_INPUT_HANDLE),
                       .hStdOutput = wr, .hStdError = wr};
    PROCESS_INFORMATION pi;
    wchar_t *cmdline = _wcsdup(GetCommandLineW());
    SetEnvironmentVariableA(env_name, env_value);
    BOOL ok = cmdline && CreateProcessW(NULL, cmdline, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    SetEnvironmentVariableA(env_name, NULL);
    free(cmdline);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return -1;
    }
    size_t len = 0;
    DWORD got;
    char sink[512];
    while (len + 1 < cap && ReadFile(rd, out + len, (DWORD)(cap - 1 - len), &got, NULL) && got) len += got;
    if (cap) out[len] = 0;
    while (ReadFile(rd, sink, sizeof sink, &got, NULL) && got) {}
    CloseHandle(rd);
    if (WaitForSingleObject(pi.hProcess, timeout_ms ? timeout_ms : INFINITE) != WAIT_OBJECT_0)
        TerminateProcess(pi.hProcess, 1), WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return (int)code;
}

int plat_random(void *out, size_t n) {
    return BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

// FILE_FLAG_OVERLAPPED handles: a read names its offset, and each thread waits on an event of its own, so concurrent
// reads on one handle do not share the file pointer or the event.
PlatFile *plat_file_open(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    return h == INVALID_HANDLE_VALUE ? NULL : (PlatFile *)h;
}

PlatFile *plat_file_open_unbuffered(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, NULL);
    return h == INVALID_HANDLE_VALUE ? NULL : (PlatFile *)h;
}

void plat_file_close(PlatFile *f) {
    if (f) CloseHandle((HANDLE)f);
}

int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    static __thread HANDLE ev;
    if (!ev && !(ev = CreateEventW(NULL, TRUE, FALSE, NULL))) return -1;
    OVERLAPPED ov = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32), .hEvent = ev};
    DWORD got = 0;
    if (ReadFile((HANDLE)f, buf, n, &got, &ov)) return got;
    DWORD e = GetLastError();
    if (e == ERROR_IO_PENDING) {
        if (GetOverlappedResult((HANDLE)f, &ov, &got, TRUE)) return got;
        e = GetLastError();
    }
    return e == ERROR_HANDLE_EOF ? 0 : e == ERROR_NOACCESS ? -2 : -1;
}

int plat_file_id(PlatFile *f, PlatFileId *out) {
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandle((HANDLE)f, &i)) return 0;
    *out = (PlatFileId){i.dwVolumeSerialNumber, (uint64_t)i.nFileIndexHigh << 32 | i.nFileIndexLow,
                        (uint64_t)i.nFileSizeHigh << 32 | i.nFileSizeLow,
                        (uint64_t)i.ftLastWriteTime.dwHighDateTime << 32 | i.ftLastWriteTime.dwLowDateTime,
                        (uint64_t)i.ftCreationTime.dwHighDateTime << 32 | i.ftCreationTime.dwLowDateTime};
    return 1;
}

const void *plat_file_map(PlatFile *f) {
    HANDLE map = CreateFileMappingW((HANDLE)f, NULL, PAGE_READONLY, 0, 0, NULL);
    const void *v = map ? MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : NULL;
    if (map) CloseHandle(map);   // the view keeps the mapping alive
    return v;
}

struct PlatView { HANDLE file; void *data; int write; };

static PlatView *view_of(HANDLE h, DWORD prot, DWORD access, uint64_t size, int write) {
    HANDLE map = CreateFileMappingW(h, NULL, prot, (DWORD)(size >> 32), (DWORD)size, NULL);
    void *v = map ? MapViewOfFile(map, access, 0, 0, 0) : NULL;
    if (map) CloseHandle(map);   // the view keeps the mapping alive
    PlatView *pv = v ? malloc(sizeof *pv) : NULL;
    if (!pv) {
        if (v) UnmapViewOfFile(v);
        CloseHandle(h);
        return NULL;
    }
    *pv = (PlatView){h, v, write};
    return pv;
}

PlatView *plat_view_open(const char *path, const void **data, uint64_t *size) {
    wchar_t w[WPATH];
    LARGE_INTEGER len;
    if (!widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    if (!GetFileSizeEx(h, &len) || len.QuadPart <= 0) {
        CloseHandle(h);
        return NULL;
    }
    PlatView *v = view_of(h, PAGE_READONLY, FILE_MAP_READ, (uint64_t)len.QuadPart, 0);
    if (v) *data = v->data, *size = (uint64_t)len.QuadPart;
    return v;
}

PlatView *plat_view_create(const char *path, uint64_t size, void **data) {
    wchar_t w[WPATH];
    if (!size || !widen(path, w, WPATH)) return NULL;
    HANDLE h = CreateFileW(w, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    // the file's clusters are allocated here, so a full disk fails now and not in a write through the view
    FILE_END_OF_FILE_INFO eof = {.EndOfFile.QuadPart = (LONGLONG)size};
    if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof eof)) {
        CloseHandle(h);
        DeleteFileW(w);
        return NULL;
    }
    PlatView *v = view_of(h, PAGE_READWRITE, FILE_MAP_WRITE, size, 1);
    if (v) *data = v->data;
    else DeleteFileW(w);
    return v;
}

int plat_view_close(PlatView *v, uint64_t keep) {
    if (!v) return 0;
    int ok = 1;
    if (v->write) ok = FlushViewOfFile(v->data, 0) != 0;
    UnmapViewOfFile(v->data);
    if (v->write) {
        FILE_END_OF_FILE_INFO eof = {.EndOfFile.QuadPart = (LONGLONG)keep};
        ok = ok && SetFileInformationByHandle(v->file, FileEndOfFileInfo, &eof, sizeof eof) && FlushFileBuffers(v->file);
    }
    CloseHandle(v->file);
    free(v);
    return ok;
}

static __thread DWORD fs_last_error;
int plat_last_os_error(void) { return (int)GetLastError(); }
int plat_fs_os_error(void) { return (int)fs_last_error; }

static int fs_err(DWORD e) {
    fs_last_error = e;
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_DIRECTORY: return PLAT_FS_NOT_FOUND;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return PLAT_FS_EXISTS;
    case ERROR_DIR_NOT_EMPTY: return PLAT_FS_NOT_EMPTY;
    case ERROR_ACCESS_DENIED: case ERROR_SHARING_VIOLATION: return PLAT_FS_BUSY;
    default: return PLAT_FS_ERROR;
    }
}

// A symbolic link or junction is a link: removed as a link, never followed. Any other reparse point (OneDrive's cloud
// placeholders, deduplicated files) is an ordinary file or directory whose content the file system fetches on access.
static int fs_kind_of(const WIN32_FIND_DATAW *fd) {
    DWORD a = fd->dwFileAttributes;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT && (fd->dwReserved0 == IO_REPARSE_TAG_SYMLINK || fd->dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT))
        return PLAT_FS_LINK;
    return a & FILE_ATTRIBUTE_DIRECTORY ? PLAT_FS_DIR : PLAT_FS_FILE;
}

int plat_fs_kind(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return PLAT_FS_MISSING;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES) return PLAT_FS_MISSING;
    if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) return a & FILE_ATTRIBUTE_DIRECTORY ? PLAT_FS_DIR : PLAT_FS_FILE;
    // the reparse tag comes with the find data only; FindFirstFileW is asked only here, since it fails on a path
    // with a trailing separator and reads wildcards
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(w, &fd);
    if (h == INVALID_HANDLE_VALUE) return PLAT_FS_LINK;
    FindClose(h);
    return fs_kind_of(&fd);
}

int plat_fs_mkdir(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return PLAT_FS_ERROR;
    return CreateDirectoryW(w, NULL) ? PLAT_FS_OK : fs_err(GetLastError());
}

int plat_fs_rmdir(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return PLAT_FS_ERROR;
    if (RemoveDirectoryW(w)) return PLAT_FS_OK;
    DWORD e = GetLastError(), a = GetFileAttributesW(w);
    if (e == ERROR_ACCESS_DENIED && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY)) {
        // a read-only directory (copied over from another emulator's save folder) refuses RemoveDirectoryW
        SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
        if (RemoveDirectoryW(w)) return PLAT_FS_OK;
        e = GetLastError();
    }
    return fs_err(e);
}

int plat_fs_unlink(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return PLAT_FS_ERROR;
    DWORD a = GetFileAttributesW(w);
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_READONLY))
        SetFileAttributesW(w, a & ~(DWORD)FILE_ATTRIBUTE_READONLY);
    return DeleteFileW(w) ? PLAT_FS_OK : fs_err(GetLastError());
}

int plat_fs_rename(const char *from, const char *to, int durable) {
    wchar_t a[WPATH], b[WPATH];
    if (!widen(from, a, WPATH) || !widen(to, b, WPATH)) return PLAT_FS_ERROR;
    return MoveFileExW(a, b, durable ? MOVEFILE_WRITE_THROUGH : 0) ? PLAT_FS_OK : fs_err(GetLastError());
}

int plat_fs_link(const char *existing, const char *path) {
    wchar_t a[WPATH], b[WPATH];
    if (!widen(existing, a, WPATH) || !widen(path, b, WPATH)) return PLAT_FS_ERROR;
    return CreateHardLinkW(b, a, NULL) ? PLAT_FS_OK : fs_err(GetLastError());
}

int plat_fs_links(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return 0;
    HANDLE f = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    BY_HANDLE_FILE_INFORMATION fi;
    int links = f != INVALID_HANDLE_VALUE && GetFileInformationByHandle(f, &fi) ? (int)fi.nNumberOfLinks : 0;
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    return links;
}

// NTFS journals directory entries; flushing the directory handle is as far as Windows goes.
void plat_fs_sync_dir(const char *path) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) return;
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        FlushFileBuffers(h);
        CloseHandle(h);
    }
}

// Restart Manager (rstrtmgr.dll, loaded on first use) names the processes that hold a file open.
typedef DWORD(WINAPI *RmStartSession_t)(DWORD *, DWORD, WCHAR *);
typedef DWORD(WINAPI *RmRegisterResources_t)(DWORD, UINT, LPCWSTR *, UINT, RM_UNIQUE_PROCESS *, UINT, LPCWSTR *);
typedef DWORD(WINAPI *RmGetList_t)(DWORD, UINT *, UINT *, RM_PROCESS_INFO *, LPDWORD);
typedef DWORD(WINAPI *RmEndSession_t)(DWORD);
static struct {
    INIT_ONCE once;
    RmStartSession_t start;
    RmRegisterResources_t add;
    RmGetList_t list;
    RmEndSession_t end;
} rm = {INIT_ONCE_STATIC_INIT};

static BOOL CALLBACK rm_load(INIT_ONCE *o, void *p, void **c) {
    (void)o, (void)p, (void)c;
    HMODULE l = plat_lib_open("rstrtmgr.dll");
    if (!l) return TRUE;
    rm.add = (RmRegisterResources_t)(void *)GetProcAddress(l, "RmRegisterResources");
    rm.list = (RmGetList_t)(void *)GetProcAddress(l, "RmGetList");
    rm.end = (RmEndSession_t)(void *)GetProcAddress(l, "RmEndSession");
    RmStartSession_t start = (RmStartSession_t)(void *)GetProcAddress(l, "RmStartSession");
    if (rm.add && rm.list && rm.end) rm.start = start;   // start set: all of them are there
    return TRUE;
}

// The files under dir (links not followed), at most BUSY_FILES of them, each a malloc'd path.
#define BUSY_FILES 256
typedef struct { LPCWSTR p[BUSY_FILES]; UINT n; } BusyFiles;

static void busy_files(const wchar_t *dir, BusyFiles *f) {
    wchar_t pat[WPATH + 4];
    swprintf(pat, WPATH + 4, L"%ls\\*", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        DWORD a = fd.dwFileAttributes;
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..") || (a & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        size_t n = wcslen(dir) + wcslen(fd.cFileName) + 2;
        wchar_t *p = n <= WPATH ? malloc(n * sizeof *p) : NULL;
        if (!p) continue;
        swprintf(p, n, L"%ls\\%ls", dir, fd.cFileName);
        if (a & FILE_ATTRIBUTE_DIRECTORY) busy_files(p, f), free(p);
        else f->p[f->n++] = p;
    } while (f->n < BUSY_FILES && FindNextFileW(h, &fd));
    FindClose(h);
}

void plat_fs_busy_reason(const char *dir, char *out, size_t cap) {
    if (!cap) return;
    *out = 0;
    wchar_t w[WPATH];
    if (!widen(dir, w, WPATH)) return;
    for (wchar_t *q = w; *q; q++)
        if (*q == L'/') *q = L'\\';
    // a rename needs DELETE access to the directory: a folder made by an elevated run can refuse it
    HANDLE h = CreateFileW(w, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_ACCESS_DENIED) snprintf(out, cap, "no permission to rename it");
        return;
    }
    CloseHandle(h);
    InitOnceExecuteOnce(&rm.once, rm_load, NULL, NULL);
    DWORD session;
    WCHAR key[CCH_RM_SESSION_KEY + 1] = {0};
    if (!rm.start || rm.start(&session, 0, key) != ERROR_SUCCESS) return;
    BusyFiles f = {.n = 0};
    busy_files(w, &f);
    RM_PROCESS_INFO info[8];
    UINT need = 0, n = 8;
    DWORD reasons = 0, e = f.n ? rm.add(session, f.n, f.p, 0, NULL, 0, NULL) : ERROR_SUCCESS;
    if (f.n && e == ERROR_SUCCESS) e = rm.list(session, &need, &n, info, &reasons);
    else n = 0;
    rm.end(session);
    for (UINT i = 0; i < f.n; i++) free((void *)f.p[i]);
    if (e == ERROR_MORE_DATA) snprintf(out, cap, "%u programs hold files in it", need);   // info is not filled then
    if (e != ERROR_SUCCESS) return;
    size_t at = 0;
    for (UINT i = 0; i < n && at < cap; i++) {   // the program's display name ("Windows Explorer") and process id
        char name[CCH_RM_MAX_APP_NAME + 1];
        if (!WideCharToMultiByte(CP_UTF8, 0, info[i].strAppName, -1, name, sizeof name, NULL, NULL)) strcpy(name, "?");
        int k = snprintf(out + at, cap - at, "%s%s %lu", i ? ", " : "", name, info[i].Process.dwProcessId);
        if (k < 0) break;
        at += (size_t)k;
    }
}

int plat_fs_list(const char *dir, int (*cb)(const char *name, int kind, uint64_t size, void *ctx), void *ctx) {
    wchar_t wd[WPATH], pat[WPATH + 4];
    if (!widen(dir, wd, WPATH)) return PLAT_FS_ERROR;
    swprintf(pat, WPATH + 4, L"%ls\\*", wd);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return fs_err(GetLastError());
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        char name[1024];
        if (!WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, name, sizeof name, NULL, NULL)) continue;
        int kind = fs_kind_of(&fd);
        if (!cb(name, kind, (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow, ctx)) break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return PLAT_FS_OK;
}

static PlatFile *fs_open(const char *path, DWORD access, DWORD share, DWORD how, int *err) {
    wchar_t w[WPATH];
    if (!widen(path, w, WPATH)) {
        if (err) *err = PLAT_FS_ERROR;
        return NULL;
    }
    HANDLE h = CreateFileW(w, access, share, NULL, how, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = fs_err(GetLastError());
        return NULL;
    }
    return (PlatFile *)h;
}

PlatFile *plat_fs_open(const char *path, int write, int *err) {
    return fs_open(path, GENERIC_READ | (write ? GENERIC_WRITE : 0),
                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, err);
}

PlatFile *plat_fs_create(const char *path, int *err) { return fs_open(path, GENERIC_WRITE, 0, CREATE_NEW, err); }

// Others may read (FILE_SHARE_READ) but not write: a second writer's open fails with a sharing violation.
PlatFile *plat_fs_open_sole(const char *path, int *err) {
    return fs_open(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, OPEN_ALWAYS, err);
}

int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off) {
    static __thread HANDLE ev;
    if (!ev && !(ev = CreateEventW(NULL, TRUE, FALSE, NULL))) return -1;
    OVERLAPPED ov = {.Offset = (DWORD)off, .OffsetHigh = (DWORD)(off >> 32), .hEvent = ev};
    DWORD put = 0;
    if (WriteFile((HANDLE)f, buf, n, &put, &ov)) return put;
    if (GetLastError() == ERROR_IO_PENDING && GetOverlappedResult((HANDLE)f, &ov, &put, TRUE)) return put;
    return -1;
}

int plat_file_set_size(PlatFile *f, uint64_t size) {
    FILE_END_OF_FILE_INFO eof = {.EndOfFile.QuadPart = (LONGLONG)size};
    return SetFileInformationByHandle((HANDLE)f, FileEndOfFileInfo, &eof, sizeof eof) ? PLAT_FS_OK
                                                                                      : fs_err(GetLastError());
}

int plat_file_fsync(PlatFile *f) { return FlushFileBuffers((HANDLE)f) != 0; }

int plat_temp_dir(char *out, size_t cap) {
    wchar_t w[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH + 1, w);
    if (!n || n > MAX_PATH) return 0;
    while (n && (w[n - 1] == L'\\' || w[n - 1] == L'/')) w[--n] = 0;
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) != 0;
}

uintptr_t plat_exe_base(void) { return (uintptr_t)GetModuleHandleW(NULL); }

int plat_module_of(uintptr_t addr, char *name, size_t cap, uintptr_t *base) {
    HMODULE m = NULL;
    wchar_t w[WPATH];
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)addr, &m) ||
        !m || !GetModuleFileNameW(m, w, WPATH))
        return 0;
    const wchar_t *n = wcsrchr(w, L'\\') ? wcsrchr(w, L'\\') + 1 : w;
    *base = (uintptr_t)m;
    return WideCharToMultiByte(CP_UTF8, 0, n, -1, name, (int)cap, NULL, NULL) != 0;
}

int plat_exe_path(char *out, size_t cap) {
    wchar_t w[WPATH];
    DWORD n = GetModuleFileNameW(NULL, w, WPATH);
    if (!n || n >= WPATH) return 0;
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) != 0;
}

size_t plat_getenv(const char *name, char *out, size_t cap) {
    wchar_t wn[256], v[WPATH];
    if (!widen(name, wn, 256)) return 0;
    DWORD n = GetEnvironmentVariableW(wn, v, WPATH);
    if (!n || n >= WPATH) return 0;
    int m = WideCharToMultiByte(CP_UTF8, 0, v, -1, out, (int)cap, NULL, NULL);
    return m ? (size_t)m - 1 : 0;
}

uint32_t plat_thread_id(void) { return GetCurrentThreadId(); }

const char *plat_ui_language(void) {
    static char tag[LOCALE_NAME_MAX_LENGTH];
    static int done;
    if (!done) {
        wchar_t w[LOCALE_NAME_MAX_LENGTH];
        LCID lcid = GetUserDefaultUILanguage();
        int n = LCIDToLocaleName(lcid, w, LOCALE_NAME_MAX_LENGTH, 0);
        if (n <= 0 || !WideCharToMultiByte(CP_UTF8, 0, w, -1, tag, sizeof tag, NULL, NULL)) tag[0] = 0;
        done = 1;
    }
    return tag;
}

const char *plat_user_locale(void) {
    static char tag[LOCALE_NAME_MAX_LENGTH];
    static int done;
    if (!done) {
        wchar_t w[LOCALE_NAME_MAX_LENGTH];
        size_t i = 0;
        if (GetUserDefaultLocaleName(w, LOCALE_NAME_MAX_LENGTH))
            for (; w[i] && w[i] < 0x80 && i + 1 < sizeof tag; i++) tag[i] = (char)w[i];
        tag[i] = 0;
        done = 1;
    }
    return tag;
}

int plat_font_path(const char *lang, char *out, size_t cap) {
    static const struct { const char *lang; const wchar_t *files[3]; } fonts[] = {
        {"ja", {L"YuGothM.ttc", L"meiryo.ttc", L"msgothic.ttc"}},
        {"ko", {L"malgun.ttf", L"gulim.ttc", NULL}},
        {"zh-Hans", {L"msyh.ttc", L"simsun.ttc", NULL}},
        {"zh-Hant", {L"msjh.ttc", L"mingliu.ttc", NULL}},
    };
    wchar_t dir[MAX_PATH], w[WPATH];
    UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    for (size_t i = 0; i < sizeof fonts / sizeof *fonts; i++) {
        if (strcmp(fonts[i].lang, lang)) continue;
        for (int k = 0; k < 3 && fonts[i].files[k]; k++) {
            swprintf(w, WPATH, L"%ls\\Fonts\\%ls", dir, fonts[i].files[k]);
            DWORD a = GetFileAttributesW(w);
            if (a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY))
                return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) != 0;
        }
    }
    return 0;
}

int plat_os_version(char *out, size_t cap) {
    // GetVersionEx reports the version the manifest asks for; ntdll's RtlGetVersion the real one
    typedef LONG(WINAPI * RtlGetVersion_t)(OSVERSIONINFOW *);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersion_t get = nt ? (RtlGetVersion_t)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    OSVERSIONINFOW v = {.dwOSVersionInfoSize = sizeof v};
    if (!get || get(&v) != 0) return 0;
    DWORD ubr = 0, size = sizeof ubr;   // the update build revision, the number after the build
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"UBR", RRF_RT_REG_DWORD,
                     NULL, &ubr, &size) != ERROR_SUCCESS)
        ubr = 0;
    snprintf(out, cap, ubr ? "Windows %lu.%lu.%lu.%lu" : "Windows %lu.%lu.%lu", v.dwMajorVersion, v.dwMinorVersion,
             v.dwBuildNumber, ubr);
    return 1;
}

// Windows' "Hardware-accelerated GPU scheduling" (Settings > Display > Graphics). Two testers' stutter went away when
// they turned it on (2026-11-27, and a GTX 1660 Ti on Windows 10 on 2026-12-05), and DLSS frame generation needs it.
// The state in force comes from the display driver: D3DKMTQueryAdapterInfo's WDDM 2.7 caps (KMTQAITYPE_WDDM_2_7_CAPS,
// 70: bit 0 the driver can schedule, bit 1 it does), from gdi32 by name, as the SDK's d3dkmthk.h is not in the
// toolchain. The setting is the system's, so the first adapter that can schedule answers for all. The registry's
// HwSchMode (2 on, 1 off) is read only where the query is missing (Windows 10 before 2004): absent, it is the system's
// own default, which the log used to leave unsaid (a Windows 10 PC with it off, the dev PC with it on). 1 on, 0 off,
// -2 no adapter's driver can (a GPU or a driver before WDDM 2.7), -1 unknown (or not Windows).
typedef struct { UINT adapter; LUID luid; ULONG sources; BOOL precise; } KmtAdapterInfo;   // D3DKMT_ADAPTERINFO
typedef struct { ULONG n; KmtAdapterInfo *a; } KmtEnumAdapters2;                         // D3DKMT_ENUMADAPTERS2
typedef struct { UINT adapter; UINT type; void *data; UINT size; } KmtQueryAdapterInfo;   // D3DKMT_QUERYADAPTERINFO
typedef LONG(APIENTRY *KmtEnumFn)(KmtEnumAdapters2 *);
typedef LONG(APIENTRY *KmtQueryFn)(const KmtQueryAdapterInfo *);
typedef LONG(APIENTRY *KmtCloseFn)(const UINT *);   // D3DKMT_CLOSEADAPTER holds the adapter's handle alone
int plat_gpu_scheduling(void) {
    static int known = -3;
    if (known != -3) return known;
    HMODULE g = GetModuleHandleW(L"gdi32.dll");
    if (!g) g = LoadLibraryW(L"gdi32.dll");
    KmtEnumFn en = g ? (KmtEnumFn)(void (*)(void))GetProcAddress(g, "D3DKMTEnumAdapters2") : NULL;
    KmtQueryFn q = g ? (KmtQueryFn)(void (*)(void))GetProcAddress(g, "D3DKMTQueryAdapterInfo") : NULL;
    KmtCloseFn cl = g ? (KmtCloseFn)(void (*)(void))GetProcAddress(g, "D3DKMTCloseAdapter") : NULL;
    if (en && q && cl) {
        KmtAdapterInfo a[16];
        KmtEnumAdapters2 e = {16, a};
        if (en(&e) == 0) {
            int answered = 0, r = -2;
            for (ULONG i = 0; i < e.n && i < 16; i++) {
                UINT caps = 0;
                KmtQueryAdapterInfo qi = {a[i].adapter, 70, &caps, sizeof caps};
                if (q(&qi) == 0) {
                    answered = 1;
                    if (r == -2 && (caps & 1)) r = caps >> 1 & 1;
                }
                cl(&a[i].adapter);
            }
            if (answered) return known = r;
        }
    }
    DWORD v = 0, size = sizeof v;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode",
                     RRF_RT_REG_DWORD, NULL, &v, &size) != ERROR_SUCCESS)
        return known = -1;
    return known = v == 2 ? 1 : v == 1 ? 0 : -1;
}

// The words the log and the system info give plat_gpu_scheduling's answer.
const char *plat_gpu_scheduling_words(void) {
    int hs = plat_gpu_scheduling();
    return hs > 0    ? ", hardware-accelerated GPU scheduling on"
           : hs == 0 ? ", hardware-accelerated GPU scheduling OFF (Settings > System > Display > Graphics; stutter "
                       "went away with it on for testers, and DLSS frame generation needs it)"
           : hs == -2 ? ", hardware-accelerated GPU scheduling not offered by the graphics driver"
                      : "";
}

// The BIOS's product name ("ROG Ally RC71L_RC71L", "Jupiter"); Wine fills the key from the host's DMI.
int plat_machine_name(char *out, size_t cap) {
    wchar_t w[256];
    DWORD size = sizeof w;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName", RRF_RT_REG_SZ,
                     NULL, w, &size) != ERROR_SUCCESS)
        return 0;
    return WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) != 0;
}

int plat_is_wine(void) {
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    return nt && GetProcAddress(nt, "wine_get_version") != NULL;
}

int plat_stderr_path(char *out, size_t cap) {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    wchar_t w[WPATH];
    if (!h || h == INVALID_HANDLE_VALUE || GetFileType(h) != FILE_TYPE_DISK) return 0;
    DWORD n = GetFinalPathNameByHandleW(h, w, WPATH, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (!n || n >= WPATH) return 0;
    const wchar_t *p = wcsncmp(w, L"\\\\?\\", 4) ? w : w + 4;   // the \\?\ prefix
    return WideCharToMultiByte(CP_UTF8, 0, p, -1, out, (int)cap, NULL, NULL) != 0;
}

int plat_console_release(void) {
    DWORD ids[2];
    if (!GetConsoleWindow() || GetConsoleProcessList(ids, 2) != 1) return 0;
    return FreeConsole() != 0;
}

// ---- desktop

int plat_clipboard_set(const char *utf8) {
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0) return 0;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)n * sizeof(wchar_t));
    if (!mem) return 0;
    wchar_t *w = GlobalLock(mem);
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, w, n);
    GlobalUnlock(mem);
    // A clipboard opened without a window gets no owner, and SetClipboardData may then fail: a message-only window of
    // the calling thread owns it for the call.
    HWND owner = CreateWindowExW(0, L"STATIC", NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
    int ok = 0;
    if (OpenClipboard(owner)) {
        ok = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, mem) != NULL;
        CloseClipboard();
    }
    if (owner) DestroyWindow(owner);
    if (!ok) GlobalFree(mem);   // after a successful SetClipboardData the system owns it
    return ok;
}

// The folder with a trailing separator and the explore verb: the shell's plain open of a path without an extension
// tries the program extensions first, and a folder with a program of its name beside it started that program (the
// launcher's Open folder, player report 2026-11-19); a program has no explore verb.
static DWORD WINAPI open_folder_main(void *arg) {
    ShellExecuteW(NULL, L"explore", arg, NULL, NULL, SW_SHOWNORMAL);
    free(arg);
    return 0;
}

int plat_open_folder(const char *path) {
    wchar_t *w = malloc(WPATH * sizeof *w);
    if (!w || !widen(path, w, WPATH - 1)) return free(w), 0;
    DWORD a = GetFileAttributesW(w);
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return free(w), 0;
    size_t n = wcslen(w);
    if (n && w[n - 1] != L'\\' && w[n - 1] != L'/') w[n] = L'\\', w[n + 1] = 0;
    // the shell can take a while to answer: not on the caller's thread (the present path)
    HANDLE t = CreateThread(NULL, 0, open_folder_main, w, 0, NULL);
    if (!t) return free(w), 0;
    CloseHandle(t);
    return 1;
}

int plat_message_box(const char *title, const char *text) {
    wchar_t t[256], *w = malloc(8192 * sizeof *w);
    if (!w || !widen(title, t, 256) || !widen(text, w, 8192)) return free(w), 0;
    MessageBoxW(NULL, w, t, MB_OK | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    free(w);
    return 1;
}

// ---- dynamic libraries

void *plat_lib_open(const char *name) {
    wchar_t w[WPATH];
    if (!widen(name, w, WPATH)) return NULL;
    int bare = !wcschr(w, L'\\') && !wcschr(w, L'/');
    return (void *)LoadLibraryExW(w, NULL, bare ? LOAD_LIBRARY_SEARCH_SYSTEM32 : 0);
}

void *plat_lib_sym(void *lib, const char *name) { return lib ? (void *)GetProcAddress((HMODULE)lib, name) : NULL; }

void *plat_lib_open_beside(const char *name, int *missing) {
    char path[WPATH];
    wchar_t w[WPATH];
    if (missing) *missing = 0;
    if (!plat_exe_path(path, sizeof path)) return NULL;
    char *end = strrchr(path, '\\'), *alt = strrchr(path, '/');
    if (alt > end) end = alt;
    if (!end || (size_t)(end + 1 - path) + strlen(name) + 1 > sizeof path) return NULL;
    strcpy(end + 1, name);
    if (!widen(path, w, WPATH)) return NULL;
    if (GetFileAttributesW(w) == INVALID_FILE_ATTRIBUTES) {
        if (missing) *missing = 1;
        return NULL;
    }
    DWORD mode = 0;
    BOOL quiet = SetThreadErrorMode(SEM_FAILCRITICALERRORS, &mode);
    HMODULE m = LoadLibraryExW(w, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (quiet) SetThreadErrorMode(mode, NULL);
    return (void *)m;
}

// The Core Audio endpoint list (MMDevice) and each endpoint's volume (IAudioEndpointVolume); nothing is changed. The
// identifiers are the SDK's (mmdeviceapi.h, endpointvolume.h, functiondiscoverykeys_devpkey.h), spelled out here so
// no import library has to carry them.
int plat_audio_out_volume(const char *const *names, int n, float *volume, int *muted, char *found, size_t cap) {
    static const CLSID clsid_enum = {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
    static const IID iid_enum = {0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};
    static const IID iid_volume = {0x5cdf2c82, 0x841e, 0x4546, {0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a}};
    static const PROPERTYKEY key_name = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
    // (a thread COM already serves in another mode answers RPC_E_CHANGED_MODE: COM works there, and is not left)
    HRESULT init = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = NULL;
    IMMDeviceCollection *list = NULL;
    UINT count = 0;
    int ok = 0;
    if (SUCCEEDED(CoCreateInstance(&clsid_enum, NULL, CLSCTX_ALL, &iid_enum, (void **)&en)) && en &&
        SUCCEEDED(en->lpVtbl->EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &list)) && list)
        list->lpVtbl->GetCount(list, &count);
    for (UINT i = 0; i < count && !ok; i++) {
        IMMDevice *dev = NULL;
        IPropertyStore *props = NULL;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (FAILED(list->lpVtbl->Item(list, i, &dev)) || !dev) continue;
        if (SUCCEEDED(dev->lpVtbl->OpenPropertyStore(dev, STGM_READ, &props)) && props &&
            SUCCEEDED(props->lpVtbl->GetValue(props, &key_name, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) {
            char name[256];
            int match = 0;
            if (!WideCharToMultiByte(CP_UTF8, 0, pv.pwszVal, -1, name, sizeof name, NULL, NULL)) name[0] = 0;
            for (int k = 0; k < n && !match; k++) match = strstr(name, names[k]) != NULL;
            IAudioEndpointVolume *ev = NULL;
            if (match && SUCCEEDED(dev->lpVtbl->Activate(dev, &iid_volume, CLSCTX_ALL, NULL, (void **)&ev)) && ev) {
                float f = 0;
                BOOL m = FALSE;
                if (SUCCEEDED(ev->lpVtbl->GetMasterVolumeLevelScalar(ev, &f)) && SUCCEEDED(ev->lpVtbl->GetMute(ev, &m))) {
                    *volume = f, *muted = m != FALSE, ok = 1;
                    if (found && cap) snprintf(found, cap, "%s", name);
                }
                ev->lpVtbl->Release(ev);
            }
        }
        PropVariantClear(&pv);
        if (props) props->lpVtbl->Release(props);
        dev->lpVtbl->Release(dev);
    }
    if (list) list->lpVtbl->Release(list);
    if (en) en->lpVtbl->Release(en);
    if (SUCCEEDED(init)) CoUninitialize();
    return ok;
}

// ---- machine load: GetSystemTimes for the CPU, PDH (pdh.dll, loaded on first use) for the thermal zones and the GPU
// engine and adapter memory counters that Task Manager reads.

typedef PDH_STATUS(WINAPI *PdhOpenQueryW_t)(LPCWSTR, DWORD_PTR, PDH_HQUERY *);
typedef PDH_STATUS(WINAPI *PdhAddEnglishCounterW_t)(PDH_HQUERY, LPCWSTR, DWORD_PTR, PDH_HCOUNTER *);
typedef PDH_STATUS(WINAPI *PdhCollectQueryData_t)(PDH_HQUERY);
typedef PDH_STATUS(WINAPI *PdhGetFormattedCounterArrayW_t)(PDH_HCOUNTER, DWORD, LPDWORD, LPDWORD,
                                                           PPDH_FMT_COUNTERVALUE_ITEM_W);
typedef PDH_STATUS(WINAPI *PdhCloseQuery_t)(PDH_HQUERY);
static struct {
    INIT_ONCE once;
    PdhOpenQueryW_t open;
    PdhAddEnglishCounterW_t add;
    PdhCollectQueryData_t collect;
    PdhGetFormattedCounterArrayW_t get;
    PdhCloseQuery_t close;
} pdh = {INIT_ONCE_STATIC_INIT};

static BOOL CALLBACK pdh_load(INIT_ONCE *o, void *p, void **c) {
    (void)o, (void)p, (void)c;
    HMODULE l = plat_lib_open("pdh.dll");
    if (!l) return TRUE;
    pdh.add = (PdhAddEnglishCounterW_t)(void *)GetProcAddress(l, "PdhAddEnglishCounterW");
    pdh.collect = (PdhCollectQueryData_t)(void *)GetProcAddress(l, "PdhCollectQueryData");
    pdh.get = (PdhGetFormattedCounterArrayW_t)(void *)GetProcAddress(l, "PdhGetFormattedCounterArrayW");
    pdh.close = (PdhCloseQuery_t)(void *)GetProcAddress(l, "PdhCloseQuery");
    PdhOpenQueryW_t open = (PdhOpenQueryW_t)(void *)GetProcAddress(l, "PdhOpenQueryW");
    if (pdh.add && pdh.collect && pdh.get && pdh.close) pdh.open = open;   // open set: all of them are there
    return TRUE;
}

// One PDH query with its wildcard counters ("\Object(*)\Counter"). A query whose open failed stays NULL.
typedef struct { PDH_HQUERY q; PDH_HCOUNTER c[2]; } PdhQuery;

static void pdh_query(PdhQuery *pq, const wchar_t *c0, const wchar_t *c1) {
    InitOnceExecuteOnce(&pdh.once, pdh_load, NULL, NULL);
    pq->q = NULL;
    if (!pdh.open || pdh.open(NULL, 0, &pq->q) != ERROR_SUCCESS) {
        pq->q = NULL;
        return;
    }
    if (pdh.add(pq->q, c0, 0, &pq->c[0]) != ERROR_SUCCESS) pq->c[0] = NULL;
    if (!c1 || pdh.add(pq->q, c1, 0, &pq->c[1]) != ERROR_SUCCESS) pq->c[1] = NULL;
    if (!pq->c[0] && !pq->c[1]) {
        pdh.close(pq->q);
        pq->q = NULL;
    }
}

// The counter's instances as a malloc'd array (free it), *count of them; NULL when there is no valid data yet (a rate
// counter needs two collections).
static PDH_FMT_COUNTERVALUE_ITEM_W *pdh_items(PDH_HCOUNTER c, DWORD *count) {
    DWORD size = 0;
    *count = 0;
    if (!c || pdh.get(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, count, NULL) != PDH_MORE_DATA || !size) return NULL;
    PDH_FMT_COUNTERVALUE_ITEM_W *items = malloc(size);
    if (items && pdh.get(c, PDH_FMT_DOUBLE | PDH_FMT_NOCAP100, &size, count, items) == ERROR_SUCCESS) return items;
    free(items);
    *count = 0;
    return NULL;
}

struct PlatLoad {
    uint64_t idle, kernel, user, proc;   // the previous call's times; kernel 0 before the first
    PdhQuery thermal, gpu;               // gpu: engine utilisation, adapter dedicated memory
    wchar_t luid[40];                    // "luid_0x<high>_0x<low>" of the adapter, lower case; empty for any
};

PlatLoad *plat_load_open(const uint8_t *gpu_luid, int pci_bus) {
    (void)pci_bus;   // the LUID names the adapter
    PlatLoad *l = calloc(1, sizeof *l);
    if (!l) return NULL;
    if (gpu_luid) {   // Vulkan's deviceLUID is the LUID struct's memory: LowPart, then HighPart
        uint32_t lo, hi;
        memcpy(&lo, gpu_luid, 4);
        memcpy(&hi, gpu_luid + 4, 4);
        swprintf(l->luid, sizeof l->luid / sizeof *l->luid, L"luid_0x%08x_0x%08x", hi, lo);
    }
    pdh_query(&l->thermal, L"\\Thermal Zone Information(*)\\Temperature", NULL);
    pdh_query(&l->gpu, L"\\GPU Engine(*)\\Utilization Percentage", L"\\GPU Adapter Memory(*)\\Dedicated Usage");
    return l;
}

void plat_load_close(PlatLoad *l) {
    if (!l) return;
    if (l->thermal.q) pdh.close(l->thermal.q);
    if (l->gpu.q) pdh.close(l->gpu.q);
    free(l);
}

void plat_cpu_load(PlatLoad *l, float *total_pct, float *proc_pct, float *temp_c) {
    *total_pct = *proc_pct = *temp_c = -1;
    if (!l) return;
    FILETIME idle, kern, user, cr, ex, pk, pu;
    if (GetSystemTimes(&idle, &kern, &user) && GetProcessTimes(GetCurrentProcess(), &cr, &ex, &pk, &pu)) {
        uint64_t i = ft64(idle), k = ft64(kern), u = ft64(user), p = ft64(pk) + ft64(pu);
        uint64_t total = (k - l->kernel) + (u - l->user);   // kernel time includes idle time
        if (l->kernel && total) {
            *total_pct = 100.0f * (float)(total - (i - l->idle)) / (float)total;
            *proc_pct = 100.0f * (float)(p - l->proc) / (float)total;
        }
        l->idle = i, l->kernel = k, l->user = u, l->proc = p;
    }
    // the firmware's ACPI zones, near the CPU on most boards; the exact package temperature needs a kernel driver
    DWORD n;
    PDH_FMT_COUNTERVALUE_ITEM_W *it;
    if (l->thermal.q && pdh.collect(l->thermal.q) == ERROR_SUCCESS && (it = pdh_items(l->thermal.c[0], &n))) {
        for (DWORD i = 0; i < n; i++) {   // the hottest zone, in kelvin
            double c = it[i].FmtValue.doubleValue - 273.15;
            if (it[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA && c > *temp_c && c < 150) *temp_c = (float)c;
        }
        free(it);
    }
}

// The adapter part of an instance name, "luid_0x..._0x...", lower case, into out (40 wide characters).
static void inst_luid(const wchar_t *name, wchar_t *out) {
    const wchar_t *p = wcsstr(name, L"luid_");
    size_t n = 0;
    while (p && p[n] && n < 26 && n < 39) out[n] = (wchar_t)towlower(p[n]), n++;   // luid_0x%08x_0x%08x: 26
    out[n] = 0;
}

void plat_gpu_load(PlatLoad *l, float *load_pct, float *vram_used_mb) {
    *load_pct = *vram_used_mb = -1;
    if (!l || !l->gpu.q || pdh.collect(l->gpu.q) != ERROR_SUCCESS) return;
    // Engine instances: "pid_<n>_luid_0x.._0x.._phys_<n>_eng_<n>_engtype_<type>". Per adapter and engine type the
    // processes' shares add up; the load is the busiest engine type.
    enum { TYPES = 32 };
    struct { wchar_t luid[40], type[32]; double sum; } t[TYPES];
    int nt = 0;
    DWORD n;
    PDH_FMT_COUNTERVALUE_ITEM_W *it = pdh_items(l->gpu.c[0], &n);
    for (DWORD i = 0; it && i < n; i++) {
        if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
        wchar_t lu[40];
        inst_luid(it[i].szName, lu);
        if (l->luid[0] && wcscmp(lu, l->luid)) continue;
        const wchar_t *ty = wcsstr(it[i].szName, L"engtype_");
        ty = ty ? ty + 8 : L"";
        int k = 0;
        while (k < nt && (wcscmp(t[k].luid, lu) || wcsncmp(t[k].type, ty, 31))) k++;
        if (k == nt) {
            if (nt == TYPES) continue;
            wcscpy(t[k].luid, lu);
            wcsncpy(t[k].type, ty, 31);
            t[k].type[31] = 0;
            t[k].sum = 0;
            nt++;
        }
        t[k].sum += it[i].FmtValue.doubleValue;
    }
    free(it);
    for (int k = 0; k < nt; k++)
        if (t[k].sum > *load_pct) *load_pct = (float)(t[k].sum > 100 ? 100 : t[k].sum);
    // Adapter memory instances: "luid_0x.._0x.._phys_<n>", bytes. Without a LUID: the adapter that uses the most.
    it = pdh_items(l->gpu.c[1], &n);
    double sum = 0, best = -1;
    for (DWORD i = 0; it && i < n; i++) {
        if (it[i].FmtValue.CStatus != PDH_CSTATUS_VALID_DATA) continue;
        wchar_t lu[40];
        inst_luid(it[i].szName, lu);
        if (l->luid[0] ? !wcscmp(lu, l->luid) : 0) sum += it[i].FmtValue.doubleValue;
        if (it[i].FmtValue.doubleValue > best) best = it[i].FmtValue.doubleValue;
    }
    if (it && (l->luid[0] ? sum > 0 : best >= 0)) *vram_used_mb = (float)((l->luid[0] ? sum : best) / 1048576.0);
    free(it);
}

void plat_mem_info(float *used_mb, float *total_mb, float *proc_mb) {
    *used_mb = *total_mb = *proc_mb = -1;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        *total_mb = (float)(ms.ullTotalPhys >> 20);
        *used_mb = (float)((ms.ullTotalPhys - ms.ullAvailPhys) >> 20);
    }
    // REKARINA_TEST_RAM_MB=<n> (test runs): the machine has n MiB of memory as far as the game's choices go (the
    // small-machine paths below 20 GiB: the snapshot ring, the compute prebuild, texture quality), for a run standing
    // in for a 16 GB PC. The process's commit can be capped as well from outside (a job object).
    static long test_ram = -1;
    if (test_ram < 0) {
        char v[32];
        DWORD n = GetEnvironmentVariableA("REKARINA_TEST_RAM_MB", v, sizeof v);
        test_ram = n && n < sizeof v ? atol(v) : 0;
    }
    if (test_ram > 0 && *total_mb > (float)test_ram) {
        *total_mb = (float)test_ram;
        if (*used_mb > *total_mb) *used_mb = *total_mb;
    }
    PROCESS_MEMORY_COUNTERS pmc;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof pmc)) *proc_mb = (float)(pmc.WorkingSetSize >> 20);
}

void plat_commit_info(double *proc_mb, double *used_mb, double *limit_mb) {
    *proc_mb = *used_mb = *limit_mb = -1;
    MEMORYSTATUSEX ms = {.dwLength = sizeof ms};
    if (GlobalMemoryStatusEx(&ms)) {
        *limit_mb = (double)(ms.ullTotalPageFile >> 20);
        *used_mb = (double)((ms.ullTotalPageFile - ms.ullAvailPageFile) >> 20);
    }
    PROCESS_MEMORY_COUNTERS_EX pmc;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof pmc))
        *proc_mb = (double)(pmc.PrivateUsage >> 20);
}

void plat_process_memory(uint64_t *resident, uint64_t *private_bytes) {
    PROCESS_MEMORY_COUNTERS_EX pm = {.cb = sizeof pm};
    *resident = *private_bytes = 0;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm))
        *resident = pm.WorkingSetSize, *private_bytes = pm.PrivateUsage;
}

// ---- child processes

struct PlatChild {
    HANDLE proc, in, out;                                  // in: our write end, out: our read end
};

PlatChild *plat_child_start(const char *exe, const char *arg, uint32_t *err) {
    wchar_t we[WPATH], wa[256] = L"", cmd[WPATH + 300];
    if (err) *err = 0;
    if (!widen(exe, we, WPATH) || (arg && !widen(arg, wa, 256))) return NULL;
    swprintf(cmd, WPATH + 300, arg ? L"\"%ls\" %ls" : L"\"%ls\"", we, wa);
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE in_r, in_w, out_r, out_w;
    // Pipes are created and handed out one child at a time: a child started meanwhile would inherit the other pipe
    // ends and keep them open after their owner closed them.
    static SRWLOCK spawn = SRWLOCK_INIT;
    AcquireSRWLockExclusive(&spawn);
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return ReleaseSRWLockExclusive(&spawn), NULL;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        CloseHandle(in_r), CloseHandle(in_w);
        return ReleaseSRWLockExclusive(&spawn), NULL;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si = {.cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = in_r, .hStdOutput = out_w,
                       .hStdError = nul != INVALID_HANDLE_VALUE ? nul : out_w};
    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    DWORD e = GetLastError();
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    ReleaseSRWLockExclusive(&spawn);
    if (!ok) {
        CloseHandle(in_w), CloseHandle(out_r);
        if (err) *err = e;
        return NULL;
    }
    CloseHandle(pi.hThread);
    PlatChild *c = malloc(sizeof *c);
    if (!c) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess), CloseHandle(in_w), CloseHandle(out_r);
        return NULL;
    }
    c->proc = pi.hProcess, c->in = in_w, c->out = out_r;
    return c;
}

long plat_stdin_read(void *buf, size_t cap) {
    DWORD got = 0;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (!in || in == INVALID_HANDLE_VALUE || !ReadFile(in, buf, (DWORD)cap, &got, NULL)) return -1;
    return (long)got;
}

void plat_child_stop(PlatChild *c) {
    if (!c) return;
    CloseHandle(c->in);
    CloseHandle(c->out);
    TerminateProcess(c->proc, 1);
    CloseHandle(c->proc);
    free(c);
}

int plat_child_write(PlatChild *c, const void *data, size_t n) {
    DWORD put = 0;
    return WriteFile(c->in, data, (DWORD)n, &put, NULL) && put == n;
}

long plat_child_read(PlatChild *c, void *buf, size_t cap) {
    DWORD got = 0;
    if (!ReadFile(c->out, buf, (DWORD)cap, &got, NULL)) return -1;
    return (long)got;
}

// ---- local IPC (platform.h): Discord's Rich Presence named pipe
struct PlatIpc { HANDLE h; };

PlatIpc *plat_ipc_connect(const char *name) {
    wchar_t wname[128], path[152];
    if (!widen(name, wname, 128)) return NULL;
    swprintf(path, 152, L"\\\\.\\pipe\\%ls", wname);
    HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;   // no listener, or the pipe is busy: the caller retries later
    PlatIpc *p = malloc(sizeof *p);
    if (!p) {
        CloseHandle(h);
        return NULL;
    }
    p->h = h;
    return p;
}

int plat_ipc_read(PlatIpc *p, void *buf, size_t n, uint32_t ms) {
    uint64_t deadline = plat_now_ms() + ms;
    for (;;) {
        DWORD have = 0;
        if (!PeekNamedPipe(p->h, NULL, 0, NULL, &have, NULL)) return -1;   // the writer closed the pipe
        if (have) {
            DWORD got = 0;
            if (!ReadFile(p->h, buf, have < n ? have : (DWORD)n, &got, NULL) || !got) return -1;
            return (int)got;
        }
        if (plat_now_ms() >= deadline) return 0;
        plat_sleep_ms(5);
    }
}

int plat_ipc_write(PlatIpc *p, const void *buf, size_t n) {
    const uint8_t *at = buf;
    while (n) {
        DWORD put = 0;
        if (!WriteFile(p->h, at, n > (1u << 30) ? 1u << 30 : (DWORD)n, &put, NULL) || !put) return 0;
        at += put, n -= put;
    }
    return 1;
}

void plat_ipc_close(PlatIpc *p) {
    if (!p) return;
    CloseHandle(p->h);
    free(p);
}


// ---- restart
// REKARINA_RESTART_WAIT names the process that called plat_restart, as its id and creation time: a process that has only
// reused the id is not waited for. Waiting keeps the new process off the old one's files (the log it moves at start,
// the saves) until the old one is gone; no handle is inherited, so none of them stays open in the new one either.
#define RESTART_WAIT "REKARINA_RESTART_WAIT"

static uint64_t process_created(HANDLE h) {
    FILETIME c, e, k, u;
    return GetProcessTimes(h, &c, &e, &k, &u) ? ft64(c) : 0;
}

int plat_restart(void) {
    char wait[48];
    snprintf(wait, sizeof wait, "%lu.%llu", GetCurrentProcessId(), (unsigned long long)process_created(GetCurrentProcess()));
    plat_setenv(RESTART_WAIT, wait);
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    wchar_t *cmd = _wcsdup(GetCommandLineW());   // CreateProcessW may write its command line
    BOOL ok = cmd && CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    free(cmd);
    plat_setenv(RESTART_WAIT, NULL);
    if (!ok) return 0;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return 1;
}

// One argument of a command line as CommandLineToArgvW reads it back: in quotes, a backslash run doubled before a quote
// and at the end, a quote escaped.
static size_t quote_arg(const wchar_t *a, wchar_t *out, size_t cap, size_t at) {
#define PUT(c) do { if (at + 1 < cap) out[at] = (c); at++; } while (0)
    PUT(L'"');
    for (const wchar_t *p = a;; p++) {
        size_t slashes = 0;
        while (*p == L'\\') p++, slashes++;
        size_t times = !*p || *p == L'"' ? 2 : 1;
        for (size_t k = 0; k < slashes * times; k++) PUT(L'\\');
        if (!*p) break;
        if (*p == L'"') PUT(L'\\');
        PUT(*p);
    }
    PUT(L'"');
    PUT(L' ');
#undef PUT
    return at;
}

int plat_spawn(const char *const *argv, const char *cwd) {
    enum { CMD = 32768 };
    wchar_t *cmd = calloc(CMD, sizeof *cmd), *arg = malloc(WPATH * sizeof *arg), *dir = malloc(WPATH * sizeof *dir);
    int ok = cmd && arg && dir && argv[0] && widen(cwd, dir, WPATH);
    size_t at = 0;
    for (int i = 0; ok && argv[i]; i++) {
        ok = widen(argv[i], arg, WPATH);
        if (ok) at = quote_arg(arg, cmd, CMD, at);
    }
    ok = ok && at < CMD && at > 0;
    if (ok) cmd[at - 1] = 0;   // the last separator
    STARTUPINFOW si = {.cb = sizeof si};
    PROCESS_INFORMATION pi;
    ok = ok && CreateProcessW(NULL, cmd, NULL, NULL, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, NULL, dir, &si,
                              &pi);
    if (ok) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    free(cmd);
    free(arg);
    free(dir);
    return ok;
}

int plat_restart_wait(uint32_t timeout_ms) {
    char v[48];
    if (!plat_getenv(RESTART_WAIT, v, sizeof v)) return 0;
    plat_setenv(RESTART_WAIT, NULL);   // the processes this one starts do not wait again
    unsigned long pid = 0;
    unsigned long long created = 0;
    if (sscanf(v, "%lu.%llu", &pid, &created) != 2) return 0;
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return 0;   // already gone
    int r = process_created(h) != created ? 0 : WaitForSingleObject(h, timeout_ms) == WAIT_OBJECT_0 ? 1 : -1;
    CloseHandle(h);
    return r;
}
