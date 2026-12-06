// Uniform blocks as of the submit call. NVN starts the GPU when nvnQueueSubmitCommands returns and the GPU reads the
// constants soon after; here the replay records for several milliseconds, and the GPU reads a pool's bytes when it
// runs the part that uses them (the VRAM mirror's sync copies run then, vk_memory.c "VRAM mirror"). Meanwhile the game,
// having handed the frame over, rewrites per-object uniform blocks on other threads with no fence: late draws read
// another object's matrix (phantom rocks, a flat far field; TotK 1.2.1's producer f_70008c6460, 14-24 ms after the
// submit). So at the start of a submission's recording every uniform range it binds is copied into an arena of its own,
// and the uniform bindings of the replay use the copy.
// - Only ranges of imported pools (memory the CPU writes) are copied, aligned out to 256 bytes (the largest
//   minUniformBufferOffsetAlignment) and at most 64 KiB from the bound address, overlapping ones merged.
// - A range the GPU wrote in a submission that has not completed is left out: its bytes reach guest memory only with
//   that submission's write-back, the mirror holds them until then.
// - A GPU write within the submission (UpdateUniformBuffer, a storage buffer a shader writes, a buffer copy or fill,
//   an image-to-buffer copy: vk_usnap_drop) drops the copies it touches from then on, so later draws read the result.
// - The arena goes back to a free list once the submission's fence is done (completion thread).
// The design follows MacNativeGames' REKARINA_UBO_SNAPSHOT (games/totk/third_party/d2r_gfx/gfx/nvn/nvn_mtl.m usnap_take,
// usnap_drop; MIT, Copyright (c) 2026 jhaizhou); the code is ours.
// The copy is taken where vk_exec_record starts: at the submit call when the replay runs on the submitting thread, later
// with REKARINA_REPLAY_ASYNC. REKARINA_UBO_SNAPSHOT=0 binds live memory as before; =ab alternates (REKARINA_AB).
#include <immintrin.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"   // DEBUG-USNAP-MASK
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "platform/platform.h"

#define ALIGN 256u
#define MAX_RANGE (64u << 10)
#define ARENA_MIN (4u << 20)
#define CALL_DEPTH 16

typedef struct Arena {
    struct Arena *next;
    VkBuffer buf;
    VmaAllocation alloc;
    uint8_t *map;
    uint8_t *cpu;    // with DLSS (vk_dlaa_available), the same bytes in host memory for the CPU's reads (vk_usnap_bytes):
                     // map is often device memory through the BAR, written fast but read back at about a microsecond a
                     // cache line. Without DLSS nothing reads them back, and the bytes go into map in one copy.
    uint64_t size;
} Arena;

typedef struct { uint64_t lo, hi; } Rng;
// dropped: bit 0 a GPU write in the replay's order made the copy stale; bit 1 an inline uniform update did
// (vk_usnap_drop_update), at update serial useq: a chunk of a stretch handed out before that update still reads the copy
typedef struct { uint64_t lo, hi, off; int dropped; uint32_t useq; } Reg;
typedef struct { uint64_t lo, hi, fence; } Wrote;

static struct {
    int mode;                   // rt_knob: 0 off, 1 on, 2 ab
    int on;                     // this submission has a snapshot
    uint64_t fence, gen;
    uint32_t useq;              // inline uniform updates that dropped regions (vk_usnap_drop_update)
    Arena *arena;
    Arena *retired;             // earlier snapshots of this submission (vk_usnap_resnap): the draws recorded before read them
    Rng *col;                   // collected ranges
    int ncol, ccol;
    Reg *reg;                   // merged, sorted by lo, disjoint
    int nreg, creg;
    Wrote *wr;                  // GPU writes of submissions not known to be complete
    int nwr, cwr;
    // since the last summary
    uint64_t subs, regions, bytes, copy_ns, hits, drops, inflight, refused, off_subs, resnaps;
    uint64_t captured, late_drops;   // snapshots the submitting thread took; their regions dropped at the install
} U;

static Arena *free_arenas;
static PlatMutex free_lock = PLAT_MUTEX_INIT;

// DEBUG-USNAP-GPUW: REKARINA_USNAP_GPUW=1 leaves out of the snapshot every range the GPU has written at any time, =2 only
// logs such ranges. Pages written: vk_usnap_drop (record time), vk_gpu_written and global memory writes (fence).
#define GW_N (1u << 18)
static uint64_t gw_pages[GW_N];
static PlatMutex gw_lock = PLAT_MUTEX_INIT;
static volatile int gw_mode;
void vk_usnap_gpuw(uint64_t addr, uint64_t n) {
    if (!__atomic_load_n(&gw_mode, __ATOMIC_RELAXED) || !n) return;
    uint64_t p0 = addr >> 12, p1 = (addr + n - 1) >> 12;
    if (p1 - p0 > 16384) p1 = p0 + 16384;
    plat_mutex_lock(&gw_lock);
    for (uint64_t p = p0; p <= p1; p++) {
        uint32_t h = (uint32_t)((p * 0x9E3779B97F4A7C15ull) >> 46) & (GW_N - 1);
        for (uint32_t k = 0; k < GW_N; k++, h = (h + 1) & (GW_N - 1)) {
            if (gw_pages[h] == p + 1) break;
            if (!gw_pages[h]) { gw_pages[h] = p + 1; break; }
        }
    }
    plat_mutex_unlock(&gw_lock);
}
static int gw_hit(uint64_t lo, uint64_t hi) {
    int hit = 0;
    plat_mutex_lock(&gw_lock);
    for (uint64_t p = lo >> 12; p <= (hi - 1) >> 12 && !hit; p++) {
        uint32_t h = (uint32_t)((p * 0x9E3779B97F4A7C15ull) >> 46) & (GW_N - 1);
        for (uint32_t k = 0; k < GW_N && gw_pages[h]; k++, h = (h + 1) & (GW_N - 1))
            if (gw_pages[h] == p + 1) { hit = 1; break; }
    }
    plat_mutex_unlock(&gw_lock);
    return hit;
}

