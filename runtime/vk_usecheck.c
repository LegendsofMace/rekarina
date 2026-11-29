// DEBUG-USECHECK (REKARINA_USE_CHECK=1): which recorded command still names an image when the image is destroyed.
// See vk_usecheck.h. A player's 4 GB RTX 3050 lost the device on a GPU write into memory that a destroyed image had
// given back 291 ms before (1.2.10, the village, 2026-11-23), and the checks before this one (REKARINA_LIVE_CHECK,
// REKARINA_REC_CHECK, REKARINA_IMGWATCH) each look at some of the paths that hand an image to a command: the draws'
// bindings, the render targets, the pool's slots, the part of a submission being recorded. This one sits below all of
// them, where every command of the runtime is recorded (vk_rec.c's wrappers of the vkCmd* calls and the descriptors
// of the draws) and where every image goes (vkDestroyImage, vmaDestroyImage). Not seen: the commands NGX and the
// FidelityFX library record themselves (their inputs and outputs are noted where they are handed over, vk_dlaa.c and
// vk_fg.cpp) and the texture pool's descriptor set (sampled reads; vk_texpool.c hands dead slots the stand-in).
// - a command that names an image notes it with its command buffer and that buffer's submission count (the next
//   submission of the buffer is the one that runs the command), the three newest command buffers per image;
// - every submission is numbered per queue and its signals noted (timeline values, a fence): a submission is complete
//   when a signal of it or of any later one on its queue is (a queue's signal covers the commands submitted before it);
// - at an image's destruction each noted use is checked: its command buffer not submitted since the use, or submitted
//   and not complete, is a HAZARD, logged with the image's label (vk_device.c vk_addr_label), the command, the code
//   that recorded it and the code that destroyed the image, and the deferral that let it go (vk_memory.c defer) with
//   its stamp;
// - a command that names an image destroyed already (a stale handle) is logged as well (STALE), and one the replay
//   records into a later submission than the stamp the image was handed to the deferral with (LATE: the grace of
//   vk_memory.c collect_locked may hide it, or not).
// The first use (2026-11-24, lane O13): 4 GB emulation tours with real driver refusals (a VRAM hog), the first report's
// route and the second's, with and without the grace: over 200,000 images destroyed, 0 hazards; the self-test
// (REKARINA_USE_CHECK=2) reports its own unfinished clear. Every command of a recording takes a lock here: a test mode.
// Code addresses are logged as offsets from vk_defer_image, which the exe's map (rekarina.map) turns into functions
// (the map's address of vk_defer_image plus the offset, looked up among the map's symbols).
#define VK_UC_IMPL
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "platform/platform.h"

uint64_t vk_exec_recording_fence(void);   // vk_exec.c: the submission this thread records, else 0

int vk_uc_on_;
static VkDevice uc_dev;
static PlatMutex uc_lock = PLAT_MUTEX_INIT;
static int uc_lost;   // the device is lost: nothing is checked any more

static const char *const op_name[UC_OPS] = {
    "a copy's source", "a copy's destination", "a blit's source", "a blit's destination", "a resolve's source",
    "a resolve's destination", "an upload's destination", "a read-back's source", "a clear", "a barrier",
    "a colour target", "a depth or stencil target", "a resolve target", "a sampled descriptor", "a storage descriptor"};

