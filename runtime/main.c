// rekarina.exe entry: reserves the guest address space, parses the command line and runs one mode.
//
//   rekarina.exe [--exefs DIR] [--romfs DIR] [--profile DIR] <mode>
//     --selftest        layout, dispatch table and host-function registry; needs no game files
//     --probe-mods      the mods folder scan, order and switches (mods.c); needs no game files
//     --probe-loader    load and relocate the modules, check them against the measured 1.2.1 values
//     --probe-kernel, --probe-ipc, --probe-services, --probe-fs    host probes
//     --probe-discord  the Rich Presence IPC exchange; skips without a Discord client; no game files
//     --probe-dpi       the process DPI awareness (per-monitor v2) and the primary monitor's size; no game files
//     --probe-gfx-abi   NVN object layouts against nvn.h's reserved sizes; needs no game files
//     --probe-nvn, --probe-nvn-tex, --probe-window, --probe-shader, --probe-vkmem, --probe-vkexec    graphics probes
//     --probe-astc      the compute ASTC decoder against astc_decode_ldr; needs no game files
//     --probe-color     the colour profile's SDR and HDR10 passes against their formulas; needs no game files
//     --probe-movie     host VP9 movie::Decoder on one RomFS movie; skips without game data
//     --probe-codec F   (Switch 2 builds) the host nn::codec video decoder on the WebM file F (ns2_codec.c)
//     --boot            run the game to the first NVN call
//     --seconds S       run the game (implies --boot's start-up) until the world clock (game time since the loaded
//                       save's first frame) passed S seconds, then exit 0 at that present
//     --shot PNG        with --seconds: save that frame; env REKARINA_GPU=null|vulkan selects the back end
//     (no mode)         run the game
//
// Also here: the runtime services the generated code calls besides rt_dispatch and rt_svc (rt_brk, rt_udf,
// rt_ticks, the function profiler hook), logging, SHA-256, and the crash reporter (a vectored exception handler that
// names the lifted function, the guest registers and the guest frame-pointer chain).
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "report.h"
#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#include "sha256.h"
#include "sysinfo.h"
#include "update_note.h"
#include "oot_achievements.h"

#define MAX_MODULES 16

// ---- logging, tracing, hashing
unsigned rt_trace;

// Log file. A game run whose stderr is not a file already (started from Explorer, a shortcut or a console) also
// writes its log to logs\totk.log next to rekarina.exe, so a player has one to attach to a report; run_game.py and
// `2> file` keep their own file. Each start moves the earlier logs to totk.1.log .. totk.4.log. A file stops at 64 MiB
// (REKARINA_TRACE can write that much). Lines from before log_open wait in a static buffer: mem_init runs first so that
// nothing else lands in the guest address space, and an earlier open would put the CRT's heap there.
#define LOG_KEEP 5
#define LOG_CAP (64ull << 20)
enum { LOG_EARLY, LOG_FILE, LOG_OFF };
static int g_log_state;
static PlatAppend *g_log_file;
static char g_log_path[PLAT_PATH_MAX * 3];
static char g_log_early[32768];
static size_t g_log_early_n;
static uint64_t g_log_bytes;

void rt_log_raw(const char *p, size_t n) {
    fwrite(p, 1, n, stderr);
    int state = __atomic_load_n(&g_log_state, __ATOMIC_ACQUIRE);
    if (state == LOG_EARLY) {
        size_t at = __atomic_fetch_add(&g_log_early_n, n, __ATOMIC_RELAXED);
        if (at + n <= sizeof g_log_early) memcpy(g_log_early + at, p, n);
    } else if (state == LOG_FILE) {
        uint64_t at = __atomic_fetch_add(&g_log_bytes, n, __ATOMIC_RELAXED);
        if (at + n <= LOG_CAP) {
            plat_append_write(g_log_file, p, n);
        } else if (at <= LOG_CAP) {   // the first write past the cap says so, once
            static const char cut[] = "[host] log: the file reached 64 MiB, the rest of this run goes to stderr only\n";
            plat_append_write(g_log_file, cut, sizeof cut - 1);
        }
    }
}

void rt_vlogf(const char *fmt, va_list ap) {
    char buf[2048];
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    if (n > 0) rt_log_raw(buf, n < (int)sizeof buf ? (size_t)n : sizeof buf - 1);
}

void rt_logf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    rt_vlogf(fmt, ap);
    va_end(ap);
}

void rt_log(const char *fmt, ...) {
    char buf[2048];
    int n = snprintf(buf, sizeof buf, "[host] ");
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(buf + n, sizeof buf - n - 1, fmt, ap);
    va_end(ap);
    n = k < 0 ? n : n + k < (int)sizeof buf - 1 ? n + k : (int)sizeof buf - 2;
    buf[n++] = '\n';
    rt_log_raw(buf, n);
}

const char *rt_log_path(void) {
    return __atomic_load_n(&g_log_state, __ATOMIC_ACQUIRE) == LOG_FILE ? g_log_path : NULL;
}

// The per-user folder a run's logs go to when the game folder's logs folder cannot be written (a read-only mount, a
// logs folder that a run under sudo made): %LOCALAPPDATA%\Rekarina\logs on Windows, $XDG_STATE_HOME/rekarina/logs or
// ~/.local/state/rekarina/logs elsewhere. report.c packs it too. 0 when the system names no such folder.
int rt_log_user_folder(char *out, size_t n) {
    char base[PLAT_PATH_MAX * 3];
    int k = -1;
#ifdef _WIN32
    if (plat_getenv("LOCALAPPDATA", base, sizeof base)) k = snprintf(out, n, "%s/Rekarina/logs", base);
#else
    if (plat_getenv("XDG_STATE_HOME", base, sizeof base)) k = snprintf(out, n, "%s/rekarina/logs", base);
    else if (plat_getenv("HOME", base, sizeof base)) k = snprintf(out, n, "%s/.local/state/rekarina/logs", base);
#endif
    return k > 0 && (size_t)k < n;
}

