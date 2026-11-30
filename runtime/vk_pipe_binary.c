// The game's own store of compiled pipelines (VK_KHR_pipeline_binary): pipeline-binaries.bin beside pipeline-cache.bin.
//
// AMD's Windows driver for RDNA 1 and 2 (its own shader compiler) built every entry-step pipeline again at each start: an
// RX 6800 6,491 in about 390 s at three starts in a row, an RX 6600 8,764 of 10,207 in 304 s, this PC's integrated Radeon
// about 115 s at each of six starts, while pipeline-cache.bin kept its size (2026-11-26/27). The driver found 1,443 of
// the RX 6600's 10,207 builds in the cache (vk_device.c, the creation feedback): what it keeps there is not what it
// builds. With this extension the driver hands its compiled pipeline over as binaries and builds a pipeline from them
// again, so the game keeps them itself: a build the store does not hold asks for them (VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR)
// and appends them, keyed by the driver's own key for the create info (vkGetPipelineKeyKHR); a build the store holds is
// made from them. The file names the driver's global key: a new driver or card starts it empty.
//
// REKARINA_PIPE_BINARY=0|1 (default 1 on AMD's Windows driver, both its branches, hw_policy.c amd_prop; 0 elsewhere): on asks the device
// for VK_KHR_pipeline_binary and VK_KHR_maintenance5 (vk_device.c create_device). An RX 6600's second start with it
// (2.0.0-rc.12, 2026-11-27): 10,283 pipelines made from the store and 7 built, a 329 MiB file, the entry step's last
// build returned after 1.2 s where it took 304 s without it. NVIDIA's own disk cache keeps everything already, so there
// it stays off (a 6 GB file for nothing). Whole pipelines only: a stage library or a pipeline linked from libraries takes
// the usual way (vk_create_graphics).
//
// The file: a header (magic, version, the global key) and records, each: a magic word, the pipeline's key, the number of
// binaries, then per binary its key and its data. The file is read through a read-only view, which keeps others from
// writing it, so a run's new records go to pipeline-binaries.new and the next start appends them to the file before it
// opens the view. A record cut short (a process that ended in the middle of a write) ends what is read.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "hw_policy.h"
#include "platform/platform.h"
#include "vk.h"

#define PB_MAGIC "RKPBIN01"
#define PB_REC 0x31524250u   // "PBR1"
#define PB_KEY VK_MAX_PIPELINE_BINARY_KEY_SIZE_KHR
#ifdef _WIN32   // the files pass 2 GiB on a card whose binaries are large: 64-bit offsets
#define pb_seek(f, o, w) _fseeki64(f, (long long)(o), w)
#define pb_tell(f) _ftelli64(f)
#else
#define pb_seek(f, o, w) fseeko(f, (off_t)(o), w)
#define pb_tell(f) ftello(f)
#endif

typedef struct {
    uint8_t key[PB_KEY];
    uint64_t at;   // the record's offset in the file
} PbSlot;

static struct {
    int on;                     // -1 not decided; 0 off; 1 on (the device has the extension)
    int wanted;                 // REKARINA_PIPE_BINARY
    PlatMutex lock;
    char path[PLAT_PATH_MAX * 2], newpath[PLAT_PATH_MAX * 2 + 8];
    PlatView *view;             // the file as it was at the start, read-only
    const uint8_t *data;
    uint64_t size;              // the view's size
    PbSlot *slot;               // open addressing over the view's records
    uint32_t mask, n;
    FILE *out;                  // this run's records: pipeline-binaries.new (opened at the first one)
    uint8_t global[PB_KEY];
    uint32_t global_size;
    PFN_vkCreatePipelineBinariesKHR create;
    PFN_vkDestroyPipelineBinaryKHR destroy;
    PFN_vkGetPipelineKeyKHR key;
    PFN_vkGetPipelineBinaryDataKHR data_of;
    PFN_vkReleaseCapturedPipelineDataKHR release;
    volatile int64_t hits, misses, stored, failed, bytes_out;
    uint64_t max_bytes;         // REKARINA_PIPE_BINARY_MAX_MB: the file and this run's records stop growing past it
    int full_said;
} PB = {.on = -1, .wanted = -1, .lock = PLAT_MUTEX_INIT};

