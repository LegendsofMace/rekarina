// The texture pool as one descriptor set (GAME_NS2; gfx.h GFX_POOL_SET).
//
// OoT's lit materials read their baked lighting (RBake_* lightmaps: BC5, BC6H and BC7 arrays) through
// texture handles they load from a table in a storage buffer, so no constant buffer names the texture: the translator
// indexes an array over the whole texture pool by the handle's texture id and a sampler array by its sampler id. With
// those arrays bound to the draw's own texture slots, every shadowed surface read a stand-in or another texture and
// came out black (the great tree, the village floor under the canopy). This set holds every registered texture at its
// id and every registered sampler at its id; gfx_shader.c moves such arrays here (patch_pool_arrays).
//
// Bindings (gfx.h): GFX_POOL_SAMP samplers, GFX_POOL_2D and GFX_POOL_2D_ARRAY sampled images (a 2D image's 2D-array
// view has one layer; an array image's 2D view is its first layer). The set is update-after-bind and partially bound:
// entries start as the replay's stand-ins and are written when a slot's texture is resolved. Each submission (once per
// vk_texture_epoch, on the replay thread) resolves the slots registered again since (the registration serial in
// vk_texture_slot_token), those whose image went (vk_tpool_image_gone, from destroy_tex) and SWEEP more in turn (a slot
// that follows another texture at its storage, storage the CPU rewrote, a slot whose pool was not live yet), through
// vk_texture_pool_slot_locked, which creates and uploads images as a draw binding would. The whole token changes too
// often to follow (its address generation is shared by every texture hashed to the same bucket: 6000 slots a frame
// resolved again in the forest). Making a texture resident costs an upload (and an ASTC decode), so each submission
// resolves slots for at most REKARINA_TPOOL_MS milliseconds (default 2); a lightmap appears a few frames after its area
// loads.
//
// The set has copies (REKARINA_TPOOL_COPIES, default 4). Every submission binds the pool, and earlier ones are often still
// on the GPU when the next one's update writes the slots the game registered again: the binding's
// UPDATE_UNUSED_WHILE_PENDING allows a write only to entries that no pending submission reads, and a slot rewritten under
// a frame still on the GPU showed that frame the next frame's texture (a render target not drawn yet, an upload not made
// yet, a texture the compaction moved before its copy ran): one-frame white specks on 4 GB cards, the pond's water a few
// percent darker for some frames after the game switched its pass layout at more than 60 fps (2026-11-26). An update now
// writes its changes into a copy no pending submission binds (each copy remembers the newest submission that bound it
// and how far it is in the change log), and the binds that follow use that copy; with every copy still on the GPU it
// waits for the one bound longest ago. REKARINA_TPOOL_COPIES=1: one set written in place, as before.
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "tex.h"
#include "vk.h"
#include "vk_exec.h"
#include "platform/platform.h"

#define TP_COPIES 8                     // copies of the set at most (REKARINA_TPOOL_COPIES)
#define CLOG_N (1u << 18)               // change log entries (a power of two)

static struct {
    int state;                          // 0 not set up, 1 usable, -1 not available
    VkDescriptorSetLayout layout, empty;
    VkDescriptorPool pool;
    VkDescriptorSet set;                // the copy the binds use now (sets[cur])
    VkDescriptorSet sets[TP_COPIES];    // the set's copies
    int ncopies, cur;
    uint64_t copy_fence[TP_COPIES];     // per copy: the newest submission value that bound it
    uint64_t copy_pos[TP_COPIES];       // per copy: the change log position it holds every change up to
    uint32_t *clog;                     // the change log, CLOG_N entries in a ring: binding index << 16 | element
    uint64_t clog_pos;                  // entries written to the log so far
    uint64_t *seen[3];                  // per binding, a bit per element: written in this sync already
    VkDescriptorSet wset;               // the copy flush() writes
    uint64_t copy_switches, copy_waits, copy_full;
    VkImageView dummy2d, dummy2da;
    VkSampler dummys;
    uint32_t *reg;                      // per texture id: the registration serial its entries were written for (0: none)
    VkImage *img;                       // per texture id: the image its views belong to (VK_NULL_HANDLE: stand-ins)
    uint8_t *dirty;                     // per texture id: resolve again (its image went)
    VkImageView *v2d, *v2da;            // per texture id: the views written
    VkSampler samp[GFX_POOL_SAMPLERS];  // per sampler id: the sampler written
    uint32_t samp_gen, epoch, scan, sweep;   // scan: where the resolve budget stopped; sweep: the next slot resolved in turn
    int ntex;                           // texture ids the set covers
    uint64_t budget_ns;
    uint64_t written, resolved;
    VkImage *gone;                      // images destroy_tex dropped since the last update (texture lock)
    uint32_t ngone, cgone;
    int gone_all;                       // the list overflowed: every slot with an image resolves again
    int dirty_any;                      // vk_tpool_slot_dirty since the last complete look
    uint64_t *regbits;                  // per texture id, a bit: registered again or marked dirty since it was looked at
    uint64_t upd_fence;                 // DEBUG-LIVECHECK: the submission the last update was made in
} T;

#define SWEEP 128   // slots resolved in turn per submission

static PlatMutex init_lock = PLAT_MUTEX_INIT;