// Moves <dir>/<stem>.log on to <stem>.1.log ... <stem>.4.log and opens a new one there; 1 when it is open.
static int log_open_in(const char *dir, const char *stem) {
    char from[PLAT_PATH_MAX * 3 + 16], to[PLAT_PATH_MAX * 3 + 16];
    plat_file_mkdir_p(dir);
    for (int i = LOG_KEEP - 1; i > 0; i--) {   // <stem>.3.log -> <stem>.4.log, ..., <stem>.log -> <stem>.1.log
        if (i > 1) snprintf(from, sizeof from, "%s/%s.%d.log", dir, stem, i - 1);
        else snprintf(from, sizeof from, "%s/%s.log", dir, stem);
        snprintf(to, sizeof to, "%s/%s.%d.log", dir, stem, i);
        if (plat_file_exists(from)) plat_file_replace(from, to);
    }
    snprintf(g_log_path, sizeof g_log_path, "%s/%s.log", dir, stem);
    g_log_file = plat_append_open(g_log_path);
    return g_log_file != NULL;
}

// Opens the log file <stem>.log for a game run (RT_FILE_STEM) or the preparation's other modes (their own stems) and
// writes the buffered lines to it; stem NULL drops them. Runs on the main thread before the boot starts other threads.
// A timed run (--seconds) whose output goes to a file of its own is a test harness's (`> run.log 2>&1`): that file is
// its log, and it writes no logs/<stem>.log. Every other run writes logs/ beside the executable, its output sent to a
// file or not: when what started a player's game sent the output to a file, his rekarina.log stayed the one from an
// older run, and the problem report packed that one (2026-12-05). When that folder cannot be written, the logs go to
// rt_log_user_folder instead of nowhere.
static void log_open(const char *stem, int timed) {
    int game = stem != NULL, moved = 0;
    char dir[PLAT_PATH_MAX * 3];
    char *cut = NULL;
    if (game && !(timed && plat_stderr_path(dir, sizeof dir)) && plat_exe_path(dir, sizeof dir)) {
        cut = plat_last_sep(dir);
        char *f = strrchr(dir, '/');
        if (f > cut) cut = f;
    }
    if (cut && (size_t)(cut - dir) + sizeof "/logs" <= sizeof dir) {
        strcpy(cut, "/logs");
        if (!log_open_in(dir, stem) && rt_log_user_folder(dir, sizeof dir)) moved = log_open_in(dir, stem);
    }
    if (!g_log_file) {
        __atomic_store_n(&g_log_state, LOG_OFF, __ATOMIC_RELEASE);
        return;
    }
    size_t n = __atomic_load_n(&g_log_early_n, __ATOMIC_RELAXED);
    if (n > sizeof g_log_early) n = sizeof g_log_early;
    plat_append_write(g_log_file, g_log_early, n);
    g_log_bytes = n;
    __atomic_store_n(&g_log_state, LOG_FILE, __ATOMIC_RELEASE);
    rt_log("log: %s%s", g_log_path, moved ? " (the game folder's logs folder cannot be written)" : "");
}

static void parse_trace(void) {
    const char *e = cfg_get("REKARINA_TRACE");   // no default: nothing is traced when unset
    if (!e) return;
    static const struct { const char *name; unsigned bit; } names[] = {
        {"svc", RT_TRACE_SVC}, {"host", RT_TRACE_HOSTCALL}, {"ipc", RT_TRACE_IPC}, {"fs", RT_TRACE_FS},
        {"gfx", RT_TRACE_GFX}, {"perf", RT_TRACE_PERF}, {"sched", RT_TRACE_SCHED}, {"audio", RT_TRACE_AUDIO},
        {"present", RT_TRACE_PRESENT}, {"all", ~0u}};
    for (const char *p = e; *p;) {
        size_t n = strcspn(p, ",");
        int known = 0;
        for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
            if (strlen(names[i].name) == n && !strncmp(p, names[i].name, n)) rt_trace |= names[i].bit, known = 1;
        if (!known && n) rt_log("REKARINA_TRACE: unknown item '%.*s' (svc, host, ipc, fs, gfx, perf, sched, audio, present, all)", (int)n, p);
        p += n + (p[n] == ',');
    }
}

void rt_sha256(const void *p, size_t n, uint8_t out[32]) { sha256(p, n, out); }

// ---- configuration
static RtConfig cfg;
const RtConfig *rt_config(void) { return &cfg; }

// ---- runtime services the generated code calls (cpu.h)
// The game update as players know it: 1.4.3 for TotK's 143; another game's number carries a marker above 1000 (OoT
// 1.1.1 is 9111, tools/build_game.py OTHER_GAMES).
const char *rt_game_version_text(void) {
    static char s[16];
    int v = rt_game_version % 1000;
    if (!s[0]) snprintf(s, sizeof s, "%d.%d.%d", v / 100, v / 10 % 10, v % 10);
    return s;
}

volatile int g_fnprof = 0;   // resolution.c switches it on until the game sets its render size (res_fn_hit)
void prof_fnwatch(uint64_t addr, uint64_t x0);   // DEBUG-HWWATCH (prof_win.c)
void fnprof_hit(uint64_t addr, uint64_t lr, uint64_t x0) { (void)lr, res_fn_hit(addr, x0), prof_fnwatch(addr, x0); }

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    char at[128], lr[128];
    rt_fatal("brk #%#x at %s (lr %s)", imm, ldr_describe(pc, at, sizeof at), ldr_describe(c->x[30], lr, sizeof lr));
}

void rt_udf(Cpu *c, uint64_t pc) {
    char at[128], lr[128];
    rt_fatal("undefined instruction at %s (lr %s)", ldr_describe(pc, at, sizeof at),
             ldr_describe(c->x[30], lr, sizeof lr));
}

// CNTPCT_EL0: the Switch counter runs at 19.2 MHz. The scale is set before main, so no thread reads it half written.
// The guest system counter: 19.2 MHz on the Switch, 31.25 MHz on the Switch 2 (ns / 32: MacNativeGames loader.c
// GUEST_TICKS for GAME_NS2).
#ifdef GAME_NS2
#define RT_TICK_HZ 31250000u
#else
#define RT_TICK_HZ 19200000u
#endif
static PlatScale tick_scale;

__attribute__((constructor)) static void tick_scale_init(void) { tick_scale = plat_scale(RT_TICK_HZ, plat_counter_hz()); }

uint64_t rt_ticks(void) { return plat_scaled(tick_scale, plat_counter()); }

// ---- crash reporter
typedef struct { uintptr_t host; uint64_t guest; } FnRev;
static FnRev *fn_rev;
static uint64_t fn_rev_n;

static int by_host(const void *a, const void *b) {
    uintptr_t x = ((const FnRev *)a)->host, y = ((const FnRev *)b)->host;
    return x < y ? -1 : x > y;
}