static void *grow(void *p, int *cap, size_t elem) {
    int n = *cap ? *cap * 2 : 1024;
    void *q = realloc(p, (size_t)n * elem);
    if (!q) rt_fatal("vk_usnap: out of memory");
    *cap = n;
    return q;
}

static Arena *arena_get(uint64_t need) {
    plat_mutex_lock(&free_lock);
    Arena **pp = &free_arenas, *a = NULL;
    for (; *pp; pp = &(*pp)->next)
        if ((*pp)->size >= need) {
            a = *pp, *pp = a->next;
            break;
        }
    plat_mutex_unlock(&free_lock);
    if (a) return a;
    a = calloc(1, sizeof *a);
    if (!a) rt_fatal("vk_usnap: out of memory");
    a->size = need < ARENA_MIN ? ARENA_MIN : (need + (1u << 20) - 1) & ~(uint64_t)((1u << 20) - 1);
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = a->size,
                             // transfer source: DLAA copies the camera block out (vk_dlaa.c mv_pass)
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    // Device-local through the BAR when the device has it (the GPU reads constants on every draw), else host memory.
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                           VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    VkResult res = vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &a->buf, &a->alloc, &info);
    if (res != VK_SUCCESS) {
        rt_log("vk_usnap: arena of %llu bytes failed (%d): this submission binds live memory",
               (unsigned long long)a->size, (int)res);
        free(a);
        return NULL;
    }
    a->map = info.pMappedData;
    VkMemoryPropertyFlags mf = 0;   // where VMA put it: under VRAM pressure AUTO_PREFER_DEVICE can fall back to host memory
    vmaGetAllocationMemoryProperties(vk_ctx()->vma, a->alloc, &mf);
    rt_log("vk_usnap: new arena of %.1f MiB in %s", a->size / 1048576.0,
           (mf & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) ? "device-local memory" : "host memory (uniform reads cross PCIe)");
    return a;
}

static void arena_done(void *arg) {   // completion thread: the GPU has read it
    Arena *a = arg;
    plat_mutex_lock(&free_lock);
    a->next = free_arenas, free_arenas = a;
    plat_mutex_unlock(&free_lock);
}

// DEBUG-USNAP-MASK: REKARINA_USNAP_SCHED=<tick0>:<ticks> with REKARINA_USNAP_RANGES=lo-hi,lo-hi,...: from tick0 on, each
// window of <ticks> game ticks snapshots only the bindings in the next range (the stage mask still applies)
// OoT: the fog's light injection (a compute pass) reads a uniform block of 0x3500 bytes, bound at two slots, that the
// game keeps in two buffers by frame and writes after the submission's snapshot is taken and before the console's GPU
// would read it, with no wait for the CPU between (every CPU wait of the frame is met before the copy: the game
// signals earlier). The copy then held an older state in some frames: the first dungeon's light shaft lost light for
// a frame and its smoothing showed it for eight (25-38 dips per 1000 frames; 0 with the compute blocks live; 197 when
// that block alone was copied, 2026-11-20). So that block is read where it is (USNAP_LIVE_SIZE: a compute-stage block
// of that size). Every compute block read live (the first form of this fix, REKARINA_USNAP_STAGES=0xffdf) mended the
// shaft as well but read every other compute block live too, though only this one was shown to need it; the others
// keep their copy as in 1.2.7. The graphics stages keep the snapshot too: their camera, jitter and shadow blocks are
// rewritten for the next frame and read live they shook the picture.
// REKARINA_USNAP_STAGES=<mask of stage slots> picks the stages copied (0xffdf: every compute block live);
// REKARINA_USNAP_LIVE_SIZE=0 copies the injection's block too (1.2.7's way).
#define USNAP_STAGES_DEFAULT 0xffff
#ifdef GAME_OOT
#define USNAP_LIVE_SIZE_DEFAULT "0x3500"
#else
#define USNAP_LIVE_SIZE_DEFAULT "0"
#endif
static uint64_t sched_lo, sched_hi = ~0ull;
static void sched_update(void) {
    static int read, nr, cur = -2;
    static uint64_t t0, w, rl[32], rh[32];
    if (!read) {
        read = 1;
        const char *e = cfg_get("REKARINA_USNAP_SCHED"), *r = cfg_get("REKARINA_USNAP_RANGES");
        if (e && r) {
            char *x;
            t0 = strtoull(e, &x, 0), w = *x == ':' ? strtoull(x + 1, NULL, 0) : 40;
            for (const char *p = r; *p && nr < 32;) {
                rl[nr] = strtoull(p, &x, 16);
                rh[nr] = *x == '-' ? strtoull(x + 1, &x, 16) : rl[nr];
                nr++;
                p = *x == ',' ? x + 1 : x;
                if (!*x) break;
            }
        }
    }
    if (!nr) return;
    uint64_t t = frame_step_ticks();
    int i = t < t0 ? -1 : (int)((t - t0) / (w ? w : 1));
    if (i >= nr) i = -1;
    if (i == cur) return;
    cur = i;
    sched_lo = i < 0 ? 0 : rl[i], sched_hi = i < 0 ? ~0ull : rh[i];
    rt_log("USNAPSCHED: config %d (%#llx..%#llx) from frame %llu tick %llu", i, (unsigned long long)sched_lo,
           (unsigned long long)sched_hi, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
           (unsigned long long)t);
}