static int setup(void) {
    VkCtx *c = vk_ctx();
    if (!c || !c->device) return 0;   // asked before the device exists: not decided yet
    if (!rt_knob("TPOOL", "1")) {
        rt_log("vk_texpool: off (REKARINA_TPOOL=0): pool-indexed texture arrays keep the draw's slots");
        return -1;
    }
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
    vkGetPhysicalDeviceFeatures2(c->phys, &f2);   // vk_device.c enables every feature the device reports
    VkPhysicalDeviceVulkan12Properties p12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12};
    vkGetPhysicalDeviceProperties2(c->phys, &p2);
    if (!f12.descriptorBindingSampledImageUpdateAfterBind || !f12.descriptorBindingPartiallyBound ||
        !f12.descriptorBindingUpdateUnusedWhilePending || !f12.runtimeDescriptorArray) {
        rt_log("vk_texpool: the device lacks update-after-bind sampled images or partially bound arrays: pool-indexed "
               "texture arrays keep the draw's slots");
        return -1;
    }
    uint32_t ntex = GFX_POOL_TEXTURES;
    if (p12.maxPerStageDescriptorUpdateAfterBindSampledImages < 2 * ntex ||
        p12.maxDescriptorSetUpdateAfterBindSampledImages < 2 * ntex ||
        p12.maxPerStageDescriptorUpdateAfterBindSamplers < GFX_POOL_SAMPLERS ||
        p12.maxDescriptorSetUpdateAfterBindSamplers < GFX_POOL_SAMPLERS) {
        rt_log("vk_texpool: the device's update-after-bind limits (%u sampled images, %u samplers per stage) are below "
               "the pool's: pool-indexed texture arrays keep the draw's slots",
               p12.maxPerStageDescriptorUpdateAfterBindSampledImages, p12.maxPerStageDescriptorUpdateAfterBindSamplers);
        return -1;
    }
    VkDescriptorBindingFlags bf = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
                                  VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;
    VkDescriptorBindingFlags flags[GFX_POOL_BINDINGS] = {bf, bf, bf};
    VkDescriptorSetLayoutBinding b[GFX_POOL_BINDINGS] = {
        {GFX_POOL_SAMP, VK_DESCRIPTOR_TYPE_SAMPLER, GFX_POOL_SAMPLERS, VK_SHADER_STAGE_ALL, NULL},
        {GFX_POOL_2D, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ntex, VK_SHADER_STAGE_ALL, NULL},
        {GFX_POOL_2D_ARRAY, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ntex, VK_SHADER_STAGE_ALL, NULL}};
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                                                      .bindingCount = GFX_POOL_BINDINGS, .pBindingFlags = flags};
    VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &fi,
                                          .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
                                          .bindingCount = GFX_POOL_BINDINGS, .pBindings = b};
    VkDescriptorSetLayoutCreateInfo ei = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if (vkCreateDescriptorSetLayout(c->device, &li, NULL, &T.layout) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(c->device, &ei, NULL, &T.empty) != VK_SUCCESS) {
        rt_log("vk_texpool: the pool set could not be created: pool-indexed texture arrays keep the draw's slots");
        return -1;
    }
    // The copies: as many as asked, as the device's update-after-bind total allows with one copy's worth to spare for
    // the rest of the renderer, and as the pool and its sets can be made (fewer when not; one is the old way).
    const char *ce = cfg_get("REKARINA_TPOOL_COPIES");
    int want = ce && *ce ? atoi(ce) : 4;
    if (want < 1) want = 1;
    if (want > TP_COPIES) want = TP_COPIES;
    uint64_t per = 2ull * ntex + GFX_POOL_SAMPLERS, all = p12.maxUpdateAfterBindDescriptorsInAllPools;
    while (want > 1 && (uint64_t)(want + 1) * per > all) want--;
    for (int k = want; k >= 1; k--) {
        VkDescriptorPoolSize sizes[2] = {{VK_DESCRIPTOR_TYPE_SAMPLER, (uint32_t)k * GFX_POOL_SAMPLERS},
                                         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, (uint32_t)k * 2 * ntex}};
        VkDescriptorPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                         .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = (uint32_t)k,
                                         .poolSizeCount = 2, .pPoolSizes = sizes};
        if (vkCreateDescriptorPool(c->device, &pi, NULL, &T.pool) != VK_SUCCESS) continue;
        VkDescriptorSetLayout ls[TP_COPIES];
        for (int i = 0; i < k; i++) ls[i] = T.layout;
        VkDescriptorSetAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = T.pool,
                                          .descriptorSetCount = (uint32_t)k, .pSetLayouts = ls};
        if (vkAllocateDescriptorSets(c->device, &ai, T.sets) == VK_SUCCESS) {
            T.ncopies = k;
            break;
        }
        vkDestroyDescriptorPool(c->device, T.pool, NULL);
        T.pool = VK_NULL_HANDLE;
    }
    if (!T.ncopies) {
        rt_log("vk_texpool: the pool set could not be allocated: pool-indexed texture arrays keep the draw's slots");
        return -1;
    }
    T.set = T.wset = T.sets[0], T.cur = 0;
    T.ntex = (int)ntex;
    T.clog = calloc(CLOG_N, sizeof *T.clog);
    for (int b = 0; b < 3; b++) T.seen[b] = calloc((ntex + 63) / 64, sizeof(uint64_t));
    if (!T.clog || !T.seen[0] || !T.seen[1] || !T.seen[2]) rt_fatal("vk_texpool: out of memory");
    T.reg = calloc(ntex, sizeof *T.reg), T.img = calloc(ntex, sizeof *T.img), T.dirty = calloc(ntex, 1);
    T.v2d = calloc(ntex, sizeof *T.v2d), T.v2da = calloc(ntex, sizeof *T.v2da);
    T.regbits = calloc((ntex + 63) / 64, sizeof *T.regbits);
    rt_heap_note("pool bits", T.regbits, (ntex + 63) / 64 * sizeof *T.regbits);   // DEBUG-HEAPCHECK
    if (!T.reg || !T.img || !T.dirty || !T.v2d || !T.v2da || !T.regbits) rt_fatal("vk_texpool: out of memory");
    const char *e = cfg_get("REKARINA_TPOOL_MS");
    int ms = e ? atoi(e) : 0;
    T.budget_ns = (uint64_t)(ms > 0 ? ms : 2) * 1000000ull;
    rt_log("vk_texpool: the texture pool's set holds %d texture ids and %d sampler ids (set %d), in %d copies (asked %d; "
           "the device allows %llu update-after-bind descriptors in all pools)", T.ntex, GFX_POOL_SAMPLERS, GFX_POOL_SET,
           T.ncopies, ce && *ce ? atoi(ce) : 4, (unsigned long long)all);
    return 1;
}

static int ready(void) {
    int s = __atomic_load_n(&T.state, __ATOMIC_ACQUIRE);
    if (s) return s > 0;
    plat_mutex_lock(&init_lock);
    if (!T.state) {
        int r = setup();
        if (r) __atomic_store_n(&T.state, r, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&init_lock);
    return T.state > 0;
}

int vk_tpool_available(void) { return ready(); }
VkDescriptorSetLayout vk_tpool_layout(void) { return ready() ? T.layout : VK_NULL_HANDLE; }
VkDescriptorSetLayout vk_tpool_empty_layout(void) { return ready() ? T.empty : VK_NULL_HANDLE; }

// Writes of one update, kept per binding and flushed in batches. Consecutive elements of a binding go out as one
// write: OoT registers about a hundred slots again every frame, mostly neighbours (its render targets of
// the frame), and each element as a write struct of its own was some 160 structs a frame for the driver to walk.
#define WB 512
static struct { VkDescriptorImageInfo info[WB]; uint32_t at[WB]; int n; } PB[3];   // samplers, 2D views, 2D-array views
static const uint32_t pb_binding[3] = {GFX_POOL_SAMP, GFX_POOL_2D, GFX_POOL_2D_ARRAY};

// DEBUG-TPOOLRACE: views of slots that showed an image, written while earlier submissions were still on the GPU. The
// set is one set bound by every submission, and the binding's UPDATE_UNUSED_WHILE_PENDING lets an update touch only
// descriptors that pending submissions do not read: a slot rewritten under a frame still on the GPU may show that frame
// the new texture (not uploaded or rendered yet) instead of the one it was recorded with. REKARINA_TPOOL_WAIT=1 (a test):
// such a flush waits for the GPU to finish every submitted value first.
static uint32_t live_writes;           // in the writes waiting for the flush
static uint64_t race_flushes, race_slots, race_waits, race_depth_sum, race_depth_max;
static void flush_race_check(void) {
    if (!live_writes) return;
    VkCtx *c = vk_ctx();
    uint64_t issued = vk_sync_fence_issued(), gpu = 0;
    vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu);
    if (gpu < issued) {   // with copies these go into a copy no pending submission binds (sync_copy)
        race_flushes++, race_slots += live_writes;
        race_depth_sum += issued - gpu;
        if (issued - gpu > race_depth_max) race_depth_max = issued - gpu;
        static int wait = -1;
        if (wait < 0) wait = rt_knob("TPOOL_WAIT", "0") != 0;
        if (wait && T.ncopies == 1) {
            VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                      .pSemaphores = &c->timeline, .pValues = &issued};
            vkWaitSemaphores(c->device, &wi, 1000000000ull);
            race_waits++;
        }
    }
    live_writes = 0;
}