// The lifted function that contains a host code address, by the nearest function start below it; 0 outside the lifted
// code.
static uint64_t lifted_function(uintptr_t rip) {
    if (!fn_rev) {
        static RtModule mods[MAX_MODULES];
        int n = rt_linked_modules(mods, MAX_MODULES);
        uint64_t total = 0;
        for (int i = 0; i < n; i++) total += mods[i].count;
        fn_rev = malloc((total ? total : 1) * sizeof *fn_rev);
        if (!fn_rev) return 0;
        for (int i = 0; i < n; i++)
            for (uint64_t k = 0; k < mods[i].count; k++)
                fn_rev[fn_rev_n++] = (FnRev){(uintptr_t)mods[i].fns[k], mods[i].addrs[k]};
        qsort(fn_rev, fn_rev_n, sizeof *fn_rev, by_host);
    }
    // The lifted code is one range with the host code outside it (kernel.c ap_init checks that); an address above the
    // last function start is taken for host code, which costs only the last function's body.
    if (!fn_rev_n || rip > fn_rev[fn_rev_n - 1].host) return 0;
    uint64_t lo = 0, hi = fn_rev_n;
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (fn_rev[mid].host <= rip) lo = mid + 1;
        else hi = mid;
    }
    return lo ? fn_rev[lo - 1].guest : 0;
}

static int readable(uint64_t a, uint64_t n) { return plat_mem_readable(a, n); }

// The game's code kept in memory (Linux; platform.h plat_code_touch): a host thread at the lowest priority, holding no
// virtual core, reads a byte of each resident page of the executable every 2 s, so the kernel takes other memory first
// when it runs short. Without it the game's own reads (gigabytes of the game's archive in a session) pushed its code out
// of the page cache on a 16 GB PC, and each fault on that code read it back from the disk, an SD card or the AppImage's
// compressed image while the faulting guest thread kept its virtual core, the threads behind it waiting too: frames of
// 100-500 ms in Longshot's measurements on such a PC (HOS_CODE_WARM, host/code_warm.c, read for its behaviour). A pass
// reads only pages already cached, so a PC with memory to spare sees no change. REKARINA_CODE_WARM=0: no thread.
static void code_warm_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_IDLE);
    for (uint64_t pass = 1;; pass++) {
        uint64_t kept, mapped, t0 = plat_now_ns();
        if (!plat_code_touch(&kept, &mapped)) {
            rt_log("main: the executable's mappings were not found: its code is not kept in memory");
            return;
        }
        if (pass == 1 || pass == 30 || pass % 900 == 0)
            rt_log("main: code kept in memory: %.0f of %.0f MiB of the executable resident, read in %.2f ms (pass %llu, "
                   "every 2 s; REKARINA_CODE_WARM)", kept * 4096.0 / 1048576.0, mapped / 1048576.0,
                   (plat_now_ns() - t0) / 1e6, (unsigned long long)pass);
        plat_sleep_ms(2000);
    }
}

static void crash_handler(const PlatCrash *x) {
    static volatile int32_t busy;
    if (plat_xchg32(&busy, 1)) plat_exit(71);
    char d[160];
    uintptr_t rip = x->rip;
    rt_logf("FATAL: %s (%#x) at host %p (", x->what, x->code, (void *)rip);
    if (x->module && !*x->module) rt_logf("outside every module)");
    else rt_logf("%s+%#llx)", x->module ? x->module : RT_EXE_STEM, (unsigned long long)x->offset);
    if (x->access >= 0)
        rt_logf(", %s address %#llx", x->access == 1 ? "writing" : x->access == 8 ? "executing" : "reading",
                (unsigned long long)x->addr);
    rt_log_raw("\n", 1);
    if (x->stack_hi) {
        rt_logf("  thread stack %#llx..%#llx, stack pointer %#llx", (unsigned long long)x->stack_lo,
                (unsigned long long)x->stack_hi, (unsigned long long)x->sp);
        if (x->access >= 0 && x->addr < x->stack_lo && x->stack_lo - x->addr < (1u << 20))
            rt_logf(": the address is %llu bytes past the stack's end (a stack overflow)",
                    (unsigned long long)(x->stack_lo - x->addr));
        else if (x->sp < x->stack_lo || x->sp >= x->stack_hi)
            rt_logf(": the stack pointer is outside it (a fiber or a foreign stack)");
        rt_log_raw("\n", 1);
    }
    uint64_t f = x->module ? 0 : lifted_function(rip);
    if (f) rt_logf("  in lifted function f_%llx = %s\n", (unsigned long long)f, ldr_describe(f, d, sizeof d));
    // abort and invalid parameter: where the host code called it; a fault in another module: the host calls that led
    // into it
    uintptr_t exe = plat_exe_base();
    for (int i = 0; i < x->nframes; i++) {
        uint64_t g = lifted_function(x->frames[i]);
        rt_logf("  host frame %2d: totk+%#llx", i, (unsigned long long)(x->frames[i] - exe));
        if (g) rt_logf(" in lifted function f_%llx", (unsigned long long)g);
        rt_log_raw("\n", 1);
    }
    Cpu *c = kern_cpu();
    if (c) {
        for (int i = 0; i < 31; i++)
            rt_logf("  x%-2d %016llx%s", i, (unsigned long long)c->x[i], i % 4 == 3 ? "\n" : "");
        rt_logf("  sp  %016llx\n  pc  %016llx  lr %s\n", (unsigned long long)c->sp, (unsigned long long)c->pc,
                ldr_describe(c->x[30], d, sizeof d));
        uint64_t fp = c->x[29];
        for (int n = 0; n < 32 && fp && !(fp & 7) && readable(fp, 16); n++) {
            uint64_t next = LD64(fp), lr = LD64(fp + 8);
            rt_logf("  guest frame %2d: %s\n", n, ldr_describe(lr, d, sizeof d));
            if (next <= fp || next - fp > (64u << 20)) break;
            fp = next;
        }
    } else {
        rt_logf("  not on a guest thread\n");
    }
    kern_free_cores_note();
    fg_guard_crashed();      // a frame generation set-up that stopped the game is left out at the next start (report.c)
    fflush(stderr);
    report_crash_notice();   // the player is told where the log is and how to make a report (report.c)
    plat_exit(71);
}