// Appends the uniform ranges the recording at h binds to col (ncol of ccol): U's own list, or a capture's (vk_usnap_capture).
static void collect(const op_hdr *h, int depth, Rng **col, int *ncol, int *ccol) {
    for (;;) {
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_)
            rt_fatal("vk_usnap: corrupt command record at %p: op %u size %u", (const void *)h, h->op, h->size);
        const void *a = nvn_op_payload(h);
        if (h->op == OP_END) return;
        if (h->op == OP_JUMP) {
            h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target;
            continue;
        }
        if (h->op == OP_CALL && depth < CALL_DEPTH) collect(nvn_op_first(((const p_jump *)a)->target), depth + 1, col, ncol, ccol);
        if (h->op == OP_BIND_UBO) {
            const p_bind_buf *b = a;
            // DEBUG-USNAP-MASK: REKARINA_USNAP_STAGES=<mask of stage slots>, REKARINA_USNAP_LO/HI=<guest range> snapshotted
            static int64_t smask = -1;
            static uint64_t alo, ahi, live_size;
            if (smask < 0) {
                const char *e = cfg_get("REKARINA_USNAP_STAGES");
                smask = e ? strtoll(e, NULL, 0) : USNAP_STAGES_DEFAULT;
                e = cfg_get("REKARINA_USNAP_LIVE_SIZE"), live_size = strtoull(e ? e : USNAP_LIVE_SIZE_DEFAULT, NULL, 0);
                e = cfg_get("REKARINA_USNAP_LO"), alo = e ? strtoull(e, NULL, 0) : 0;
                e = cfg_get("REKARINA_USNAP_HI"), ahi = e ? strtoull(e, NULL, 0) : ~0ull;
            }
            int live = (b->stage & 15) == 5 && live_size && b->size == live_size;   // the injection's block
            static int live_told;
            if (live && live_told < 4 && __atomic_fetch_add(&live_told, 1, __ATOMIC_RELAXED) < 4)
                rt_log("vk_usnap: the compute block %#llx of %#llx bytes at c%d is read where it is (REKARINA_USNAP_LIVE_SIZE)",
                       (unsigned long long)b->addr, (unsigned long long)b->size, (int)b->index);
            if (!(smask >> (b->stage & 15) & 1) || b->addr < alo || b->addr >= ahi || live ||
                (!(b->stage & 15) && (b->addr < sched_lo || b->addr >= sched_hi))) {
                h = nvn_op_next(h);
                continue;
            }
            if (b->addr && b->size) {
                uint64_t n = b->size < MAX_RANGE ? b->size : MAX_RANGE;
                // the vertex stage's object and bone blocks: also the game's other copy on either side, which still
                // holds last frame's (vk_mvprev.c)
                uint64_t step = vk_mvprev_step(b->stage, b->index, b->size);
                // which neighbours lie in an imported pool, per block and vk_mem_gen: the same blocks are bound by
                // many draws, and two resolves for each binding were a quarter of the snapshot's time
                // per thread: a capture on the submitting thread collects beside the replay thread
                static _Thread_local struct { uint64_t addr, size, gen; int ok; } nc[1024];
                uint32_t ci = (uint32_t)((b->addr ^ n << 48) * 0x9E3779B97F4A7C15ull >> 54);
                uint64_t gen = vk_mem_gen();
                int known = step && nc[ci].addr == b->addr && nc[ci].size == n && nc[ci].gen == gen, ok = 0;
                for (int k = step ? -1 : 0; k <= (step ? 1 : 0); k++) {
                    uint64_t at = b->addr + (uint64_t)((int64_t)k * (int64_t)step);
                    if (k < 0 && b->addr < step) continue;
                    // a neighbour past its pool would make the whole merged region fail the pool check below, and
                    // the bindings in it read live memory again
                    VkMemSpan sp;
                    uint64_t lo = at & ~(uint64_t)(ALIGN - 1);
                    if (k && known) {
                        if (!(nc[ci].ok >> (k + 1) & 1)) continue;
                    } else if (k) {
                        if (!vk_mem_resolve(lo, at + n - lo, &sp) || sp.alloc || !sp.pool || sp.avail < at + n - lo ||
                            (sp.cls != VK_MCLS_HOST_CACHED && sp.cls != VK_MCLS_HOST_UNC))
                            continue;
                        ok |= 1 << (k + 1);
                    }
                    if (*ncol == *ccol) *col = grow(*col, ccol, sizeof **col), rt_heap_note("usnap col", *col, *ccol * sizeof **col);
                    (*col)[(*ncol)++] = (Rng){at & ~(uint64_t)(ALIGN - 1), at + n};
                }
                if (step && !known) nc[ci].addr = b->addr, nc[ci].size = n, nc[ci].gen = gen, nc[ci].ok = ok;
            }
        }
        h = nvn_op_next(h);
    }
}

static int by_lo(const void *a, const void *b) {
    uint64_t x = ((const Rng *)a)->lo, y = ((const Rng *)b)->lo;
    return x < y ? -1 : x > y;
}
static int wr_by_lo(const void *a, const void *b) {
    uint64_t x = ((const Wrote *)a)->lo, y = ((const Wrote *)b)->lo;
    return x < y ? -1 : x > y;
}

// Sorts the collected ranges by lo. A town frame binds about 10,000 uniform ranges and qsort took half a millisecond
// of the copy's 0.96 ms on the game thread, so they go through an LSD radix sort on (lo - lowest) / ALIGN, three
// passes of 11 bits; qsort is left for a span that does not fit in 33 bits (2 TiB).
#define RADIX_BITS 11
static void sort_col(Rng *col, int n, int cap) {
    static _Thread_local Rng *tmp;
    static _Thread_local int ctmp;
    if (n < 2) return;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (int i = 0; i < n; i++) {
        if (col[i].lo < lo) lo = col[i].lo;
        if (col[i].lo > hi) hi = col[i].lo;
    }
    if ((hi - lo) / ALIGN >> (3 * RADIX_BITS)) {
        qsort(col, (size_t)n, sizeof *col, by_lo);
        return;
    }
    if (ctmp < n) {
        free(tmp);
        ctmp = cap;
        if (!(tmp = malloc((size_t)ctmp * sizeof *tmp))) rt_fatal("vk_usnap: out of memory");
    }
    Rng *src = col, *dst = tmp;
    for (int pass = 0; pass < 3; pass++) {
        int shift = pass * RADIX_BITS, count[1 << RADIX_BITS] = {0};
        for (int i = 0; i < n; i++) count[(src[i].lo - lo) / ALIGN >> shift & ((1 << RADIX_BITS) - 1)]++;
        for (int k = 0, sum = 0; k < 1 << RADIX_BITS; k++) {
            int c = count[k];
            count[k] = sum, sum += c;
        }
        for (int i = 0; i < n; i++) dst[count[(src[i].lo - lo) / ALIGN >> shift & ((1 << RADIX_BITS) - 1)]++] = src[i];
        Rng *t = src;
        src = dst, dst = t;
    }
    if (src != col) memcpy(col, src, (size_t)n * sizeof *src);   // three passes end in tmp
}