int vk_pbin_wanted(void) {
    // On by default on AMD's Windows driver (hw_policy.c amd_prop, decided at the start of vk_device.c create_device): its
    // RDNA 1 / 2 branch (amd_sc) since 2.0.0-rc.13, and its LLPC branch (RX 7000 / 9000) since 2.0.5: an RX 9060 XT found
    // 181 of 11,455 graphics pipelines in the driver's cache at each start and built the rest for about ten minutes, and
    // with pipe_binary = 1 its second start was quick (a player, 2026-11-30).
    if (PB.wanted < 0) PB.wanted = rt_knob("PIPE_BINARY", hw_pol.amd_prop ? "1" : "0") != 0;
    return PB.wanted;
}

static uint32_t key_hash(const uint8_t *k) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < PB_KEY; i++) h = (h ^ k[i]) * 16777619u;
    return h;
}

static void slot_put(const uint8_t *k, uint64_t at) {
    if ((PB.n + 1) * 2 > PB.mask + 1) {
        uint32_t cap = PB.mask ? (PB.mask + 1) * 2 : 4096;
        PbSlot *t = calloc(cap, sizeof *t), *old = PB.slot;
        if (!t) return;
        uint32_t om = PB.mask;
        PB.slot = t, PB.mask = cap - 1, PB.n = 0;
        for (uint32_t i = 0; old && i <= om; i++)
            if (old[i].at) slot_put(old[i].key, old[i].at);
        free(old);
    }
    uint32_t i = key_hash(k) & PB.mask;
    while (PB.slot[i].at && memcmp(PB.slot[i].key, k, PB_KEY)) i = (i + 1) & PB.mask;
    if (!PB.slot[i].at) PB.n++;
    memcpy(PB.slot[i].key, k, PB_KEY), PB.slot[i].at = at;
}