// ---- the game's end, guarded
// Players with FSR frame generation on 8 GB cards had a frozen game whose process could not be ended (2026-11-22). Every
// exit path (the window's close and the menu's Quit, the game's own exit, the end of a --seconds run) arms this before
// its flushes. If the process still runs EXIT_GRACE_MS later, a thread the exit waits for (a stalled present, a driver
// call that does not return) holds it: the log says so and the process ends without the rest (plat_terminate: no
// libraries' detach either). What the flushes write survives a cut: saves commit through ready-<n> folders that the
// next start rolls forward (fs_host.c), the pipeline cache through a file that replaces the old one whole.
// REKARINA_EXIT_GRACE_MS sets the wait, REKARINA_TEST_EXIT_HANG=1 makes the exit wait for ever once armed (test switches).
#define EXIT_GRACE_MS 30000u   // a pipeline cache of 0.6 GB written to a slow disk still fits
static volatile int32_t exit_armed;
static uint32_t exit_grace_ms = EXIT_GRACE_MS;
static char exit_why[64];

static void exit_guard_main(void *arg) {
    (void)arg;
    plat_sleep_ms(exit_grace_ms);
    rt_log("exit: the game had not ended %.1f s after its exit began (%s; frame generation %s): something it waits for "
           "does not come back, so the process ends now without the rest", exit_grace_ms / 1000.0, exit_why,
           cfg_value("REKARINA_FRAMEGEN"));
    plat_terminate(0);
}

void rt_exit_guard(const char *why) {
    if (plat_xchg32(&exit_armed, 1)) return;
    snprintf(exit_why, sizeof exit_why, "%s", why);
    const char *e = cfg_env("REKARINA_EXIT_GRACE_MS");
    if (e && atoi(e) > 0) exit_grace_ms = (uint32_t)atoi(e);
    if (!plat_thread_spawn(exit_guard_main, NULL, "exit guard", 0)) rt_log("exit: the guard of the exit could not start");
    const char *hang = cfg_env("REKARINA_TEST_EXIT_HANG");
    if (hang && *hang == '1') {
        rt_log("exit: REKARINA_TEST_EXIT_HANG: the exit (%s) waits here for ever; the guard ends it in %u ms", why,
               exit_grace_ms);
        for (;;) plat_sleep_ms(1000);
    }
}

// ---- self-test: layout, dispatch table, host-function registry, without game files
static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("  FAIL: " __VA_ARGS__); putchar('\n'); } } while (0)

static double now_s(void) { return (double)plat_now_ns() / 1e9; }

static volatile int host_probe_hits;
static void host_probe(Cpu *c) { host_probe_hits++; c->x[0] = 42; }

// The instruction set build_game.py --cpu compiled for: v3 (AVX2/FMA/BMI2, the default) or v2 (SSE4.2/POPCNT).
#ifndef RT_CPU_LEVEL
#define RT_CPU_LEVEL 3
#endif

static void check_cpu(void) {
    __builtin_cpu_init();
#if RT_CPU_LEVEL >= 3
    int ok = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2");
    printf("cpu: x86-64-v3 (AVX2, FMA, BMI2) %s\n", ok ? "present" : "MISSING");
    CHECK(ok, "the lifted code is built for x86-64-v3");
#else
    int ok = __builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt");
    printf("cpu: x86-64-v2 (SSE4.2, POPCNT) %s\n", ok ? "present" : "MISSING");
    CHECK(ok, "the lifted code is built for x86-64-v2");
#endif
}

// Layout: ascending, no overlap, below 2^39, and inside the window mem_init reserved.
static void check_layout(void) {
    const RtLayoutEntry *lay = rt_layout;
    int n = rt_layout_count;
    printf("layout: %d modules\n", n);
    for (int i = 0; i < n; i++) {
        printf("  %-8s base %#llx  size %#10llx  end %#llx\n", lay[i].name, (unsigned long long)lay[i].base,
               (unsigned long long)lay[i].size, (unsigned long long)(lay[i].base + lay[i].size));
        CHECK(lay[i].size > 0, "%s has size 0", lay[i].name);
        CHECK(lay[i].base % 0x10000 == 0, "%s base is not 64 KiB aligned", lay[i].name);
        CHECK(lay[i].base + lay[i].size <= RT_KERNEL_BASE, "%s reaches into the kernel region", lay[i].name);
        if (i) {
            CHECK(lay[i].base > lay[i - 1].base, "%s base is not above %s", lay[i].name, lay[i - 1].name);
            CHECK(lay[i - 1].base + lay[i - 1].size <= lay[i].base, "%s overlaps %s", lay[i - 1].name, lay[i].name);
        }
        uint64_t end;
        int ours = plat_mem_state(lay[i].base, lay[i].base + 1, &end) == PLAT_MEM_RESERVED;
        CHECK(ours, "%s is not inside the reserved module window", lay[i].name);
    }
    const RtGuestLayout *g = mem_layout();
    printf("guest memory: aslr %#llx+%#llx stack %#llx heap %#llx alias %#llx+%#llx kernel %#llx host functions %#llx\n",
           (unsigned long long)g->aslr.base, (unsigned long long)g->aslr.size, (unsigned long long)g->stack.base,
           (unsigned long long)g->heap.base, (unsigned long long)g->alias.base, (unsigned long long)g->alias.size,
           (unsigned long long)g->kernel.base, (unsigned long long)g->hostfn.base);
    CHECK(g->alias.base + g->alias.size <= lay[0].base && g->heap.base + g->heap.size <= g->alias.base,
          "guest regions overlap");
}