// Keeps the GPU writes of submissions that are not done, merged into disjoint ranges sorted by lo (the terrain rewrites
// one block before every draw: hundreds of equal entries), each with the newest fence among its parts.
static void wr_prune(void) {
    uint64_t done = vk_sync_fence_done();
    int n = 0;
    for (int i = 0; i < U.nwr; i++)
        if (U.wr[i].fence > done) U.wr[n++] = U.wr[i];
    qsort(U.wr, (size_t)n, sizeof *U.wr, wr_by_lo);
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (m && U.wr[i].lo <= U.wr[m - 1].hi) {
            if (U.wr[i].hi > U.wr[m - 1].hi) U.wr[m - 1].hi = U.wr[i].hi;
            if (U.wr[i].fence > U.wr[m - 1].fence) U.wr[m - 1].fence = U.wr[i].fence;
        } else {
            U.wr[m++] = U.wr[i];
        }
    }
    U.nwr = m;
}
static int wr_hits(const Wrote *wr, int nwr, uint64_t lo, uint64_t hi) {   // pruned: disjoint, sorted
    int a = 0, b = nwr;
    while (a < b) {
        int k = (a + b) / 2;
        if (wr[k].hi <= lo) a = k + 1;
        else b = k;
    }
    return a < nwr && wr[a].lo < hi;
}

// ---- Copies taken on the submitting thread (vk_backend.c, the asynchronous replay with REKARINA_ASYNC_CAPTURE)
// The game's submit call takes a submission's uniform copies itself (vk_usnap_capture) while the replay thread may still
// record the submissions before it; the replay thread puts them in place when it starts that submission
// (vk_usnap_install). Two things then run beside each other: the capture reads the GPU writes in flight (U.wr), which
// the replay thread adds to as it records, so U.wr is shared under wr_lock; and the writes the replay thread records
// after a capture read U.wr would have left their ranges out of it, so every write also goes into a ring with a running
// number (wring, wseq), and the install drops the captured regions that the writes after its number touch, as the
// replay's own copy would have left them out (they read live memory, where the mirror holds the GPU's bytes).
#define WRING_N 65536u
static struct { uint64_t lo, hi; } wring[WRING_N];
static uint64_t wseq;
static PlatMutex wr_lock = PLAT_MUTEX_INIT;
int vk_replay_capture_early(void);   // vk_backend.c
static int wr_shared(void) {
    static int on = -1;
    if (on < 0) on = vk_replay_capture_early();
    return on;
}

// Records a GPU write of [addr, addr + n) for the snapshots of later submissions (U.fence: the submission recorded).
static void wr_add(uint64_t addr, uint64_t n) {
    int sh = wr_shared();
    if (sh) plat_mutex_lock(&wr_lock);
    if (U.nwr == U.cwr) U.wr = grow(U.wr, &U.cwr, sizeof *U.wr), rt_heap_note("usnap wr", U.wr, U.cwr * sizeof *U.wr);
    U.wr[U.nwr++] = (Wrote){addr, addr + n, U.fence};
    if (sh) {
        wring[wseq % WRING_N].lo = addr, wring[wseq % WRING_N].hi = addr + n;
        wseq++;
        plat_mutex_unlock(&wr_lock);
    }
}

// The GPU writes in flight, pruned and merged (wr_prune), for one merge pass; seq: the writes recorded up to that view.
// Shared, a copy in a buffer of the calling thread's, since the other thread prunes U.wr again after the lock.
static const Wrote *wr_view(int *n, uint64_t *seq) {
    if (!wr_shared()) {
        wr_prune();
        *n = U.nwr;
        if (seq) *seq = 0;
        return U.wr;
    }
    static _Thread_local Wrote *wv;
    static _Thread_local int cwv;
    plat_mutex_lock(&wr_lock);
    wr_prune();
    if (cwv < U.nwr) {
        int c = U.nwr < 1024 ? 1024 : U.nwr * 2;
        free(wv);
        if (!(wv = malloc(sizeof *wv * (size_t)c))) rt_fatal("vk_usnap: out of memory");
        cwv = c;
    }
    if (U.nwr) memcpy(wv, U.wr, sizeof *wv * (size_t)U.nwr);
    *n = U.nwr;
    if (seq) *seq = wseq;
    plat_mutex_unlock(&wr_lock);
    return wv;
}

static void take(uint64_t t0);
static int first_above(uint64_t a);

static void summary(void) {
    if (U.subs + U.off_subs < 3600) return;
    double s = U.subs ? (double)U.subs : 1.0;
    rt_log("vk_usnap: %llu submissions with a snapshot, %llu without; per submission %.0f ranges, %.1f KiB copied in "
           "%.3f ms, %.0f uniform bindings from the copy, %.1f dropped by GPU writes, %.1f left out (GPU writes in "
           "flight), %.1f refused (not an imported pool); %llu taken again after a wait for the CPU; %llu taken at the "
           "submit call, %.1f of their regions dropped for GPU writes recorded after it",
           (unsigned long long)U.subs, (unsigned long long)U.off_subs, U.regions / s, U.bytes / s / 1024.0,
           U.copy_ns / s / 1e6, U.hits / s, U.drops / s, U.inflight / s, U.refused / s, (unsigned long long)U.resnaps,
           (unsigned long long)U.captured, U.late_drops / (U.captured ? (double)U.captured : 1.0));
    U.subs = U.off_subs = U.regions = U.bytes = U.copy_ns = U.hits = U.drops = U.inflight = U.refused = U.resnaps = 0;
    U.captured = U.late_drops = 0;
}

