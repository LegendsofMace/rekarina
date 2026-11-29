// VRAM headroom: the next VMA block of a memory type is allocated on a background thread, not on the render thread.
//
// VMA places an allocation in an existing block of its memory type and allocates a new block (vkAllocateMemory, 32 to
// 256 MiB) only when none has room. On the render thread that took 8-19 ms per block, several times in the first
// minute of play while VRAM grows (textures from create_tex, mirrors). A new VkDeviceMemory made by any other thread
// (VMA's pfnAllocate callback) wakes this thread for its memory type, which it then checks every 500 ms. A check
// allocates half a default block of that type (the largest size VMA still places in blocks, not in dedicated memory).
// When a block has that much room the allocation lands there and is freed at once. When none has, VMA allocates a new
// block here, and the allocation stays as that block's anchor: VMA deletes an empty block at the next free of its
// type (VmaBlockVector::Free, "we have another empty block"), so a spare block left empty lasted until the next
// texture went. The previous anchor is freed then, which gives its half block to the render thread, so at most half
// a block per memory type is held back.
// Under VRAM pressure no headroom is kept: the spare block counts against the budget that decides whether a pool gets
// its VRAM mirror (vk_memory.c), so while use plus two blocks passes 85% of the budget the anchor goes and nothing new
// is allocated.
// REKARINA_VRAM_HEADROOM=0 turns it off.

#include <string.h>

#include "cfg.h"
#include "host.h"
#include "vk.h"
#include "platform/platform.h"

#define HR_PERIOD_MS 500
#define HR_SMALL_HEAP (1ull << 30)   // VMA_SMALL_HEAP_MAX_SIZE: smaller heaps use blocks of a heap eighth

static struct {
    int on, stop;
    PlatMutex lock;             // held around each top-up; vk_headroom_stop takes it before the allocator goes
    int started;
    PlatEvent ev;               // auto-reset: another thread allocated, or stop
    volatile uint32_t tid;      // the headroom thread's id
    volatile int64_t types;    // memory types a thread other than this one allocated device memory of
    volatile int64_t made;     // blocks this thread brought in
    volatile int64_t other;    // device memory of 32 MiB or more other threads allocated (VMA blocks, large dedicated)
    VmaAllocation anchor[64]; // per memory type: the half block that keeps the newest spare block from being deleted
} H;

// Every VkDeviceMemory VMA makes and frees, by memory type (vk_mem_churn): a block made and freed again within frames
// costs a driver allocation each time (3 to 5 ms for 64 MiB of host memory in a 16 GB player's log) and its commit.
static volatile int64_t mk_n[64], mk_b[64], fr_n[64], fr_b[64];

static void VKAPI_PTR on_free(VmaAllocator a, uint32_t type, VkDeviceMemory m, VkDeviceSize size, void *user) {
    (void)a, (void)m, (void)user;
    if (type < 64) plat_inc64(&fr_n[type]), plat_add64(&fr_b[type], (int64_t)size);
}

void vk_mem_churn(uint32_t type, int64_t *made, int64_t *made_bytes, int64_t *freed, int64_t *freed_bytes) {
    *made = type < 64 ? mk_n[type] : 0, *made_bytes = type < 64 ? mk_b[type] : 0;
    *freed = type < 64 ? fr_n[type] : 0, *freed_bytes = type < 64 ? fr_b[type] : 0;
}

static void VKAPI_PTR on_allocate(VmaAllocator a, uint32_t type, VkDeviceMemory m, VkDeviceSize size, void *user) {
    (void)a, (void)m, (void)size, (void)user;
    if (type < 64) plat_inc64(&mk_n[type]), plat_add64(&mk_b[type], (int64_t)size);
    if (!H.on || type >= 64) return;
    if (plat_thread_id() == H.tid) {
        plat_inc64(&H.made);
        return;
    }
    if (size >= 32ull << 20) plat_inc64(&H.other);
    plat_or64(&H.types, (int64_t)(1ull << type));
    plat_event_set(&H.ev);
}

const VmaDeviceMemoryCallbacks *vk_headroom_callbacks(void) {
    static const VmaDeviceMemoryCallbacks cb = {.pfnAllocate = on_allocate, .pfnFree = on_free};
    // Off for OoT unless REKARINA_VRAM_HEADROOM=1: with the thread on, the first vkBindImageMemory onto pool
    // memory in a scene's first frame took 80-110 ms (measured five times, 190-245 ms for that frame against 124-138 ms
    // without the thread), and the frames over 25, 50 and 100 ms of the first half minute came out the same either way.
#ifdef GAME_OOT
    H.on = cfg_get("REKARINA_VRAM_HEADROOM") && cfg_bool("REKARINA_VRAM_HEADROOM");
#else
    H.on = !cfg_get("REKARINA_VRAM_HEADROOM") || cfg_bool("REKARINA_VRAM_HEADROOM");
#endif
    return &cb;   // the counts for vk_mem_churn always; on_allocate does the headroom's work only when it is on
}

static VkDeviceSize block_size(const VkCtx *c, uint32_t type) {
    VkDeviceSize heap = c->mem_props.memoryHeaps[c->mem_props.memoryTypes[type].heapIndex].size;
    return heap <= HR_SMALL_HEAP ? heap / 8 : 256ull << 20;   // VMA's default preferredLargeHeapBlockSize
}