static void flush(void) {
    static VkWriteDescriptorSet w[3 * WB];
    uint64_t st = sec_begin();
    uint32_t nw = 0, nd = 0;
    for (int b = 0; b < 3; b++) {
        for (int i = 0; i < PB[b].n;) {
            int j = i + 1;
            while (j < PB[b].n && PB[b].at[j] == PB[b].at[j - 1] + 1) j++;
            w[nw++] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = T.wset,
                                             .dstBinding = pb_binding[b], .dstArrayElement = PB[b].at[i],
                                             .descriptorCount = (uint32_t)(j - i),
                                             .descriptorType = b ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
                                             .pImageInfo = &PB[b].info[i]};
            i = j;
        }
        nd += (uint32_t)PB[b].n;
        PB[b].n = 0;
    }
    if (nw) vkUpdateDescriptorSets(vk_ctx()->device, nw, w, 0, NULL);
    if (st) sec_end(SEC_TP_PUT, st), sec_count(SEC_TP_DESC, nd);
    T.written += nd;
}

// One entry into the batch for the copy being synced (T.wset), with the value the slot has now.
static void emit(int b, uint32_t at) {
    if (PB[b].n == WB) flush();
    PB[b].info[PB[b].n] = b ? (VkDescriptorImageInfo){VK_NULL_HANDLE, b == 1 ? T.v2d[at] : T.v2da[at], VK_IMAGE_LAYOUT_GENERAL}
                            : (VkDescriptorImageInfo){T.samp[at], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_GENERAL};
    PB[b].at[PB[b].n++] = at;
}

// A slot's entry changed (the caller set T.samp / T.v2d / T.v2da): logged; the update's end writes it into the copy the
// next binds use (sync_copy), and the other copies take it in when they are used again.
static void put(uint32_t binding, uint32_t at, VkImageView view, VkSampler samp) {
    (void)view, (void)samp;
    uint32_t b = binding == GFX_POOL_SAMP ? 0 : binding == GFX_POOL_2D ? 1 : 2;
    T.clog[T.clog_pos++ & (CLOG_N - 1)] = b << 16 | at;
}

// The end of an update: its changes (and those the copy missed while other copies were used) go into a copy no pending
// submission binds, and the binds that follow use it. Texture lock held.
static void sync_copy(void) {
    uint64_t pos = T.clog_pos;
    int k = T.cur;
    if (T.copy_pos[k] == pos) {   // nothing changed: the copy in use stays
        live_writes = 0;
        return;
    }
    flush_race_check();
    if (T.ncopies > 1) {
        VkCtx *c = vk_ctx();
        uint64_t gpu = 0;
        vkGetSemaphoreCounterValue(c->device, c->timeline, &gpu);
        if (__atomic_load_n(&T.copy_fence[k], __ATOMIC_ACQUIRE) > gpu) {
            int best = -1;   // of the copies the GPU is done with, the one with the fewest changes to take in
            for (int i = 0; i < T.ncopies; i++)
                if (__atomic_load_n(&T.copy_fence[i], __ATOMIC_ACQUIRE) <= gpu && (best < 0 || T.copy_pos[i] > T.copy_pos[best]))
                    best = i;
            if (best < 0) {   // every copy is on the GPU: the one bound longest ago, once the GPU is past it
                best = 0;
                for (int i = 1; i < T.ncopies; i++)
                    if (T.copy_fence[i] < T.copy_fence[best]) best = i;
                uint64_t v = __atomic_load_n(&T.copy_fence[best], __ATOMIC_ACQUIRE);
                if (v <= vk_sync_fence_issued()) {   // a value not submitted yet (being recorded) is never waited for
                    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                              .pSemaphores = &c->timeline, .pValues = &v};
                    vkWaitSemaphores(c->device, &wi, 1000000000ull);
                }
                T.copy_waits++;
            }
            k = best;
        }
    }
    T.wset = T.sets[k];
    uint64_t from = T.copy_pos[k];
    if (pos - from > CLOG_N) {   // the log no longer holds what this copy missed: every entry
        T.copy_full++;
        for (int i = 0; i < GFX_POOL_SAMPLERS; i++) emit(0, (uint32_t)i);
        for (int i = 0; i < T.ntex; i++) emit(1, (uint32_t)i), emit(2, (uint32_t)i);
    } else {
        for (uint64_t p = from; p < pos; p++) {
            uint32_t e = T.clog[p & (CLOG_N - 1)], b = e >> 16, at = e & 0xffff;
            uint64_t bit = 1ull << (at & 63);
            if (T.seen[b][at >> 6] & bit) continue;
            T.seen[b][at >> 6] |= bit;
            emit((int)b, at);
        }
        for (uint64_t p = from; p < pos; p++) {
            uint32_t e = T.clog[p & (CLOG_N - 1)];
            T.seen[e >> 16][(e & 0xffff) >> 6] = 0;
        }
    }
    flush();
    T.copy_pos[k] = pos;
    if (k != T.cur) {
        T.copy_switches++;
        __atomic_store_n(&T.cur, k, __ATOMIC_RELEASE);
        __atomic_store_n(&T.set, T.sets[k], __ATOMIC_RELEASE);
    }
}

// Every entry as a stand-in (first update).
static void fill_dummies(void) {
    vk_exec_pool_dummies(&T.dummy2d, &T.dummy2da, &T.dummys);
    VkDescriptorImageInfo *ii = malloc(sizeof *ii * (size_t)T.ntex);
    if (!ii) rt_fatal("vk_texpool: out of memory");
    for (int k = 0; k < T.ncopies; k++) {
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = T.sets[k],
                                  .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = ii};
        for (int i = 0; i < T.ntex; i++) ii[i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, T.dummy2d, VK_IMAGE_LAYOUT_GENERAL};
        w.dstBinding = GFX_POOL_2D, w.descriptorCount = (uint32_t)T.ntex;
        vkUpdateDescriptorSets(vk_ctx()->device, 1, &w, 0, NULL);
        for (int i = 0; i < T.ntex; i++) ii[i].imageView = T.dummy2da, T.v2d[i] = T.dummy2d, T.v2da[i] = T.dummy2da;
        w.dstBinding = GFX_POOL_2D_ARRAY;
        vkUpdateDescriptorSets(vk_ctx()->device, 1, &w, 0, NULL);
        for (int i = 0; i < GFX_POOL_SAMPLERS; i++) ii[i] = (VkDescriptorImageInfo){T.dummys, VK_NULL_HANDLE, 0}, T.samp[i] = T.dummys;
        w.dstBinding = GFX_POOL_SAMP, w.descriptorCount = GFX_POOL_SAMPLERS, w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        vkUpdateDescriptorSets(vk_ctx()->device, 1, &w, 0, NULL);
    }
    free(ii);
    T.samp_gen = vk_sampler_gen() - 1;   // the samplers are read at the first update
}

void vk_tpool_image_gone(VkImage image) {
    if (__atomic_load_n(&T.state, __ATOMIC_ACQUIRE) <= 0 || T.gone_all) return;
    if (T.ngone == T.cgone) {
        uint32_t c = T.cgone ? T.cgone * 2 : 64;
        VkImage *g = c <= 65536 ? realloc(T.gone, sizeof *g * c) : NULL;
        if (!g) {
            T.gone_all = 1;
            return;
        }
        T.gone = g, T.cgone = c;
    }
    T.gone[T.ngone++] = image;
}

