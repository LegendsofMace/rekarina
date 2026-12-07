// Vulkan instance, physical device choice, logical device, VMA, timeline semaphore and the validation messenger.
// Ported from LAS Recomp, runtime/nvn/vulkan/device.c:33-330
// (https://github.com/peiikai/LASRecomp @ da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai),
// without SDL. The VMA implementation is runtime/vk_vma.cpp (VMA is C++ only).
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "hw_policy.h"
#include "nvn_api.h"
#include "vk.h"
#include "platform/platform.h"
#include "vk_dlaa.h"
#include "vk_fsr3own.h"
#include "vk_fg.h"
#include "vk_dlssg.h"
#include "vk_reflex.h"

static uint32_t g_gfx_queues = 1;   // queues the graphics family offers (pick_device)
static uint32_t g_awb_queues;       // queues the compute-only family offers (pick_device)

static VkCtx g_vk;
static int g_ready;
static PlatMutex g_lock = PLAT_MUTEX_INIT;

static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    int err = (sev & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    if (err) plat_inc32(&g_vk.validation_errors);
    static volatile int32_t logged;
    if (plat_inc32(&logged) <= 500) rt_log("vk validation %s: %s", err ? "error" : "warning", d->pMessage);
    return VK_FALSE;
}

// ---- address bindings (VK_EXT_device_address_binding_report; REKARINA_VK_ADDR_REPORT=0 turns it off)
// A device fault gives the GPU address of the bad access and nothing else. Pool buffers are known by their device
// address (vk_memory.c vk_mem_fault_report); images and the runtime's other buffers are not, and the faults of Castle
// Town Market all read "an address in no pool buffer" (2026-11-12). With this extension the driver reports every image
// and buffer's address range when it binds and unbinds memory: the last AB_N of those events are kept, and a fault
// lists the ones around its address with their age and what the runtime called the object (vk_addr_label).
#define AB_N (1u << 17)
#define AL_N (1u << 16)
typedef struct { uint64_t base, size, handle, t_ns; uint32_t type; uint8_t bind; } AddrEv;
typedef struct { uint64_t handle; char text[248]; } AddrLabel;   // DEBUG-IMGWATCH: 88 cut the notes short   // the label, then its notes (vk_addr_note)
static AddrEv *ab_ring;
static AddrLabel *ab_labels;
static uint32_t ab_next;
static int ab_want = -1;
static PlatMutex ab_lock = PLAT_MUTEX_INIT;
static VkDebugUtilsMessengerEXT ab_messenger;

static int addr_report_wanted(void) {
    if (ab_want < 0) {
        const char *e = cfg_get("REKARINA_VK_ADDR_REPORT");
        ab_want = !(e && *e == '0');
    }
    return ab_want;
}

static VKAPI_ATTR VkBool32 VKAPI_CALL addr_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                              const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)sev, (void)user;
    if (!(type & VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT) || !ab_ring) return VK_FALSE;
    for (const VkBaseInStructure *p = d->pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_DEVICE_ADDRESS_BINDING_CALLBACK_DATA_EXT) continue;
        const VkDeviceAddressBindingCallbackDataEXT *b = (const VkDeviceAddressBindingCallbackDataEXT *)p;
        plat_mutex_lock(&ab_lock);
        ab_ring[ab_next++ % AB_N] = (AddrEv){b->baseAddress, b->size, d->objectCount ? d->pObjects[0].objectHandle : 0, plat_now_ns(),
                                             d->objectCount ? (uint32_t)d->pObjects[0].objectType : 0,
                                             b->bindingType == VK_DEVICE_ADDRESS_BINDING_TYPE_BIND_EXT};
        plat_mutex_unlock(&ab_lock);
    }
    return VK_FALSE;
}

void vk_addr_label(uint64_t handle, const char *fmt, ...) {
    if (!ab_labels || !handle) return;
    AddrLabel l = {.handle = handle};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(l.text, sizeof l.text, fmt, ap);
    va_end(ap);
    plat_mutex_lock(&ab_lock);
    ab_labels[(handle * 0x9E3779B97F4A7C15ull) >> 48] = l;   // one label per bucket: a later object may take it
    plat_mutex_unlock(&ab_lock);
}

// What became of a labelled object, appended to its label while there is room: a texture image's end and whether it was
// parked, held or freed, its drop from the park and its adoption by a new texture, each with the frame (vk_texture.c
// destroy_tex, park_drop, adopt_released). The fault report then says what each image that lay at the address went
// through and when, against the report's own frame.
void vk_addr_note(uint64_t handle, const char *fmt, ...) {
    if (!ab_labels || !handle) return;
    char add[32];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(add, sizeof add, fmt, ap);
    va_end(ap);
    plat_mutex_lock(&ab_lock);
    AddrLabel *l = &ab_labels[(handle * 0x9E3779B97F4A7C15ull) >> 48];
    if (l->handle != handle) *l = (AddrLabel){.handle = handle};
    size_t n = strlen(l->text);
    if (n + 1 < sizeof l->text) snprintf(l->text + n, sizeof l->text - n, "%s", add);
    plat_mutex_unlock(&ab_lock);
}

// DEBUG-USECHECK: an image's label and notes into out (vk_usecheck.c); 0 when the handle has none.
int vk_addr_label_get(uint64_t handle, char *out, size_t n) {
    if (!ab_labels || !handle || !n) return 0;
    plat_mutex_lock(&ab_lock);
    const AddrLabel *l = &ab_labels[(handle * 0x9E3779B97F4A7C15ull) >> 48];
    int have = l->handle == handle && l->text[0];
    if (have) snprintf(out, n, "%s", l->text);
    plat_mutex_unlock(&ab_lock);
    return have;
}

// DEBUG-IMGWATCH: an image's label and notes, logged (vk_texture.c vk_texture_reap_check).
void vk_addr_label_print(uint64_t handle) {
    if (!ab_labels || !handle) return;
    char text[sizeof ab_labels[0].text] = "";
    plat_mutex_lock(&ab_lock);
    const AddrLabel *l = &ab_labels[(handle * 0x9E3779B97F4A7C15ull) >> 48];
    if (l->handle == handle) memcpy(text, l->text, sizeof text);
    plat_mutex_unlock(&ab_lock);
    rt_log("IMGWATCH   image %#llx: %s", (unsigned long long)handle, text[0] ? text : "(no label)");
}

// The binding events whose range holds the fault's address range, newest first (at most 12 lines).
static void addr_fault_report(uint64_t addr, uint64_t precision) {
    if (!ab_ring) return;
    uint64_t lo = precision ? addr & ~(precision - 1) : addr, hi = lo + (precision ? precision : 1), now = plat_now_ns();
    {   // the report comes when a call fails, which can be seconds after the GPU stopped: the times below count from here
        uint64_t vk_mem_lost_seen_ns(void);
        uint64_t seen = vk_mem_lost_seen_ns();
        if (seen) rt_log("vk: fault address %#llx: the device was first seen lost %.1f ms before the report",
                         (unsigned long long)addr, (now - seen) / 1e6);
        rt_log("vk: fault address %#llx: the report comes at frame %llu (the frames in the labels below count the same way)",
               (unsigned long long)addr, (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
    }
    int shown = 0, nwho = 0;
    uint64_t who[24];
    plat_mutex_lock(&ab_lock);
    uint32_t n = ab_next < AB_N ? ab_next : AB_N;
    for (uint32_t k = 0; k < n && shown < 12; k++) {
        const AddrEv *e = &ab_ring[(ab_next - 1 - k) % AB_N];
        if (e->base >= hi || e->base + e->size <= lo) continue;
        const AddrLabel *l = &ab_labels[(e->handle * 0x9E3779B97F4A7C15ull) >> 48];
        rt_log("vk: fault address %#llx: %s %#llx (%s) %s %#llx+%#llx %.1f ms before the report",
               (unsigned long long)addr, e->type == VK_OBJECT_TYPE_IMAGE ? "image" : e->type == VK_OBJECT_TYPE_BUFFER ? "buffer" : "object",
               (unsigned long long)e->handle, l->handle == e->handle ? l->text : "no label", e->bind ? "bound at" : "UNBOUND from",
               (unsigned long long)e->base, (unsigned long long)e->size, (now - e->t_ns) / 1e6);
        shown++;
        if (e->type == VK_OBJECT_TYPE_IMAGE && nwho < 24 && (!nwho || who[nwho - 1] != e->handle)) who[nwho++] = e->handle;
    }
    {   // The live objects next to the address: the one that ends nearest below it and the one that starts nearest
        // above. An access past the end of a live image or buffer (a copy's region, a draw's index, a viewport larger
        // than its target) faults at an address where nothing lies, and the list above then shows only what lay there
        // once, which reads as "used after it was destroyed" (a 4 GB card's loss of 2026-11-25: the newest object at the
        // address had gone 72 s before). An object is live when the newest event of its handle at its base is a bind;
        // the events are read newest first with a set of the pairs already decided.
        uint32_t cap = 1u << 18;
        struct { uint64_t handle, base; } *seen = calloc(cap, sizeof *seen);
        const AddrEv *below = NULL, *above = NULL;
        for (uint32_t k = 0; seen && k < n; k++) {
            const AddrEv *e = &ab_ring[(ab_next - 1 - k) % AB_N];
            if (!e->handle || !e->size) continue;
            uint32_t h = (uint32_t)(((e->handle ^ e->base * 0x9E3779B97F4A7C15ull) * 0x9E3779B97F4A7C15ull) >> 46) & (cap - 1);
            int old = 0;
            while (seen[h].handle && !(old = seen[h].handle == e->handle && seen[h].base == e->base)) h = (h + 1) & (cap - 1);
            if (old) continue;
            seen[h].handle = e->handle, seen[h].base = e->base;
            if (!e->bind) continue;   // its newest event is an unbind: gone
            if (e->base + e->size <= lo && (!below || e->base + e->size > below->base + below->size)) below = e;
            if (e->base >= hi && (!above || e->base < above->base)) above = e;
        }
        for (int w = 0; w < 2; w++) {
            const AddrEv *e = w ? above : below;
            if (!e) continue;
            const AddrLabel *l = &ab_labels[(e->handle * 0x9E3779B97F4A7C15ull) >> 48];
            uint64_t gap = w ? e->base - hi : lo - (e->base + e->size);
            rt_log("vk: fault address %#llx: the nearest live object %s: %s %#llx (%s) at %#llx+%#llx, bound %.1f ms before the "
                   "report, %s %llu bytes %s the address%s", (unsigned long long)addr, w ? "above" : "below",
                   e->type == VK_OBJECT_TYPE_IMAGE ? "image" : e->type == VK_OBJECT_TYPE_BUFFER ? "buffer" : "object",
                   (unsigned long long)e->handle, l->handle == e->handle ? l->text : "no label", (unsigned long long)e->base,
                   (unsigned long long)e->size, (now - e->t_ns) / 1e6, w ? "starts" : "ends", (unsigned long long)gap,
                   w ? "after" : "before", !w && gap < 0x10000 ? ": an access past its end would fault here" : "");
        }
        free(seen);
    }
    plat_mutex_unlock(&ab_lock);
    // DEBUG-WHONAMES: REKARINA_FAULT_WHO=1: what still names an image that lay at the address (the tables take their
    // locks, which a thread stopped by the lost device may hold: off by default so the report always ends)
    const char *fw = cfg_env("REKARINA_FAULT_WHO");
    for (int i = 0; fw && *fw == '1' && i < nwho; i++) {
        void vk_texture_who_names(uint64_t image);
        void vk_tpool_who_names(uint64_t image);
        void vk_exec_draw_who_names(uint64_t image);
        void vk_exec_who_names(uint64_t image);
        rt_log("vk: fault address: who still names image %#llx:", (unsigned long long)who[i]);
        void vk_mem_defer_who(uint64_t handle);
        vk_mem_defer_who(who[i]);
        vk_tpool_who_names(who[i]);
        vk_exec_draw_who_names(who[i]);
        vk_exec_who_names(who[i]);
        vk_texture_who_names(who[i]);
    }
    if (!shown)
        rt_log("vk: fault address %#llx: no image or buffer was bound there in the last %u binding events", (unsigned long long)addr, n);
}

// DEBUG-FAULTIP: the binding events whose range holds a faulting shader's instruction pointer, of any object type (the
// driver may report the allocation that holds shader code, with the pipeline or another object as its owner), newest
// first; and the nearest event below it, to show where the code heap lies.
static void addr_ip_report(uint64_t ip) {
    if (!ab_ring) return;
    int shown = 0;
    uint64_t now = plat_now_ns(), best_lo = 0;
    const AddrEv *below = NULL;
    plat_mutex_lock(&ab_lock);
    uint32_t n = ab_next < AB_N ? ab_next : AB_N;
    for (uint32_t k = 0; k < n; k++) {
        const AddrEv *e = &ab_ring[(ab_next - 1 - k) % AB_N];
        if (e->base <= ip && e->base + e->size > ip) {
            if (shown++ < 8)
                rt_log("vk: instruction pointer %#llx: object type %u handle %#llx %s %#llx+%#llx %.1f ms before the report",
                       (unsigned long long)ip, e->type, (unsigned long long)e->handle, e->bind ? "bound at" : "UNBOUND from",
                       (unsigned long long)e->base, (unsigned long long)e->size, (now - e->t_ns) / 1e6);
        } else if (e->base <= ip && e->base >= best_lo) {
            best_lo = e->base, below = e;
        }
    }
    if (!shown && below)
        rt_log("vk: instruction pointer %#llx is in no reported range; the nearest below: object type %u handle %#llx %#llx+%#llx",
               (unsigned long long)ip, below->type, (unsigned long long)below->handle, (unsigned long long)below->base,
               (unsigned long long)below->size);
    else if (!shown)
        rt_log("vk: instruction pointer %#llx: no reported range below it in the last %u binding events", (unsigned long long)ip, n);
    plat_mutex_unlock(&ab_lock);
}

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return 1;
    return 0;
}

static int layer_present(const char *name) {
    uint32_t n = 0;
    vkEnumerateInstanceLayerProperties(&n, NULL);
    VkLayerProperties *l = calloc(n ? n : 1, sizeof *l);
    vkEnumerateInstanceLayerProperties(&n, l);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) if (!strcmp(l[i].layerName, name)) found = 1;
    free(l);
    return found;
}

static int instance_ext_present(const char *name) {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n ? n : 1, sizeof *e);
    vkEnumerateInstanceExtensionProperties(NULL, &n, e);
    int found = 0;
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) found = 1;
    free(e);
    return found;
}

// Mesa's drivers (RADV on Linux and the Steam Deck) keep a shader cache of their own beside our pipeline cache, by
// default in ~/.cache and up to 1 GB: about 35 MB in a minute of the title screen. A Deck's /home is small and the game
// usually sits on the SD card, so unless MESA_SHADER_CACHE_DIR names a folder, it goes to mesa-cache beside the exe.
static void mesa_cache_beside_exe(void) {
    char dir[PLAT_PATH_MAX * 2];
    if (plat_getenv("MESA_SHADER_CACHE_DIR", dir, sizeof dir)) return;
    int len = plat_exe_path(dir, sizeof dir - 16);
    char *cut = len ? plat_last_sep(dir) : NULL;
    if (!cut) return;
    strcpy(cut + 1, "mesa-cache");
    plat_setenv("MESA_SHADER_CACHE_DIR", dir);
}