static uint64_t slot_find(const uint8_t *k) {
    if (!PB.slot) return 0;
    for (uint32_t i = key_hash(k) & PB.mask; PB.slot[i].at; i = (i + 1) & PB.mask)
        if (!memcmp(PB.slot[i].key, k, PB_KEY)) return PB.slot[i].at;
    return 0;
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

// One record at off within the view: 1 and its end, 0 when it is cut short or not a record.
static int record_at(uint64_t off, uint64_t *next) {
    if (off + 4 + PB_KEY + 4 > PB.size || rd32(PB.data + off) != PB_REC) return 0;
    uint64_t p = off + 4 + PB_KEY;
    uint32_t n = rd32(PB.data + p);
    p += 4;
    if (!n || n > 64) return 0;
    for (uint32_t i = 0; i < n; i++) {
        if (p + 4 + PB_KEY + 8 > PB.size) return 0;
        uint32_t ks = rd32(PB.data + p);
        uint64_t ds = rd64(PB.data + p + 4 + PB_KEY);
        if (!ks || ks > PB_KEY || ds > (1ull << 30) || p + 4 + PB_KEY + 8 + ds > PB.size) return 0;
        p += 4 + PB_KEY + 8 + ds;
    }
    *next = p;
    return 1;
}

// The last run's records (pipeline-binaries.new, a header and records) appended to pipeline-binaries.bin when both
// name the same global key, or taking its place when the file names another or is missing; then removed.
static void merge_new(void) {
    FILE *in = fopen(PB.newpath, "rb");
    if (!in) return;
    const long head = 8 + 4 + PB_KEY;
    uint8_t h1[8 + 4 + PB_KEY], h2[8 + 4 + PB_KEY];
    int ok = fread(h1, 1, sizeof h1, in) == sizeof h1 && !memcmp(h1, PB_MAGIC, 8) && rd32(h1 + 8) == PB.global_size &&
             !memcmp(h1 + 12, PB.global, PB.global_size);
    FILE *out = NULL;
    if (ok) {
        out = fopen(PB.path, "r+b");
        int same = out && fread(h2, 1, sizeof h2, out) == sizeof h2 && !memcmp(h1, h2, sizeof h1);
        if (out && !same) fclose(out), out = NULL;
        if (!out && (out = fopen(PB.path, "wb"))) fwrite(h1, 1, sizeof h1, out);   // a new file with the new header
        else if (out) pb_seek(out, 0, SEEK_END);
    }
    uint64_t moved = 0, whole = 0;
    if (out) {   // the whole records only: the game ends without closing the file, so its end may be cut
        pb_seek(in, 0, SEEK_END);
        uint64_t len = (uint64_t)pb_tell(in), at = (uint64_t)head;
        for (;;) {
            uint8_t rh[4 + PB_KEY + 4];
            if (at + sizeof rh > len || pb_seek(in, at, SEEK_SET) || fread(rh, 1, sizeof rh, in) != sizeof rh ||
                rd32(rh) != PB_REC || !rd32(rh + 4 + PB_KEY) || rd32(rh + 4 + PB_KEY) > 64)
                break;
            uint64_t p = at + sizeof rh;
            uint32_t n = rd32(rh + 4 + PB_KEY), i = 0;
            for (; i < n; i++) {
                uint8_t bh[4 + PB_KEY + 8];
                if (p + sizeof bh > len || pb_seek(in, p, SEEK_SET) || fread(bh, 1, sizeof bh, in) != sizeof bh) break;
                uint64_t ds = rd64(bh + 4 + PB_KEY);
                if (ds > (1ull << 30) || p + sizeof bh + ds > len) break;
                p += sizeof bh + ds;
            }
            if (i < n) break;
            at = p;
        }
        whole = at - (uint64_t)head;
        static uint8_t buf[1 << 20];
        pb_seek(in, head, SEEK_SET);
        while (moved < whole) {
            size_t want = whole - moved < sizeof buf ? (size_t)(whole - moved) : sizeof buf, got = fread(buf, 1, want, in);
            if (!got) break;
            fwrite(buf, 1, got, out), moved += got;
        }
        fclose(out);
    }
    fclose(in);
    plat_file_delete(PB.newpath);
    if (moved) rt_log("vk: pipeline binaries: the last run's %.1f MiB added to %s", moved / 1048576.0, PB.path);
}

static void store_open(VkDevice d) {
    char exe[PLAT_PATH_MAX * 2];
    int n = plat_exe_path(exe, sizeof exe);
    char *cut = n && n < (int)sizeof exe ? plat_last_sep(exe) : NULL;
    if (!cut) return;
    *cut = 0;
    snprintf(PB.path, sizeof PB.path, "%s/pipeline-binaries.bin", exe);
    snprintf(PB.newpath, sizeof PB.newpath, "%s/pipeline-binaries.new", exe);
    VkPipelineBinaryKeyKHR g = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    if (PB.key(d, NULL, &g) != VK_SUCCESS || !g.keySize || g.keySize > PB_KEY) return;
    memcpy(PB.global, g.key, g.keySize), PB.global_size = g.keySize;
    merge_new();
    const void *data = NULL;
    uint64_t size = 0;
    PB.view = plat_view_open(PB.path, &data, &size);
    const uint64_t head = 8 + 4 + PB_KEY;
    if (PB.view && size >= head && !memcmp(data, PB_MAGIC, 8) && rd32((const uint8_t *)data + 8) == PB.global_size &&
        !memcmp((const uint8_t *)data + 12, PB.global, PB.global_size)) {
        PB.data = data, PB.size = size;
        uint64_t off = head, next;
        while (record_at(off, &next)) slot_put(PB.data + off + 4, off), off = next;
        rt_log("vk: pipeline binaries: %u pipelines in %s (%.1f MiB)%s", PB.n, PB.path, size / 1048576.0,
               off < size ? ", a record cut short at its end" : "");
    } else {
        if (PB.view) plat_view_close(PB.view, 0), PB.view = NULL;
        if (size) rt_log("vk: pipeline binaries: %s was written for another driver or card: started anew", PB.path);
    }
}

void vk_pbin_init(VkDevice d) {   // vk_device.c, after the device was made with the extension
    PB.create = (PFN_vkCreatePipelineBinariesKHR)vkGetDeviceProcAddr(d, "vkCreatePipelineBinariesKHR");
    PB.destroy = (PFN_vkDestroyPipelineBinaryKHR)vkGetDeviceProcAddr(d, "vkDestroyPipelineBinaryKHR");
    PB.key = (PFN_vkGetPipelineKeyKHR)vkGetDeviceProcAddr(d, "vkGetPipelineKeyKHR");
    PB.data_of = (PFN_vkGetPipelineBinaryDataKHR)vkGetDeviceProcAddr(d, "vkGetPipelineBinaryDataKHR");
    PB.release = (PFN_vkReleaseCapturedPipelineDataKHR)vkGetDeviceProcAddr(d, "vkReleaseCapturedPipelineDataKHR");
    PB.on = 0;
    if (!PB.create || !PB.destroy || !PB.key || !PB.data_of || !PB.release) {
        rt_log("vk: pipeline binaries: the driver lacks a function of VK_KHR_pipeline_binary: off");
        return;
    }
    store_open(d);
    PB.on = PB.global_size != 0;
    {   // NVIDIA's binaries came to about 2.1 MiB a pipeline (3,141 pipelines, 6,576 MiB, 2026-11-27); AMD's are not known
        const char *e = cfg_get("REKARINA_PIPE_BINARY_MAX_MB");
        long long mb = e && *e ? atoll(e) : 8192;
        PB.max_bytes = (uint64_t)(mb > 0 ? mb : 8192) << 20;
    }
    rt_log("vk: pipeline binaries %s (REKARINA_PIPE_BINARY)", PB.on ? "on: compiled pipelines are kept in the game folder" : "off: no global key");
}

int vk_pbin_on(void) { return PB.on > 0; }

// Appends a record: the pipeline's key and its binaries' keys and data. Under PB.lock.
static void append(const uint8_t *pkey, uint32_t n, const VkPipelineBinaryKeyKHR *keys, void *const *data, const size_t *size) {
    if (!PB.out) {
        PB.out = fopen(PB.newpath, "wb");
        if (!PB.out) return;
        uint8_t head[8 + 4 + PB_KEY] = {0};
        memcpy(head, PB_MAGIC, 8), memcpy(head + 8, &PB.global_size, 4), memcpy(head + 12, PB.global, PB.global_size);
        fwrite(head, 1, sizeof head, PB.out);
    }
    uint32_t m = PB_REC;
    fwrite(&m, 4, 1, PB.out), fwrite(pkey, 1, PB_KEY, PB.out), fwrite(&n, 4, 1, PB.out);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t k[PB_KEY] = {0};
        uint32_t ks = keys[i].keySize;
        uint64_t ds = size[i];
        memcpy(k, keys[i].key, ks <= PB_KEY ? ks : PB_KEY);
        fwrite(&ks, 4, 1, PB.out), fwrite(k, 1, PB_KEY, PB.out), fwrite(&ds, 8, 1, PB.out), fwrite(data[i], 1, size[i], PB.out);
        plat_add64(&PB.bytes_out, (int64_t)(4 + PB_KEY + 8 + ds));
    }
}