void vk_tpool_slot_dirty(int id) {
    if (__atomic_load_n(&T.state, __ATOMIC_ACQUIRE) <= 0 || id < 0 || id >= T.ntex) return;
    T.dirty[id] = 1;
    T.dirty_any = 1;
    T.regbits[id >> 6] |= 1ull << (id & 63);
}

// vk_texture_register, texture lock held: the slot's registration changed. The update looks at these slots instead of
// reading every slot's registration (the game registers a few hundred slots a frame; two passes over 32,768 slots were
// 0.25 to 0.4 ms of each frame's replay in the field and the Market). REKARINA_TPOOL_REGBITS=0: every slot, as before.
void vk_tpool_slot_registered(int id) {
    if (__atomic_load_n(&T.state, __ATOMIC_ACQUIRE) <= 0 || id < 0 || id >= T.ntex) return;
    T.regbits[id >> 6] |= 1ull << (id & 63);
}

static int regbits_on(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("TPOOL_REGBITS", "1") != 0;
    return on;
}

// Marks the slots whose image went. Texture lock held.
static void take_gone(int n) {
    if (!T.ngone && !T.gone_all) return;
    if (T.gone_all) {
        for (int id = 0; id < n; id++)
            if (T.img[id]) T.dirty[id] = 1, T.regbits[id >> 6] |= 1ull << (id & 63);
    } else {
        uint32_t cap = 64;
        while (cap < T.ngone * 2) cap *= 2;
        VkImage *set = calloc(cap, sizeof *set);   // open addressing; images are never VK_NULL_HANDLE
        if (!set) {
            for (int id = 0; id < n; id++)
                if (T.img[id]) T.dirty[id] = 1, T.regbits[id >> 6] |= 1ull << (id & 63);
        } else {
            for (uint32_t i = 0; i < T.ngone; i++) {
                uint32_t h = (uint32_t)(((uint64_t)T.gone[i] * 0x9E3779B97F4A7C15ull) >> 40) & (cap - 1);
                while (set[h] && set[h] != T.gone[i]) h = (h + 1) & (cap - 1);
                set[h] = T.gone[i];
            }
            for (int id = 0; id < n; id++) {
                VkImage im = T.img[id];
                if (!im) continue;
                uint32_t h = (uint32_t)(((uint64_t)im * 0x9E3779B97F4A7C15ull) >> 40) & (cap - 1);
                while (set[h] && set[h] != im) h = (h + 1) & (cap - 1);
                if (set[h]) T.dirty[id] = 1, T.regbits[id >> 6] |= 1ull << (id & 63);
            }
            free(set);
        }
    }
    T.ngone = 0, T.gone_all = 0;
}

static int pump_ms(void) {       // REKARINA_TPOOL_PUMP_MS, 0 off
    static int ms = -1;
    if (ms < 0) { const char *e = cfg_get("REKARINA_TPOOL_PUMP_MS"); ms = e && *e ? atoi(e) : 8; }
    return ms;
}
static int pumping;              // update() runs from vk_tpool_pump: its own budget
static int update_stopped;       // the last update() left slots for a later one
static uint64_t last_bind_frame; // the frame of the last pool bind

// vk_arrive.c: 1 when a draw bound the pool while frame was recorded (a scene is drawn; loading screens bind none).
int vk_tpool_bound_recently(uint64_t frame) {
    uint64_t b = __atomic_load_n(&last_bind_frame, __ATOMIC_RELAXED);
    return b && b + 1 >= frame;
}

// The update's budget while vk_arrive.c holds a scene's first frames unshown (REKARINA_ARRIVE_POOL_MS, default 40): the
// frames are not seen, so the slots are resolved in long runs; the lock is still let go between updates for the game's
// registering threads.
int vk_arrive_holding(void);
int codec_movie_live(void);   // ns2_codec.c (frame_rate.c answers 0 where no codec is built)
static uint64_t hold_ns(void) {
    static uint64_t ns;
    if (!ns) {
        const char *e = cfg_get("REKARINA_ARRIVE_POOL_MS");
        int ms = e && *e ? atoi(e) : 40;
        ns = (uint64_t)(ms > 0 ? ms : 1) * 1000000ull;
    }
    return ns;
}

// Slots left for a later update in this one because the texture stream still prepares their texture
// (vk_texture_stream_defer): their bits are set again at the end of the update (a list too long for this makes the
// next update a complete look instead).
#define DEFER_N 2048
static int defer_ids[DEFER_N], ndefer, defer_over;

// DEBUG-WHONAMES: the last slot writes (what each slot was given, when, in which submission's update), for the device
// fault report: a fault comes seconds after the read and the slot that showed the image may have been written again
// since. A ring under the texture lock.
// REKARINA_POOL_HISTORY=<writes> (DEBUG-WHONAMES): the ring's length, rounded up to a power of two (default 65,536, about
// 10-20 s of play); a fault whose image went a minute before needs a longer one (1048576: 56 MiB).
static uint32_t pw_n_;
static uint32_t pw_len(void) {
    if (!pw_n_) {
        const char *e = cfg_get("REKARINA_POOL_HISTORY");
        uint32_t want = e && *e ? (uint32_t)strtoul(e, NULL, 0) : 65536, n = 1024;
        while (n < want && n < (1u << 24)) n <<= 1;
        pw_n_ = n;
    }
    return pw_n_;
}
#define PW_N pw_len()
static struct { uint64_t image, v2d, v2da, fence, ns; int id; uint8_t force, parked; } *pw_ring;
static uint32_t pw_next;
static void pw_note(int id, VkImage im, VkImageView a, VkImageView b, int force) {
    if (!pw_ring && !(pw_ring = calloc(PW_N, sizeof *pw_ring))) return;
    pw_ring[pw_next++ % PW_N] = (typeof(*pw_ring)){(uint64_t)(uintptr_t)im, (uint64_t)(uintptr_t)a, (uint64_t)(uintptr_t)b,
                                                    T.upd_fence, plat_now_ns(), id, (uint8_t)force, 0};
}