static inline uint32_t hsh(uint64_t k, int bits) { return (uint32_t)((k * 0x9E3779B97F4A7C15ull) >> (64 - bits)); }
static inline int64_t off_of(const void *site) { return (const char *)site - (const char *)(uintptr_t)vk_defer_image; }
static inline uint64_t frame_now(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

// ---- open-addressing tables keyed by a handle (0 empty, 1 a removed entry), grown by rehashing; uc_lock held

typedef struct { uint64_t cb; const void *site; uint64_t ns, frame; uint32_t gen; uint16_t op, tid; } Use;
#define NUSE 3
typedef struct { uint64_t k; Use u[NUSE]; } UEnt;           // an image's newest uses, newest first
typedef struct { uint64_t k, image; } VEnt;                 // a view and its image
typedef struct { uint64_t k, ord; uint32_t nsub, qi; } CEnt; // a command buffer: its submissions so far, the last one's
typedef struct { uint64_t k, ord; uint32_t qi; } FEnt;       // a fence: the submission it was last handed with

#define TABLE(T, name)                                                                                                  \
    static T *name##_e;                                                                                                 \
    static uint32_t name##_bits, name##_used, name##_dead;                                                              \
    static T *name##_find(uint64_t k) {                                                                                 \
        if (!name##_e) return NULL;                                                                                     \
        uint32_t m = (1u << name##_bits) - 1;                                                                           \
        for (uint32_t i = hsh(k, name##_bits), n = 0; n <= m; i = (i + 1) & m, n++) {                                  \
            if (name##_e[i].k == k) return &name##_e[i];                                                                \
            if (!name##_e[i].k) return NULL;                                                                            \
        }                                                                                                               \
        return NULL;                                                                                                    \
    }                                                                                                                   \
    static void name##_grow(void);                                                                                      \
    static T *name##_add(uint64_t k) {   /* the entry for k, new ones zeroed */                                          \
        T *f = name##_find(k);                                                                                          \
        if (f) return f;                                                                                                \
        if (!name##_e || (name##_used + name##_dead + 1) * 10 > (7u << name##_bits)) name##_grow();                     \
        if (!name##_e) return NULL;                                                                                     \
        uint32_t m = (1u << name##_bits) - 1;                                                                           \
        for (uint32_t i = hsh(k, name##_bits);; i = (i + 1) & m)                                                        \
            if (name##_e[i].k <= 1) {                                                                                   \
                if (name##_e[i].k == 1) name##_dead--;                                                                  \
                memset(&name##_e[i], 0, sizeof name##_e[i]);                                                            \
                name##_e[i].k = k, name##_used++;                                                                       \
                return &name##_e[i];                                                                                    \
            }                                                                                                           \
    }                                                                                                                   \
    static __attribute__((unused)) void name##_del(uint64_t k) {                                                        \
        T *f = name##_find(k);                                                                                          \
        if (f) f->k = 1, name##_used--, name##_dead++;                                                                  \
    }                                                                                                                   \
    static void name##_grow(void) {                                                                                     \
        uint32_t ob = name##_bits, bits = ob ? ob : 12;                                                                 \
        while ((name##_used + 1) * 10 > (5u << bits)) bits++;   /* live entries at most half the new table */           \
        T *old = name##_e, *e = calloc((size_t)1 << bits, sizeof *e);                                                    \
        if (!e) return;                                                                                                 \
        name##_e = e, name##_bits = bits, name##_used = 0, name##_dead = 0;                                             \
        for (uint32_t i = 0; old && i < (1u << ob); i++)                                                                \
            if (old[i].k > 1) *name##_add(old[i].k) = old[i];                                                           \
        free(old);                                                                                                      \
    }
TABLE(UEnt, ut)
TABLE(VEnt, vt)
TABLE(CEnt, ct)
TABLE(FEnt, ft)

// ---- queues: each submission (a batch) numbered, with what signals its completion
#define QMAX 8
#define QR 8192
typedef struct { uint64_t ord; VkSemaphore sem; uint64_t val; VkFence fence; } QEnt;
typedef struct { VkQueue q; uint64_t ord, done; QEnt *ring; } QSt;
static QSt qs[QMAX];
static int nq;
static VkSemaphore tsem[32];   // the timeline semaphores (uc_vkCreateSemaphore): only those have a counter to read
static int ntsem;

static int queue_index(VkQueue q) {
    for (int i = 0; i < nq; i++)
        if (qs[i].q == q) return i;
    if (nq == QMAX || !(qs[nq].ring = calloc(QR, sizeof(QEnt)))) return -1;
    qs[nq].q = q;
    return nq++;
}

static int is_timeline(VkSemaphore s) {
    for (int i = 0; i < ntsem; i++)
        if (tsem[i] == s) return 1;
    return 0;
}

// 1 when the counter of s is at v or past it; sets uc_lost on a lost device's answer
static int sem_reached(VkSemaphore s, uint64_t v) {
    uint64_t now = 0;
    VkResult r = vkGetSemaphoreCounterValue(uc_dev, s, &now);
    if (r != VK_SUCCESS || now == UINT64_MAX) { uc_lost = 1; return 0; }
    return now >= v;
}

// Whether submission ord of queue qi is complete: a signal of it or of a later submission of the queue is.
static int ord_done(int qi, uint64_t ord) {
    QSt *s = &qs[qi];
    if (ord <= s->done) return 1;
    for (uint64_t o = s->ord; o >= ord && o + QR > s->ord && o > s->done; o--) {
        const QEnt *e = &s->ring[o % QR];
        if (e->ord != o) continue;
        int done = 0;
        if (e->sem) done = sem_reached(e->sem, e->val);
        else if (e->fence) {
            const FEnt *f = ft_find((uint64_t)(uintptr_t)e->fence);
            done = f && f->ord == o && vkGetFenceStatus(uc_dev, e->fence) == VK_SUCCESS;
        }
        if (uc_lost) return 1;
        if (done) {
            s->done = o;
            return 1;
        }
    }
    return 0;
}

// ---- the deferral's stamp, the destroyed handles and each image's making, direct-mapped (a later one takes the place)
#define DB 16
static struct { uint64_t image, tl, seq, ns, frame; const void *site; } *dfr;
static struct { uint64_t image, ns, frame; const void *site; } *grave;
static struct { uint64_t image, ns, frame; const void *site; uint32_t w, h, d, fmt, usage, layers; } *birth;

// ---- counts and the summary
static uint64_t n_notes, n_destroyed, n_checked, n_stale_uses, n_late, n_hz[3];
static uint64_t sum_ns;
static int n_logged, n_stale_logged, n_late_logged;
static uint64_t watch_texels;   // DEBUG-USEWATCH (watch_note)

void vk_uc_init(VkDevice d) {
    uc_dev = d;
    const char *e = cfg_env("REKARINA_USE_CHECK");
    if (!e || !*e || *e == '0') return;
    plat_mutex_lock(&uc_lock);
    ut_grow(), vt_grow(), ct_grow(), ft_grow();
    dfr = calloc((size_t)1 << DB, sizeof *dfr);
    grave = calloc((size_t)1 << DB, sizeof *grave);
    birth = calloc((size_t)1 << DB, sizeof *birth);
    int ok = ut_e && vt_e && ct_e && ft_e && dfr && grave && birth;
    plat_mutex_unlock(&uc_lock);
    if (!ok) return;
    const char *w = cfg_env("REKARINA_USE_WATCH_MP");
    if (w && atof(w) > 0) watch_texels = (uint64_t)(atof(w) * 1e6), rt_log("vk: use watch: images of %s megatexels and more", w);
    __atomic_store_n(&vk_uc_on_, *e == '2' ? 2 : 1, __ATOMIC_RELEASE);
    rt_log("vk: use check on (REKARINA_USE_CHECK): an image destroyed while a command that names it is still to run "
           "is reported (code addresses as offsets from vk_defer_image)%s", *e == '2' ? "; with its self-test" : "");
}

static Use *use_slot(UEnt *u, uint64_t cb) {   // the slot for cb, the newest first: an older one moves down
    int at = NUSE - 1;
    for (int i = 0; i < NUSE; i++)
        if (u->u[i].cb == cb) { at = i; break; }
    Use keep = u->u[at];
    memmove(&u->u[1], &u->u[0], sizeof u->u[0] * (size_t)at);
    u->u[0] = keep.cb == cb ? keep : (Use){0};
    return &u->u[0];
}

// DEBUG-USEWATCH: REKARINA_USE_WATCH_MP=<megatexels> (with the check on): the uses of every image of at least that many
// texels (width x height x layers), the first three of each kind of command per image, with the frame and the code
// that recorded it; to tell what a huge image of the game is for (a 12288x12288 depth image of 288 MiB, nearly the size
// of the game's render target heap, made at the start and again on the Market entry, 2026-11-24).
static struct { uint64_t image; uint32_t w, h, layers, fmt; uint8_t n[UC_OPS]; } watched[8];
static void watch_note(uint64_t image, int op, const void *site) {
    const typeof(*birth) *b = &birth[hsh(image, DB)];
    if (b->image != image || (uint64_t)b->w * b->h * (b->layers ? b->layers : 1) < watch_texels) return;
    int k = -1;
    for (int i = 0; i < 8 && k < 0; i++)
        if (watched[i].image == image) k = i;
    for (int i = 0; i < 8 && k < 0; i++)
        if (!watched[i].image) k = i, watched[i].image = image, watched[i].w = b->w, watched[i].h = b->h,
                               watched[i].layers = b->layers, watched[i].fmt = b->fmt;
    if (k < 0 || watched[k].n[op] >= 3) return;
    watched[k].n[op]++;
    rt_log("USE WATCH: image %#llx (%ux%u, %u layers, format %u, made at frame %llu) %s at vk_defer_image%+lld, frame %llu",
           (unsigned long long)image, b->w, b->h, b->layers, b->fmt, (unsigned long long)b->frame, op_name[op],
           (long long)off_of(site), (unsigned long long)frame_now());
}

static void note_locked(VkCommandBuffer cb, uint64_t image, int op, const void *site, uint64_t now) {
    n_notes++;
    if (watch_texels) watch_note(image, op, site);
    const typeof(*grave) *g = &grave[hsh(image, DB)];
    if (g->image == image) {   // a handle destroyed and not made again since: the command names freed memory
        n_stale_uses++;
        if (n_stale_logged < 200) {
            n_stale_logged++;
            rt_log("USE CHECK: STALE: %s at vk_defer_image%+lld (frame %llu) names image %#llx, DESTROYED %.1f ms "
                   "before (frame %llu) by vk_defer_image%+lld", op_name[op], (long long)off_of(site),
                   (unsigned long long)frame_now(), (unsigned long long)image, (now - g->ns) / 1e6,
                   (unsigned long long)g->frame, (long long)off_of(g->site));
        }
    } else {
        // Handed to the deferral and not destroyed yet: a command of the replay's recorded into a later submission
        // than the deferral's stamp is late (the grace may hide it, or not: it is the hazard before it happens).
        const typeof(*dfr) *d = &dfr[hsh(image, DB)];
        uint64_t rf = d->image == image ? vk_exec_recording_fence() : 0;
        if (rf > d->tl && d->tl) {
            n_late++;
            if (n_late_logged < 200) {
                n_late_logged++;
                rt_log("USE CHECK: LATE: %s at vk_defer_image%+lld (frame %llu) names image %#llx in submission %llu, "
                       "%llu after the stamp %llu it was handed to the deferral with %.1f ms before (frame %llu) by "
                       "vk_defer_image%+lld", op_name[op], (long long)off_of(site), (unsigned long long)frame_now(),
                       (unsigned long long)image, (unsigned long long)rf, (unsigned long long)(rf - d->tl),
                       (unsigned long long)d->tl, (now - d->ns) / 1e6, (unsigned long long)d->frame,
                       (long long)off_of(d->site));
            }
        }
    }
    CEnt *c = ct_add((uint64_t)(uintptr_t)cb);
    UEnt *u = ut_add(image);
    if (!c || !u) return;
    Use *s = use_slot(u, (uint64_t)(uintptr_t)cb);
    *s = (Use){(uint64_t)(uintptr_t)cb, site, now, frame_now(), c->nsub + 1, (uint16_t)op, (uint16_t)plat_thread_id()};
}

void vk_uc_note(VkCommandBuffer cb, uint64_t image, int op, const void *site) {
    if (!image || !cb) return;
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&uc_lock);
    note_locked(cb, image, op, site, now);
    plat_mutex_unlock(&uc_lock);
}

void vk_uc_note_view(VkCommandBuffer cb, uint64_t view, int op, const void *site) {
    if (!view || !cb) return;
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&uc_lock);
    const VEnt *v = vt_find(view);
    if (v && v->image) note_locked(cb, v->image, op, site, now);
    plat_mutex_unlock(&uc_lock);
}

void vk_uc_deferred(uint64_t image, uint64_t tl, uint64_t seq, const void *site) {
    if (!image) return;
    plat_mutex_lock(&uc_lock);
    dfr[hsh(image, DB)] = (typeof(*dfr)){image, tl, seq, plat_now_ns(), frame_now(), site};
    plat_mutex_unlock(&uc_lock);
}

static void summary(uint64_t now) {   // uc_lock held: every 30 s
    rt_log("USE CHECK: %llu commands named images, %llu images destroyed, %llu uses checked; hazards: %llu not submitted, "
           "%llu not complete, %llu in a command buffer never seen submitted; %llu commands named a destroyed image, %llu "
           "named one in a submission after its deferral's stamp",
           (unsigned long long)n_notes, (unsigned long long)n_destroyed, (unsigned long long)n_checked,
           (unsigned long long)n_hz[0], (unsigned long long)n_hz[1], (unsigned long long)n_hz[2],
           (unsigned long long)n_stale_uses, (unsigned long long)n_late);
    sum_ns = now;
}

// An image is destroyed now (site: the destroying call's caller): its noted uses are checked, then forgotten.
static void destroyed(uint64_t image, const void *site) {
    if (!image) return;
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&uc_lock);
    n_destroyed++;
    UEnt *u = ut_find(image);
    for (int i = 0; u && !uc_lost && i < NUSE; i++) {
        const Use *s = &u->u[i];
        if (!s->cb) continue;
        n_checked++;
        const CEnt *c = ct_find(s->cb);
        int kind = -1;   // 0 not submitted since the use, 1 submitted and not complete, 2 a command buffer never submitted
        if (!c || !c->nsub) kind = 2;
        else if (c->nsub < s->gen) kind = 0;
        else if (c->nsub == s->gen && !ord_done((int)c->qi, c->ord)) kind = 1;
        if (kind < 0 || uc_lost) continue;
        n_hz[kind]++;
        if (n_logged >= 400) continue;
        n_logged++;
        char label[256] = "no label";
        int vk_addr_label_get(uint64_t handle, char *out, size_t n);
        vk_addr_label_get(image, label, sizeof label);
        char where[160];
        if (kind == 0) snprintf(where, sizeof where, "its command buffer %#llx was not submitted since", (unsigned long long)s->cb);
        else if (kind == 1)
            snprintf(where, sizeof where, "its command buffer %#llx went in submission %llu of queue %u, which is not "
                     "complete (the queue is complete to %llu, %llu submitted)", (unsigned long long)s->cb,
                     (unsigned long long)c->ord, c->qi, (unsigned long long)qs[c->qi].done, (unsigned long long)qs[c->qi].ord);
        else snprintf(where, sizeof where, "its command buffer %#llx was never seen submitted", (unsigned long long)s->cb);
        const typeof(*dfr) *d = &dfr[hsh(image, DB)];
        char how[200] = "not through the deferral";
        if (d->image == image)
            snprintf(how, sizeof how, "handed to the deferral %.1f ms before (frame %llu) by vk_defer_image%+lld, stamp "
                     "value %llu, upload batch %llu", (now - d->ns) / 1e6, (unsigned long long)d->frame,
                     (long long)off_of(d->site), (unsigned long long)d->tl, (unsigned long long)d->seq);
        const typeof(*birth) *b = &birth[hsh(image, DB)];
        char made[160] = "made: not known";
        if (b->image == image)
            snprintf(made, sizeof made, "made %.1f ms before (frame %llu) by vk_defer_image%+lld, %ux%ux%u x%u format %u "
                     "usage %#x", (now - b->ns) / 1e6, (unsigned long long)b->frame, (long long)off_of(b->site), b->w, b->h,
                     b->d, b->layers, b->fmt, b->usage);
        rt_log("USE CHECK: HAZARD: image %#llx (%s) destroyed at frame %llu by vk_defer_image%+lld while %s recorded at "
               "vk_defer_image%+lld (frame %llu, %.1f ms before, thread %u) is still to run: %s; %s; %s",
               (unsigned long long)image, label, (unsigned long long)frame_now(), (long long)off_of(site), op_name[s->op],
               (long long)off_of(s->site), (unsigned long long)s->frame, (now - s->ns) / 1e6, (unsigned)s->tid, where, how,
               made);
    }
    ut_del(image);
    grave[hsh(image, DB)] = (typeof(*grave)){image, now, frame_now(), site};
    if (now - sum_ns > 30000000000ull) summary(now);
    plat_mutex_unlock(&uc_lock);
}

// A new image has this handle (made by site from ci): what an older one with it left is forgotten.
// REKARINA_USE_CHECK=2: the check checked on itself once, at the first submission recorded after frame 1200: a 16x16
// image is made, cleared in the command buffer being recorded and looked up as a destruction would look it up (a
// hazard: its command buffer is not submitted yet); at the next submission it is looked up again (a hazard while the
// GPU has not run that command buffer, else none) and then handed to the deferral as any image, whose destruction must
// then find nothing. Each step is logged as "USE CHECK: SELF-TEST".
static int probe(uint64_t image) {   // the kind a destruction now would report (-1 none); nothing is changed
    int worst = -1;
    plat_mutex_lock(&uc_lock);
    const UEnt *u = ut_find(image);
    for (int i = 0; u && i < NUSE; i++) {
        const Use *s = &u->u[i];
        if (!s->cb) continue;
        const CEnt *c = ct_find(s->cb);
        int kind = !c || !c->nsub ? 2 : c->nsub < s->gen ? 0 : c->nsub == s->gen && !ord_done((int)c->qi, c->ord) ? 1 : -1;
        if (kind >= 0 && (worst < 0 || kind < worst)) worst = kind;
    }
    plat_mutex_unlock(&uc_lock);
    return worst;
}

void vk_uc_selftest(VkCommandBuffer cb) {
    static int state;
    static VkImage img;
    static VmaAllocation al;
    static const char *const what[] = {"not submitted since", "submitted, not complete", "never seen submitted"};
    if (vk_uc_on_ < 2 || state > 1 || (!state && frame_now() < 1200)) return;
    VkCtx *c = vk_ctx();
    if (!c) return;
    if (!state) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R8_UNORM, .extent = {16, 16, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (uc_vmaCreateImage(c->vma, &ci, &ai, &img, &al, NULL) != VK_SUCCESS) { state = 2; return; }
        VkImageMemoryBarrier2 ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                    .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                    .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                    .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib};
        rc_vkCmdPipelineBarrier2(cb, &di);
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange rg = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        rc_vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &rg);
        int k = probe((uint64_t)(uintptr_t)img);
        rt_log("USE CHECK: SELF-TEST 1 (a clear recorded now, its command buffer not submitted): %s (%s)",
               k >= 0 ? what[k] : "nothing to run", k == 0 ? "as it must" : "WRONG");
        state = 1;
        return;
    }
    int k = probe((uint64_t)(uintptr_t)img);
    rt_log("USE CHECK: SELF-TEST 2 (the next submission's start): %s; the image goes to the deferral now, its destruction "
           "must report nothing", k >= 0 ? what[k] : "nothing to run (the GPU ran it)");
    vk_defer_image(img, al);
    state = 2;
}

static void born(uint64_t image, const VkImageCreateInfo *ci, const void *site) {
    uint64_t now = plat_now_ns();
    plat_mutex_lock(&uc_lock);
    ut_del(image);
    if (grave[hsh(image, DB)].image == image) grave[hsh(image, DB)].image = 0;
    if (dfr[hsh(image, DB)].image == image) dfr[hsh(image, DB)].image = 0;
    for (int i = 0; i < 8; i++)   // a handle made again: a new image to watch
        if (watched[i].image == image) memset(&watched[i], 0, sizeof watched[i]);
    birth[hsh(image, DB)] = (typeof(*birth)){image, now, frame_now(), site, ci->extent.width, ci->extent.height,
                                              ci->extent.depth, (uint32_t)ci->format, (uint32_t)ci->usage, ci->arrayLayers};
    plat_mutex_unlock(&uc_lock);
}

void vk_uc_adopt(uint64_t image) {
    if (!__builtin_expect(vk_uc_on_, 0) || !image) return;
    VkImageCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    born(image, &ci, __builtin_return_address(0));
}

// ---- the calls the macros of vk_usecheck.h route here

VkResult uc_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out) {
    VkResult r = vkCreateImage(d, ci, a, out);
    if (__builtin_expect(vk_uc_on_, 0) && r == VK_SUCCESS) born((uint64_t)(uintptr_t)*out, ci, __builtin_return_address(0));
    return r;
}

void uc_vkDestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
    if (__builtin_expect(vk_uc_on_, 0)) destroyed((uint64_t)(uintptr_t)img, __builtin_return_address(0));
    vkDestroyImage(d, img, a);
}

VkResult uc_vmaCreateImage(VmaAllocator vma, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *aci, VkImage *out,
                           VmaAllocation *alloc, VmaAllocationInfo *info) {
    VkResult r = vmaCreateImage(vma, ci, aci, out, alloc, info);
    if (__builtin_expect(vk_uc_on_, 0) && r == VK_SUCCESS) born((uint64_t)(uintptr_t)*out, ci, __builtin_return_address(0));
    return r;
}

void uc_vmaDestroyImage(VmaAllocator vma, VkImage img, VmaAllocation alloc) {
    if (__builtin_expect(vk_uc_on_, 0)) destroyed((uint64_t)(uintptr_t)img, __builtin_return_address(0));
    vmaDestroyImage(vma, img, alloc);
}

VkResult uc_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out) {
    VkResult r = vkCreateImageView(d, ci, a, out);
    if (__builtin_expect(vk_uc_on_, 0) && r == VK_SUCCESS) {
        plat_mutex_lock(&uc_lock);
        VEnt *v = vt_add((uint64_t)(uintptr_t)*out);
        if (v) v->image = (uint64_t)(uintptr_t)ci->image;
        plat_mutex_unlock(&uc_lock);
    }
    return r;
}

void uc_vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    if (__builtin_expect(vk_uc_on_, 0) && v) {
        plat_mutex_lock(&uc_lock);
        vt_del((uint64_t)(uintptr_t)v);
        plat_mutex_unlock(&uc_lock);
    }
    vkDestroyImageView(d, v, a);
}

// One batch handed to queue q: its command buffers get its number; sem/val: its first timeline signal (none: 0);
// fence: the call's fence, given with the last batch.
static void batch_locked(int qi, uint32_t ncb, const VkCommandBuffer *cbs, const VkCommandBufferSubmitInfo *cbi,
                         VkSemaphore sem, uint64_t val, VkFence fence) {
    QSt *s = &qs[qi];
    uint64_t ord = ++s->ord;
    s->ring[ord % QR] = (QEnt){ord, sem, val, fence};
    for (uint32_t i = 0; i < ncb; i++) {
        VkCommandBuffer cb = cbs ? cbs[i] : cbi[i].commandBuffer;
        CEnt *c = ct_add((uint64_t)(uintptr_t)cb);
        if (c) c->nsub++, c->ord = ord, c->qi = (uint32_t)qi;
    }
    if (fence) {
        FEnt *f = ft_add((uint64_t)(uintptr_t)fence);
        if (f) f->ord = ord, f->qi = (uint32_t)qi;
    }
}

VkResult uc_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f) {
    if (!__builtin_expect(vk_uc_on_, 0)) return vkQueueSubmit(q, n, si, f);
    plat_mutex_lock(&uc_lock);   // held over the call: the numbers follow the queue's order
    VkResult r = vkQueueSubmit(q, n, si, f);
    int qi = r == VK_SUCCESS ? queue_index(q) : -1;
    for (uint32_t k = 0; qi >= 0 && k < n; k++) {
        VkSemaphore sem = VK_NULL_HANDLE;
        uint64_t val = 0;
        const VkTimelineSemaphoreSubmitInfo *ts = NULL;
        for (const VkBaseInStructure *p = si[k].pNext; p; p = p->pNext)
            if (p->sType == VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO) ts = (const void *)p;
        for (uint32_t j = 0; ts && j < si[k].signalSemaphoreCount && j < ts->signalSemaphoreValueCount && !sem; j++)
            if (is_timeline(si[k].pSignalSemaphores[j])) sem = si[k].pSignalSemaphores[j], val = ts->pSignalSemaphoreValues[j];
        batch_locked(qi, si[k].commandBufferCount, si[k].pCommandBuffers, NULL, sem, val, k + 1 == n ? f : VK_NULL_HANDLE);
    }
    if (qi >= 0 && !n && f) batch_locked(qi, 0, NULL, NULL, VK_NULL_HANDLE, 0, f);
    plat_mutex_unlock(&uc_lock);
    return r;
}

VkResult uc_vkQueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f) {
    if (!__builtin_expect(vk_uc_on_, 0)) return vkQueueSubmit2(q, n, si, f);
    plat_mutex_lock(&uc_lock);
    VkResult r = vkQueueSubmit2(q, n, si, f);
    int qi = r == VK_SUCCESS ? queue_index(q) : -1;
    for (uint32_t k = 0; qi >= 0 && k < n; k++) {
        VkSemaphore sem = VK_NULL_HANDLE;
        uint64_t val = 0;
        for (uint32_t j = 0; j < si[k].signalSemaphoreInfoCount && !sem; j++)
            if (is_timeline(si[k].pSignalSemaphoreInfos[j].semaphore))
                sem = si[k].pSignalSemaphoreInfos[j].semaphore, val = si[k].pSignalSemaphoreInfos[j].value;
        batch_locked(qi, si[k].commandBufferInfoCount, NULL, si[k].pCommandBufferInfos, sem, val, k + 1 == n ? f : VK_NULL_HANDLE);
    }
    if (qi >= 0 && !n && f) batch_locked(qi, 0, NULL, NULL, VK_NULL_HANDLE, 0, f);
    plat_mutex_unlock(&uc_lock);
    return r;
}

VkResult uc_vkCreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *out) {
    VkResult r = vkCreateSemaphore(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    for (const VkBaseInStructure *p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO &&
            ((const VkSemaphoreTypeCreateInfo *)p)->semaphoreType == VK_SEMAPHORE_TYPE_TIMELINE) {
            plat_mutex_lock(&uc_lock);
            if (ntsem < (int)(sizeof tsem / sizeof tsem[0])) tsem[ntsem++] = *out;
            plat_mutex_unlock(&uc_lock);
        }
    return r;
}