void vk_pbin_flush(void) {   // vk_pipeline_save
    if (!vk_pbin_on()) return;
    plat_mutex_lock(&PB.lock);
    if (PB.out) fflush(PB.out);
    long long h = PB.hits, m = PB.misses, s = PB.stored, f = PB.failed, b = PB.bytes_out;
    plat_mutex_unlock(&PB.lock);
    static long long said;
    if (h + m != said && (said = h + m))
        rt_log("vk: pipeline binaries: %lld pipelines made from the store, %lld built (%lld kept, %.1f MiB written), %lld "
               "taken the usual way after a failure", h, m, s, b / 1048576.0, f);
}

// The driver's key for this create info (the same structure the creation gets, without the capture flag).
static int key_of(VkDevice d, const void *ci, uint8_t out[PB_KEY]) {
    VkPipelineCreateInfoKHR pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_INFO_KHR, .pNext = (void *)ci};
    VkPipelineBinaryKeyKHR k = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
    if (PB.key(d, &pc, &k) != VK_SUCCESS || !k.keySize || k.keySize > PB_KEY) return 0;
    memset(out, 0, PB_KEY);
    memcpy(out, k.key, k.keySize);
    return 1;
}

// The binaries of a stored record, made in the driver; 0 when there is none or the driver refuses them.
static uint32_t binaries_from_store(VkDevice d, const uint8_t *pkey, VkPipelineBinaryKHR *out, uint32_t max) {
    uint64_t at = slot_find(pkey);
    if (!at) return 0;
    uint64_t p = at + 4 + PB_KEY;
    uint32_t n = rd32(PB.data + p);
    p += 4;
    if (n > max) return 0;
    VkPipelineBinaryKeyKHR keys[64];
    VkPipelineBinaryDataKHR data[64];
    for (uint32_t i = 0; i < n; i++) {
        keys[i] = (VkPipelineBinaryKeyKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR, .keySize = rd32(PB.data + p)};
        memcpy(keys[i].key, PB.data + p + 4, PB_KEY);
        uint64_t ds = rd64(PB.data + p + 4 + PB_KEY);
        data[i] = (VkPipelineBinaryDataKHR){.dataSize = (size_t)ds, .pData = (void *)(PB.data + p + 4 + PB_KEY + 8)};
        p += 4 + PB_KEY + 8 + ds;
    }
    VkPipelineBinaryKeysAndDataKHR kd = {.binaryCount = n, .pPipelineBinaryKeys = keys, .pPipelineBinaryData = data};
    VkPipelineBinaryCreateInfoKHR bci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR, .pKeysAndDataInfo = &kd};
    VkPipelineBinaryHandlesInfoKHR hi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR,
                                         .pipelineBinaryCount = n, .pPipelineBinaries = out};
    return PB.create(d, &bci, NULL, &hi) == VK_SUCCESS ? n : 0;
}