// One slot: its image and views now, or the stand-in. 1: left for a later update (it showed the stand-in and still does,
// or, REKARINA_TPOOL_DEFER_OLD=1, it keeps the image it showed).
// A slot that showed an image and whose new texture's stream job is in flight waited for that job here, under the texture
// lock: in the Market 150 frames after arrival one update waited 24 ms for 8 jobs (the game's threads blocked behind it in
// vk_texture_register for 9 ms; frames of 25-39 ms, 2026-11-28). Now such a slot is left for a later update like a new
// one, when its image is still there (not dirty): it shows that image a few frames longer, as it does when the update's
// budget runs out before its turn. The 1440p tour (field and Market, two pairs): 12 frames over 25 ms against 25 before,
// fps the same (2026-11-28). REKARINA_TPOOL_DEFER_OLD=0: the wait, as before.
static int defer_old_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = cfg_get("REKARINA_TPOOL_DEFER_OLD");
        on = e && *e ? atoi(e) != 0 : 1;
        if (!on) rt_log("vk_texpool: a slot that shows a live image waits for its texture's stream job (REKARINA_TPOOL_DEFER_OLD=0)");
    }
    return on;
}
static int resolve_slot(int id, uint32_t reg) {
    if (reg && (!T.img[id] || (!T.dirty[id] && defer_old_on())) && vk_texture_stream_defer(id)) {
        if (ndefer < DEFER_N) defer_ids[ndefer++] = id;
        else defer_over = 1;
        // a look of the sweep at a slot that did not change: the next update looks at it all the same (it passes over
        // slots whose registration it already resolved, and the sweep comes back to this one seconds later)
        if (T.reg[id] == reg && !T.dirty[id]) T.reg[id] = 0;
        return 1;
    }
    lf_count(LF_POOL_RES, 1);
    VkImageView a = T.dummy2d, b = T.dummy2da;
    VkImage im = VK_NULL_HANDLE;
    if (reg) {
        view_t v;
        int hv;
        uint64_t sec1 = sec_begin();
        const VkTexImage *img = vk_texture_pool_slot_locked(id, &v, &hv);
        sec_end(SEC_TP_RESOLVE, sec1);
        sec_end(T.img[id] ? SEC_TP_OLD : SEC_TP_NEW, sec1);
        if (sec1) sec_count(SEC_TP_SLOTS, 1);
        // REKARINA_TPOOL_HIDE=<classes> (a test): the pool shows the stand-in for textures of these classes
        // (vk_texture_pool_class), to see on screen which classes shaders read through the pool. What they do not read
        // may be evicted while registered (vk_texture.c evictable).
        static int hide = -1;
        if (hide < 0) { const char *e = cfg_get("REKARINA_TPOOL_HIDE"); hide = e && *e ? atoi(e) : 0; }
        // the class bits 1, 2 and 4 name a class to hide; with 8 in the mask, of those classes only the textures a draw
        // has bound (8 alone: every such texture)
        int cls = img && hide ? vk_texture_pool_class(img) : 0;
        if (img && hide && (hide & 8 ? (cls & 8) && (!(hide & 7) || (cls & hide & 7)) : cls & hide)) {
            im = img->image;
            img = NULL;
        }
        if (img) {
            if (sec1 && img->layers > 1 && (img->format == VK_FORMAT_BC5_UNORM_BLOCK || img->format == VK_FORMAT_BC5_SNORM_BLOCK ||
                                            img->format == VK_FORMAT_BC6H_UFLOAT_BLOCK || img->format == VK_FORMAT_BC6H_SFLOAT_BLOCK ||
                                            img->format == VK_FORMAT_BC7_UNORM_BLOCK || img->format == VK_FORMAT_BC7_SRGB_BLOCK))
                sec_count(SEC_TP_ARRAY, 1);   // the classes the texture arrays read
            sec1 = sec_begin();
            VkImageView x = vk_exec_pool_view(img, &v, hv, 3), y = vk_exec_pool_view(img, &v, hv, 0x103);
            sec_end(SEC_TP_VIEWS, sec1);
            if (x) a = x;
            if (y) b = y;
            im = img->image;
        }
        T.resolved++;
    }
    if (__builtin_expect(vk_live_check_on(), 0)) {   // DEBUG-LIVECHECK: what the slot is given
        if (a != T.dummy2d) vk_live_check_use((uint64_t)(uintptr_t)a, "the texture pool's slot (resolved, 2D view)", (uint64_t)id);
        if (b != T.dummy2da) vk_live_check_use((uint64_t)(uintptr_t)b, "the texture pool's slot (resolved, array view)", (uint64_t)id);
    }
    // A slot whose image went (dirty) is written even when the handles compare equal. The old views are destroyed once
    // the GPU is past the submission that let the image go, and the driver hands their handle values to later views:
    // the view found now can carry the dead one's handle while the set still holds the dead one's descriptor, which a
    // shader indexing the slot reads at the destroyed image's address (a lost device, possibly seconds later).
    int force = T.dirty[id];
    {   // DEBUG-TPOOLABA: dirty slots whose new view had the old view's handle (the write the old rule skipped)
        static uint64_t n_same;
        if (force && ((a != T.dummy2d && a == T.v2d[id]) || (b != T.dummy2da && b == T.v2da[id])) && !(n_same++ & 255))
            rt_log("vk_texpool: %llu slots so far whose image went got a view with the old view's handle (slot %d)",
                   (unsigned long long)n_same, id);
    }
    if (force || a != T.v2d[id] || b != T.v2da[id] || im != T.img[id]) pw_note(id, im, a, b, force);   // DEBUG-WHONAMES
    if ((force || a != T.v2d[id] || b != T.v2da[id]) && (T.v2d[id] != T.dummy2d || T.v2da[id] != T.dummy2da)) live_writes++;
    if (force || a != T.v2d[id]) T.v2d[id] = a, put(GFX_POOL_2D, (uint32_t)id, a, VK_NULL_HANDLE);
    if (force || b != T.v2da[id]) T.v2da[id] = b, put(GFX_POOL_2D_ARRAY, (uint32_t)id, b, VK_NULL_HANDLE);
    T.reg[id] = reg, T.img[id] = im, T.dirty[id] = 0;
    return 0;
}

static uint64_t knob_ms(const char *name, int def) {
    const char *e = cfg_get(name);
    int ms = e && *e ? atoi(e) : def;
    return (uint64_t)(ms > 0 ? ms : 2) * 1000000ull;
}