void vk_usnap_begin(const uint64_t *handles, int n, uint64_t fence) {
    if (!U.mode) U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;   // stored +1: 0 is "not read yet"
    static int gw_read;   // DEBUG-USNAP-GPUW
    if (!gw_read) gw_read = 1, __atomic_store_n(&gw_mode, rt_knob("USNAP_GPUW", "0"), __ATOMIC_RELAXED);
    U.on = 0, U.fence = fence, U.gen++;
    summary();
    if (!RT_KNOB_ON(U.mode - 1)) {
        U.off_subs++;
        return;
    }
    uint64_t t0 = kern_now_ns();
    sched_update();   // DEBUG-USNAP-MASK
    U.ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0, &U.col, &U.ncol, &U.ccol);
    take(t0);
}

// A snapshot being made: its regions (merged, checked, sorted by lo) and the arena that holds their bytes.
typedef struct { Reg *reg; int nreg, creg, on; Arena *arena; uint64_t total, refused, inflight; } Snap;

// The collected ranges col (ncol of ccol) merged, checked against the GPU writes in flight wr (nwr) and copied into a
// new arena: s->on when it worked.
static void snap_make(Snap *s, Rng *col, int ncol, int ccol, const Wrote *wr, int nwr) {
    sort_col(col, ncol, ccol);
    // merge, keeping only what lies wholly in one imported pool and no GPU write in flight touches
    s->nreg = 0;
    uint64_t total = 0;
    for (int i = 0; i < ncol;) {
        uint64_t lo = col[i].lo, hi = col[i].hi;
        for (i++; i < ncol && col[i].lo <= hi; i++)
            if (col[i].hi > hi) hi = col[i].hi;
        VkMemSpan sp;
        if (!vk_mem_resolve(lo, hi - lo, &sp) || sp.alloc || !sp.pool || sp.avail < hi - lo ||
            (sp.cls != VK_MCLS_HOST_CACHED && sp.cls != VK_MCLS_HOST_UNC)) {
            s->refused++;
            continue;
        }
        if (wr_hits(wr, nwr, lo, hi)) {
            s->inflight++;
            continue;
        }
        if (gw_mode && gw_hit(lo, hi)) {   // DEBUG-USNAP-GPUW
            static uint64_t seen[256];
            static int nseen;
            int k = 0;
            while (k < nseen && seen[k] != lo) k++;
            if (k == nseen && nseen < 256) {
                seen[nseen++] = lo;
                rt_log("USNAPGW: snapshot region %#llx..%#llx overlaps pages the GPU wrote%s", (unsigned long long)lo,
                       (unsigned long long)hi, gw_mode == 1 ? ": left out" : "");
            }
            if (gw_mode == 1) continue;
        }
        if (s->nreg == s->creg) s->reg = grow(s->reg, &s->creg, sizeof *s->reg), rt_heap_note("usnap reg", s->reg, s->creg * sizeof *s->reg);
        s->reg[s->nreg++] = (Reg){lo, hi, total, 0};
        total += (hi - lo + ALIGN - 1) & ~(uint64_t)(ALIGN - 1);
    }
    if (!s->nreg) return;
    if (!(s->arena = arena_get(total))) return;
    uint8_t *dst = s->arena->map;
    // a host copy too where the replay reads the copies on the CPU: DLSS's camera, and the asynchronous replay's
    // storage pointers (vk_exec_draw.c ubo_ptr), each draw's an uncached read across the bus otherwise
    if (vk_dlaa_available() || vk_replay_async()) {
        if (!s->arena->cpu && !(s->arena->cpu = malloc(s->arena->size))) rt_fatal("vk_usnap: out of memory");
        dst = s->arena->cpu;
    }
    for (int i = 0; i < s->nreg; i++)
        memcpy(dst + s->reg[i].off, (const void *)(uintptr_t)s->reg[i].lo, s->reg[i].hi - s->reg[i].lo);
    if (dst != s->arena->map) memcpy(s->arena->map, dst, total);   // one sequential write into the device copy
    vmaFlushAllocation(vk_ctx()->vma, s->arena->alloc, 0, total);   // a no-op on coherent memory
    s->total = total, s->on = 1;
}

// The collected ranges merged, checked and copied into a new arena (U.on when it worked).
static void take(uint64_t t0) {
    int nwr;
    const Wrote *wr = wr_view(&nwr, NULL);
    Snap s = {.reg = U.reg, .creg = U.creg};
    snap_make(&s, U.col, U.ncol, U.ccol, wr, nwr);
    U.reg = s.reg, U.creg = s.creg, U.nreg = s.nreg;
    U.refused += s.refused, U.inflight += s.inflight;
    if (!s.on) return;
    U.arena = s.arena, U.on = 1;
    U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += s.total, U.copy_ns += kern_now_ns() - t0;
}

// The submitting thread's copy of a submission's uniform ranges (top of "Copies taken on the submitting thread"); the
// replay thread hands it to vk_usnap_install at the submission's start, or to vk_usnap_capture_free.
typedef struct UsnapCap { Snap s; uint64_t seq, ns; int off; } UsnapCap;

void *vk_usnap_capture(const uint64_t *handles, int n) {
    UsnapCap *c = calloc(1, sizeof *c);
    if (!c) rt_fatal("vk_usnap: out of memory");
    static int mode = -1;
    if (mode < 0) mode = rt_knob("UBO_SNAPSHOT", "1");
    if (mode != 1) {   // off (or the A/B mode, which alternates on the replay thread): bindings read live memory
        c->off = 1;
        return c;
    }
    uint64_t t0 = kern_now_ns();
    static _Thread_local Rng *col;
    static _Thread_local int ccol;
    int ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0, &col, &ncol, &ccol);
    int nwr;
    const Wrote *wr = wr_view(&nwr, &c->seq);
    snap_make(&c->s, col, ncol, ccol, wr, nwr);
    c->ns = kern_now_ns() - t0;
    return c;
}