// Every function start dispatches to its own function. The word after a start (unless that is a start too), a
// misaligned address and the word below the module dispatch to nothing.
static void check_modules(const RtModule *mods, int n) {
    uint64_t total = 0;
    for (int i = 0; i < n; i++) {
        const RtModule *m = &mods[i];
        const RtLayoutEntry *l = NULL;
        for (int k = 0; k < rt_layout_count; k++)
            if (!strcmp(rt_layout[k].name, m->name)) l = &rt_layout[k];
        CHECK(l && l->base == m->base && l->size == m->size, "%s: linked base/size differ from the layout", m->name);

        uint64_t bad = 0, bad_neg = 0;
        for (uint64_t k = 0; k < m->count; k++) {
            uint64_t a = m->addrs[k];
            if (rt_dispatch_lookup(a) != m->fns[k] && !rt_dispatch_replaced(a) && bad++ < 5)
                printf("  FAIL: %s_fn_addrs[%llu] %#llx does not dispatch to its function\n", m->name,
                       (unsigned long long)k, (unsigned long long)a);
            int next_is_start = k + 1 < m->count && m->addrs[k + 1] == a + 4;
            if ((!next_is_start && rt_dispatch_lookup(a + 4)) || rt_dispatch_lookup(a + 2)) bad_neg++;
        }
        if (rt_dispatch_lookup(m->base - 4)) bad_neg++;
        failures += bad > 0;
        CHECK(!bad_neg, "%s: %llu addresses that are not function starts dispatch to a function", m->name,
              (unsigned long long)bad_neg);
        uint64_t lo = m->count ? m->addrs[0] : 0, hi = m->count ? m->addrs[m->count - 1] : 0;
        printf("  %-8s %8llu functions, first %#llx, last %#llx: %s\n", m->name, (unsigned long long)m->count,
               (unsigned long long)lo, (unsigned long long)hi, bad || bad_neg ? "FAIL" : "ok");
        total += m->count;
    }
    printf("  total    %8llu functions\n", (unsigned long long)total);
}

static void bench(const RtModule *mods, int n) {
    uint64_t total = 0, sink = 0;
    double t0 = now_s();
    for (int i = 0; i < n; i++) {
        for (uint64_t k = 0; k < mods[i].count; k++) sink += (uintptr_t)rt_dispatch_lookup(mods[i].addrs[k]);
        total += mods[i].count;
    }
    double dt = now_s() - t0;
    __asm__ volatile("" ::"r"(sink));
    if (total) printf("lookup: %.1f ns per function start (address order)\n", dt * 1e9 / (double)total);
}

// Memory SVCs without modules: heap, physical memory in the alias region, a stack move, QueryMemory, GetInfo.
static void check_memory(void) {
    const RtGuestLayout *g = mem_layout();
    RtMemoryInfo q;
    uint64_t heap = 0, v = 0;
    int before = failures;
    CHECK(mem_set_heap_size(0x400000, &heap) == 0 && heap == g->heap.base, "SetHeapSize 4 MiB");
    memset((void *)(uintptr_t)heap, 0xAB, 0x400000);
    mem_query(heap + 0x1000, &q);
    CHECK(q.base == heap && q.size == 0x400000 && q.state == 5 && q.perm == 3, "QueryMemory on the heap");
    CHECK(mem_set_heap_size(0x300000, &heap) != 0, "SetHeapSize accepts a size that is not a 2 MiB multiple");

    uint64_t a = g->alias.base + 0x100000;
    CHECK(mem_map_physical(a, 0x10000) == 0, "MapPhysicalMemory");
    ST64(a + 0x8000, 0x1234);
    CHECK(mem_map_physical(a - 0x4000, 0x20000) == 0 && LD64(a + 0x8000) == 0x1234,
          "MapPhysicalMemory over a mapped range lost its contents");
    mem_query(a, &q);
    CHECK(q.base == a - 0x4000 && q.size == 0x20000 && q.state == 5, "QueryMemory on mapped alias pages");
    mem_info(7, &v);
    CHECK(v == 0x400000 + 0x20000, "GetInfo 7 (used memory) %#llx", (unsigned long long)v);

    uint64_t stack = g->stack.base + 0x100000;
    ST64(a + 8, 0x99);
    CHECK(mem_map(stack, a, 0x4000) == 0 && LD64(stack + 8) == 0x99, "MapMemory alias -> stack did not copy");
    ST64(stack + 0x10, 0x5678);
    mem_query(stack, &q);
    CHECK(q.base == stack && q.size == 0x4000 && q.state == 0xB, "QueryMemory on a moved stack");
    mem_query(a, &q);
    CHECK(q.base == a && q.state == 5 && q.perm == 0, "QueryMemory on a moved stack's source");
    CHECK(mem_unmap_physical(a, 0x4000) != 0, "UnmapPhysicalMemory under a moved stack");
    CHECK(mem_unmap(stack, a, 0x4000) == 0 && LD64(a + 0x10) == 0x5678, "UnmapMemory did not copy the stack back");

    CHECK(mem_unmap_physical(a - 0x4000, 0x20000) == 0, "UnmapPhysicalMemory");
    mem_query(a, &q);
    CHECK(q.state == 0 && q.base == g->alias.base && q.size == g->alias.size, "QueryMemory on the free alias region");
    CHECK(mem_map_physical(a, 0x1000) == 0 && LD64(a + 0x10) == 0 && mem_unmap_physical(a, 0x1000) == 0,
          "remapped physical memory is not zeroed");
    uint64_t pool = 0;
    mem_info(6, &pool);   // the pool differs by game: map a little more than it holds
    CHECK(mem_map_physical(a, (pool + 0x200000) & ~0xfffull) == 0x10801, "MapPhysicalMemory beyond the pool is not LimitReached");
    mem_query(RT_HOSTFN_BASE + 0x40, &q);
    CHECK(q.state == 0x10 && q.base == RT_HOSTFN_BASE, "QueryMemory on the host-function window");
    mem_query(g->alias.base + g->alias.size + 0x1000, &q);
    CHECK(q.state == 3 && q.base == g->alias.base + g->alias.size, "QueryMemory on host memory");
    CHECK(mem_set_heap_size(0, &heap) == 0, "SetHeapSize 0");
    printf("memory: heap, physical memory, stack move, QueryMemory, GetInfo: %s\n", failures > before ? "FAIL" : "ok");
}