// The slots to resolve, within the time budget; a slot left over is next.
static uint64_t n_updates;
static void update(void) {
    uint64_t sec0 = sec_begin();
    n_updates++;
    T.upd_fence = vk_exec_recording_fence();
    static int filled;
    if (!filled) fill_dummies(), filled = 1;
    vk_texture_lock();
    uint32_t sg = vk_sampler_gen();
    if (sg != T.samp_gen) {
        T.samp_gen = sg;
        for (int i = 0; i < GFX_POOL_SAMPLERS; i++) {
            VkSampler s = vk_sampler_by_id_locked(i);
            if (!s) s = T.dummys;
            if (s != T.samp[i]) T.samp[i] = s, put(GFX_POOL_SAMP, (uint32_t)i, VK_NULL_HANDLE, s);
        }
    }
    int n = vk_texture_slot_count();
    if (n > T.ntex) n = T.ntex;
    // Whether every slot is looked at: only when a slot was registered since the last complete look (the registry's
    // generation, read before the scans: a registration during them is seen next time), an image went, or the last
    // update left slots over. Otherwise only the sweep's slots are: the two scans read the registration of every
    // slot, 28,000 in OoT, 0.4 to 0.5 ms of every frame's replay with nothing to find.
    static uint32_t scan_gen;
    static int scan_n;
    uint32_t reg_gen = vk_texture_slots_gen();
    int bits = regbits_on() && scan_gen;   // after one complete look: the bits name every slot registered since
    // The images that went mark their slots in the bits too (take_gone), so they need no look at every slot either:
    // the game destroys transient targets nearly every frame, and that alone made every update a full one.
    int full = n != scan_n || T.gone_all || update_stopped || (!bits && (reg_gen != scan_gen || T.dirty_any || T.ngone));
    take_gone(n);
    uint64_t t0 = plat_now_ns();
    int checked = 0, stopped = 0;
    // A scene load registers thousands of slots at once; resolved 2 ms at a time, the lightmaps came in over the first seconds of
    // play and half the world was dark. While the previous update left a large backlog (REKARINA_TPOOL_BURST_MIN slots, default 1024)
    // the budget is REKARINA_TPOOL_BURST_MS (default 50), so they finish behind the game's fade from black. A smaller backlog
    // is the world streaming in while the player moves: the Market registers a few hundred slots within half a
    // second of running, about a tenth of them new textures to create and upload, and under the long budget those were
    // frames of 25 to 50 ms, ten in a row (2026-11-12). They get REKARINA_TPOOL_MID_MS (default 4) per update instead. Slots
    // that showed an image before (a texture the game's compaction moved, a slot registered again) may be on screen and
    // would show the stand-in while they wait, so those come first and keep the long budget: they mostly find their
    // image by its content (vk_texture.c adopt_released) and cost no upload.
    static int backlog;
    static uint64_t burst_ns, mid_ns, old_ns;
    static int burst_min;
    if (!burst_ns) {
        burst_ns = knob_ms("REKARINA_TPOOL_BURST_MS", 50), mid_ns = knob_ms("REKARINA_TPOOL_MID_MS", 4);
        // REKARINA_TPOOL_OLD_MS: the old slots' budget while no large backlog waits (a test of the field's and the
        // Market's slowest frames, a quarter of which are this update at 7-8 ms); default the long budget, as before
        old_ns = knob_ms("REKARINA_TPOOL_OLD_MS", 50);
        const char *e = cfg_get("REKARINA_TPOOL_BURST_MIN");
        burst_min = e && *e ? atoi(e) : 1024;
    }
    uint64_t pump_ns = (uint64_t)pump_ms() * 1000000ull;
    uint64_t budget_old = pumping ? pump_ns : backlog >= burst_min ? burst_ns : old_ns;
    uint64_t budget = pumping ? pump_ns : backlog >= burst_min ? burst_ns : backlog >= 16 ? mid_ns : T.budget_ns;
    if (vk_arrive_holding()) budget = budget_old = hold_ns();
    // A movie plays (ns2_codec.c codec_movie_live): the game loads the forest behind its opening movie, and the place's
    // slots are resolved while the movie shows (nothing is held then: vk_arrive.c movie_live). The movie must keep its
    // 60 fps, or its picture falls behind its sound, but no scene binds the pool, so the pump ran its 8 ms in the game's
    // own submission on every frame, and the replay thread waited for the lock meanwhile: a tester's 6-core PC (GTX
    // 1650 SUPER, 2.0.9-rc.11) held the texture lock 3-9 ms a frame through the movie's first 100 frames and the movie
    // ran under 60 fps there. While a movie plays the updates of a frame get REKARINA_TPOOL_MOVIE_MS together (default
    // 2, 0: the budgets above), and the slots are done over more of the movie. Together, as the pool is updated at every
    // submission, the game's and the replay's, four to six a frame in the movie: 2 ms for each update, and the two
    // loops' budgets each measured from their own start, held the lock 12-18 ms a frame and the same tester's movie still
    // fell behind its sound (2.0.9-rc.13).
    static uint64_t movie_frame, movie_spent;   // the frame whose updates movie_spent counts (gfx_counters.frames)
    uint64_t movie_ns = 0;
    if (!vk_arrive_holding() && codec_movie_live()) {
        static uint64_t movie_cfg = 1;
        if (movie_cfg == 1) {
            const char *e = cfg_get("REKARINA_TPOOL_MOVIE_MS");
            int ms = e && *e ? atoi(e) : 2;
            movie_cfg = ms > 0 ? (uint64_t)ms * 1000000ull : 0;
            rt_log("vk_texpool: while a movie plays the pool's updates of a frame take %d ms together at most "
                   "(REKARINA_TPOOL_MOVIE_MS%s)", ms, ms > 0 ? "" : ": off");
        }
        if ((movie_ns = movie_cfg)) {
            uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
            if (f != movie_frame) movie_frame = f, movie_spent = 0;
            uint64_t left = movie_spent < movie_ns ? movie_ns - movie_spent : 0;
            if (budget > left) budget = left;
            if (budget_old > left) budget_old = left;
        }
    }
    // The budget is looked at after every slot: a new texture's slot can cost milliseconds (its creation, its storage's
    // hash, its cache file's read), and sixteen of them between two looks held the lock 30-90 ms where the budget said
    // 4 or 8 (the start's logo, the title). REKARINA_TPOOL_CHECK_EVERY=16 (a power of two; the default with
    // REKARINA_UPFRONT=0): every sixteenth, as before.
    static int every = -1;
    if (every < 0) {
        int vk_upfront(void);
        const char *e = cfg_get("REKARINA_TPOOL_CHECK_EVERY");
        int k = e && *e ? atoi(e) : vk_upfront() ? 1 : 16;
        every = k > 1 ? k - 1 : 0;
    }
    uint32_t sweep_lo = n ? T.sweep % (uint32_t)n : 0, sweep_n = n < SWEEP ? (uint32_t)n : SWEEP;
    const uint64_t *regs = vk_texture_slot_regs();   // n > 0: a slot was registered, so the words exist
    int nw = (n + 63) / 64;
    if (!full && regs) {   // the slots the bits name, those that showed an image first (the long budget), then the rest
        for (int pass = 0; pass < 2 && !stopped; pass++)
            for (int w = 0; w < nw && !stopped; w++) {
                uint64_t m = T.regbits[w];
                while (m) {
                    int id = w * 64 + __builtin_ctzll(m);
                    uint64_t bit = m & -m;
                    m &= m - 1;
                    if (id >= n) { T.regbits[w] &= ~bit; continue; }
                    if (!pass && !T.img[id]) continue;   // the second pass
                    uint32_t reg = (uint32_t)(regs[id] >> 16);
                    if (reg != T.reg[id] || T.dirty[id]) {
                        if ((++checked & every) == 0 && plat_now_ns() - t0 > (pass ? budget : budget_old)) {
                            stopped = 1;
                            break;
                        }
                        resolve_slot(id, reg);
                    }
                    T.regbits[w] &= ~bit;
                }
            }
    }
    for (int id = 0; id < n && full; id++) {   // the slots that showed an image
        uint32_t reg = (uint32_t)(regs[id] >> 16);
        if (!T.img[id] || (reg == T.reg[id] && !T.dirty[id])) continue;
        if ((++checked & every) == 0 && plat_now_ns() - t0 > budget_old) {
            stopped = 1;
            break;
        }
        resolve_slot(id, reg);
    }
    uint64_t t1 = plat_now_ns();
    if (movie_ns) budget = budget > t1 - t0 ? budget - (t1 - t0) : 0;   // a movie: one budget for both loops
    for (int k = 0, id = !n ? 0 : full ? (int)(T.scan % (uint32_t)n) : (int)sweep_lo, todo = full ? n : (int)sweep_n; k < todo && !stopped;
         k++, id = id + 1 == n ? 0 : id + 1) {
        uint32_t reg = (uint32_t)(regs[id] >> 16);   // the slot's registration serial; 0: never registered
        int in_sweep = (uint32_t)((uint32_t)id - sweep_lo) % (uint32_t)n < sweep_n;
        if (reg == T.reg[id] && !T.dirty[id] && !(in_sweep && reg)) continue;
        if ((++checked & every) == 0 && plat_now_ns() - t1 > budget) {
            T.scan = (uint32_t)id;   // the rest at the next submission
            stopped = 1;
            break;
        }
        resolve_slot(id, reg);
    }
    if (full && !stopped) {
        scan_gen = reg_gen, scan_n = n, T.dirty_any = 0;
        memset(T.regbits, 0, (size_t)nw * sizeof *T.regbits);   // every slot was looked at
    } else if (!full && !stopped) {
        scan_gen = reg_gen, T.dirty_any = 0;   // the bits named every change
    }
    backlog = 0;
    if (stopped)
        for (int id = 0; id < n; id++) backlog += (uint32_t)(regs[id] >> 16) != T.reg[id] || T.dirty[id];
    update_stopped = stopped;
    if (ndefer || defer_over) {   // the slots the texture stream still prepares: the next update looks at them again
        for (int i = 0; i < ndefer; i++) T.regbits[defer_ids[i] >> 6] |= 1ull << (defer_ids[i] & 63);
        if (defer_over || !regbits_on()) update_stopped = 1;
        ndefer = 0, defer_over = 0;
    }
    if (stopped) {
        // A slot whose image went and whose turn did not come within the budget must not keep its views: they are
        // destroyed with the image once the GPU is past this submission, and the next one samples the slot. It shows
        // the stand-in until it is resolved (dirty stays set). The Market, where the game's texture
        // compaction makes and destroys about 1.5 textures a frame and 100 slots wait at any time, lost the device this
        // way in 3 of 21 two-minute runs: an occlusion query not available after its fence, then an invalid read at an
        // address in no pool buffer (VK_EXT_device_fault), with frame generation and without (2026-11-12).
        static uint64_t parked_slots;
        uint64_t before = parked_slots;
        for (int id = 0; id < n; id++) {
            if (!T.dirty[id] || !T.img[id]) continue;
            pw_note(id, VK_NULL_HANDLE, T.dummy2d, T.dummy2da, 2);   // DEBUG-WHONAMES (2: parked)
            if (T.v2d[id] != T.dummy2d) T.v2d[id] = T.dummy2d, put(GFX_POOL_2D, (uint32_t)id, T.dummy2d, VK_NULL_HANDLE);
            if (T.v2da[id] != T.dummy2da) T.v2da[id] = T.dummy2da, put(GFX_POOL_2D_ARRAY, (uint32_t)id, T.dummy2da, VK_NULL_HANDLE);
            T.img[id] = VK_NULL_HANDLE;
            parked_slots++, lf_count(LF_POOL_STANDIN, 1);
        }
        if (before / 4096 != parked_slots / 4096 || (!before && parked_slots))
            rt_log("vk_texpool: %llu slots so far took the stand-in while they waited for their turn after their image went",
                   (unsigned long long)parked_slots);
        {   // DEBUG-PARKLOG: REKARINA_PARK_LOG=1: each update that parks slots on the stand-in, with its frame
            static int on = -1;
            if (on < 0) on = cfg_env("REKARINA_PARK_LOG") != NULL;
            if (on && parked_slots != before)
                rt_log("PARKLOG frame %llu: %llu slots on the stand-in", (unsigned long long)gfx_counters.frames,
                       (unsigned long long)(parked_slots - before));
        }
    }
    if (__builtin_expect(vk_live_check_on(), 0)) {   // DEBUG-LIVECHECK: what every slot shows after the update
        void vk_texture_slot_log(int id);
        // An image that went DURING this update (the slots resolved after a slot can replace the released entry it showed:
        // the subtitle strips, a new R8 line at the storage of the last one) is in T.gone until the next update takes it
        // in (take_gone), which rewrites the slot (or gives it the stand-in) before the next submission binds the set.
        // Until then the slot names it only in the submission being recorded, in which the image still lives: it was
        // parked in the image cache or held (its memory lives; the check counted such a handle as DESTROYED at value 0),
        // or it waits for the GPU to pass this submission. Its views go the same way. So the slot's image is not a
        // hazard here; its views are still checked. (On the release head this printed 5 reports a run in the field and at
        // the square, all of this kind, 2026-11-18.)
        static uint64_t n_gone_now;
        for (int id = 0; id < n; id++) {
            int bad = 0;
            if (T.v2d[id] != T.dummy2d) bad |= vk_live_check_use((uint64_t)(uintptr_t)T.v2d[id], "a texture pool slot after the update (2D view)", (uint64_t)id);
            if (T.v2da[id] != T.dummy2da) bad |= vk_live_check_use((uint64_t)(uintptr_t)T.v2da[id], "a texture pool slot after the update (array view)", (uint64_t)id);
            int gone_now = 0;
            for (uint32_t i = 0; T.img[id] && i < T.ngone && !gone_now; i++) gone_now = T.gone[i] == T.img[id];
            if (gone_now && !(n_gone_now++ & 1023))
                rt_log("vk_texpool: live check: %llu slots so far named an image that went during the update (taken in by "
                       "the next one; slot %d)", (unsigned long long)n_gone_now, id);
            if (T.img[id] && !gone_now && !T.gone_all)
                bad |= vk_live_check_use((uint64_t)(uintptr_t)T.img[id], "a texture pool slot after the update (its image)", (uint64_t)id);
            if (bad) {
                rt_log("LIVE CHECK: pool slot %d: dirty %d, written for serial %u, serial now %u; update %s, %u images gone and "
                       "not taken in", id, (int)T.dirty[id], T.reg[id], (uint32_t)(regs[id] >> 16), stopped ? "stopped" : "complete",
                       T.ngone);
                vk_texture_slot_log(id);
            }
        }
    }
    if (sec0 && stopped) sec_peak(SEC_TP_BACKLOG, (uint64_t)backlog);   // slots still to resolve after this update
    if (movie_ns) movie_spent += plat_now_ns() - t0;
    T.sweep = sweep_lo + sweep_n;
    sync_copy();
    static uint64_t last_log;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f >= last_log + 1800) {
        last_log = f;
        rt_log("vk_texpool: frame %llu: %llu slots resolved, %llu descriptors written so far; %llu updates rewrote %llu "
               "slots that showed an image while earlier submissions were on the GPU (%s; %llu waited for it; submissions "
               "on the GPU then: mean %.2f, at most %llu); %llu updates in all",
               (unsigned long long)f, (unsigned long long)T.resolved, (unsigned long long)T.written,
               (unsigned long long)race_flushes, (unsigned long long)race_slots,
               T.ncopies > 1 ? "into a copy none of them binds" : "in place", (unsigned long long)race_waits,
               race_flushes ? (double)race_depth_sum / (double)race_flushes : 0.0, (unsigned long long)race_depth_max,
               (unsigned long long)n_updates);
        if (T.ncopies > 1)
            rt_log("vk_texpool: %d copies of the set: %llu switches, %llu waits for the GPU, %llu copies written whole",
                   T.ncopies, (unsigned long long)T.copy_switches, (unsigned long long)T.copy_waits,
                   (unsigned long long)T.copy_full);
    }
    vk_texture_unlock();
    sec_end(SEC_TP_UPDATE, sec0);
}