// The replay thread, where vk_exec_record would take the copies (vk_usnap_begin): the capture becomes this submission's
// snapshot, less the regions that GPU writes recorded since the capture touch.
void vk_usnap_install(void *cap, uint64_t fence) {
    UsnapCap *c = cap;
    if (!U.mode) U.mode = rt_knob("UBO_SNAPSHOT", "1") + 1;
    U.on = 0, U.fence = fence, U.gen++;
    summary();
    U.refused += c->s.refused, U.inflight += c->s.inflight;
    if (!c->s.on) {
        if (c->off) U.off_subs++;
        if (c->s.arena) vk_completion_add(fence, arena_done, c->s.arena);
        free(c->s.reg), free(c);
        return;
    }
    if (U.creg < c->s.nreg) {   // U's own array, as take() keeps it
        while (U.creg < c->s.nreg) U.reg = grow(U.reg, &U.creg, sizeof *U.reg);
        rt_heap_note("usnap reg", U.reg, U.creg * sizeof *U.reg);
    }
    memcpy(U.reg, c->s.reg, sizeof *U.reg * (size_t)c->s.nreg);
    U.nreg = c->s.nreg;
    free(c->s.reg);
    U.arena = c->s.arena, U.on = 1;
    uint64_t late = 0;
    plat_mutex_lock(&wr_lock);
    if (wseq - c->seq > WRING_N) {   // more writes than the ring keeps: every region reads live memory
        for (int i = 0; i < U.nreg; i++) U.reg[i].dropped |= 1;
        late = (uint64_t)U.nreg;
    } else {
        for (uint64_t q = c->seq; q < wseq; q++) {
            uint64_t lo = wring[q % WRING_N].lo, hi = wring[q % WRING_N].hi;
            for (int i = first_above(lo); i < U.nreg && U.reg[i].lo < hi; i++)
                if (!(U.reg[i].dropped & 1)) U.reg[i].dropped |= 1, late++;
        }
    }
    plat_mutex_unlock(&wr_lock);
    U.drops += late, U.late_drops += late;
    U.subs++, U.captured++, U.regions += (uint64_t)U.nreg, U.bytes += c->s.total, U.copy_ns += c->ns;
    free(c);
}

// A capture no recording took (its submission recorded nothing): the arena goes back once fence is done.
void vk_usnap_capture_free(void *cap, uint64_t fence) {
    UsnapCap *c = cap;
    if (!c) return;
    if (c->s.arena) vk_completion_add(fence, arena_done, c->s.arena);
    free(c->s.reg), free(c);
}

// A wait in the command stream for the CPU (OP_WAIT_EVENT) has been satisfied: the commands after it read the uniform
// blocks as the CPU left them by then, as the console's GPU, which stopped there, reads them. The ranges bound from
// `from` to the end of its recording and in the recordings `rest` are copied again into a new arena; the draws
// recorded before keep the old one, which goes back at the fence with it.
void vk_usnap_resnap(const void *from, const uint64_t *rest, int nrest) {
    if (!U.on) return;   // no snapshot in this submission: its bindings read memory as it is
    uint64_t t0 = kern_now_ns();
    if (U.arena) U.arena->next = U.retired, U.retired = U.arena, U.arena = NULL;
    U.on = 0, U.gen++;
    U.ncol = 0;
    collect(from, 0, &U.col, &U.ncol, &U.ccol);
    for (int i = 0; i < nrest; i++)
        if (rest[i]) collect(nvn_op_first(rest[i]), 0, &U.col, &U.ncol, &U.ccol);
    U.resnaps++;
    take(t0);
}

// A submission held at a wait for another queue (vk_exec.c "Queues interleaved") reads the uniform blocks as of its own
// submit, as the rest of it would have: its snapshot is taken out of U here and goes in and out of U around each stretch
// of the rest (the game rewrites these blocks for the next frame meanwhile; read live, the culling of a held compute
// queue used the next frame's block, and every second frame's mesh lists were wrong). A GPU write of the rest also drops
// the copies of the submission it is recorded in (U.other).
typedef struct UsnapHeld { Arena *arena; Reg *reg; int nreg, creg, on; } UsnapHeld;
static UsnapHeld *U_other;

void *vk_usnap_hold(void) {
    UsnapHeld *h = calloc(1, sizeof *h);
    if (!h) rt_fatal("vk_usnap: out of memory");
    h->arena = U.arena, h->on = U.on, h->nreg = U.nreg, h->creg = U.nreg;
    if (U.on && U.nreg) {
        if (!(h->reg = malloc(sizeof *h->reg * (size_t)U.nreg))) rt_fatal("vk_usnap: out of memory");
        memcpy(h->reg, U.reg, sizeof *h->reg * (size_t)U.nreg);
    }
    U.arena = NULL, U.on = 0, U.gen++;   // the parts recorded so far keep it: it goes back at the rest's last fence
    return h;
}

// The exchange is made under vk_par_lock: vk_exec.c held_resume does not wait for the chunks of a draw stretch, and a
// chunk drops regions of U under that lock (vk_usnap_drop, for a binding its draw writes). Without it a drop could pair
// one snapshot's region array with the other's count and the enter's U_other, and write past the end of the held copy
// (malloc'd to its exact count in vk_usnap_hold): a broken heap.
extern PlatMutex vk_par_lock;   // vk_exec.c
static int held_lock(void) {   // REKARINA_USNAP_HELD_LOCK=0: no lock and an immediate free, as before (a test switch)
    static int on = -1;
    if (on < 0) on = rt_knob("USNAP_HELD_LOCK", "1") != 0;
    return on;
}
static void held_exchange(UsnapHeld *h, UsnapHeld *other) {
    int lk = held_lock();
    if (lk) plat_mutex_lock(&vk_par_lock);
    Arena *a = U.arena; Reg *r = U.reg; int n = U.nreg, c = U.creg, on = U.on;
    U.arena = h->arena, U.reg = h->reg, U.nreg = h->nreg, U.creg = h->creg, U.on = h->on;
    h->arena = a, h->reg = r, h->nreg = n, h->creg = c, h->on = on;
    U.gen++;
    U_other = other;
    if (lk) plat_mutex_unlock(&vk_par_lock);
}
void vk_usnap_held_enter(void *held) { held_exchange(held, held); }   // now U is the held one's, held the running one's
void vk_usnap_held_leave(void *held) { held_exchange(held, NULL); }