// NVIDIA's driver keeps its compiled pipelines in one per-user folder, capped at about 1 GB and shared by every Vulkan and
// OpenGL program. Once that is full nothing more is stored: the 42,177 shaders tools/oot_prepare_shaders.py builds never
// reached it, and pipelines met in play compiled from nothing on every run, for seconds at a time (a 4.9 s frame after
// picking up a rock). Each of these is left alone when the user has set it. REKARINA_NV_CACHE=0 keeps the driver's own folder;
// REKARINA_NV_CACHE_DIR names another folder for it (rekarina.ini nv_cache_dir: a player with the game on a slow drive
// asked to put it on a faster one, and the driver's own variable cannot be set from the ini).
// main calls this first: the window system loads the driver before the instance exists, and the driver reads these once.
// rekarina.ini is read by then (mem_init).
// NVIDIA's disk cache is one .bin of compiled pipelines per program with a .toc index beside it whose entries hold
// 32-bit offsets into the .bin. Once the .bin passes 4 GiB, what the driver appends there never gets into the index: it
// is never found again, those pipelines compile from nothing at every start, and the .bin keeps growing. The size limit
// set below lets the folder pass that and the driver's cleanup is off, so pipelines of earlier translations pile up in
// the one file. Seen in a test folder (2026-12-05): a 5.3 GB .bin whose index was last written two hours before, its
// last entry at offset 0xffff5a92; every pipeline of a changed translator built anew at each of five starts, 130 to
// 180 s of driver time per tour, against 3 s for pipelines indexed earlier. So a .bin of ours of REKARINA_NV_CACHE_ROLL_MB
// (3900 by default, 0 never) or more goes with its index before the driver opens it: the driver starts the file anew and
// what the game meets compiles once and is found from then on. That start is a cold one (the game's own pipeline cache
// barely helps without the driver's file: the entry step's builders took 209 s on the RTX 5070's PC while play went on),
// so the file goes only near the limit, not earlier.
typedef struct {
    char path[PLAT_PATH_MAX * 2];
    uint64_t limit;
    int depth;   // 0 in GLCache, 1 in a GPU's folder, 2 in a driver's folder (the .bin and .toc files)
} NvRoll;

static int nv_roll_visit(const char *name, int is_dir, void *ctx) {
    NvRoll *r = ctx;
    size_t len = strlen(r->path), n;
    if (len + strlen(name) + 2 >= sizeof r->path) return 0;
    snprintf(r->path + len, sizeof r->path - len, "/%s", name);
    n = strlen(r->path);
    if (is_dir && r->depth < 2) {
        r->depth++;
        plat_dir_each(r->path, nv_roll_visit, r);
        r->depth--;
    } else if (!is_dir && r->depth == 2 && n > 4 && !strcmp(r->path + n - 4, ".bin")) {
        int64_t size = plat_file_size(r->path);
        if (size >= 0 && (uint64_t)size >= r->limit) {
            plat_file_delete(r->path);
            int gone = !plat_file_exists(r->path);
            if (gone) memcpy(r->path + n - 4, ".toc", 4), plat_file_delete(r->path);
            rt_log("vk: NVIDIA's disk cache file %s had grown to %.2f GiB; its index reaches only the first 4 GiB%s: %s "
                   "(REKARINA_NV_CACHE_ROLL_MB)", name, (double)size / (1 << 30),
                   (uint64_t)size >> 32 ? ", so what the driver added past that was never found again" : "",
                   gone ? "removed with its index, the driver starts it anew (pipelines compile again once)"
                        : "it could not be removed (in use?)");
        }
    }
    r->path[len] = 0;
    return 0;
}

static void nv_cache_roll(const char *dir) {
    const char *e = cfg_get("REKARINA_NV_CACHE_ROLL_MB");
    long long mb = e && *e ? atoll(e) : 3900;
    if (mb <= 0) return;
    NvRoll r = {.limit = (uint64_t)mb << 20};
    if (snprintf(r.path, sizeof r.path, "%s/GLCache", dir) >= (int)sizeof r.path || !plat_dir_exists(r.path)) return;
    plat_dir_each(r.path, nv_roll_visit, &r);
}

void vk_nvidia_cache_beside_exe(void) {
    char dir[PLAT_PATH_MAX * 2], tmp[32];
    const char *off = cfg_get("REKARINA_NV_CACHE");
    if (off && off[0] == '0') return;
    if (!plat_getenv("__GL_SHADER_DISK_CACHE_PATH", dir, sizeof dir)) {
        const char *own = cfg_get("REKARINA_NV_CACHE_DIR");
        if (own && *own && strlen(own) < sizeof dir) {
            snprintf(dir, sizeof dir, "%s", own);
        } else {
            int len = plat_exe_path(dir, sizeof dir - 16);
            char *cut = len ? plat_last_sep(dir) : NULL;
            if (!cut) return;
            strcpy(cut + 1, "nv-cache");
        }
        plat_file_mkdir_p(dir);   // the driver ignores a path that does not exist
        // (only where the game chose the folder: a child of the game inherits the variable and leaves the files alone,
        // and so does a folder the user named for the driver)
        nv_cache_roll(dir);
        plat_setenv("__GL_SHADER_DISK_CACHE_PATH", dir);
        if (own && *own) rt_log("vk: NVIDIA's disk cache in %s (REKARINA_NV_CACHE_DIR)", dir);
    }
    if (!plat_getenv("__GL_SHADER_DISK_CACHE", tmp, sizeof tmp)) plat_setenv("__GL_SHADER_DISK_CACHE", "1");
    if (!plat_getenv("__GL_SHADER_DISK_CACHE_SIZE", tmp, sizeof tmp)) plat_setenv("__GL_SHADER_DISK_CACHE_SIZE", "21474836480");
    if (!plat_getenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", tmp, sizeof tmp)) plat_setenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1");
}

// The swap chain says full-screen exclusive is disallowed (gfx_window_win.c gfx_window_swapchain_next): Windows only,
// REKARINA_VK_FSE=0 leaves the choice to the driver as before.
static int g_inst_caps2;   // VK_KHR_get_surface_capabilities2 enabled on the instance
static int fse_wanted(void) {
#ifdef _WIN32
    return rt_knob("VK_FSE", "1");
#else
    return 0;
#endif
}

static int create_instance(void) {
    vk_dlssg_early();   // DLSS Frame Generation: Streamline before any Vulkan call of the process (its slInit asks so)
    mesa_cache_beside_exe();
    const char *ext[12];
    uint32_t n_ext = (uint32_t)gfx_window_vk_extensions(ext, 7);
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    int validate = cfg_bool("REKARINA_VK_VALIDATION");
    if (validate && !layer_present(layers[0])) {
        rt_log("vk: REKARINA_VK_VALIDATION set but %s is not installed; continuing without", layers[0]);
        validate = 0;
    }
    int utils = instance_ext_present(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (validate || ((vk_dlssg_wanted() || addr_report_wanted()) && utils)) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    if (vk_hdr_wanted() && instance_ext_present(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME))   // HDR10 surface formats
        ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
    // Surface capabilities 2: VK_EXT_full_screen_exclusive needs it (Windows, create_device), and so does
    // VK_KHR_present_id2, which DEBUG-PRESENTTIMING builds on
    if ((fse_wanted() || cfg_get("REKARINA_PRESENT_TIMING")) && n_ext < 12 &&
        instance_ext_present(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)) {
        ext[n_ext++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME;
        g_inst_caps2 = 1;
    }
    vk_dlaa_instance_exts(ext, &n_ext, 12);
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = RT_PORT_NAME,
                             .pEngineName = RT_PORT_NAME, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    rdoc_init();
    VkResult r = vk_dlssg_create_instance(&ci, &g_vk.instance);
    if (r != VK_SUCCESS) { rt_log("vk: vkCreateInstance failed (%d); is a Vulkan 1.3 driver installed?", (int)r); return 0; }
    g_vk.validation = validate;
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.instance, &mi, NULL, &g_vk.messenger);
    }
    if (addr_report_wanted() && utils) {   // the binding reports come as messages of their own type
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_VERBOSE_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_DEVICE_ADDRESS_BINDING_BIT_EXT,
            .pfnUserCallback = addr_cb};
        if (!f || f(g_vk.instance, &mi, NULL, &ab_messenger) != VK_SUCCESS) ab_want = 0;
    } else {
        ab_want = 0;
    }
    return 1;
}

static const char *const k_required_ext[] = {
    VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};

// Name of the first missing required extension, or NULL.
static const char *missing_required(VkPhysicalDevice pd) {
    uint32_t n = 0;
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n ? n : 1, sizeof *e);
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
    const char *miss = NULL;
    for (size_t i = 0; i < sizeof k_required_ext / sizeof *k_required_ext && !miss; i++)
        if (!has_ext(e, n, k_required_ext[i])) miss = k_required_ext[i];
    free(e);
    return miss;
}

static int g_gfx_sparse;   // the graphics queue family takes vkQueueBindSparse
// Graphics+compute family that can present to the window.
static uint32_t find_gfx_family(VkPhysicalDevice pd, const VkQueueFamilyProperties *qp, uint32_t nq) {
    for (uint32_t i = 0; i < nq; i++)
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
            gfx_window_vk_presentable(g_vk.instance, pd, i))
            return i;
    return UINT32_MAX;
}

static int name_has(const char *s, const char *sub) {
    for (size_t n = strlen(sub); *s; s++)
        if (!strncasecmp(s, sub, n)) return 1;
    return 0;
}

// First discrete GPU with Vulkan 1.3, the required extensions and a graphics+present queue; REKARINA_GPU_INDEX (index) or
// REKARINA_GPU_NAME (case-insensitive part of the name) overrides. The menu's Graphics card row writes both: the index
// counts in the enumeration's order, which a driver update or a card plugged in can change, so where the index's card
// does not have the name, the first card that has it is taken, and where no card has it, the best device (the card is
// gone). Two cards of one name keep the index.
static int pick_device(void) {
    uint32_t n = 0;
    vk_dlssg_enumerate(g_vk.instance, &n, NULL);
    if (!n) { rt_log("vk: no Vulkan device"); return 0; }
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    vk_dlssg_enumerate(g_vk.instance, &n, pd);
    {   // DEBUG-GPULIST: REKARINA_GPU_LIST_SWAP=1 swaps this list's first two cards, the other order Streamline's
        // interposer gives on some laptops (a test of the number-without-a-name rule below on a PC whose lists agree)
        const char *sw = cfg_env("REKARINA_GPU_LIST_SWAP");
        if (sw && *sw == '1' && n >= 2) { VkPhysicalDevice t = pd[0]; pd[0] = pd[1]; pd[1] = t; }
    }
    const char *e = cfg_get("REKARINA_GPU_INDEX");   // no fixed default: the best device when unset
    int want = e && *e ? atoi(e) : -1;
    const char *name = cfg_get("REKARINA_GPU_NAME");
    if (want >= 0 && name && *name) {
        VkPhysicalDeviceProperties p;
        if (want < (int)n) vkGetPhysicalDeviceProperties(pd[want], &p);
        if (want >= (int)n || !name_has(p.deviceName, name)) {
            int moved = -1;
            for (uint32_t i = 0; i < n && moved < 0; i++) {
                vkGetPhysicalDeviceProperties(pd[i], &p);
                if (name_has(p.deviceName, name)) moved = (int)i;
            }
            if (moved >= 0) rt_log("vk: REKARINA_GPU_INDEX=%d is not the card named %s, gpu %d is: that one", want, name, moved);
            else rt_log("vk: no gpu has the name REKARINA_GPU_NAME=%s (REKARINA_GPU_INDEX=%d): the best device instead", name, want);
            want = moved;
            if (moved < 0) name = NULL;
        }
    }
    if (want >= 0 && !(name && *name)) {
        // An index saved without a name (the menu wrote the index alone up to 1.2.10) counts in whatever order the
        // cards were listed in when it was chosen, and with DLSS frame generation on the list comes from Streamline's
        // interposer (vk_dlssg_enumerate), which puts the cards in another order than Vulkan's loader does. A player's
        // laptop (2.0.0-rc.3, an RTX card and Intel graphics, gpu_index = 1 in the ini, frame generation on): number 1
        // was the Intel there, and the game ended in Intel's driver, twice. So where the two orders name different
        // cards at that index, the card is the loader's, unless exactly one of the two is NVIDIA's and the other is
        // not: Streamline is loaded only for DLSS frame generation, which runs on an NVIDIA card alone.
        uint32_t m = 0;
        vkEnumeratePhysicalDevices(g_vk.instance, &m, NULL);
        VkPhysicalDevice *raw = m ? calloc(m, sizeof *raw) : NULL;
        if (raw && vkEnumeratePhysicalDevices(g_vk.instance, &m, raw) >= 0 && want < (int)m && want < (int)n) {
            VkPhysicalDeviceProperties a, b, q;
            vkGetPhysicalDeviceProperties(raw[want], &a);
            vkGetPhysicalDeviceProperties(pd[want], &b);
            if (a.vendorID != b.vendorID || a.deviceID != b.deviceID || strcmp(a.deviceName, b.deviceName)) {
                int nv_a = a.vendorID == 0x10de, nv_b = b.vendorID == 0x10de, at = -1;
                if (nv_b && !nv_a) at = want;   // the listed order's card is the NVIDIA one: as saved
                for (uint32_t i = 0; i < n && at < 0; i++) {
                    vkGetPhysicalDeviceProperties(pd[i], &q);
                    if (q.vendorID == a.vendorID && q.deviceID == a.deviceID && !strcmp(q.deviceName, a.deviceName)) at = (int)i;
                }
                rt_log("vk: REKARINA_GPU_INDEX=%d without a name: Vulkan's own list has %s there, this start's list %s; "
                       "gpu %d is taken (the Graphics card row saves the name with the number)", want, a.deviceName,
                       b.deviceName, at >= 0 ? at : want);
                if (at >= 0) want = at;
            }
        }
        free(raw);
    }
    int best = -1, best_score = -1;
again:
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        rt_log("vk: gpu %u: %s (type %d, api %u.%u.%u)", i, p.deviceName, (int)p.deviceType, VK_API_VERSION_MAJOR(p.apiVersion),
               VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        if (want >= 0 && (int)i != want) continue;
        if (name && *name && !name_has(p.deviceName, name)) continue;
        if (p.apiVersion < VK_API_VERSION_1_3) { rt_log("vk: gpu %u skipped: Vulkan below 1.3", i); continue; }
        const char *miss = missing_required(pd[i]);
        if (miss) { rt_log("vk: gpu %u skipped: missing extension %s", i, miss); continue; }
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, NULL);
        VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp);
        vkGetPhysicalDeviceQueueFamilyProperties(pd[i], &nq, qp);
        uint32_t fam = find_gfx_family(pd[i], qp, nq);
        free(qp);
        if (fam == UINT32_MAX) { rt_log("vk: gpu %u skipped: no graphics+compute+present queue family", i); continue; }
        int score = (int)i == want ? 100 : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                  : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0 && (want >= 0 || (name && *name))) {
        // The saved choice names no usable device now (a card gone, another order after a driver update, a device the
        // menu lists but the game cannot use): the automatic choice rather than a game that does not start
        if (want >= 0) rt_log("vk: REKARINA_GPU_INDEX=%d is not usable (see above): the best device instead", want);
        else rt_log("vk: no usable gpu matches REKARINA_GPU_NAME=%s (see above): the best device instead", name);
        want = -1, name = NULL;
        goto again;
    }
    if (best < 0) {
        if (want >= 0) rt_log("vk: REKARINA_GPU_INDEX=%d is not usable (see above)", want);
        else if (name && *name) rt_log("vk: no usable gpu matches REKARINA_GPU_NAME=%s (see above)", name);
        else rt_log("vk: no device with Vulkan 1.3 and the required extensions (see above)");
        free(pd);
        return 0;
    }
    g_vk.phys = pd[best];
    g_vk.device_index = best;
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    vkGetPhysicalDeviceMemoryProperties(g_vk.phys, &g_vk.mem_props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq ? nq : 1, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.gfx_family = find_gfx_family(g_vk.phys, qp, nq);
    g_gfx_queues = qp[g_vk.gfx_family].queueCount;
    g_gfx_sparse = (qp[g_vk.gfx_family].queueFlags & VK_QUEUE_SPARSE_BINDING_BIT) != 0;
    g_vk.xfer_family = g_vk.gfx_family;
    g_vk.awb_family = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++)   // a compute-only family (async compute; the async write-back runs there)
        if ((qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
            g_vk.awb_family = i, g_awb_queues = qp[i].queueCount;
            break;
        }
    for (uint32_t i = 0; i < nq; i++)   // a family that does transfer only (async DMA engine)
        if ((qp[i].queueFlags & VK_QUEUE_TRANSFER_BIT) && !(qp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))) {
            g_vk.xfer_family = i;
            break;
        }
    free(qp);
    rt_log("vk: using gpu %d: %s", best, g_vk.props.deviceName);
    vk_mem_class_log(&g_vk.props, &g_vk.mem_props);
    return 1;
}