// REKARINA_SECTIONS, the 60-frame line: slots registered and those the pool has not resolved (racy reads; a diagnostic).
void vk_tpool_backlog(int *registered, int *unresolved) {
    int n = vk_texture_slot_count(), r = 0, u = 0;
    if (!T.reg) n = 0;
    else if (n > T.ntex) n = T.ntex;
    for (int id = 0; id < n; id++) {
        uint32_t reg = (uint32_t)(vk_texture_slot_token(id) >> 32);
        if (!reg) continue;
        r++;
        u += reg != T.reg[id] || T.dirty[id];
    }
    *registered = r, *unresolved = u;
}

// Submissions while no draw binds the pool (the title and the loading screen, long before the first scene frame) resolve
// the registered slots a piece at a time. The first scene frames then find them done, where they used to spend hundreds
// of milliseconds creating and uploading in plain view. The budget is what keeps the loading screen smooth; resolving
// them unbudgeted from the title on ran at 7 fps. REKARINA_TPOOL_PUMP_MS: the budget per submission, 0 off.
void vk_tpool_pump(void) {
    static uint32_t done_gen;
    if (pump_ms() <= 0 || !ready()) return;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (last_bind_frame && f < last_bind_frame + 30) return;   // a scene is on screen: its binds drive the updates
    uint32_t ep = vk_texture_epoch(), g = vk_texture_slots_gen();
    if (ep == T.epoch || (g == done_gen && !update_stopped)) return;
    T.epoch = ep;
    pumping = 1;
    update();
    pumping = 0;
    if (!update_stopped) done_gen = g;
}