void vk_usnap_held_done(void *held, uint64_t fence) {
    UsnapHeld *h = held;
    if (h->arena) vk_completion_add(fence, arena_done, h->arena);
    // the chunks of the rest's last stretch may still read these regions through their view (vk_usnap_par_view): freed
    // once the GPU is past the submission being recorded, after every chunk of it
    if (held_lock()) vk_defer_free(h->reg), vk_defer_free(h);
    else free(h->reg), free(h);
}

void vk_usnap_end(uint64_t fence) {
    if (U.arena) vk_completion_add(fence, arena_done, U.arena), U.arena = NULL;
    for (Arena *a = U.retired, *next; a; a = next) next = a->next, vk_completion_add(fence, arena_done, a);
    U.retired = NULL;
    U.on = 0, U.gen++;
}

// First region whose end is above a.
static int first_above(uint64_t a) {
    int lo = 0, hi = U.nreg;
    while (lo < hi) {
        int m = (lo + hi) / 2;
        if (U.reg[m].hi <= a) lo = m + 1;
        else hi = m;
    }
    return lo;
}

// The snapshot of the submission whose draw stretches are recorded in chunks (vk_exec.c), as the chunk threads read
// it: taken by the replay thread before the chunks go out (vk_usnap_par_view) and left alone until they are waited for.
// U itself changes places with a held rest's snapshot while a chunk may still be recorded (vk_usnap_held_enter); the
// arena and the regions the view names stay the running submission's. A region dropped meanwhile is seen dropped.
static struct { Arena *arena; Reg *reg; int nreg, on; uint64_t gen; } PV;
void vk_usnap_par_view(void) {
    if (PV.arena == U.arena && PV.reg == U.reg && PV.nreg == U.nreg && PV.on == U.on) return;
    PV.arena = U.arena, PV.reg = U.reg, PV.nreg = U.nreg, PV.on = U.on, PV.gen++;
}

// The update serial a chunk's lookups count drops up to (vk_usnap_view_limit): set from its stretch's handout, so the
// inline uniform updates the replay thread records meanwhile (it no longer waits for the chunks at one) do not take
// the copy from draws that come before them.
static _Thread_local uint32_t view_useq = UINT32_MAX;
uint32_t vk_usnap_update_serial(void) { return U.useq; }
void vk_usnap_view_limit(uint32_t useq) { view_useq = useq; }

static int find_view(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *out) {
    if (!PV.on || !n) return 0;
    static _Thread_local struct { uint64_t addr, gen; int i; } vc[256];
    typeof(vc[0]) *c = &vc[(addr >> 8 ^ addr >> 16) & 255];
    int i;
    if (c->addr == addr && c->gen == PV.gen) i = c->i;
    else {
        int lo = 0, hi = PV.nreg;
        while (lo < hi) {
            int m = (lo + hi) / 2;
            if (PV.reg[m].hi <= addr) lo = m + 1;
            else hi = m;
        }
        i = lo, c->addr = addr, c->gen = PV.gen, c->i = i;
    }
    if (i >= PV.nreg) return 0;
    const Reg *r = &PV.reg[i];
    int dropped = __atomic_load_n(&r->dropped, __ATOMIC_ACQUIRE);
    if ((dropped & 1) || ((dropped & 2) && r->useq <= view_useq) || addr < r->lo || addr + n > r->hi) return 0;
    uint64_t off = r->off + (addr - r->lo);
    if (off % align) return 0;
    *out = (VkDescriptorBufferInfo){PV.arena->buf, off, n};
    return 1;
}

int vk_usnap_find(uint64_t addr, uint64_t n, uint64_t align, VkDescriptorBufferInfo *out) {
    extern _Thread_local int vk_par_worker;   // vk_exec.c: this thread records a chunk of a draw stretch
    if (vk_par_worker) return find_view(addr, n, align, out);
    if (!U.on || !n) return 0;
    // The scene's blocks are bound by draw after draw: the region found for an address is kept while the snapshot
    // stands (U.gen moves with every new snapshot and every dropped region), which spares the search of ~900 regions.
    static _Thread_local struct { uint64_t addr, gen; int i; } fc[256];   // each replaying thread its own
    typeof(fc[0]) *c = &fc[(addr >> 8 ^ addr >> 16) & 255];
    int i;
    if (c->addr == addr && c->gen == U.gen) i = c->i;
    else i = first_above(addr), c->addr = addr, c->gen = U.gen, c->i = i;
    if (i >= U.nreg) return 0;
    const Reg *r = &U.reg[i];
    if (r->dropped || addr < r->lo || addr + n > r->hi) return 0;
    uint64_t off = r->off + (addr - r->lo);
    if (off % align) return 0;
    *out = (VkDescriptorBufferInfo){U.arena->buf, off, n};
    U.hits++;
    return 1;
}

void vk_usnap_drop(uint64_t addr, uint64_t n) {
    vk_usnap_gpuw(addr, n);   // DEBUG-USNAP-GPUW
    if (!U.mode || !n) return;
    wr_add(addr, n);
    if (U_other && U_other->on)   // a held rest writes: the running submission's copies of the range go too
        for (int i = 0; i < U_other->nreg; i++)
            if (U_other->reg[i].lo < addr + n && addr < U_other->reg[i].hi && !(U_other->reg[i].dropped & 1))
                __atomic_store_n(&U_other->reg[i].dropped, U_other->reg[i].dropped | 1, __ATOMIC_RELEASE), U.drops++, U.gen++;
    if (!U.on) return;
    for (int i = first_above(addr); i < U.nreg && U.reg[i].lo < addr + n; i++)
        if (!(U.reg[i].dropped & 1)) __atomic_store_n(&U.reg[i].dropped, U.reg[i].dropped | 1, __ATOMIC_RELEASE), U.drops++, U.gen++;
}