static int selftest(void) {
    static RtModule mods[MAX_MODULES];
    int n = rt_linked_modules(mods, MAX_MODULES);

    check_cpu();
    check_layout();
    uint64_t probe = hostfn_register("<selftest probe>", host_probe);

    double t0 = now_s();
    hostfn_seal();
    double dt = now_s() - t0;
    RtDispatchStats s = rt_dispatch_stats();
    printf("dispatch: %d modules linked, table covers %#llx-%#llx: %llu slots, %.1f MiB reserved, built in %.0f ms\n",
           n, (unsigned long long)s.lo, (unsigned long long)s.hi, (unsigned long long)s.slots,
           (double)s.table_bytes / (1 << 20), dt * 1e3);
    check_modules(mods, n);
    CHECK(s.functions > 0, "no functions linked");
    Cpu *c = plat_aligned_alloc(sizeof(Cpu), 64);
    memset(c, 0, sizeof *c);
    uint64_t r = rt_call(c, probe, 1, (uint64_t)7);
    CHECK(rt_dispatch_lookup(probe) && r == 42 && host_probe_hits == 1 && c->x[30] == 0,
          "a registered host function does not dispatch through rt_call");
    CHECK(!rt_dispatch_lookup(probe + 16), "an unregistered host-function address dispatches");
    CHECK(rt_dispatch_lookup(RT_RET_HOST), "the rt_call return sentinel is not registered");
    plat_aligned_free(c);
    bench(mods, n);

    void *k1 = mem_kernel_alloc(0x200, 16), *k2 = mem_kernel_alloc(0x2000, 0x1000);
    CHECK((uintptr_t)k1 - RT_KERNEL_BASE < RT_KERNEL_SIZE && !((uintptr_t)k2 & 0xFFF) && k1 != k2,
          "kernel-region allocation");
    mem_kernel_free(k1, 0x200);
    CHECK(mem_kernel_alloc(0x200, 16) == k1, "a freed kernel-region block is not reused");
    check_memory();

    float used, total, proc;
    plat_mem_info(&used, &total, &proc);
    if (proc >= 0) printf("process: working set %.0f MiB\n", proc);
    printf("selftest: %s (%d failures)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}

// --probe-crash-call and --probe-crash-null crash on purpose, to check the report of a fault outside this executable.
// call: strlen in the C runtime library (ucrtbase.dll, libc.so.6) reads address 8, the way a driver faults inside a
// call the host made; the report names the library and the host frames that called it. null: a call through a null
// function pointer, which leaves rip at 0, outside every module. Both end with exit code 71 and a FATAL line in the
// log.
static size_t (*volatile probe_strlen)(const char *) = strlen;
static void (*volatile probe_null)(void);

static int probe_crash(int null) {
    if (null) probe_null();
    else printf("%zu\n", probe_strlen((const char *)(uintptr_t)8));
    printf("probe-crash: still running, the crash did not happen\n");
    return 1;
}

static int usage(const char *argv0) {
    fprintf(stderr, "usage: %s [--exefs DIR] [--romfs DIR] [--profile DIR] [--selftest | --probe-loader | "
                    "--probe-cfg | --probe-dpi | --probe-mods | --probe-kernel | --probe-ipc | --probe-services | --probe-fs | --probe-gfx-abi | "
                    "--probe-nvn | --probe-nvn-tex | --probe-window | --probe-shader | --probe-vkmem | "
                    "--probe-vkexec | --probe-astc | --probe-color | --probe-movie | --probe-codec FILE | --probe-crash-call | --probe-crash-null | --probe-discord | "
                    "--prepare-shaders | --warm-shaders | --warm-libraries | --prepare-textures | --scan-textures | --boot |--seconds S [--shot PNG]]\n", argv0);
    return 2;
}

// Paths for a copied folder (tools/package_build.py). Per path: REKARINA_EXEFS, REKARINA_ROMFS, REKARINA_PROFILE_DIR, else the
// folder next to rekarina.exe (exefs with main.npdm, romfs with romfs.bin, any profile folder) if it is there, else the
// path baked in at build time. A relative value is relative to rekarina.exe's folder.
static char pp_exefs[PLAT_PATH_MAX * 2], pp_romfs[PLAT_PATH_MAX * 2], pp_profile[PLAT_PATH_MAX * 2];

static const char *portable_path(const char *dir, const char *var, const char *sub, const char *must, char *out, size_t cap,
                                 const char *fallback) {
    const char *e = cfg_get(var);
    if (e && *e) {
        int abs_path = e[0] == '\\' || e[0] == '/' || e[1] == ':';
        if (abs_path) snprintf(out, cap, "%s", e);
        else snprintf(out, cap, "%s/%s", dir, e);
        return out;
    }
    char probe[PLAT_PATH_MAX * 3];
    snprintf(out, cap, "%s/%s", dir, sub);
    if (!must) return plat_dir_exists(out) ? out : fallback;   // the folder itself is the sign
    snprintf(probe, sizeof probe, "%s/%s", out, must);
    return plat_file_exists(probe) ? out : fallback;
}

static void portable_paths(RtConfig *c) {
    char exe[PLAT_PATH_MAX * 2];
    int n = plat_exe_path(exe, sizeof exe);
    char *cut = n && n < sizeof exe ? plat_last_sep(exe) : NULL;
    if (!cut) return;
    *cut = 0;
    c->exefs = portable_path(exe, "REKARINA_EXEFS", "exefs", "main.npdm", pp_exefs, sizeof pp_exefs, c->exefs);
    c->romfs = portable_path(exe, "REKARINA_ROMFS", "romfs", "romfs.bin", pp_romfs, sizeof pp_romfs, c->romfs);
    c->profile = portable_path(exe, "REKARINA_PROFILE_DIR", "profile", NULL, pp_profile, sizeof pp_profile, c->profile);
}

int main(int argc, char **argv) {
    mem_init();   // first: claim the guest address space before anything else can land there; reads totk.ini
    // Rekarina.exe opened from Explorer or a shortcut: the console Windows made for it showed the log in a second window
    // (and every line written to it costs the writing thread a console redraw). The launcher starts the game without one
    // (DETACHED_PROCESS), and on Windows 11 24H2 and later the manifest asks for none (rekarina.manifest,
    // consoleAllocationPolicy); on older systems it is let go here, after a moment on the screen. A console shared with
    // the shell that started the game stays. REKARINA_CONSOLE=1 keeps it; the log is in logs/rekarina.log either way.
    {
        const char *keep = cfg_get("REKARINA_CONSOLE");
        if (!(keep && *keep && strcmp(keep, "0")) && plat_console_release())
            rt_log("console: the console Windows made for this process was let go");
    }
    extern void vk_nvidia_cache_beside_exe(void);
    {   // The driver reads its cache settings once, when it loads. The texture walk (the entry step's child, tex_prepare.c)
        // asks for no NVIDIA disk cache: it has a few encoders. (NVIDIA's Linux driver honours it; the Windows one gives
        // the walk a small cache file of its own beside the game's, which costs nothing.)
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--scan-textures")) plat_setenv("__GL_SHADER_DISK_CACHE", "0");
        // and the preparation's modes show no message box: they run behind the game's picture or the launcher, and a
        // box nobody sees kept the game's entry step waiting for its child (report.c box_wanted)
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--scan-textures") || !strcmp(argv[i], "--warm-libraries"))
                plat_setenv("REKARINA_NO_CRASH_BOX", "1");
        // The preparation's modes draw no frame, so they load no frame generation: with framegen = dlss in
        // rekarina.ini, Streamline asks every device for VK_NV_optical_flow, and on a Radeon vkCreateDevice failed, so the
        // setup's translation and the texture walk stopped with "no Vulkan device" (2026-11-21, the integrated Radeon).
        static const char *const tool_modes[] = {"--prepare-shaders", "--warm-shaders", "--warm-libraries",
                                                 "--scan-textures", "--prepare-textures"};
        for (int i = 1; i < argc; i++)
            for (size_t k = 0; k < sizeof tool_modes / sizeof *tool_modes; k++)
                if (!strcmp(argv[i], tool_modes[k])) plat_setenv("REKARINA_FRAMEGEN", "off");
    }
    vk_nvidia_cache_beside_exe();   // before anything can load the graphics driver
    // The build that wrote the log, at its top: an attached log from another install or version shows at a glance.
    rt_log("version: " RT_PORT_NAME " %s, game %s", rt_port_version, rt_game_version_text());
    // A restart from the settings menu (gfx_present.c gfx_window_closed) starts this process while the one it replaces
    // is still exiting: its log, RomFS and saves are free once it is gone.
    if (plat_restart_wait(30000) < 0) rt_log("restart: the previous process still runs after 30 s; starting anyway");
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    {   // DEBUG-AFFINITY: REKARINA_AFFINITY=<mask>: the process on those logical processors only, before any thread pool
        // is sized (plat_cpu_usable), as `start /affinity` does: a smaller processor on this one
        const char *a = cfg_env("REKARINA_AFFINITY");
        if (a && *a) rt_log("main: affinity %s: %s", a, plat_process_affinity(strtoull(a, NULL, 0)) ? "set" : "refused");
    }
    plat_crash_hook(crash_handler);
    parse_trace();
    prof_start();
    // Timed guest waits (kernel.c block_inner) sleep in whole milliseconds; at the default 15.6 ms tick a 1 ms wait
    // costs a full tick. REKARINA_TIMER_1MS=0 keeps the default for comparison.
    plat_power_full();
    if (cfg_bool("REKARINA_TIMER_1MS")) plat_timer_1ms();
    {   // The working set's soft minimum (platform.h plat_ws_floor): a quarter of the RAM, at most 4 GiB, so the game's
        // pages are not the first Windows trims when the PC runs short of memory. REKARINA_WS_FLOOR_MB=<MiB> sets
        // another (at most half the RAM), 0 leaves Windows' own.
        float used = 0, total = 0, proc = 0;
        plat_mem_info(&used, &total, &proc);
        uint64_t ram = total > 0 ? (uint64_t)total : 0, mb = ram / 4 > 4096 ? 4096 : ram / 4;
        const char *e = cfg_get("REKARINA_WS_FLOOR_MB");
        if (e && *e) mb = strtoull(e, NULL, 10), mb = mb > ram / 2 ? ram / 2 : mb;
        // REKARINA_WS_HARD=1 (off until measured): a hard minimum, the soft one where it is refused. A soft one did not
        // hold on 16 GB PCs: Windows took a player's working set from 8.0 to 0.49 GB in one go with 11.8 GB of the
        // game's memory committed, and every frame of 80 to 360 ms in that session came after it, the game's pages
        // read back from the page file (rc.15 log, 2026-12-04).
        unsigned long err = 0, herr = 0;
        int hard = mb && rt_knob("WS_HARD", "0") && plat_ws_floor(mb, 1, &herr);
        if (herr) rt_log("main: the working set's hard minimum of %llu MiB was refused (error %lu)", (unsigned long long)mb, herr);
        if (hard)
            rt_log("main: the working set's hard minimum is %llu MiB of the PC's %llu MiB (REKARINA_WS_HARD, "
                   "REKARINA_WS_FLOOR_MB)", (unsigned long long)mb, (unsigned long long)ram);
        else if (mb && plat_ws_floor(mb, 0, &err))
            rt_log("main: the working set's minimum is %llu MiB of the PC's %llu MiB (REKARINA_WS_FLOOR_MB)",
                   (unsigned long long)mb, (unsigned long long)ram);
        else if (mb && err)
            rt_log("main: the working set's minimum of %llu MiB was refused (error %lu)", (unsigned long long)mb, err);
    }
    {
        uint64_t k, m;
        if (rt_knob("CODE_WARM", "1") && plat_code_touch(&k, &m) && !plat_thread_spawn(code_warm_main, NULL, "code warm", 0))
            rt_log("main: the thread keeping the code in memory could not start");
    }
    {   // the system, and Windows' GPU scheduling (testers' stutter came with it turned off: platform/win32.c)
        char os[128];
        if (plat_os_version(os, sizeof os))
            rt_log("main: %s%s%s", os, plat_is_wine() ? " (Wine)" : "", plat_gpu_scheduling_words());
        // the processor by name: a report of frames the CPU side holds back said only "16 usable logical processors"
        char cpu[128];
        sysinfo_cpu_name(cpu, sizeof cpu);
        uint32_t slow = 0, fast = plat_cpu_fast(&slow);
        if (slow) rt_log("main: CPU %s, %u logical processors (%u on fast cores, %u on slower ones)", cpu[0] ? cpu : "unknown",
                         plat_cpu_count(), fast, slow);
        else rt_log("main: CPU %s, %u logical processors", cpu[0] ? cpu : "unknown", plat_cpu_count());
    }
    mem_cold_start();
    cfg = (RtConfig){.exefs = rt_default_exefs, .romfs = rt_default_romfs, .profile = rt_default_profile,
                     .gpu = cfg_get("REKARINA_GPU")};
    portable_paths(&cfg);   // command-line paths below still win
    if (cfg.gpu && strcmp(cfg.gpu, "null") && strcmp(cfg.gpu, "vulkan")) {
        rt_logf("REKARINA_GPU must be null or vulkan, not '%s'\n", cfg.gpu);
        return 2;
    }
    const char *mode = NULL, *codec_file = NULL;
    for (int i = 1; i < argc; i++) {
        const char **path = !strcmp(argv[i], "--exefs") ? &cfg.exefs : !strcmp(argv[i], "--romfs") ? &cfg.romfs
                          : !strcmp(argv[i], "--profile") ? &cfg.profile : NULL;
        if (path) {
            if (++i == argc) return usage(argv[0]);
            *path = argv[i];
        } else if (!strcmp(argv[i], "--seconds")) {
            char *end;
            if (++i == argc) return usage(argv[0]);
            double s = strtod(argv[i], &end);
            if (*end || !(s > 0) || s > 1e6) return usage(argv[0]);
            cfg.seconds = s;
        } else if (!strcmp(argv[i], "--shot")) {
            if (++i == argc) return usage(argv[0]);
            cfg.shot = argv[i];
        } else if (!mode && !strcmp(argv[i], "--probe-codec")) {   // the one mode with an argument: the file
            if (++i == argc) return usage(argv[0]);
            mode = argv[i - 1];
            codec_file = argv[i];
        } else if (!mode && !strncmp(argv[i], "--", 2)) {
            mode = argv[i];
        } else {
            return usage(argv[0]);
        }
    }
    if (cfg.shot && !cfg.seconds) return usage(argv[0]);
    if (cfg.seconds && mode) return usage(argv[0]);
    // the texture walk (the entry step's child, prep.c prep_child) and the launcher's libraries build write their own
    // logs beside the game's: the walk's stderr goes nowhere
    log_open(!mode ? RT_FILE_STEM
             : !strcmp(mode, "--warm-libraries") ? RT_FILE_STEM "-warm-libraries"
             : !strcmp(mode, "--scan-textures") ? RT_FILE_STEM "-scan-textures" : NULL,
             cfg.seconds > 0);
    if (mode && !strcmp(mode, "--make-report")) return report_main();   // the launcher's "Problem report" (report.c)
    if (mode && !strcmp(mode, "--memory-test")) {   // Linux: can the GPU share the game's memory? (memtest.c)
        int memtest_main(void);
        return memtest_main();
    }
    if (!mode) {
        report_last_run_failed();   // read now, while logs/rekarina.1.log is the run before this one
        report_last_run_os_events();
        {   // The game above the desktop's other programs (process_priority = normal | above | high; above by default).
            // Its frame is some twelve busy threads on the machine's cores: with a sensor monitor, a browser and a
            // download client taking a quarter of an 8-core CPU at normal priority, the camera spin fell from 94 to
            // 53-74 fps (2026-11-11), each of them getting its share of every core the replay was on. Above normal,
            // Windows runs the game's threads first and the others in what is left. Not for the shader preparation,
            // which runs beside the player's other work, and not for the entry step of a start either: its builds
            // fill every logical CPU for about a second, and above normal that second made the other programs'
            // sound stutter (a normal-priority thread woke 22-124 ms late at every start, 16 ms at normal priority;
            // 2026-11-16). So the level is taken when the guest starts (boot.c rt_boot).
            const char *e = cfg_value("REKARINA_PROCESS_PRIORITY");
            int level = !strcmp(e, "normal") ? 0 : !strcmp(e, "high") ? 2 : 1;
            rt_boot_process_priority(level);
            rt_log("main: process priority %s once the game starts (process_priority)",
                   level == 2 ? "high" : level ? "above normal" : "normal");
        }
        cfg.boot = cfg.seconds > 0;   // --seconds starts the game like --boot, with its checkpoints
        discord_init();   // the Rich Presence thread (discord_rpc.c); it reads rekarina.ini itself and idles while off
#ifdef GAME_OOT
        update_note_start();   // asks once whether a newer release exists (update_note.c)
        ach_init();            // the achievements' reader (oot_achievements.c); it idles while the setting is off
#endif
        rt_boot();
        return 0;
    }
    if (!strcmp(mode, "--selftest")) return selftest();
    if (!strcmp(mode, "--probe-loader")) return probe_loader();
    if (!strcmp(mode, "--probe-crash-call")) return probe_crash(0);
    if (!strcmp(mode, "--probe-crash-null")) return probe_crash(1);
    if (!strcmp(mode, "--probe-cfg")) return probe_cfg();
#ifdef _WIN32
    if (!strcmp(mode, "--probe-dpi")) return probe_dpi();   // the Win32 DPI awareness of rekarina.manifest
#endif
    if (!strcmp(mode, "--probe-mods")) return probe_mods();
    if (!strcmp(mode, "--probe-discord")) return probe_discord();
#ifdef GAME_OOT
    if (!strcmp(mode, "--probe-achievements")) return probe_achievements();
#endif
    if (!strcmp(mode, "--probe-kernel")) return probe_kernel();
    if (!strcmp(mode, "--probe-ipc")) return probe_ipc();
    if (!strcmp(mode, "--probe-services")) return probe_services();
    if (!strcmp(mode, "--probe-fs")) return probe_fs();
    if (!strcmp(mode, "--probe-gfx-abi")) return probe_gfx_abi();
    if (!strcmp(mode, "--probe-nvn")) return probe_nvn();
    if (!strcmp(mode, "--probe-nvn-tex")) return probe_nvn_tex();
    if (!strcmp(mode, "--probe-window")) return probe_window();
    if (!strcmp(mode, "--probe-shader")) return probe_shader();
    if (!strcmp(mode, "--probe-vkmem")) return probe_vkmem();
    if (!strcmp(mode, "--probe-vkexec")) return probe_vkexec();
    if (!strcmp(mode, "--probe-astc")) return probe_astc();
    if (!strcmp(mode, "--probe-color")) return probe_color();
    if (!strcmp(mode, "--probe-vkdevice")) return probe_vkdevice();
    if (!strcmp(mode, "--probe-movie")) return probe_movie();
#ifdef GAME_NS2
    if (!strcmp(mode, "--probe-codec")) return probe_codec(codec_file);
#else
    (void)codec_file;   // the mode exists in Switch 2 builds only
#endif
    if (!strcmp(mode, "--prepare-shaders")) return vk_pipeline_prepare_shaders();
    if (!strcmp(mode, "--warm-shaders")) return vk_pipeline_warm_shaders();
    if (!strcmp(mode, "--warm-libraries")) return vk_pipeline_warm_libraries();
    if (!strcmp(mode, "--scan-textures")) return tex_prepare_scan_main();
    if (!strcmp(mode, "--prepare-textures")) return tex_prepare_main();
    if (!strcmp(mode, "--boot")) { cfg.boot = 1; rt_boot(); return 0; }
    return usage(argv[0]);
}