// The submission's update of the set, which its first bind makes: done here ahead of binds that other threads record
// (vk_exec.c "Draw stretches on worker threads": the chunks' threads must find the set up to date and only bind it).
void vk_tpool_prepare(void) {
    if (!ready()) return;
    uint32_t ep = vk_texture_epoch();
    if (ep != T.epoch) {
        T.epoch = ep;
        update();
    }
}

// DEBUG-LIVECHECK: the pool is bound; the update before a submission's first bind must have been made in this
// submission (vk_sync.c vk_sync_submit has the case where it was not). Reported once a submission, with the slots
// whose views wait for a destruction that comes before this submission is done.
static void live_check_bind(void) {
    static volatile uint64_t said;
    uint64_t f = vk_exec_recording_fence();
    if (!f || f == T.upd_fence || __atomic_exchange_n(&said, f, __ATOMIC_RELAXED) == f) return;
    static volatile int32_t n_no, n_dead_subs;
    int n = vk_texture_slot_count(), dead = 0;
    if (n > T.ntex) n = T.ntex;
    vk_texture_lock();
    for (int id = 0; id < n; id++) {
        if (T.v2d[id] != T.dummy2d) dead += vk_live_check_use((uint64_t)(uintptr_t)T.v2d[id], "a texture pool slot bound without an update (2D view)", (uint64_t)id);
        if (T.v2da[id] != T.dummy2da) dead += vk_live_check_use((uint64_t)(uintptr_t)T.v2da[id], "a texture pool slot bound without an update (array view)", (uint64_t)id);
    }
    vk_texture_unlock();
    int k = plat_inc32(&n_no);
    if (dead) plat_inc32(&n_dead_subs);
    if (k <= 8 || dead || !(k & 255))
        rt_log("LIVE CHECK: the texture pool is bound in submission %llu, its last update was made in %llu: %d views in it wait "
               "for a destruction before this submission is done (%d such submissions so far, %d of them with such views; %u "
               "images gone and not taken in)", (unsigned long long)f, (unsigned long long)T.upd_fence, dead, k,
               (int)n_dead_subs, T.ngone);
}

void vk_tpool_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout) {
    if (!ready()) return;
    last_bind_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
    uint32_t ep = vk_texture_epoch();
    // A thread that records a chunk of a draw stretch only binds. The epoch can move while a submission is being
    // recorded (another thread's submit call bumps it before it waits for the submit lock: vk_backend.c submit_sync),
    // and the update it asks for would then run here, inside a chunk: the replay thread makes it at its next bind or
    // stretch (vk_tpool_prepare).
    extern _Thread_local int vk_par_worker;
    if (ep != T.epoch && !vk_par_worker) {
        T.epoch = ep;
        update();
    }
    if (__builtin_expect(vk_live_check_on(), 0)) live_check_bind();
    // The copy this submission binds remembers it: no update writes that copy until the GPU is past it.
    int k = __atomic_load_n(&T.cur, __ATOMIC_ACQUIRE);
    uint64_t f = vk_exec_recording_fence();
    if (!f) f = vk_sync_fence_issued() + 1;
    uint64_t was = __atomic_load_n(&T.copy_fence[k], __ATOMIC_RELAXED);
    while (was < f && !__atomic_compare_exchange_n(&T.copy_fence[k], &was, f, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {}
    VkDescriptorSet set = T.sets[k];
    vkCmdBindDescriptorSets(cb, bp, layout, GFX_POOL_SET, 1, &set, 0, NULL);
}

// DEBUG-WHONAMES (the device fault report): pool entries that show the image
void vk_tpool_who_names(uint64_t image) {
    if (__atomic_load_n(&T.state, __ATOMIC_ACQUIRE) <= 0 || !T.img) return;
    int n = vk_texture_slot_count(), shown = 0;
    if (n > T.ntex) n = T.ntex;
    for (int id = 0; id < n; id++)
        if ((uint64_t)(uintptr_t)T.img[id] == image && shown++ < 8)
            rt_log("  pool slot %d shows it (dirty %d, written for serial %u, serial now %u)", id, (int)T.dirty[id], T.reg[id],
                   (uint32_t)(vk_texture_slot_token(id) >> 32));
    rt_log("  pool: %d slots show it; %u images gone and not yet taken in", shown, T.ngone);
    if (!pw_ring) return;
    // the history: every write that gave a slot this image (newest first), and the write that slot got next
    uint64_t now = plat_now_ns();
    uint32_t have = pw_next < PW_N ? pw_next : PW_N, listed = 0;
    for (uint32_t k = 0; k < have && listed < 12; k++) {
        uint32_t i = (pw_next - 1 - k) % PW_N;
        if (pw_ring[i].image != image) continue;
        listed++;
        int id = pw_ring[i].id;
        uint32_t nx = PW_N;   // the slot's next write after this one
        for (uint32_t j = 0; j < k && nx == PW_N; j++) {
            uint32_t q = (pw_next - k + j) % PW_N;
            if (pw_ring[q].id == id) nx = q;
        }
        rt_log("  pool history: slot %d was given it %.1f ms before the report (update of submission %llu, view %#llx/%#llx%s); "
               "%s", id, (now - pw_ring[i].ns) / 1e6, (unsigned long long)pw_ring[i].fence,
               (unsigned long long)pw_ring[i].v2d, (unsigned long long)pw_ring[i].v2da, pw_ring[i].force ? ", forced" : "",
               nx == PW_N ? "NOT WRITTEN SINCE" : "written again after");
        if (nx != PW_N)
            rt_log("  pool history:   slot %d next: %.1f ms before the report, submission %llu, image %#llx view %#llx%s", id,
                   (now - pw_ring[nx].ns) / 1e6, (unsigned long long)pw_ring[nx].fence, (unsigned long long)pw_ring[nx].image,
                   (unsigned long long)pw_ring[nx].v2d, pw_ring[nx].force == 2 ? " (parked: the stand-in)" : "");
    }
    rt_log("  pool history: %u writes of it among the last %u", listed, have);
}

void vk_tpool_shutdown(void) {
    VkCtx *c = vk_ctx();
    if (T.state > 0 && c && c->device) {
        vkDestroyDescriptorPool(c->device, T.pool, NULL);
        vkDestroyDescriptorSetLayout(c->device, T.layout, NULL);
        vkDestroyDescriptorSetLayout(c->device, T.empty, NULL);
    }
    free(T.reg), free(T.img), free(T.dirty), free(T.v2d), free(T.v2da), free(T.gone);
    free(T.clog), free(T.seen[0]), free(T.seen[1]), free(T.seen[2]);
    memset(&T, 0, sizeof T);
}