typedef struct {
    VkPhysicalDeviceFeatures2 f2;
    VkPhysicalDeviceVulkan11Features f11;
    VkPhysicalDeviceVulkan12Features f12;
    VkPhysicalDeviceVulkan13Features f13;
    VkPhysicalDeviceDepthClipControlFeaturesEXT clip;
    VkPhysicalDeviceMemoryPriorityFeaturesEXT mprio;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds;
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3;
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids;
    VkPhysicalDeviceConditionalRenderingFeaturesEXT cond;
    VkPhysicalDeviceTransformFeedbackFeaturesEXT xfb;
    VkPhysicalDeviceProvokingVertexFeaturesEXT pv;
    VkPhysicalDeviceRobustness2FeaturesEXT rob2;
    VkPhysicalDeviceFaultFeaturesEXT fault;
    VkPhysicalDeviceAddressBindingReportFeaturesEXT abr;
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT fsi;
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl;
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT fbl;
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR lr;
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT af;
    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR pep;   // DEBUG-PIPESTATS
    VkPhysicalDeviceCooperativeMatrixFeaturesNV cm;
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cmk;   // FSR 4 (vk_ffx.cpp) and HMMA.16816 on AMD (gfx_shader_coop_matrix)
#ifdef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
    VkPhysicalDeviceShaderFloat8FeaturesEXT f8;
#endif
#if !defined(_WIN32) && defined(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd;   // Linux FSR 4 (vk_ffx.cpp): its auto exposure and INT8 models
#endif
    VkPhysicalDevicePresentTimingFeaturesEXT pt;      // DEBUG-PRESENTTIMING
    VkPhysicalDevicePresentId2FeaturesKHR pid2;
    VkPhysicalDevicePresentIdFeaturesKHR pid1;        // NVIDIA Reflex (vk_reflex.c): the present ids its markers name
    VkPhysicalDeviceAntiLagFeaturesAMD antilag;       // AMD Anti-Lag 2 (vk_reflex.c)
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT mmp;   // Linux: driver-backed guest memory (vk_memory.c vk_mem_driver_backed)
    VkPhysicalDeviceMaintenance5Features m5;          // vk_pipe_binary.c (REKARINA_PIPE_BINARY)
    VkPhysicalDevicePipelineBinaryFeaturesKHR pbin;
#ifdef GAME_NS2
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh;
    VkPhysicalDeviceFragmentShadingRateFeaturesKHR vrs;
#endif
} FeatureChain;

// The result guard's wait (memory.c): a guest thread gives its virtual core up while its access waits for the GPU.
static int guard_wait(uint64_t fence) {
    if (fence > vk_sync_fence_issued()) return 0;   // not submitted yet (the replay touching its own pages): no wait
    int away = kern_core_away();
    int ok = vk_sync_fence_wait(fence, 500000000ull);   // half a second at most, then the page opens as before
    kern_core_back(&away);
    return ok;
}

static uint64_t result_frame(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

// REKARINA_SECTIONS: VMA's vkAllocateMemory goes through this (thread, size, time); off, VMA calls the driver directly.
static VKAPI_ATTR VkResult VKAPI_CALL timed_alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a,
                                                  VkDeviceMemory *m) {
    uint64_t t0 = sec_clock();
    VkResult r = vkAllocateMemory(d, i, a, m);
    sec_alloc_note(i->allocationSize, i->memoryTypeIndex, sec_clock() - t0);
    return r;
}

// Memory priorities: every vkAllocateMemory of the allocator goes through this where the extension is on. The allocator
// passes an allocation's own priority field for dedicated memory and a pool's for its blocks, and that field is 0 (the
// lowest there is) wherever the code that allocates never named one, which is most of it: those get the Vulkan
// default, 0.5. The sums by class (bytes ever allocated, not what is held) go to the log at every further 2 GiB.
static VKAPI_ATTR VkResult VKAPI_CALL timed_alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a,
                                                  VkDeviceMemory *m);
// A refusal remembered (REKARINA_ALLOC_MEMO=0: every request goes to the driver). The allocator does not know a heap
// is full: a request that fits no block asks the driver for a new one, and after a refusal for one of half the size,
// a quarter and an eighth, before it takes another memory type. On an RX 5600 XT's small host-visible heap (1 GiB,
// 128 MiB blocks), full, two requests a frame did that: eight refused calls a frame of 0.13 to 2.3 ms each on the
// replay thread (2.0.0-rc.5, 2026-11-25). So a memory type that refused a size refuses that size and larger ones here,
// with no call, for 250 ms or until memory goes back to the driver (memo_free), or a request as large succeeds.
// DEBUG: REKARINA_ALLOC_TEST_REFUSE_TYPE=<type> refuses every request of that memory type as a full heap would.
static struct { uint64_t until_ns, size; } alloc_no[VK_MAX_MEMORY_TYPES];
static uint64_t alloc_no_n;
static int alloc_memo_on = -1;
static VKAPI_ATTR void VKAPI_CALL memo_free(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    for (uint32_t h = 0; h < VK_MAX_MEMORY_TYPES; h++) __atomic_store_n(&alloc_no[h].until_ns, 0, __ATOMIC_RELAXED);
    vkFreeMemory(d, m, a);
}

// The block reserve (REKARINA_VMA_RESERVE=<blocks>, 2 by default, 0 = off, at most RSV_MAX): a few
// of the allocator's new device-local blocks made ahead on a thread of their own, handed out at once. With video memory
// nearly full a single vkAllocateMemory took 4-18 ms on NVIDIA whatever its size (2026-12-03, REKARINA_SECTIONS' slow-call
// lines: half of them the allocator's new 16 MiB blocks), and it ran under the texture lock (vk_texture.c's pool update)
// or on the replay thread right after an arrival, so the frame waited for it. Only a request shaped like the last block
// asked is served (its memory type, size, priority and allocate flags; a dedicated allocation never), and a block is made
// ahead only while the budget keeps RSV_ROOM free above it, so a nearly full 4 GB card does not hold blocks it needs.
// Measured 2026-12-03 (RTX, 1440p tour field + Market, ABBA plus a third pair): no slow block call left on the frame's
// threads (8 and 4 without it), fps 117.7 / 1 % low 68.4 / 2.5 frames over 25 ms against 116.2 / 65.2 / 5.5.
#define RSV_MAX 4
#define RSV_ROOM (256ull << 20)
typedef struct { uint64_t size; uint32_t type, flags, mask; float prio; int has_prio, has_flags; } RsvKey;
static struct {
    PlatMutex mu;
    PlatCond cv;
    int want, n, key_set, stale, cand_n;
    RsvKey key, cand;
    VkDeviceMemory mem[RSV_MAX];
    uint64_t taken, made, tight, slow_ns, slow_n;
} rsv;
static uint64_t rsv_block_bytes;   // the allocator's block size (REKARINA_VMA_BLOCK_MB)

static int rsv_same(const RsvKey *x, const RsvKey *y) {
    return x->size == y->size && x->type == y->type && x->has_prio == y->has_prio && x->prio == y->prio &&
           x->has_flags == y->has_flags && x->flags == y->flags && x->mask == y->mask;
}

// The request's shape, or 0 for one the reserve never serves: another size, a memory type that is not device-local
// alone, or anything in the chain besides a priority and allocate flags (a dedicated allocation, an import).
static int rsv_shape(const VkMemoryAllocateInfo *i, RsvKey *k) {
    memset(k, 0, sizeof *k);
    if (!rsv_block_bytes || i->allocationSize != rsv_block_bytes || i->memoryTypeIndex >= g_vk.mem_props.memoryTypeCount)
        return 0;
    VkMemoryPropertyFlags f = g_vk.mem_props.memoryTypes[i->memoryTypeIndex].propertyFlags;
    if (!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) || (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) return 0;
    k->size = i->allocationSize, k->type = i->memoryTypeIndex;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)i->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) {
            k->has_prio = 1, k->prio = ((const VkMemoryPriorityAllocateInfoEXT *)s)->priority;
        } else if (s->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) {
            const VkMemoryAllocateFlagsInfo *fi = (const VkMemoryAllocateFlagsInfo *)s;
            k->has_flags = 1, k->flags = fi->flags, k->mask = fi->deviceMask;
        } else {
            return 0;
        }
    }
    return 1;
}

// A held block of this shape (1, *m set), else 0. The reserve takes a new shape when it was asked for twice in a row
// with no request of the held shape between, so two pools of different priorities asking in turn do not make it let
// its blocks go and make new ones at every request.
static int rsv_take(const RsvKey *k, VkDeviceMemory *m) {
    int got = 0;
    plat_mutex_lock(&rsv.mu);
    if (rsv.key_set && rsv_same(&rsv.key, k)) {
        rsv.cand_n = 0;
        if (rsv.n > 0) *m = rsv.mem[--rsv.n], got = 1, rsv.taken++;
    } else if (!rsv.key_set) {
        rsv.key = *k, rsv.key_set = 1;
    } else {
        if (rsv.cand_n && rsv_same(&rsv.cand, k)) rsv.cand_n++;
        else rsv.cand = *k, rsv.cand_n = 1;
        if (rsv.cand_n >= 2) rsv.key = *k, rsv.stale = 1, rsv.cand_n = 0;   // the thread lets the old shape's blocks go
    }
    plat_cond_signal(&rsv.cv);
    plat_mutex_unlock(&rsv.mu);
    return got;
}

static void rsv_main(void *arg) {
    VkDevice d = (VkDevice)arg;
    uint64_t vk_mem_lost_seen_ns(void);
    uint64_t said = 0;
    for (;;) {
        VkDeviceMemory drop[RSV_MAX];
        int ndrop = 0;
        plat_mutex_lock(&rsv.mu);
        while (!rsv.key_set || (rsv.n >= rsv.want && !rsv.stale)) plat_cond_wait(&rsv.cv, &rsv.mu);
        if (rsv.stale) {
            while (rsv.n > 0) drop[ndrop++] = rsv.mem[--rsv.n];
            rsv.stale = 0;
        }
        RsvKey k = rsv.key;
        plat_mutex_unlock(&rsv.mu);
        for (int j = 0; j < ndrop; j++) vkFreeMemory(d, drop[j], NULL);
        if (vk_mem_lost_seen_ns()) return;
        uint64_t used, budget;
        int exact;
        if (!vk_mem_vram(&used, &budget, &exact) || !exact || used + k.size + RSV_ROOM > budget) {
            __atomic_fetch_add(&rsv.tight, 1, __ATOMIC_RELAXED);
            plat_sleep_ms(250);   // the budget is read again; a block given back to the driver makes room
            continue;
        }
        VkMemoryAllocateFlagsInfo fi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = k.flags,
                                        .deviceMask = k.mask};
        VkMemoryPriorityAllocateInfoEXT pi = {.sType = VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT,
                                              .priority = k.prio};
        VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = k.size,
                                   .memoryTypeIndex = k.type};
        const void **tail = &ai.pNext;
        if (k.has_flags) *tail = &fi, tail = &fi.pNext;
        if (k.has_prio) *tail = &pi;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        uint64_t t0 = plat_now_ns();
        VkResult r = vkAllocateMemory(d, &ai, NULL, &mem);
        uint64_t took = plat_now_ns() - t0;
        if (took >= 4000000ull) rsv.slow_ns += took, rsv.slow_n++;
        if (r != VK_SUCCESS) {
            __atomic_fetch_add(&rsv.tight, 1, __ATOMIC_RELAXED);
            plat_sleep_ms(250);
            continue;
        }
        plat_mutex_lock(&rsv.mu);
        if (rsv_same(&rsv.key, &k) && !rsv.stale && rsv.n < rsv.want) {   // (a shape changed meanwhile: given back)
            rsv.mem[rsv.n++] = mem, mem = VK_NULL_HANDLE;
            rsv.made++;
        }
        uint64_t made = rsv.made, taken = rsv.taken, tight = rsv.tight, sn = rsv.slow_n, sns = rsv.slow_ns;
        plat_mutex_unlock(&rsv.mu);
        if (mem) vkFreeMemory(d, mem, NULL);
        if (made >= said * 2 || made == said + 64) {
            said = made;
            rt_log("vk: block reserve: %llu blocks made ahead, %llu handed out, %llu waits for room; %llu calls of 4 ms or "
                   "more off the frame's threads, %.1f ms (REKARINA_VMA_RESERVE)", (unsigned long long)made,
                   (unsigned long long)taken, (unsigned long long)tight, (unsigned long long)sn, (double)sns / 1e6);
        }
    }
}

static void rsv_start(VkDevice d, uint64_t block_bytes) {
    const char *e = cfg_get("REKARINA_VMA_RESERVE");
    int want = e && *e ? atoi(e) : 2;
    if (want <= 0) return;
    if (want > RSV_MAX) want = RSV_MAX;
    if (!g_vk.has_memory_budget) {
        rt_log("vk: no block reserve: the driver gives no memory budget (REKARINA_VMA_RESERVE)");
        return;
    }
    plat_mutex_init(&rsv.mu);
    plat_cond_init(&rsv.cv);
    rsv.want = want;
    if (!plat_thread_spawn(rsv_main, d, "vk-reserve", 0)) {
        rt_log("vk: no block reserve: its thread did not start");
        return;
    }
    __atomic_store_n(&rsv_block_bytes, block_bytes, __ATOMIC_RELEASE);
    rt_log("vk: block reserve on: %d blocks of %llu MiB made ahead while %llu MiB of the budget stay free "
           "(REKARINA_VMA_RESERVE)", want, (unsigned long long)(block_bytes >> 20), (unsigned long long)(RSV_ROOM >> 20));
}