static int room(const VkCtx *c, uint32_t type, VkDeviceSize block) {
    VmaBudget b[VK_MAX_MEMORY_HEAPS];
    vmaGetHeapBudgets(c->vma, b);
    const VmaBudget *h = &b[c->mem_props.memoryTypes[type].heapIndex];
    return h->budget && h->usage + 2 * block <= h->budget / 100 * 85;
}

static void drop_anchor(const VkCtx *c, uint32_t type) {
    if (H.anchor[type]) vmaFreeMemory(c->vma, H.anchor[type]);
    H.anchor[type] = NULL;
}

static void top_up(const VkCtx *c, uint32_t type) {
    VkDeviceSize block = block_size(c, type);
    if (!room(c, type, block)) {
        drop_anchor(c, type);
        return;
    }
    VkMemoryRequirements req = {.size = block / 2, .alignment = 256, .memoryTypeBits = 1u << type};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_UNKNOWN};
    VmaAllocation a;
    int64_t before = H.made;
    uint64_t t0 = plat_now_ns();   // DEBUG-HRTIME
    if (vmaAllocateMemory(c->vma, &req, &ai, &a, NULL) != VK_SUCCESS) return;
    uint64_t t1 = plat_now_ns();
    if (H.made == before) {   // there was room
        vmaFreeMemory(c->vma, a);
        if (plat_now_ns() - t0 > 2000000)
            rt_log("HRTIME type %u: room, allocate %.2f ms free %.2f ms at %.3f s", type, (t1 - t0) / 1e6, (plat_now_ns() - t1) / 1e6, t0 / 1e9);
        return;
    }
    rt_log("HRTIME type %u: new block, allocate %.2f ms at %.3f s", type, (t1 - t0) / 1e6, t0 / 1e9);
    drop_anchor(c, type);
    H.anchor[type] = a;
    static volatile int32_t logged;
    if (plat_inc32(&logged) <= 32)
        rt_log("vk: headroom: a %.0f MiB block of memory type %u allocated ahead (%lld so far; %lld allocations of 32 MiB "
               "or more on other threads)", (double)block / 1048576.0, type, (long long)H.made, (long long)H.other);
}

static void headroom_main(void *arg) {
    (void)arg;
    __atomic_store_n(&H.tid, plat_thread_id(), __ATOMIC_RELEASE);
    // Below normal; REKARINA_HEADROOM_PRIO=normal was tried against the slow binds of a scene's first frame and changed
    // nothing (vk_headroom_callbacks).
    {
        const char *e = cfg_get("REKARINA_HEADROOM_PRIO");
        if (!e || strcmp(e, "normal")) plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    }
    uint64_t watch = 0;   // memory types seen so far
    for (;;) {
        if (watch) plat_event_wait_ns(&H.ev, (uint64_t)HR_PERIOD_MS * 1000000u);
        else plat_event_wait(&H.ev);
        watch |= (uint64_t)plat_xchg64(&H.types, 0);
        plat_mutex_lock(&H.lock);
        const VkCtx *c = H.stop ? NULL : vk_ctx();
        for (uint32_t t = 0; c && t < c->mem_props.memoryTypeCount && t < 64; t++) {
            if (!(watch >> t & 1)) continue;
            // REKARINA_HEADROOM_GAP=1: between submissions only (a test)
            extern volatile int32_t vk_exec_busy;
            static int gap = -1;
            if (gap < 0) gap = rt_knob("HEADROOM_GAP", "0");   // tried, no gain: the first bind stayed slow
            for (int i = 0; gap && i < 2000 && __atomic_load_n(&vk_exec_busy, __ATOMIC_ACQUIRE); i++) plat_sleep_ns(250000);
            top_up(c, t);
        }
        int stop = H.stop;
        if (stop && (c = vk_ctx()))
            for (uint32_t t = 0; t < 64; t++) drop_anchor(c, t);
        plat_mutex_unlock(&H.lock);
        if (stop) return;
    }
}

// Before the allocator is destroyed: waits for a running top-up, frees the anchors, and the thread allocates no more.
void vk_headroom_stop(void) {
    if (!H.started) return;
    plat_mutex_lock(&H.lock);
    H.stop = 1;
    const VkCtx *c = vk_ctx();
    for (uint32_t t = 0; c && t < 64; t++) drop_anchor(c, t);
    plat_mutex_unlock(&H.lock);
    plat_event_set(&H.ev);
}

void vk_headroom_start(void) {
    if (!H.on || H.started) return;
    plat_mutex_init(&H.lock);
    plat_event_init(&H.ev, 0, 0);
    if (!plat_thread_spawn(headroom_main, NULL, "vk headroom", 0)) {
        H.on = 0;
        rt_log("vk: headroom: no thread, new VMA blocks stay on the allocating thread");
        return;
    }
    H.started = 1;
    rt_log("vk: headroom: the next VMA block of each memory type in use is allocated on a background thread "
           "(REKARINA_VRAM_HEADROOM=0 turns it off)");
}