// After a build with the capture flag: its binaries appended to the store, the captured data let go.
static void keep(VkDevice d, VkPipeline p, const uint8_t *pkey) {
    VkPipelineBinaryCreateInfoKHR bci = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_CREATE_INFO_KHR, .pipeline = p};
    VkPipelineBinaryHandlesInfoKHR hi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_HANDLES_INFO_KHR};
    VkPipelineBinaryKHR h[64];
    uint32_t n = 0;
    if (PB.create(d, &bci, NULL, &hi) == VK_SUCCESS && hi.pipelineBinaryCount && hi.pipelineBinaryCount <= 64) {
        hi.pPipelineBinaries = h;
        if (PB.create(d, &bci, NULL, &hi) == VK_SUCCESS) n = hi.pipelineBinaryCount;
    }
    VkPipelineBinaryKeyKHR keys[64];
    void *data[64] = {0};
    size_t size[64] = {0};
    uint32_t got = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPipelineBinaryDataInfoKHR di = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_DATA_INFO_KHR, .pipelineBinary = h[i]};
        keys[i] = (VkPipelineBinaryKeyKHR){.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_KEY_KHR};
        if (PB.data_of(d, &di, &keys[i], &size[i], NULL) == VK_SUCCESS && size[i] && (data[i] = malloc(size[i])) &&
            PB.data_of(d, &di, &keys[i], &size[i], data[i]) == VK_SUCCESS)
            got++;
    }
    uint64_t bytes = 0;
    for (uint32_t i = 0; i < got; i++) bytes += size[i];
    if (n && got == n) {
        plat_mutex_lock(&PB.lock);
        if (PB.size + (uint64_t)PB.bytes_out + bytes <= PB.max_bytes) append(pkey, n, keys, data, size), plat_inc64(&PB.stored);
        else if (!PB.full_said++)
            rt_log("vk: pipeline binaries: the store is at its limit of %llu MiB (REKARINA_PIPE_BINARY_MAX_MB): no more added",
                   (unsigned long long)(PB.max_bytes >> 20));
        plat_mutex_unlock(&PB.lock);
    }
    for (uint32_t i = 0; i < n; i++) free(data[i]), PB.destroy(d, h[i], NULL);
    VkReleaseCapturedPipelineDataInfoKHR ri = {.sType = VK_STRUCTURE_TYPE_RELEASE_CAPTURED_PIPELINE_DATA_INFO_KHR, .pipeline = p};
    PB.release(d, &ri, NULL);
}