static VKAPI_ATTR VkResult VKAPI_CALL prio_alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a,
                                                 VkDeviceMemory *m) {
    static uint64_t sum[3], said;   // frame, geometry, the default (textures with it)
    // After the device was lost nothing more goes to the driver: the game's threads go on until the run's end and kept
    // asking for memory, the allocator's retries 2 GiB a line in the log (8,000 lines on an RX 6800, 2026-11-26), and
    // AMD's driver then crashed inside such a call (amdvlk64.dll writing address 0) before the report's message box.
    uint64_t vk_mem_lost_seen_ns(void);
    if (vk_mem_lost_seen_ns()) return VK_ERROR_DEVICE_LOST;
    if (alloc_memo_on < 0) alloc_memo_on = rt_knob("ALLOC_MEMO", "1") != 0;
    uint32_t heap = i->memoryTypeIndex < VK_MAX_MEMORY_TYPES ? i->memoryTypeIndex : 0;   // (the memo's key: the memory type)
    static int test_type = -2;
    if (test_type == -2) { const char *e = cfg_get("REKARINA_ALLOC_TEST_REFUSE_TYPE"); test_type = e && *e ? atoi(e) : -1; }
    if (alloc_memo_on) {
        uint64_t u = __atomic_load_n(&alloc_no[heap].until_ns, __ATOMIC_RELAXED);
        if (u && plat_now_ns() < u && i->allocationSize >= __atomic_load_n(&alloc_no[heap].size, __ATOMIC_RELAXED)) {
            uint64_t n = __atomic_add_fetch(&alloc_no_n, 1, __ATOMIC_RELAXED);
            if (n == 1 || n % 20000 == 0)
                rt_log("vk: %llu memory requests answered from a memory type's last refusal without a call (type %u, %llu MiB "
                       "asked; REKARINA_ALLOC_MEMO)", (unsigned long long)n, heap, (unsigned long long)(i->allocationSize >> 20));
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    for (VkBaseOutStructure *s = (VkBaseOutStructure *)i->pNext; s && g_vk.has_memory_priority; s = s->pNext) {
        if (s->sType != VK_STRUCTURE_TYPE_MEMORY_PRIORITY_ALLOCATE_INFO_EXT) continue;
        VkMemoryPriorityAllocateInfoEXT *p = (VkMemoryPriorityAllocateInfoEXT *)s;
        if (p->priority <= 0.0f) p->priority = 0.5f;
        int k = p->priority >= VK_PRIO_FRAME ? 0 : p->priority >= VK_PRIO_GEOMETRY ? 1 : 2;
        __atomic_fetch_add(&sum[k], i->allocationSize, __ATOMIC_RELAXED);
        break;
    }
    uint64_t all = 0, v[3];
    for (int k = 0; k < 3; k++) all += v[k] = __atomic_load_n(&sum[k], __ATOMIC_RELAXED);
    uint64_t was = __atomic_load_n(&said, __ATOMIC_RELAXED);
    if (all >> 31 > was && __atomic_compare_exchange_n(&said, &was, all >> 31, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        rt_log("vk: memory allocated so far by priority: frame %llu, geometry %llu, default %llu MiB",
               (unsigned long long)(v[0] >> 20), (unsigned long long)(v[1] >> 20), (unsigned long long)(v[2] >> 20));
    RsvKey k;   // a block made ahead (REKARINA_VMA_RESERVE), the priority above already in its shape
    if (__atomic_load_n(&rsv_block_bytes, __ATOMIC_ACQUIRE) && (int)i->memoryTypeIndex != test_type && rsv_shape(i, &k) &&
        rsv_take(&k, m))
        return VK_SUCCESS;
    VkResult r = (int)i->memoryTypeIndex == test_type ? VK_ERROR_OUT_OF_DEVICE_MEMORY
                 : sec_on ? timed_alloc(d, i, a, m) : vkAllocateMemory(d, i, a, m);
    static uint64_t refused_n;
    if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY && (int)i->memoryTypeIndex == test_type) {
        uint64_t n = __atomic_add_fetch(&refused_n, 1, __ATOMIC_RELAXED);
        if (n == 1 || n % 1000 == 0) rt_log("vk: DEBUG test refusal %llu of memory type %d", (unsigned long long)n, test_type);
    }
    if (alloc_memo_on) {
        if (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY) {
            __atomic_store_n(&alloc_no[heap].size, i->allocationSize, __ATOMIC_RELAXED);
            __atomic_store_n(&alloc_no[heap].until_ns, plat_now_ns() + 250000000ull, __ATOMIC_RELAXED);
        } else if (r == VK_SUCCESS && i->allocationSize >= __atomic_load_n(&alloc_no[heap].size, __ATOMIC_RELAXED))
            __atomic_store_n(&alloc_no[heap].until_ns, 0, __ATOMIC_RELAXED);
    }
    return r;
}

static int create_device(void) {
    // The hardware policy (hw_policy.c) first: the extension choices below read it (vk_pbin_wanted, the KHR matrices)
    vk_caps_driver(g_vk.phys);
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne ? ne : 1, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
#ifdef GAME_NS2
    const char *ext[64];   // (two for NVIDIA Reflex, vk_reflex.c) (one for VK_EXT_memory_priority) one more: VK_EXT_mesh_shader (and one for DEBUG-PIPESTATS, one for cooperative matrices, one for Linux FSR 4's compute derivatives)
#else
    const char *ext[63];   // (two for NVIDIA Reflex, vk_reflex.c) (one for VK_EXT_memory_priority) three for FSR 4's extensions (Linux: compute derivatives too), two for the placed map (VK_KHR_map_memory2, VK_EXT_map_memory_placed), one for full-screen exclusive
#endif
    uint32_t n_ext = 0;
    for (size_t i = 0; i < sizeof k_required_ext / sizeof *k_required_ext; i++) ext[n_ext++] = k_required_ext[i];
    // Whether the driver could hand out its compiled pipelines for us to keep (VK_KHR_pipeline_binary): AMD's Windows
    // driver for RDNA 1 and 2 builds every entry-step pipeline again at each start (vk_create_graphics's creation
    // feedback), and that extension would let the game keep them itself. Asked of the players' logs only.
    if (has_ext(ep, ne, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME)) {   // and what it says of its own cache
        VkPhysicalDevicePipelineBinaryPropertiesKHR pb = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_PROPERTIES_KHR};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &pb};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        rt_log("vk: the driver offers VK_KHR_pipeline_binary (an internal cache %d, its control %d, prefers it %d, "
               "precompiled %d, compressed data %d)", (int)pb.pipelineBinaryInternalCache,
               (int)pb.pipelineBinaryInternalCacheControl,
               (int)pb.pipelineBinaryPrefersInternalCache, (int)pb.pipelineBinaryPrecompiledInternalCache,
               (int)pb.pipelineBinaryCompressedData);
    } else {
        rt_log("vk: the driver does not offer VK_KHR_pipeline_binary");
    }

    FeatureChain *c = calloc(1, sizeof *c);
    void **tail = &c->f2.pNext;
#define CHAIN(member, stype) do { c->member.sType = stype; *tail = &c->member; tail = &c->member.pNext; } while (0)
    c->f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    CHAIN(f11, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES);
    CHAIN(f12, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES);
    CHAIN(f13, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES);
    CHAIN(clip, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT);
#define OPTIONAL_EXT(flag, name, member, stype) do { \
        if (has_ext(ep, ne, name)) { g_vk.flag = 1; ext[n_ext++] = name; CHAIN(member, stype); } } while (0)
    OPTIONAL_EXT(has_custom_border_color, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME, cbc, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT);
    OPTIONAL_EXT(has_eds, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, eds, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT);
    OPTIONAL_EXT(has_eds2, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME, eds2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT);
    OPTIONAL_EXT(has_eds3, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME, eds3, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT);
    OPTIONAL_EXT(has_vertex_input_dynamic_state, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME, vids, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT);
    OPTIONAL_EXT(has_conditional_rendering, VK_EXT_CONDITIONAL_RENDERING_EXTENSION_NAME, cond, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT);
    OPTIONAL_EXT(has_transform_feedback, VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME, xfb, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TRANSFORM_FEEDBACK_FEATURES_EXT);
    OPTIONAL_EXT(has_provoking_vertex, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME, pv, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT);
    OPTIONAL_EXT(has_robustness2, VK_EXT_ROBUSTNESS_2_EXTENSION_NAME, rob2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT);
    OPTIONAL_EXT(has_device_fault, VK_EXT_DEVICE_FAULT_EXTENSION_NAME, fault, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT);
    if (ab_want > 0 && has_ext(ep, ne, VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME)) {
        ext[n_ext++] = VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME;
        CHAIN(abr, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ADDRESS_BINDING_REPORT_FEATURES_EXT);
        ab_ring = calloc(AB_N, sizeof *ab_ring), ab_labels = calloc(AL_N, sizeof *ab_labels);
        if (!ab_ring || !ab_labels) free(ab_ring), free(ab_labels), ab_ring = NULL, ab_labels = NULL;
    }
    // Ryujinx's SPIR-V declares fragment shader interlock whenever the host reports it (vk_pipeline.c spirv_fixup).
    OPTIONAL_EXT(has_fragment_shader_interlock, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME, fsi,
                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT);
    // Feedback loops (vk.h VkCtx.feedback): the layout, and barriers inside dynamic rendering
    int has_fbl = 0, has_lr = 0;
    if (has_ext(ep, ne, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
        has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME)) {
        has_fbl = has_lr = 1;
        ext[n_ext++] = VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME;
        CHAIN(fbl, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT);
        CHAIN(lr, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR);
    }
#ifdef GAME_NS2
    // NVN2 task and mesh shaders (vk_pipeline.c vk_pipeline_stages): VK_EXT_mesh_shader when the GPU has it
    OPTIONAL_EXT(has_mesh_shader, VK_EXT_MESH_SHADER_EXTENSION_NAME, mesh, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT);
    // The foliage's far shadow cascades shade one fragment per 2x2 pixels (vk_exec_draw.c mesh_shading_rate)
    OPTIONAL_EXT(has_vrs, VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME, vrs, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADING_RATE_FEATURES_KHR);
#endif
    vk_dlaa_device_exts(ep, ne, ext, &n_ext, 40);   // NGX's; the eight slots after it stay for the eight below
    // FSR 3.1 (vk_ffx.cpp): its Vulkan back end looks vkGetBufferMemoryRequirements2KHR up by that name, which resolves
    // only with the extension enabled (the core function has no suffix); without it the back end called address 0
    if ((vk_dlaa_fsr3() || vk_fg_wanted() || vk_dlssg_wanted()) && has_ext(ep, ne, VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME))
        ext[n_ext++] = VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME;
    // DLSS Frame Generation (vk_dlssg.c): Streamline's plugins look functions of extensions core in Vulkan 1.3 up by
    // their suffixed names too, which resolve only with the extension itself enabled
    if (vk_dlssg_wanted()) {
        static const char *const promoted[] = {VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                                               VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME,
                                               VK_KHR_BIND_MEMORY_2_EXTENSION_NAME, VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
                                               VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME, VK_KHR_MAINTENANCE_1_EXTENSION_NAME,
                                               VK_KHR_MAINTENANCE_2_EXTENSION_NAME, VK_KHR_MAINTENANCE_3_EXTENSION_NAME};
        for (size_t i = 0; i < sizeof promoted / sizeof *promoted && n_ext < 56; i++)
            if (has_ext(ep, ne, promoted[i])) ext[n_ext++] = promoted[i];
    }
    // Float atomic add (gfx_shader_float_atomics): the translator's RED / ATOMG .ADD.F32 become one atomic, not a compare-and-swap loop.
    OPTIONAL_EXT(has_atomic_float, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME, af, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT);
#ifndef _WIN32
    // Driver-backed guest memory (plat_mem_back): a pool's device memory mapped at the pool's address.
    if (has_ext(ep, ne, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME) && has_ext(ep, ne, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME)) {
        g_vk.has_map_placed = 1;
        ext[n_ext++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
        CHAIN(mmp, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT);
    }
#endif
    if (has_ext(ep, ne, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) { g_vk.has_memory_budget = 1; ext[n_ext++] = VK_EXT_MEMORY_BUDGET_EXTENSION_NAME; }
    // The game's own store of compiled pipelines (vk_pipe_binary.c vk_pbin_wanted: on by default on AMD's RDNA 1 / 2 branch): the extension needs maintenance5
    int pbin = 0;
    if (vk_pbin_wanted() && has_ext(ep, ne, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_MAINTENANCE_5_EXTENSION_NAME) &&
        n_ext + 2 <= sizeof ext / sizeof *ext) {
        pbin = 1;
        ext[n_ext++] = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_PIPELINE_BINARY_EXTENSION_NAME;
        CHAIN(m5, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES);
        CHAIN(pbin, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR);
    } else if (vk_pbin_wanted()) {
        rt_log("vk: pipeline binary store wanted (REKARINA_PIPE_BINARY), but the driver lacks VK_KHR_pipeline_binary or VK_KHR_maintenance5: off");
    }
    // ---- Memory priorities (REKARINA_MEM_PRIORITY, default 1; 0: every allocation as before, at the driver's 0.5)
    // When the game holds more video memory than the card has for it, Windows moves some of its allocations to system
    // memory, and nothing told it which: a 4 GB card's long session stood at 20 fps with the GPU busy 48 ms a frame at
    // 54 % load where the same spot after a restart ran at 41 fps and 17 ms with the same 3.4-3.5 GiB held (a tester's
    // pictures, 2.0.0-rc.5, 2026-11-25): what every frame draws into or reads had gone to system memory and what the
    // scene no longer used had stayed on the card. With VK_EXT_memory_priority an allocation says how much it matters
    // (vk.h VK_PRIO_*): the render targets, the frame's pools and the shadow maps most, the mirrors next, and
    // everything else, the textures made from the game's files with it, the default. The allocator applies it to
    // dedicated allocations and to pools; small sub-allocated things share blocks at the default.
    // Measured on an RTX 5070 with the process holding 8.7 GiB of unused memory beside the game (driver 11.3 to 13.4 GiB
    // against a budget of about 10; the Market and the field by turns, 1080p, two runs each, 2026-11-25): without
    // priorities the Market ran at 14 to 19 fps with the GPU busy 46 to 65 ms a frame and the field at 28 to 40 fps;
    // with them 72 to 75 and 82 to 86 fps, the GPU busy 7.4 to 9.5 ms.
    if (rt_knob("MEM_PRIORITY", "1") && has_ext(ep, ne, VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME) && n_ext < sizeof ext / sizeof *ext) {
        g_vk.has_memory_priority = 1;
        rt_log("vk: video memory allocations carry priorities (VK_EXT_memory_priority, REKARINA_MEM_PRIORITY)");
        ext[n_ext++] = VK_EXT_MEMORY_PRIORITY_EXTENSION_NAME;
        CHAIN(mprio, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PRIORITY_FEATURES_EXT);
    }
    // Full-screen exclusive disallowed on the swap chain (gfx_window_win.c gfx_window_swapchain_next): NVIDIA's and AMD's
    // Windows drivers report the extension; it needs surface capabilities 2 on the instance.
    if (g_inst_caps2 && fse_wanted() && has_ext(ep, ne, "VK_EXT_full_screen_exclusive") && n_ext < sizeof ext / sizeof *ext) {
        g_vk.has_fse = 1;
        ext[n_ext++] = "VK_EXT_full_screen_exclusive";
        rt_log("vk: swap chains disallow full-screen exclusive (REKARINA_VK_FSE=0: the driver's choice)");
    }
    // GPU timestamps on the CPU clock (vk_sync.c): the perf line splits GPU idle time into waiting for a submission or not.
    if (has_ext(ep, ne, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) { g_vk.has_calibrated = 2; ext[n_ext++] = VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME; }
    else if (has_ext(ep, ne, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) { g_vk.has_calibrated = 1; ext[n_ext++] = VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME; }
    if (vk_hdr_wanted() && has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME)) {   // the display's peak (vk_hdr_metadata)
        g_vk.has_hdr_metadata = 1;
        ext[n_ext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
    }
    // GPU breadcrumbs for a lost device (vk_crumbs.c): AMD's drivers and RADV report it.
    if (has_ext(ep, ne, VK_AMD_BUFFER_MARKER_EXTENSION_NAME)) { g_vk.has_buffer_marker = 1; ext[n_ext++] = VK_AMD_BUFFER_MARKER_EXTENSION_NAME; }
    // Pass marks on NVIDIA (vk_crumbs.c): checkpoints only with REKARINA_PASS_CRUMBS=1, since NVIDIA documents a cost for
    // the extension. NVIDIA's drivers report it, AMD's do not.
    if (vk_pass_marks_want_nv() && has_ext(ep, ne, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME)) {
        g_vk.has_nv_checkpoints = 1;
        ext[n_ext++] = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME;
    }
    int cmk_on = 0;   // VK_KHR_cooperative_matrix enabled and c->cmk chained (HMMA.16816 below, FSR 4 after it)
#ifdef GAME_NS2
    // Cooperative matrices (gfx_shader_coop_matrix): HMMA.16816 with an f16 accumulator, the matrix multiply of the game's
    // networks (the movies' and the 3D picture's upscalers), runs on the tensor cores (translator patch 0033) when the
    // device has VK_NV_cooperative_matrix's 16 x 8 x 16 f16 matrices at subgroup scope and 16-bit floats in shaders.
    // REKARINA_COOP_MATRIX=khr (a test switch) runs it on VK_KHR_cooperative_matrix's 16 x 16 x 16 f16 ones instead (patch
    // 0047), on a device that lists them: AMD's RDNA 3 and 4 have matrix units for them (WMMA), where every card without
    // the NV extension emulates the multiply in shared memory. Not on by default yet: no RDNA 3 or 4 card has run it here.
    // Never on AMD's Windows driver for RDNA 1 and 2 (vk_caps.amd_sc), switch or not: it lists the matrices without the
    // units and crashed inside vkCreateComputePipelines building the movie network's largest kernels with them
    // (docs/oot-xlate.md). REKARINA_COOP_MATRIX=0: the emulation everywhere.
    const char *coop_mode = cfg_get("REKARINA_COOP_MATRIX");
    int coop_off = coop_mode && !strcmp(coop_mode, "0"), coop_force_khr = coop_mode && !strcmp(coop_mode, "khr");
    int coop_ok = 0, coop_khr = 0;
    if (coop_force_khr && !hw_pol.coop_khr_allowed) {
        coop_force_khr = 0;
        rt_log("vk: REKARINA_COOP_MATRIX=khr not taken: AMD's driver for RDNA 1 and 2 crashes building these kernels");
    }
    if (!coop_off && !coop_force_khr && has_ext(ep, ne, VK_NV_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
        PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesNV q = (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesNV)
            vkGetInstanceProcAddr(g_vk.instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesNV");
        uint32_t np = 0;
        VkCooperativeMatrixPropertiesNV cp[64];
        if (q && q(g_vk.phys, &np, NULL) == VK_SUCCESS && np) {
            if (np > 64) np = 64;
            for (uint32_t i = 0; i < np; i++) cp[i] = (VkCooperativeMatrixPropertiesNV){.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_NV};
            if (q(g_vk.phys, &np, cp) != VK_SUCCESS) np = 0;
        }
        for (uint32_t i = 0; i < np && !coop_ok; i++)
            coop_ok = cp[i].MSize == 16 && cp[i].NSize == 8 && cp[i].KSize == 16 && cp[i].AType == VK_COMPONENT_TYPE_FLOAT16_NV &&
                      cp[i].BType == VK_COMPONENT_TYPE_FLOAT16_NV && cp[i].CType == VK_COMPONENT_TYPE_FLOAT16_NV &&
                      cp[i].DType == VK_COMPONENT_TYPE_FLOAT16_NV && cp[i].scope == VK_SCOPE_SUBGROUP_NV;
        if (coop_ok) {
            ext[n_ext++] = VK_NV_COOPERATIVE_MATRIX_EXTENSION_NAME;
            CHAIN(cm, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_NV);
        }
    }
    if (coop_force_khr && has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) && n_ext < sizeof ext / sizeof *ext) {
        PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR q = (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
            vkGetInstanceProcAddr(g_vk.instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
        uint32_t np = 0;
        VkCooperativeMatrixPropertiesKHR cp[64];
        if (q && q(g_vk.phys, &np, NULL) == VK_SUCCESS && np) {
            if (np > 64) np = 64;
            for (uint32_t i = 0; i < np; i++) cp[i] = (VkCooperativeMatrixPropertiesKHR){.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR};
            if (q(g_vk.phys, &np, cp) != VK_SUCCESS) np = 0;
        }
        for (uint32_t i = 0; i < np && !coop_khr; i++)
            coop_khr = cp[i].MSize == 16 && cp[i].NSize == 16 && cp[i].KSize == 16 && cp[i].AType == VK_COMPONENT_TYPE_FLOAT16_KHR &&
                       cp[i].BType == VK_COMPONENT_TYPE_FLOAT16_KHR && cp[i].CType == VK_COMPONENT_TYPE_FLOAT16_KHR &&
                       cp[i].ResultType == VK_COMPONENT_TYPE_FLOAT16_KHR && !cp[i].saturatingAccumulation &&
                       cp[i].scope == VK_SCOPE_SUBGROUP_KHR;
        if (coop_khr) {
            ext[n_ext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
            CHAIN(cmk, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR);
            cmk_on = 1;
        }
    }
#endif
    // FSR 4 (vk_ffx.cpp): AMD's upscaler library runs FSR 4's network in shaders that need device features the
    // application enables, and it offers FSR 4 by the card, not by what was enabled. FSR 4.1 brings a model per card
    // class (Longshot's gpu/vk/fsr4_models.h names its providers: FP8, INT8, INT8 Navi 2, Lite): the FP8 one, for the RX
    // 9000 cards, takes cooperative matrices of 8-bit floats (VK_KHR_cooperative_matrix with VK_EXT_shader_float8); the
    // INT8 ones, for RDNA 3 / 3.5 and RDNA 2, 8-bit integers (the 16-bit float, 8-bit integer and integer dot product
    // features are core and enabled with the rest of the chain). Until 1.2.11 both extensions were demanded, which only
    // RX 9000 cards have, so a Radeon 8060S that the library offers FSR 4 to ran FSR 3.1. Now on AMD cards each of the
    // two is enabled where the driver has it. The RX 6000 cards (RDNA 2) have no cooperative matrices at all, and FSR
    // 4.1's model for them works on 8-bit integer dot products: since 2.0 FSR 4 may run on an AMD card with 16-bit floats,
    // 8-bit integers and either cooperative matrices or integer dot products (fsr4_ready), and the library decides
    // whether it offers FSR 4 to the card at all (where it lists no FSR 4, as on an RDNA 2 laptop chip's older driver, it
    // runs FSR 3.1 by itself). FSR 3.1 runs where the library refuses FSR 4's context or dispatch (vk_ffx.cpp).
    // REKARINA_FSR4_EXTS=0 leaves the extensions and the gate out, and FSR 3.1 then runs in FSR 4's place
    // (vk_ffx.cpp fsr_version).
    int fsr4_exts = 0, fsr4_f8 = 0, fsr4_cm = 0, csd_on = 0;
#ifdef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
    if (hw_pol.fsr4_exts && rt_knob("FSR4_EXTS", "1") && n_ext + 2 <= sizeof ext / sizeof *ext) {
        fsr4_exts = 1;
        if (has_ext(ep, ne, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
            if (!cmk_on) {   // the HMMA path above (REKARINA_COOP_MATRIX=khr) may have enabled and chained it already
                ext[n_ext++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
                CHAIN(cmk, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR);
                cmk_on = 1;
            }
            fsr4_cm = 1;
            if (has_ext(ep, ne, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) {
                ext[n_ext++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
                CHAIN(f8, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT);
                fsr4_f8 = 1;
            }
        }
#if !defined(_WIN32) && defined(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
        // The Linux build of FSR 4 (vk_ffx.cpp vk_ffx_load: fsr4up-vk) takes derivatives in compute shaders for its auto
        // exposure, and its INT8 models for RDNA 2 and 3 need them in the network too: the application enables them,
        // as it does the matrices above. Windows is left as it was (AMD's library there asks for nothing more).
        if (has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) && n_ext + 1 <= sizeof ext / sizeof *ext) {
            ext[n_ext++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
            CHAIN(csd, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR);
            csd_on = 1;
        }
#endif
    }
#endif
#if !defined(_WIN32) && defined(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
    // Another maker's card on Linux: the Linux FSR 4 library offers its INT8 network to any card that can run it
    // (fsr4up-vk; vk_ffx.cpp fsr4_device), and that network's prepass takes derivatives in compute shaders as well
    if (!fsr4_exts && rt_knob("FSR4_EXTS", "1") && has_ext(ep, ne, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME) &&
        n_ext + 1 <= sizeof ext / sizeof *ext) {
        ext[n_ext++] = VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME;
        CHAIN(csd, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR);
        csd_on = 1;
    }
#endif
    // DEBUG-PIPESTATS: REKARINA_PIPESTATS=1: the driver's statistics of each pipeline (vk_pipeline.c pipestats_log)
    if (cfg_get("REKARINA_PIPESTATS") && has_ext(ep, ne, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME)) {
        ext[n_ext++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
        CHAIN(pep, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR);
    }
    // Graphics pipeline library: chained last so it can be dropped again when vk_caps_gpl declines it.
    void **gpl_link = NULL;
    if (has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) && has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME)) {
        ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
        gpl_link = tail;
        CHAIN(gpl, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT);
    }
    // DEBUG-PRESENTTIMING: REKARINA_PRESENT_TIMING=1: when each present's first pixel became visible, from the
    // presentation engine, for the pacing log (gfx_present.c)
    if (cfg_get("REKARINA_PRESENT_TIMING") && has_ext(ep, ne, VK_EXT_PRESENT_TIMING_EXTENSION_NAME) &&
        has_ext(ep, ne, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) && n_ext + 2 <= sizeof ext / sizeof *ext) {
        ext[n_ext++] = VK_EXT_PRESENT_TIMING_EXTENSION_NAME;
        ext[n_ext++] = VK_KHR_PRESENT_ID_2_EXTENSION_NAME;
        CHAIN(pt, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT);
        CHAIN(pid2, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR);
        g_vk.has_present_timing = 1;
    }
    // NVIDIA Reflex without Streamline (vk_reflex.c): VK_NV_low_latency2 and the present ids its markers name; or AMD
    // Anti-Lag 2 (VK_AMD_anti_lag)
    int reflex = vk_reflex_device_exts(ep, ne, ext, &n_ext, sizeof ext / sizeof *ext);
    if (reflex == 1) CHAIN(pid1, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR);
    else if (reflex == 2) CHAIN(antilag, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD);
    int drm_node = has_ext(ep, ne, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);   // vk_gpu_clock_hold below
    free(ep);

    // The driver fills the chain with what it supports; the same chain then enables all of it (robustBufferAccess
    // stays on: guest shaders index constant buffers freely and out-of-range reads must stay harmless).
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &c->f2);
    if (pbin && !c->pbin.pipelineBinaries) {
        rt_log("vk: pipeline binaries: the driver has the extension without its feature: off");
        pbin = 0;
    }
    if (g_vk.has_present_timing && !(c->pt.presentTiming && c->pid2.presentId2)) g_vk.has_present_timing = 0;
    // FSR 4 on a card AMD names no model for: on Windows its Lite model (vk_ffx_models.c), on Linux the INT8 network the
    // Linux FSR 4 library offers any card (vk_ffx.cpp fsr4_device). The three core features their shaders take, enabled
    // with the rest of the chain; on Linux also derivatives in compute shaders (above).
    g_vk.fsr4_lite_ready = c->f12.shaderFloat16 && c->f12.shaderInt8 && c->f13.shaderIntegerDotProduct;
#if !defined(_WIN32) && defined(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)
    if (!csd_on || !c->csd.computeDerivativeGroupLinear) g_vk.fsr4_lite_ready = 0;
#else
    (void)csd_on;
#endif
    if (cmk_on) c->cmk.cooperativeMatrixRobustBufferAccess = VK_FALSE;   // matrices load from shared memory only (and FSR 4's, below)
#ifdef VK_EXT_SHADER_FLOAT8_EXTENSION_NAME
    if (fsr4_exts) {
        // (the robust form of the matrix loads is the library's to ask for, as Longshot leaves it: off)
        if (fsr4_cm) c->cmk.cooperativeMatrixRobustBufferAccess = VK_FALSE;
        int fp8 = fsr4_f8 && c->f8.shaderFloat8 && c->f8.shaderFloat8CooperativeMatrix;
        int cm = fsr4_cm && c->cmk.cooperativeMatrix, idot = c->f13.shaderIntegerDotProduct;
        g_vk.fsr4_ready = c->f12.shaderFloat16 && c->f12.shaderInt8 && (cm || idot);
        rt_log("vk: FSR 4 on this AMD card (VK_KHR_cooperative_matrix: %s; VK_EXT_shader_float8: %s; shaderFloat16 %d, "
               "shaderInt8 %d, shaderIntegerDotProduct %d): FSR 4 %s",
               !fsr4_cm ? "not on this driver" : cm ? "cooperativeMatrix" : "without its feature",
               !fsr4_f8 ? "not on this driver" : fp8 ? "shaderFloat8 and shaderFloat8CooperativeMatrix" : "without its features",
               (int)c->f12.shaderFloat16, (int)c->f12.shaderInt8, (int)idot,
               !g_vk.fsr4_ready ? "cannot run here"
               : fp8            ? "can run (8-bit float matrices: the FP8 model where the library takes it)"
               : cm             ? "can run (8-bit integer models, as the library chooses)"
                                : "can run where the library lists it (its 8-bit integer model for cards without cooperative "
                                  "matrices); FSR 3.1 where it refuses");
    }
#endif
    if (cfg_get("REKARINA_PRESENT_TIMING"))
        rt_log("vk: present timing %s (presentTiming %d, presentAtAbsoluteTime %d, presentId2 %d)",
               g_vk.has_present_timing ? "on" : "not available", (int)c->pt.presentTiming, (int)c->pt.presentAtAbsoluteTime,
               (int)c->pid2.presentId2);
    vk_caps_features(&c->f2.features);
    if (gpl_link) {
        VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &gp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        if (!vk_caps_gpl(&c->gpl, &gp)) { *gpl_link = NULL; n_ext -= 2; }
    }
    const VkPhysicalDeviceFeatures *h = &c->f2.features;
    const char *miss = NULL;
    if (!c->f12.timelineSemaphore) miss = "timelineSemaphore";
    else if (!c->f13.dynamicRendering) miss = "dynamicRendering";
    else if (!c->f13.synchronization2) miss = "synchronization2";
    else if (!h->shaderStorageImageWriteWithoutFormat) miss = "shaderStorageImageWriteWithoutFormat";
    else if (!c->clip.depthClipControl) miss = "depthClipControl";
    else if (!h->shaderInt64) miss = "shaderInt64";
    else if (!h->samplerAnisotropy) miss = "samplerAnisotropy";
    else if (!h->independentBlend) miss = "independentBlend";
    else if (!h->geometryShader) miss = "geometryShader";
    else if (!h->textureCompressionBC) miss = "textureCompressionBC";
    if (miss) { rt_log("vk: required feature missing on %s: %s", g_vk.props.deviceName, miss); free(c); return 0; }
    if (!c->fault.deviceFault) g_vk.has_device_fault = 0;   // vkGetDeviceFaultInfoEXT needs the feature, not just the extension
    if (g_vk.has_map_placed && !(c->mmp.memoryMapPlaced && c->mmp.memoryUnmapReserve)) g_vk.has_map_placed = 0;
#ifndef _WIN32
    vk_mem_driver_memory(g_vk.has_map_placed);
#endif
    if (!c->af.shaderBufferFloat32AtomicAdd) g_vk.has_atomic_float = 0;   // storage buffers and device addresses both need it
#ifdef GAME_NS2
    if (g_vk.has_vrs) {   // the rate is set per draw: no rate attachment and no per-primitive rates
        c->vrs.attachmentFragmentShadingRate = c->vrs.primitiveFragmentShadingRate = VK_FALSE;
        g_vk.has_vrs = c->vrs.pipelineFragmentShadingRate;
        rt_log("vk: fragment shading rate: %s", g_vk.has_vrs ? "per draw" : "not supported");
    }
    if (g_vk.has_mesh_shader) {
        // only what the replay uses: the multiview, shading-rate and query parts need features this chain does not enable
        c->mesh.multiviewMeshShader = c->mesh.primitiveFragmentShadingRateMeshShader = c->mesh.meshShaderQueries = VK_FALSE;
        g_vk.has_mesh_shader = c->mesh.meshShader && c->mesh.taskShader;
        rt_log("vk: VK_EXT_mesh_shader: task %d, mesh %d", (int)c->mesh.taskShader, (int)c->mesh.meshShader);
    }
#endif
    g_vk.has_buffer_device_address = c->f12.bufferDeviceAddress;
    // sparse buffers with memory per piece (vk_memory.c "Partial mirrors"): the two features, enabled with every other
    // the device reports, and a graphics queue that takes binds
    g_vk.has_sparse_buffer = h->sparseBinding && h->sparseResidencyBuffer && g_gfx_sparse;
    g_vk.has_astc_ldr = h->textureCompressionASTC_LDR;
    g_vk.has_fragment_stores = h->fragmentStoresAndAtomics;
    {
        const char *e = cfg_get("REKARINA_FEEDBACK");
        int layout_ok = has_fbl && has_lr && c->fbl.attachmentFeedbackLoopLayout && c->lr.dynamicRenderingLocalRead;
        int want_layout = !(e && !strcmp(e, "restart"));
#ifdef GAME_OOT
        // OoT on a card that is not AMD's: the restart, unless REKARINA_FEEDBACK=layout asks for the layout.
        // The layout mode gives every attachable image the feedback usage at its creation, and with that usage an
        // RTX 5070 took 12.2 ms of GPU time for a frame of forest village at 2560x1440 against 9.0 without (75 against
        // 90 fps, standing camera); the game has two feedback draws a frame, so the restarts cost nothing to speak of.
        // The layout mode came for AMD cards, where the read without it showed dark blocks (vk.h VkCtx.feedback).
        if (!hw_pol.feedback_layout && !(e && !strcmp(e, "layout"))) want_layout = 0;
#endif
        g_vk.feedback = e && !strcmp(e, "0") ? VK_FEEDBACK_OFF : layout_ok && want_layout ? VK_FEEDBACK_LAYOUT : VK_FEEDBACK_RESTART;
        rt_log("vk: feedback loops: %s (attachmentFeedbackLoopLayout %d, dynamicRenderingLocalRead %d)",
               g_vk.feedback == VK_FEEDBACK_LAYOUT ? "feedback layout + by-region barrier"
               : g_vk.feedback == VK_FEEDBACK_RESTART ? "pass restart + full barrier" : "off (REKARINA_FEEDBACK=0)",
               has_fbl && c->fbl.attachmentFeedbackLoopLayout, has_lr && c->lr.dynamicRenderingLocalRead);
    }

    // Frame generation (vk_fg.cpp) presents on a second queue of the graphics family and acquires on a third
    static const float prio_all[3] = {1.0f, 1.0f, 1.0f};
    uint32_t nq_gfx = vk_fg_queue_count() < g_gfx_queues ? vk_fg_queue_count() : g_gfx_queues;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi[3] = {
        {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = g_vk.gfx_family, .queueCount = nq_gfx,
         .pQueuePriorities = prio_all}};
    uint32_t nqi = 1;
    if (g_vk.xfer_family != g_vk.gfx_family) {
        qi[1] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                          .queueFamilyIndex = g_vk.xfer_family, .queueCount = 1, .pQueuePriorities = &prio};
        nqi = 2;
    }
    // AMD frame generation's present queue (vk_fg_present_compute): a second queue of the compute-only family, beside the
    // async write-back's first
    // and its async compute queue for the generation work (vk_fg_async_wanted, REKARINA_FG_ASYNC): the next one
    int fg_compute = nq_gfx >= 2 && g_vk.awb_family != UINT32_MAX && g_awb_queues >= 2 &&
                     vk_fg_present_compute(gfx_window_vk_presentable(g_vk.instance, g_vk.phys, g_vk.awb_family));
    int fg_async = nq_gfx >= 2 && g_vk.awb_family != UINT32_MAX && vk_fg_async_wanted() &&
                   g_awb_queues >= 2u + (fg_compute ? 1u : 0u);
    // A graphics family of one queue (RADV, Mesa's driver for AMD's cards, the Steam Deck's included): AMD frame
    // generation presents and acquires on the compute-only family's second and third queues, as AMD's own samples
    // present from a compute queue; without them it would stay off for want of queues
    int fg_cq = vk_fg_queue_count() >= 3 && nq_gfx < 2 && g_vk.awb_family != UINT32_MAX && g_awb_queues >= 3 &&
                gfx_window_vk_presentable(g_vk.instance, g_vk.phys, g_vk.awb_family);
    uint32_t ncomp = fg_cq ? 3u : 1u + (fg_compute ? 1u : 0u) + (fg_async ? 1u : 0u);
    if (g_vk.awb_family != UINT32_MAX && g_vk.awb_family != g_vk.gfx_family && g_vk.awb_family != g_vk.xfer_family)
        qi[nqi++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                              .queueFamilyIndex = g_vk.awb_family, .queueCount = ncomp,
                                              .pQueuePriorities = prio_all};
    else g_vk.awb_family = UINT32_MAX, fg_compute = fg_async = fg_cq = 0;
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &c->f2, .queueCreateInfoCount = nqi,
                             .pQueueCreateInfos = qi, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    VkResult r = vk_dlssg_create_device(g_vk.instance, g_vk.phys, &di, &g_vk.device);
#ifdef GAME_NS2
    int coop_features = c->cm.cooperativeMatrix && c->f12.shaderFloat16;   // read before the chain is freed
    // (the KHR matrices' modules take the Vulkan memory model, translator patch 0047)
    int coop_khr_features = cmk_on && c->cmk.cooperativeMatrix && c->f12.shaderFloat16 && c->f12.vulkanMemoryModel &&
                            c->f12.vulkanMemoryModelDeviceScope;
#endif
    int nu_feature = c->f12.shaderSampledImageArrayNonUniformIndexing;
    int reflex_feature = reflex == 1 ? c->pid1.presentId : reflex == 2 ? c->antilag.antiLag : 0;
    free(c);
    {   // REKARINA_NONUNIFORM=0|1|all (gfx_shader.c patch_nonuniform): texture array accesses with a per-invocation index
        // (1) or every computed index (all) decorated NonUniform. Vulkan leaves such an access undefined without the
        // decoration. It is off by default on NVIDIA, whose hardware takes a descriptor per lane anyway, and on AMD:
        // on an RX 6600 (AMD's Windows driver, RDNA 2) 1.2.9's decorated modules crashed the driver now and then while
        // it linked a pipeline from stage libraries in play (amdvlk64.dll in vk_pipeline.c gpl_link, as new effects
        // came up), and with REKARINA_NONUNIFORM=0 the same fights ran clean; on RDNA 3 / 4 it did not change the
        // flicker it was meant for. Other GPUs keep 1. =1 turns it on anywhere for tests; it needs
        // shaderSampledImageArrayNonUniformIndexing.
        const char *e = cfg_get("REKARINA_NONUNIFORM");
        int set = e && *e;
        int mode = set ? (!strcmp(e, "all") ? 2 : strcmp(e, "0") != 0) : hw_pol.nonuniform;
        gfx_shader_nonuniform = nu_feature ? mode : 0;
        rt_log("vk: texture array accesses decorated NonUniform: %s%s",
               !mode ? "off" : !nu_feature ? "no, the device lacks the feature"
               : mode == 2 ? "every computed index" : "those with a per-invocation index",
               set ? " (REKARINA_NONUNIFORM)" : hw_pol.nvidia ? " (NVIDIA: not needed; REKARINA_NONUNIFORM=1 turns it on)"
               : hw_pol.amd ? " (AMD: off by default; REKARINA_NONUNIFORM=1 turns it on)"
                     : " (the default here; REKARINA_NONUNIFORM=0 turns it off)");
    }
    if (r != VK_SUCCESS) { rt_log("vk: vkCreateDevice failed (%d)", (int)r); return 0; }
    {   // the Steam Deck's GPU held at amdgpu's peak power state (vk_gpu_clock.c; Linux, REKARINA_GPU_CLOCK)
        void vk_gpu_clock_hold(VkPhysicalDevice pd, int drm_ext);
        vk_gpu_clock_hold(g_vk.phys, drm_node);
    }
    vk_uc_init(g_vk.device);   // DEBUG-USECHECK: before the first image, view or semaphore
    if (pbin) vk_pbin_init(g_vk.device);   // vk_pipe_binary.c: its functions and the store's file
    vk_dlssg_device_ready(g_vk.device);
    vk_reflex_device(g_vk.device, reflex_feature);
    vkGetDeviceQueue(g_vk.device, g_vk.gfx_family, 0, &g_vk.gfx_queue);
    if (nq_gfx >= 2) {
        VkQueue present, acquire;
        if (fg_compute) vkGetDeviceQueue(g_vk.device, g_vk.awb_family, 1, &present);
        else vkGetDeviceQueue(g_vk.device, g_vk.gfx_family, 1, &present);
        vkGetDeviceQueue(g_vk.device, g_vk.gfx_family, nq_gfx - 1, &acquire);
        VkQueue async = VK_NULL_HANDLE;
        if (fg_async) vkGetDeviceQueue(g_vk.device, g_vk.awb_family, ncomp - 1, &async);
        vk_fg_queues(present, fg_compute ? g_vk.awb_family : g_vk.gfx_family, acquire, g_vk.gfx_family, async, g_vk.awb_family);
        rt_log("fg: queues: the graphics family offers %u, the compute-only family %u; AMD frame generation presents on the "
               "%s family's second queue%s (REKARINA_FG_PRESENT_QUEUE, REKARINA_FG_ASYNC)", g_gfx_queues, g_awb_queues,
               fg_compute ? "compute-only" : "graphics",
               fg_async ? ", its generation work on a compute queue of its own" : ", its generation work beside the game's");
    }
    if (fg_cq) {
        VkQueue present, acquire;
        vkGetDeviceQueue(g_vk.device, g_vk.awb_family, 1, &present);
        vkGetDeviceQueue(g_vk.device, g_vk.awb_family, 2, &acquire);
        vk_fg_queues(present, g_vk.awb_family, acquire, g_vk.awb_family, VK_NULL_HANDLE, g_vk.awb_family);
        rt_log("fg: queues: the graphics family offers %u, the compute-only family %u; AMD frame generation presents and "
               "acquires on the compute-only family's second and third queues", g_gfx_queues, g_awb_queues);
    } else if (vk_fg_queue_count() >= 3 && nq_gfx < 2) {
        rt_log("fg: queues: the graphics family offers %u, the compute-only family %u%s: no queues for AMD frame generation",
               g_gfx_queues, g_awb_queues, g_vk.awb_family != UINT32_MAX && g_awb_queues >= 3 ? " (it cannot present to the window)" : "");
    }
    if (g_vk.xfer_family != g_vk.gfx_family) vkGetDeviceQueue(g_vk.device, g_vk.xfer_family, 0, &g_vk.xfer_queue);
    else { g_vk.xfer_queue = g_vk.gfx_queue; g_vk.xfer_shared = 1; }
    if (g_vk.awb_family != UINT32_MAX) vkGetDeviceQueue(g_vk.device, g_vk.awb_family, 0, &g_vk.awb_queue);

    VkPhysicalDeviceExternalMemoryHostPropertiesEXT emh = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT mpp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    if (g_vk.has_map_placed) emh.pNext = &mpp;
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &emh};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
    g_vk.min_imported_host_alignment = (uint32_t)emh.minImportedHostPointerAlignment;
    g_vk.map_placed_align = (uint32_t)(mpp.minPlacedMemoryMapAlignment ? mpp.minPlacedMemoryMapAlignment : 4096);
#ifdef GAME_NS2
    // NVN2 shaders reach global memory at loaded addresses through device addresses of the pool buffers (vk_memory.c
    // vk_mem_gmem_table); shaderInt64 is required above. Read by gfx_shader_set_host, which vk_caps_init calls.
    gfx_shader_gmem = g_vk.has_buffer_device_address;
    gfx_shader_float_atomics = g_vk.has_atomic_float && rt_knob("FLOAT_ATOMICS", "1");
    // 1: NV's 16 x 8 x 16, 2: KHR's 16 x 16 x 16 (vk_caps.c takes 2 back where compute does not run 32 lanes wide)
    gfx_shader_coop_matrix = coop_ok && coop_features ? 1 : coop_khr && coop_khr_features ? 2 : 0;
    rt_log("vk: HMMA.16816 %s", gfx_shader_coop_matrix == 1 ? "on cooperative matrices (VK_NV_cooperative_matrix)"
                                 : gfx_shader_coop_matrix == 2 ? "on 16 x 16 x 16 cooperative matrices (VK_KHR_cooperative_matrix)"
                                                               : "emulated in shared memory");
    {   // REKARINA_MESH_INDICES=auto|whole|split: how a mesh shader's entry point stores a primitive's indices (translator
        // patch 0041). Split (a thread per index byte) is what NVIDIA has run since the first mesh draw and stays there;
        // AMD's Windows driver for RDNA 1 and 2 loses split stores (no mesh draw showed anything), so every other
        // device gets whole vectors, which no driver has a reason to lose.
        const char *mi = cfg_get("REKARINA_MESH_INDICES");
        gfx_shader_mesh_whole = mi && !strcmp(mi, "whole") ? 1 : mi && !strcmp(mi, "split") ? 0 : hw_pol.mesh_whole;
        rt_log("vk: mesh shaders store a primitive's indices %s (REKARINA_MESH_INDICES)",
               gfx_shader_mesh_whole ? "whole, one thread a primitive" : "split, one thread an index");
    }
    rt_log("vk: float atomic add %s", gfx_shader_float_atomics ? "native (VK_EXT_shader_atomic_float)" : "as compare-and-swap loops");
    rt_log("vk: NVN2 global memory pool table %s", gfx_shader_gmem ? "on (bufferDeviceAddress)" : "off: no bufferDeviceAddress");
#endif
    vk_caps_init(&g_vk);
    mem_result_set_wait(guard_wait, kern_guest_thread);   // REKARINA_RESULT_GUARD (memory.c)
    mem_result_setup(vk_sync_fence_done, result_frame);   // REKARINA_RESULT_WATCH (memory.c)

    sec_init();
    static VmaVulkanFunctions vma_fn;
    vma_fn.vkAllocateMemory = prio_alloc;   // priorities, the refusal memo, and REKARINA_SECTIONS' timing inside it
    vma_fn.vkFreeMemory = memo_free;
    // Blocks of 16 MiB (REKARINA_VMA_BLOCK_MB; the allocator's own default is 256): a block goes back to the system only
    // when nothing is left in it, and the textures of a map the player left (vk_texture.c evict_cold) were made
    // together, so they empty small blocks whole where they left a quarter-gigabyte block a tenth full: after four
    // map changes the blocks held 1.9 GiB with no allocation in it, counted against the video memory budget. 64 MiB
    // blocks still held 0.7-1.2 GiB free late in a 4-map tour: a texture that stayed or a mirror pinned each one. With
    // 16 MiB the free space inside blocks after the tour was 495 MiB against 884 (the driver's count 8,910 against
    // 9,274), and 721-843 against 928-1,155 in another pair, with no more frames over 25 ms (2026-11-17).
    const char *bm = cfg_get("REKARINA_VMA_BLOCK_MB");
    int block_mb = bm && atoi(bm) >= 16 ? atoi(bm) : 16;
    // DEBUG-HEAPLIMIT: REKARINA_VMA_HEAP_MB=<heap 0>[,<heap 1>...] (MiB, 0 = no limit): the allocator refuses what would
    // take a heap past that (VK_ERROR_OUT_OF_DEVICE_MEMORY), as the 4 GB cards' drivers did, so the paths that answer a
    // refused allocation (vk_memory.c "A refused allocation") run on a large card. With REKARINA_VRAM_BUDGET_MB the
    // budget the game sees fits it. Memory the game allocates without the allocator (host imports) is not counted.
    static VkDeviceSize heap_limit[VK_MAX_MEMORY_HEAPS];
    int heap_limited = 0;
    {
        const char *e = cfg_get("REKARINA_VMA_HEAP_MB");
        for (uint32_t h = 0; e && *e && h < g_vk.mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++) {
            long mb = strtol(e, (char **)&e, 10);
            heap_limit[h] = mb > 0 ? (VkDeviceSize)mb << 20 : VK_WHOLE_SIZE;
            heap_limited |= mb > 0;
            if (*e == ',') e++;
            else e = NULL;
        }
        for (uint32_t h = 0; heap_limited && h < g_vk.mem_props.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++) {
            if (!heap_limit[h]) heap_limit[h] = VK_WHOLE_SIZE;
            if (heap_limit[h] != VK_WHOLE_SIZE)
                rt_log("vk: DEBUG-HEAPLIMIT heap %u: the allocator refuses past %llu MiB", h, (unsigned long long)(heap_limit[h] >> 20));
        }
    }
    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.device, .instance = g_vk.instance,
                                 .pHeapSizeLimit = heap_limited ? heap_limit : NULL,
                                 .vulkanApiVersion = VK_API_VERSION_1_3,
                                 .preferredLargeHeapBlockSize = (VkDeviceSize)block_mb << 20,
                                 .flags = (g_vk.has_buffer_device_address ? VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT : 0) |
                                          (g_vk.has_memory_budget ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT : 0) |
                                          (g_vk.has_memory_priority ? VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT : 0),
                                 .pDeviceMemoryCallbacks = vk_headroom_callbacks(),
                                 .pVulkanFunctions = vma_fn.vkAllocateMemory ? &vma_fn : NULL};
    rsv_start(g_vk.device, (uint64_t)block_mb << 20);   // before the allocator's first block (REKARINA_VMA_RESERVE)
    if ((r = vmaCreateAllocator(&ai, &g_vk.vma)) != VK_SUCCESS) { rt_log("vk: vmaCreateAllocator failed (%d)", (int)r); return 0; }
    {   // DEBUG-VRAMHOG: REKARINA_VRAM_HOG_MB=<n> takes that much device memory away for the life of the process, to see
        // the port on a card with less VRAM (dedicated 256 MiB buffers, never used)
        const char *e = cfg_get("REKARINA_VRAM_HOG_MB");
        int mb = e ? atoi(e) : 0, got = 0;
        for (int i = 0; i < mb / 256; i++) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256ull << 20,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
            VmaAllocationCreateInfo ci = {.usage = VMA_MEMORY_USAGE_GPU_ONLY, .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT,
                                          .priority = VK_PRIO_TEXTURE};   // (it stands for textures nothing draws with)
            VkBuffer hb;
            VmaAllocation ha;
            if (vmaCreateBuffer(g_vk.vma, &bi, &ci, &hb, &ha, NULL) == VK_SUCCESS) got += 256;
        }
        if (mb) rt_log("vk: DEBUG-VRAMHOG holds %d MiB of device memory", got);
    }

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    if ((r = vkCreateSemaphore(g_vk.device, &si, NULL, &g_vk.timeline)) != VK_SUCCESS) {
        rt_log("vk: timeline semaphore creation failed (%d)", (int)r);
        return 0;
    }
    vk_crumbs_init(&g_vk);
    return 1;
}

static long g_errors_total;     // outlives the device so the probe can print it after vk_shutdown

static void destroy_all(void) {
    gfx_window_release_vk();
    if (g_vk.device) vkDeviceWaitIdle(g_vk.device);
    if (g_ready) vk_interface_coverage_release();
    if (g_vk.device) vk_astc_release();
    if (g_vk.device) vk_crumbs_release();
    if (g_vk.device && g_ready) vk_fsr3own_release();   // (vk_ctx answers only while g_ready: a failed start made none)
    if (g_vk.timeline) vkDestroySemaphore(g_vk.device, g_vk.timeline, NULL);
    vk_headroom_stop();
    if (g_vk.vma) vmaDestroyAllocator(g_vk.vma);
    if (g_vk.device) vkDestroyDevice(g_vk.device, NULL);
    if (g_vk.messenger) {
        PFN_vkDestroyDebugUtilsMessengerEXT f =
            (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.instance, "vkDestroyDebugUtilsMessengerEXT");
        if (f) f(g_vk.instance, g_vk.messenger, NULL);
    }
    if (g_vk.instance) vkDestroyInstance(g_vk.instance, NULL);
    g_errors_total += g_vk.validation_errors;
    memset(&g_vk, 0, sizeof g_vk);
}

long vk_validation_errors_total(void) { return g_errors_total + (g_ready ? g_vk.validation_errors : 0); }

int vk_init(void) {
    plat_mutex_lock(&g_lock);
    if (!g_ready) {
        memset(&g_vk, 0, sizeof g_vk);
        if (create_instance() && pick_device() && create_device()) g_ready = 1, vk_headroom_start(), vk_dlaa_init();
        else destroy_all();
    }
    int ok = g_ready;
    plat_mutex_unlock(&g_lock);
    return ok;
}

void vk_shutdown(void) {
    plat_mutex_lock(&g_lock);
    if (g_ready) { destroy_all(); g_ready = 0; }
    plat_mutex_unlock(&g_lock);
}

VkCtx *vk_ctx(void) { return g_ready ? &g_vk : NULL; }

static const char *fault_address_type(VkDeviceFaultAddressTypeEXT t) {
    switch (t) {
    case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT: return "none";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT: return "read invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT: return "write invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT: return "execute invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT: return "instruction pointer (unknown)";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT: return "instruction pointer (invalid)";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT: return "instruction pointer (fault)";
    default: return "unknown type";
    }
}

// A hang seen before any loss (vk_sync.c completion_main: no submission finished for seconds while work was pending):
// the breadcrumbs and the pass and draw marks that are on, once per run, while the GPU still holds them. The line's
// "GPU hang" counts as a lost device for the runs after it (report.c), which mark their passes and draws (vk_crumbs.c
// marks_after_loss): the Deck's faults ended in a kill before the game saw a loss, so no run after them had the marks.
void vk_gpu_hang_report(double secs, uint64_t reached, uint64_t issued) {
    static int said;
    if (__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) return;
    rt_log("vk: GPU hang: no submission finished for %.1f s while %llu waited (the last finished %llu); where the GPU "
           "stopped:", secs, (unsigned long long)(issued - reached), (unsigned long long)reached);
    vk_crumbs_report();
    vk_pass_marks_report();
}

// The query runs once per process. Threads that hit the loss at the same time wait on the lock until it is logged, so
// none of them reaches its rt_fatal and ends the process before the report is written.
void vk_device_fault_report(VkResult r) {
    static PlatMutex lock = PLAT_MUTEX_INIT;
    static int done;
    if (r != VK_ERROR_DEVICE_LOST) return;
    plat_mutex_lock(&lock);
    if (done) { plat_mutex_unlock(&lock); return; }
    done = 1;
    vk_crumbs_report();
    vk_pass_marks_report();
    vk_texture_vram_history_report();
    VkCtx *c = vk_ctx();
    PFN_vkGetDeviceFaultInfoEXT get =
        c && c->has_device_fault ? (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(c->device, "vkGetDeviceFaultInfoEXT")
                                 : NULL;
    if (!get) {
        rt_log("vk: device lost; no fault report (VK_EXT_device_fault %s)", c && c->has_device_fault ? "has no entry point"
                                                                                                    : "not enabled");
        plat_mutex_unlock(&lock);
        return;
    }
    VkDeviceFaultCountsEXT n = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    VkResult q = get(c->device, &n, NULL);
    VkDeviceFaultAddressInfoEXT *ai = calloc(n.addressInfoCount + 1, sizeof *ai);
    VkDeviceFaultVendorInfoEXT *vi = calloc(n.vendorInfoCount + 1, sizeof *vi);
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = ai, .pVendorInfos = vi};
    uint64_t binary = n.vendorBinarySize;
    // The vendor binary (NVIDIA: a GPU crash dump that names the faulting shader for tools that read it) is written beside
    // the log as rekarina-device-fault.bin, or into the working folder when the log goes elsewhere; it costs nothing
    // until a device is lost, and a lost device in anyone's play then leaves it for the problem report.
    // REKARINA_FAULT_BIN=<file> names another file, =0 writes none.
    const char *bin_path = cfg_env("REKARINA_FAULT_BIN");
    static char def_path[1024];
    if (!bin_path || !*bin_path) {
        const char *lp = rt_log_path();
        snprintf(def_path, sizeof def_path, "%s", lp ? lp : "");
        char *cut = strrchr(def_path, '/'), *cut2 = strrchr(def_path, '\\');
        if (cut2 > cut) cut = cut2;
        if (cut) snprintf(cut + 1, sizeof def_path - (size_t)(cut + 1 - def_path), RT_FILE_STEM "-device-fault.bin");
        else snprintf(def_path, sizeof def_path, RT_FILE_STEM "-device-fault.bin");
        bin_path = def_path;
    } else if (!strcmp(bin_path, "0")) {
        bin_path = NULL;
    }
    void *bin = bin_path && *bin_path && binary ? malloc(binary) : NULL;
    info.pVendorBinaryData = bin;
    if (!bin) n.vendorBinarySize = 0;
    if (q == VK_SUCCESS && ai && vi) q = get(c->device, &n, &info);
    if (bin && (q == VK_SUCCESS || q == VK_INCOMPLETE)) {
        FILE *f = fopen(bin_path, "wb");
        size_t w = f ? fwrite(bin, 1, (size_t)n.vendorBinarySize, f) : 0;
        if (f) fclose(f);
        rt_log("vk: device fault vendor binary: %zu of %llu bytes written to %s", w, (unsigned long long)binary, bin_path);
    }
    free(bin);
    if (q != VK_SUCCESS && q != VK_INCOMPLETE) {
        rt_log("vk: device lost; vkGetDeviceFaultInfoEXT failed (%d)", (int)q);
    } else {
        rt_log("vk: device fault: \"%s\" (%u address infos, %u vendor infos, vendor binary %llu bytes)", info.description,
               n.addressInfoCount, n.vendorInfoCount, (unsigned long long)binary);
        // The faulting access lies in the precision-aligned range around the reported address.
        for (uint32_t i = 0; i < n.addressInfoCount; i++)
            rt_log("vk: device fault address %u: %s at %#llx, precision %#llx", i, fault_address_type(ai[i].addressType),
                   (unsigned long long)ai[i].reportedAddress, (unsigned long long)ai[i].addressPrecision);
        for (uint32_t i = 0; i < n.addressInfoCount; i++)
            if (ai[i].addressType != VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT &&
                ai[i].addressType != VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT &&
                ai[i].addressType != VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT)
                vk_mem_fault_report(ai[i].reportedAddress, ai[i].addressPrecision), addr_fault_report(ai[i].reportedAddress, ai[i].addressPrecision);
            else
                addr_ip_report(ai[i].reportedAddress);   // DEBUG-FAULTIP
        for (uint32_t i = 0; i < n.vendorInfoCount; i++)
            rt_log("vk: device fault vendor info %u: \"%s\" code %#llx data %#llx", i, vi[i].description,
                   (unsigned long long)vi[i].vendorFaultCode, (unsigned long long)vi[i].vendorFaultData);
    }
    free(ai);
    free(vi);
    plat_mutex_unlock(&lock);
}

int vk_selftest(void) {
    if (!vk_init()) return 1;
    VkCtx *c = &g_vk;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64 << 10,
                             .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO, .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT};
    VkBuffer buf;
    VmaAllocation alloc;
    VkResult r = vmaCreateBuffer(c->vma, &bi, &aci, &buf, &alloc, NULL);
    if (r != VK_SUCCESS) { rt_log("vk selftest: vmaCreateBuffer failed (%d)", (int)r); return 2; }
    vmaDestroyBuffer(c->vma, buf, alloc);

    VkSemaphoreSignalInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = c->timeline, .value = 1};
    if ((r = vkSignalSemaphore(c->device, &sig)) != VK_SUCCESS) { rt_log("vk selftest: vkSignalSemaphore failed (%d)", (int)r); return 3; }
    uint64_t value = 1;
    VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &c->timeline,
                              .pValues = &value};
    if ((r = vkWaitSemaphores(c->device, &wi, 1000000000ull)) != VK_SUCCESS) { rt_log("vk selftest: vkWaitSemaphores failed (%d)", (int)r); return 4; }
    uint64_t now = 0;
    vkGetSemaphoreCounterValue(c->device, c->timeline, &now);
    if (now != 1) { rt_log("vk selftest: timeline value %llu, expected 1", (unsigned long long)now); return 5; }
    return 0;
}

// --probe-vkdevice (host.h)
int probe_vkdevice(void) {
    int rc = vk_selftest();
    VkCtx *c = vk_ctx();
    if (rc || !c) { printf("probe-vkdevice: FAILED (selftest %d)\n", rc ? rc : 1); vk_shutdown(); return 1; }
    uint32_t v = c->props.apiVersion;
    printf("probe-vkdevice: device %d \"%s\" api %u.%u.%u, gfx queue family %u, transfer family %u%s, host import alignment %#x\n",
           c->device_index, c->props.deviceName, VK_API_VERSION_MAJOR(v), VK_API_VERSION_MINOR(v), VK_API_VERSION_PATCH(v),
           c->gfx_family, c->xfer_family, c->xfer_shared ? " (shared queue)" : "", c->min_imported_host_alignment);
    printf("probe-vkdevice: optional: custom_border=%d eds=%d eds2=%d eds3=%d vertex_input=%d cond_render=%d xfb=%d provoking=%d "
           "robustness2=%d fault=%d budget=%d bda=%d interlock=%d buffer_marker=%d nv_checkpoints=%d validation=%d\n",
           c->has_custom_border_color, c->has_eds, c->has_eds2, c->has_eds3, c->has_vertex_input_dynamic_state,
           c->has_conditional_rendering, c->has_transform_feedback, c->has_provoking_vertex, c->has_robustness2,
           c->has_device_fault, c->has_memory_budget, c->has_buffer_device_address, c->has_fragment_shader_interlock,
           c->has_buffer_marker, c->has_nv_checkpoints, c->validation);
    vk_shutdown();
    printf("probe-vkdevice: %s (validation errors %ld)\n", g_errors_total ? "FAILED" : "passed", g_errors_total);
    return g_errors_total ? 1 : 0;
}

// ---- pipelines the driver's compiler refuses
// AMD's Windows compiler refuses some of the game's programs (ReLink, 2026-11-18: VK_ERROR_UNKNOWN for the Market's
// dogs on an RX 6600, whose draws were then left out) and Intel's A-series driver refuses optimised builds of some
// compute pipelines (Longshot, 2026-11-21: its ASTC decoder was never made and every texture was decoded on the CPU).
// Both drivers build those without their optimizer. So a creation that fails with anything but running out of memory
// or a lost device is asked once more with VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT; the first 20 are logged.
// DEBUG-PIPEREFUSE: REKARINA_PIPE_REFUSE=<n> takes every n-th first try as refused without asking the driver, to run
// that path where no driver refuses.
static int pipe_refuse_n = -1;
static volatile int32_t pipe_tries, pipe_retries;

static int pipe_refused_for_test(void) {
    if (pipe_refuse_n < 0) {
        const char *e = cfg_env("REKARINA_PIPE_REFUSE");
        pipe_refuse_n = e && *e ? atoi(e) : 0;
    }
    return pipe_refuse_n > 0 && plat_inc32(&pipe_tries) % pipe_refuse_n == 0;
}

static int pipe_retry_wanted(VkResult r, VkPipelineCreateFlags f) {
    return r < 0 && r != VK_ERROR_OUT_OF_HOST_MEMORY && r != VK_ERROR_OUT_OF_DEVICE_MEMORY && r != VK_ERROR_DEVICE_LOST &&
           !(f & VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT);
}

static void pipe_retry_log(const char *what, VkResult first, VkResult second) {
    if (plat_inc32(&pipe_retries) <= 20)
        rt_log("vk: a %s pipeline failed (%d) with the driver's optimizer: %s", what, (int)first,
               second == VK_SUCCESS ? "made without it" : "not made without it either");
}

// The build gate. Three starts of an RTX 3080 (NVIDIA 621.40, 3840x2160, Windows HDR on) with Fullscreen and a picture
// height other than the window's stopped inside the driver (nvoglv64.dll+0xf6389 reading 0x10, once +0x9ceca) on a
// thread four frames under its start, as a pipeline builder's call is, right after the entry step queued the mesh
// pipelines' stage libraries; each of those starts had not logged its window yet, and the good starts made the window
// and its swap chain before that point (2026-11-26). The progress picture opens the window on the main thread while the
// step's builders run (boot.c prep_wait), so the surface and swap chain were made at the same time as pipelines. They are
// no longer: making them waits for the builds under way and holds new ones back meanwhile (REKARINA_BUILD_GATE=0: off).
static PlatMutex build_gate = PLAT_MUTEX_INIT;
static _Thread_local int gate_held;   // this thread holds the gate closed (nested): its own builds pass
static int gate_on(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("BUILD_GATE", "1") != 0;
    return on;
}
void vk_build_gate_close(const char *what) {
    if (!gate_on() || gate_held++) return;
    uint64_t t0 = plat_now_ns();
    plat_mutex_lock(&build_gate);
    uint64_t ms = (plat_now_ns() - t0) / 1000000;
    if (ms >= 50) rt_log("vk: %s waited %llu ms for the pipeline builds under way", what, (unsigned long long)ms);
}
void vk_build_gate_open(void) {
    if (!gate_on() || !gate_held || --gate_held) return;
    plat_mutex_unlock(&build_gate);
}
static void gate_in(void) { if (!gate_held && gate_on()) plat_mutex_lock_shared(&build_gate); }
static void gate_out(void) { if (!gate_held && gate_on()) plat_mutex_unlock_shared(&build_gate); }

// DEBUG-PIPEMEM: REKARINA_PIPE_MEM_TRACE=<MiB>: the pipeline builds run one at a time, each followed by a look at the
// device-local heaps' usage (VK_EXT_memory_budget). The rise is summed by kind (graphics, library, compute) and apart
// from what grew between builds (images, buffers, the allocator's blocks); a build that raised it by at least <MiB> is
// logged. On NVIDIA the driver's part of video memory grew to 1.7 GB on a 4 GB card over a long round, and destroying
// pipelines gave nothing back (PIPE_EVICT, 2026-12-04): this says whether the growth follows the builds one by one
// (their code) or comes in steps (a pool sized for the largest pipeline so far, such as the local memory for spills).
// Taken after the build gate (gate_in), released before gate_out, so it never waits on the gate while held.
static int pm_mib = -1;
static PlatMutex pm_lock = PLAT_MUTEX_INIT;
static uint64_t pm_rise[3], pm_count[3], pm_jumps[3], pm_between, pm_last, pm_next_report = 500;
static uint64_t pm_used(void) {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &b};
    vkGetPhysicalDeviceMemoryProperties2(g_vk.phys, &p2);
    uint64_t u = 0;
    for (uint32_t h = 0; h < p2.memoryProperties.memoryHeapCount && h < VK_MAX_MEMORY_HEAPS; h++)
        if (p2.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) u += b.heapUsage[h];
    return u;
}
static int pm_begin(uint64_t *before) {
    if (pm_mib < 0) {
        const char *e = cfg_get("REKARINA_PIPE_MEM_TRACE");
        int v = e && *e ? atoi(e) : 0;
        if (v > 0 && !g_vk.has_memory_budget) v = 0;
        if (v > 0) rt_log("PIPEMEM: pipeline builds one at a time, a rise of %d MiB or more logged (REKARINA_PIPE_MEM_TRACE)", v);
        pm_mib = v;
    }
    if (!pm_mib) return 0;
    plat_mutex_lock(&pm_lock);
    uint64_t u = pm_used();
    if (pm_last && u > pm_last) pm_between += u - pm_last;
    *before = u;
    return 1;
}
static void pm_end(uint64_t before, int kind, VkResult r) {
    static const char *names[3] = {"graphics", "library", "compute"};
    uint64_t u = pm_used();
    pm_count[kind]++;
    if (u > before) {
        uint64_t d = u - before;
        pm_rise[kind] += d;
        if (d >= (uint64_t)pm_mib << 20) {
            pm_jumps[kind]++;
            rt_log("PIPEMEM a %s build (#%llu of its kind, result %d) raised the device-local usage by %.1f MiB to %.0f MiB",
                   names[kind], (unsigned long long)pm_count[kind], (int)r, d / 1048576.0, u / 1048576.0);
        }
    }
    pm_last = u;
    uint64_t n = pm_count[0] + pm_count[1] + pm_count[2];
    if (n >= pm_next_report) {
        pm_next_report = n + 500;
        rt_log("PIPEMEM after %llu builds: graphics %llu +%.0f MiB (%llu jumps), libraries %llu +%.0f MiB (%llu), compute %llu "
               "+%.0f MiB (%llu); between builds +%.0f MiB; device-local in use %.0f MiB", (unsigned long long)n,
               (unsigned long long)pm_count[0], pm_rise[0] / 1048576.0, (unsigned long long)pm_jumps[0],
               (unsigned long long)pm_count[1], pm_rise[1] / 1048576.0, (unsigned long long)pm_jumps[1],
               (unsigned long long)pm_count[2], pm_rise[2] / 1048576.0, (unsigned long long)pm_jumps[2],
               pm_between / 1048576.0, u / 1048576.0);
    }
    plat_mutex_unlock(&pm_lock);
}

// What the driver says of each build through an application pipeline cache (VkPipelineCreationFeedback, core in Vulkan
// 1.3, which the device needs): whether it found the pipeline in that cache, and how long the build took by its clock.
// On AMD's Windows driver for RDNA 1 and 2 every start built the entry step's pipelines again (an RX 6800: 6,491 in 390 s
// at each of three starts, 2026-11-26; this PC's integrated Radeon: about 115 s at each of six starts) while the cache
// file stayed the size it was loaded at; these counts say whether that driver finds anything in it. vk_pipe_feedback
// reads them (vk_pipeline.c: the entry step and the exit). REKARINA_PIPE_FEEDBACK=0: nothing asked.
static volatile int64_t fb_asked, fb_valid, fb_hits, fb_ns, fb_cs_asked, fb_cs_hits;   // fb_cs_*: compute pipelines
static int fb_on(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("PIPE_FEEDBACK", "1") != 0;
    return on;
}
static void fb_note(VkResult r, const VkPipelineCreationFeedback *f, int compute) {
    if (r != VK_SUCCESS) return;
    plat_inc64(&fb_asked);
    if (compute) plat_inc64(&fb_cs_asked);
    if (!(f->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) return;
    plat_inc64(&fb_valid);
    if (f->flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) {
        plat_inc64(&fb_hits);
        if (compute) plat_inc64(&fb_cs_hits);
    }
    plat_add64(&fb_ns, (int64_t)f->duration);
}
void vk_pipe_feedback(uint64_t *asked, uint64_t *valid, uint64_t *hits, uint64_t *ns) {
    *asked = (uint64_t)fb_asked, *valid = (uint64_t)fb_valid, *hits = (uint64_t)fb_hits, *ns = (uint64_t)fb_ns;
}
void vk_pipe_feedback_compute(uint64_t *asked, uint64_t *hits) { *asked = (uint64_t)fb_cs_asked, *hits = (uint64_t)fb_cs_hits; }

static int chained(const void *next, VkStructureType t) {   // a structure of type t in a pNext chain
    for (const VkBaseInStructure *b = next; b; b = b->pNext)
        if (b->sType == t) return 1;
    return 0;
}

// Pipelines made so far (libraries, whole graphics pipelines, compute), for the minute's footprint line: on NVIDIA every
// one adds code the driver keeps in video memory, so a player's log can set the driver's part against them.
static volatile int64_t made_n[3];
static void made_note(VkResult r, int kind) {
    if (r == VK_SUCCESS) plat_inc64(&made_n[kind]);
}
void vk_pipe_made_counts(int64_t out[3]) {
    for (int i = 0; i < 3; i++) out[i] = made_n[i];
}

static VkResult create_graphics(VkDevice d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *p);
VkResult vk_create_graphics(VkDevice d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *p) {
    VkResult r = create_graphics(d, cache, ci, p);
    made_note(r, (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ? 0 : 1);
    return r;
}
static VkResult create_compute(VkDevice d, VkPipelineCache cache, const VkComputePipelineCreateInfo *ci, VkPipeline *p);
VkResult vk_create_compute(VkDevice d, VkPipelineCache cache, const VkComputePipelineCreateInfo *ci, VkPipeline *p) {
    VkResult r = create_compute(d, cache, ci, p);
    made_note(r, 2);
    return r;
}

static VkResult create_graphics(VkDevice d, VkPipelineCache cache, const VkGraphicsPipelineCreateInfo *ci, VkPipeline *p) {
    gate_in();
    VkPipelineCreationFeedback fbk = {0};
    VkPipelineCreationFeedbackCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                .pPipelineCreationFeedback = &fbk};
    VkGraphicsPipelineCreateInfo asked;
    int fb = cache && fb_on();
    uint64_t pmb = 0;
    const int pmk = (ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ? 1 : 0, pmo = pm_begin(&pmb);
    if (cache && vk_pbin_on() && !(ci->flags & (VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR)) && !chained(ci->pNext,
            VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) && vk_pbin_create(d, cache, ci, 0, p) == VK_SUCCESS) {
        if (pmo) pm_end(pmb, pmk, VK_SUCCESS);
        gate_out();   // from the game's own store, or built and kept there (vk_pipe_binary.c)
        return VK_SUCCESS;
    }
    if (fb) asked = *ci, fbi.pNext = ci->pNext, asked.pNext = &fbi, ci = &asked;
    VkResult r = pipe_refused_for_test() ? VK_ERROR_UNKNOWN : vkCreateGraphicsPipelines(d, cache, 1, ci, NULL, p);
    if (fb) fb_note(r, &fbk, 0);
    if (!pipe_retry_wanted(r, ci->flags)) {
        if (pmo) pm_end(pmb, pmk, r);
        gate_out();
        return r;
    }
    VkGraphicsPipelineCreateInfo again = *ci;
    again.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    *p = VK_NULL_HANDLE;
    VkResult r2 = vkCreateGraphicsPipelines(d, cache, 1, &again, NULL, p);
    if (pmo) pm_end(pmb, pmk, r2);
    gate_out();
    pipe_retry_log((ci->flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ? "library" : "graphics", r, r2);
    return r2;
}

static VkResult create_compute(VkDevice d, VkPipelineCache cache, const VkComputePipelineCreateInfo *ci, VkPipeline *p) {
    gate_in();
    VkPipelineCreationFeedback fbk = {0};
    VkPipelineCreationFeedbackCreateInfo fbi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                                                .pPipelineCreationFeedback = &fbk};
    VkComputePipelineCreateInfo asked;
    int fb = cache && fb_on();
    uint64_t pmb = 0;
    const int pmo = pm_begin(&pmb);
    if (cache && vk_pbin_on() && !(ci->flags & VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR) &&   // statistics come with a build
        vk_pbin_create(d, cache, ci, 1, p) == VK_SUCCESS) {
        if (pmo) pm_end(pmb, 2, VK_SUCCESS);
        gate_out();
        return VK_SUCCESS;
    }
    if (fb) asked = *ci, fbi.pNext = ci->pNext, asked.pNext = &fbi, ci = &asked;
    VkResult r = pipe_refused_for_test() ? VK_ERROR_UNKNOWN : vkCreateComputePipelines(d, cache, 1, ci, NULL, p);
    if (fb) fb_note(r, &fbk, 1);
    if (!pipe_retry_wanted(r, ci->flags)) {
        if (pmo) pm_end(pmb, 2, r);
        gate_out();
        return r;
    }
    VkComputePipelineCreateInfo again = *ci;
    again.flags |= VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT;
    *p = VK_NULL_HANDLE;
    VkResult r2 = vkCreateComputePipelines(d, cache, 1, &again, NULL, p);
    if (pmo) pm_end(pmb, 2, r2);
    gate_out();
    pipe_retry_log("compute", r, r2);
    return r2;
}