// An inline uniform update (vk_exec_draw.c op_update_ub) as vk_usnap_drop, except that the running submission's
// regions are marked with the update's serial: chunks of stretches handed out before it keep reading the copy, as the
// draws before the update do in the replay's order. A held rest's regions go as by a GPU write.
void vk_usnap_drop_update(uint64_t addr, uint64_t n) {
    if (!U.mode || !n || !U.on) {
        vk_usnap_drop(addr, n);
        return;
    }
    if (U_other && U_other->on) {
        int on = U.on;
        U.on = 0;   // the held rest's regions and the write record, through the plain path
        vk_usnap_drop(addr, n);
        U.on = on;
    } else {
        vk_usnap_gpuw(addr, n);
        wr_add(addr, n);
    }
    uint32_t s = ++U.useq;
    for (int i = first_above(addr); i < U.nreg && U.reg[i].lo < addr + n; i++)
        if (!U.reg[i].dropped) {
            U.reg[i].useq = s;
            __atomic_store_n(&U.reg[i].dropped, 2, __ATOMIC_RELEASE);
            U.drops++, U.gen++;
        }
}

uint64_t vk_usnap_gen(void) { return U.gen; }

// the host copy where there is one (DLSS), else the device copy
static uint8_t *host_copy(void) { return U.arena->cpu ? U.arena->cpu : U.arena->map; }

const uint8_t *vk_usnap_map(void) { return U.arena ? host_copy() : NULL; }

// A deferred wait for the CPU's signal is met (vk_exec_xfer.c vk_exec_wait_resolve): the arena of the commands after the
// wait, taken before the signal, takes the CPU's bytes again before the part that reads it goes to the GPU.
void vk_usnap_refresh(void) {
    if (!U.on || !U.arena || !U.nreg) return;
    uint64_t t0 = kern_now_ns(), total = 0;
    uint8_t *dst = host_copy();
    for (int i = 0; i < U.nreg; i++) {
        memcpy(dst + U.reg[i].off, (const void *)(uintptr_t)U.reg[i].lo, U.reg[i].hi - U.reg[i].lo);
        if (U.reg[i].off + (U.reg[i].hi - U.reg[i].lo) > total) total = U.reg[i].off + (U.reg[i].hi - U.reg[i].lo);
    }
    if (dst != U.arena->map) memcpy(U.arena->map, dst, total);
    vmaFlushAllocation(vk_ctx()->vma, U.arena->alloc, 0, total);
    U.copy_ns += kern_now_ns() - t0;
}

// Replaces bytes of this submission's copy of a guest range, in the host copy and in the one the GPU reads (vk_dlaa.c
// vk_dlaa_pjitter). 0 when the range has no copy.
int vk_usnap_poke(uint64_t addr, const void *p, uint64_t n) {
    VkDescriptorBufferInfo bi;
    if (!vk_usnap_find(addr, n, 1, &bi)) return 0;
    memcpy(host_copy() + bi.offset, p, n);
    if (U.arena->cpu) memcpy(U.arena->map + bi.offset, p, n);
    vmaFlushAllocation(vk_ctx()->vma, U.arena->alloc, bi.offset, n);
    return 1;
}

// The arena vk_usnap_find's offsets point into on this thread: a chunk thread's lookups go through its view
// (find_view), whose arena stays the running submission's while U changes places with a held rest's snapshot
// (vk_usnap_held_enter); the replay thread's go through U.
static Arena *found_arena(void) {
    extern _Thread_local int vk_par_worker;   // vk_exec.c
    return vk_par_worker ? PV.arena : U.arena;
}

const uint8_t *vk_usnap_bytes(uint64_t addr, uint64_t n) {
    VkDescriptorBufferInfo bi;
    if (!vk_usnap_find(addr, n, 1, &bi)) return NULL;
    Arena *a = found_arena();
    return (a->cpu ? a->cpu : a->map) + bi.offset;
}

// The copy of [addr, addr+n) into out; 0 when the range has no copy. Without a host copy (no DLAA: take() writes the
// device copy alone) the bytes are in device memory through the BAR, write-combined, where every plain load is an
// uncached read across the bus: the shadow mask filter's camera (44 floats, vk_maskfilter.c camera) took 1.7 % of the
// render thread's samples that way in the field (2026-12-01, REKARINA_PROFILE_RENDER). Streaming loads read whole
// 64-byte lines; a line that holds a byte of the range lies in that byte's page, which is mapped.
int vk_usnap_read(uint64_t addr, void *out, uint64_t n) {
    VkDescriptorBufferInfo bi;
    if (!vk_usnap_find(addr, n, 1, &bi)) return 0;
    Arena *ar = found_arena();
    const uint8_t *src = (ar->cpu ? ar->cpu : ar->map) + bi.offset;
    if (ar->cpu || !n) {
        memcpy(out, src, n);
        return 1;
    }
    _mm_mfence();   // the device copy's writes (take) leave the write-combining buffers first
    uintptr_t s = (uintptr_t)src, a = s & ~(uintptr_t)63, e = s + n;
    uint8_t *o = out;
    for (; a < e; a += 64) {
        __m128i line[4];
        for (int k = 0; k < 4; k++) line[k] = _mm_stream_load_si128((__m128i *)(a + 16 * (uintptr_t)k));
        uintptr_t lo = a < s ? s - a : 0, hi = a + 64 > e ? e - a : 64;
        memcpy(o, (const uint8_t *)line + lo, hi - lo);
        o += hi - lo;
    }
    return 1;
}

// The arenas back on the free list (vk_exec_draw_shutdown: the device is idle, every completion ran).
void vk_usnap_shutdown(void) {
    plat_mutex_lock(&free_lock);
    for (Arena *a = free_arenas, *next; a; a = next) next = a->next, vmaDestroyBuffer(vk_ctx()->vma, a->buf, a->alloc), free(a->cpu), free(a);
    free_arenas = NULL;
    plat_mutex_unlock(&free_lock);
}