// A whole graphics or compute pipeline through the store (vk_create_graphics / vk_create_compute when vk_pbin_on).
// compute: ci is a VkComputePipelineCreateInfo, else a VkGraphicsPipelineCreateInfo. Returns VK_ERROR_UNKNOWN without
// a pipeline when the caller should take the usual way.
VkResult vk_pbin_create(VkDevice d, VkPipelineCache cache, const void *ci, int compute, VkPipeline *p) {
    uint8_t pkey[PB_KEY];
    if (!key_of(d, ci, pkey)) return VK_ERROR_UNKNOWN;
    VkPipelineBinaryKHR h[64];
    uint32_t n = PB.data ? binaries_from_store(d, pkey, h, 64) : 0;
    VkResult r;
    if (n) {   // made from the stored binaries: no compile
        VkPipelineBinaryInfoKHR bi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_BINARY_INFO_KHR, .binaryCount = n, .pPipelineBinaries = h};
        if (compute) {
            VkComputePipelineCreateInfo c = *(const VkComputePipelineCreateInfo *)ci;
            bi.pNext = c.pNext, c.pNext = &bi;
            r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &c, NULL, p);
        } else {
            VkGraphicsPipelineCreateInfo g = *(const VkGraphicsPipelineCreateInfo *)ci;
            bi.pNext = g.pNext, g.pNext = &bi;
            r = vkCreateGraphicsPipelines(d, VK_NULL_HANDLE, 1, &g, NULL, p);
        }
        for (uint32_t i = 0; i < n; i++) PB.destroy(d, h[i], NULL);
        if (r == VK_SUCCESS) {
            plat_inc64(&PB.hits);
            return r;
        }
        plat_inc64(&PB.failed);
        *p = VK_NULL_HANDLE;
        return VK_ERROR_UNKNOWN;
    }
    // built, with the capture flag (the flags move into VkPipelineCreateFlags2CreateInfo, which then replaces them)
    VkPipelineCreateFlags2CreateInfo f2 = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO};
    if (compute) {
        VkComputePipelineCreateInfo c = *(const VkComputePipelineCreateInfo *)ci;
        f2.flags = (VkPipelineCreateFlags2)c.flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR, f2.pNext = c.pNext, c.pNext = &f2;
        r = vkCreateComputePipelines(d, cache, 1, &c, NULL, p);
    } else {
        VkGraphicsPipelineCreateInfo g = *(const VkGraphicsPipelineCreateInfo *)ci;
        f2.flags = (VkPipelineCreateFlags2)g.flags | VK_PIPELINE_CREATE_2_CAPTURE_DATA_BIT_KHR, f2.pNext = g.pNext, g.pNext = &f2;
        r = vkCreateGraphicsPipelines(d, cache, 1, &g, NULL, p);
    }
    if (r != VK_SUCCESS) {
        plat_inc64(&PB.failed);
        *p = VK_NULL_HANDLE;
        return VK_ERROR_UNKNOWN;
    }
    plat_inc64(&PB.misses);
    keep(d, *p, pkey);
    return r;
}
