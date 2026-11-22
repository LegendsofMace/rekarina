// DLAA: NVIDIA DLSS at the scene's own size (REKARINA_DLAA, rekarina.ini dlaa). NGX is loaded at run time from the driver's
// NGX core: on Windows _nvngx.dll, found through HKLM\SOFTWARE\NVIDIA Corporation\Global\NGXCore; on Linux
// libnvidia-ngx.so.1, which the NVIDIA driver installs on the library path. NGX loads the DLSS model from the folder of
// the executable: nvngx_dlss.dll on Windows, libnvidia-ngx-dlss.so.<version> on Linux. No NVIDIA SDK code or header is
// compiled in: the few NGX types used are declared here from the SDK's documented ABI.
//
// The core's parameter object is a C++ class whose virtual functions are called through its vtable: the Set overloads
// in slots 0-7 and the Get overloads in 8-15. MSVC (the Windows core) lays out each group of overloads in reverse
// declaration order, the Itanium C++ ABI (the Linux core, built with GCC) in declaration order. vtable_ok checks the
// layout with a set-then-get round trip before anything relies on it.
//
// Where DLAA runs in the frame, the jitter and the motion vectors: see the sections below.
#ifdef _WIN32
#include <windows.h>
#include <immintrin.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_exec.h"
#include "vk_dlssg.h"
#include "vk_fg.h"
#include "vk_ffx.h"

// Native HDR output is not in this port: the scene always goes through the game's own tonemap.
static int vk_hdr_native(void) { return 0; }
static int vk_hdr_native_picture(VkFormat f) { (void)f; return 0; }
#include "vk_rec.h"
#include "dlaa_mv_spv.h"

typedef int NgxResult;   // NVSDK_NGX_Result: 1 success, 0xBAD00000 | n failures
#define NGX_OK(r) (((unsigned)(r) & 0xFFF00000u) != 0xBAD00000u)
#define NGX_VERSION_API 0x15
#define NGX_FEATURE_SUPERSAMPLING 1
#define NGX_PERFQ_DLAA 5   // NVSDK_NGX_PerfQuality_Value: 0 performance, 1 balanced, 2 quality, 3 ultra performance
typedef struct NgxParam NgxParam;
typedef struct NgxHandle NgxHandle;
typedef struct { void *slot[17]; } NgxParamVtbl;
struct NgxParam { const NgxParamVtbl *vt; };
typedef struct {   // NVSDK_NGX_ImageViewInfo_VK
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat format;
    unsigned width, height;
} NgxImageView;
typedef struct {   // NVSDK_NGX_Resource_VK
    union { NgxImageView img; struct { VkBuffer buffer; unsigned bytes; } buf; } r;
    int type;      // 0 image view, 1 buffer
    _Bool rw;
} NgxResourceVK;

typedef NgxResult (*PFN_Init)(unsigned long long app, const wchar_t *path, VkInstance, VkPhysicalDevice, VkDevice,
                              PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, int version, const void *info);
typedef NgxResult (*PFN_ReqExt)(unsigned *ni, const char ***ie, unsigned *nd, const char ***de);
typedef NgxResult (*PFN_Params)(NgxParam **);
typedef NgxResult (*PFN_DestroyParams)(NgxParam *);
typedef NgxResult (*PFN_Create)(VkCommandBuffer, int feature, NgxParam *, NgxHandle **);
typedef NgxResult (*PFN_Evaluate)(VkCommandBuffer, const NgxHandle *, const NgxParam *, void *callback);
typedef NgxResult (*PFN_Release)(NgxHandle *);

static struct {
    void *core;   // the NGX core library (an HMODULE on Windows)
    PFN_Init init;
    PFN_ReqExt req_ext;
    PFN_Params caps, alloc_params;
    PFN_DestroyParams destroy_params;
    PFN_Create create;
    PFN_Evaluate evaluate;
    PFN_Release release;
    int tried, loaded, available;
    int wanted;   // -1 not read yet
} N = {.wanted = -1};

typedef void (*SetI)(NgxParam *, const char *, int);
typedef void (*SetU)(NgxParam *, const char *, unsigned);
typedef void (*SetF)(NgxParam *, const char *, float);
typedef void (*SetP)(NgxParam *, const char *, void *);
typedef NgxResult (*GetI)(const NgxParam *, const char *, int *);
typedef NgxResult (*GetU)(const NgxParam *, const char *, unsigned *);
typedef NgxResult (*GetF)(const NgxParam *, const char *, float *);
typedef NgxResult (*GetP)(const NgxParam *, const char *, void **);
// The SDK declares Set(u64), Set(float), Set(double), Set(u32), Set(int), Set(ID3D11Resource *), Set(ID3D12Resource *),
// Set(void *), then the Get overloads in the same order, then Reset.
#ifdef _WIN32
enum { S_P = 0, S_D12, S_D11, S_I, S_U32, S_D, S_F, S_U64, G_P, G_D12, G_D11, G_I, G_U32, G_D, G_F, G_U64 };
#else
enum { S_U64 = 0, S_F, S_D, S_U32, S_I, S_D11, S_D12, S_P, G_U64, G_F, G_D, G_U32, G_I, G_D11, G_D12, G_P };
#endif
static void p_seti(NgxParam *p, const char *n, int v) { ((SetI)p->vt->slot[S_I])(p, n, v); }
static void p_setu(NgxParam *p, const char *n, unsigned v) { ((SetU)p->vt->slot[S_U32])(p, n, v); }
static void p_setf(NgxParam *p, const char *n, float v) { ((SetF)p->vt->slot[S_F])(p, n, v); }
static void p_setp(NgxParam *p, const char *n, void *v) { ((SetP)p->vt->slot[S_P])(p, n, v); }
static int p_geti(const NgxParam *p, const char *n, int *v) { return NGX_OK(((GetI)p->vt->slot[G_I])(p, n, v)); }
static int p_getu(const NgxParam *p, const char *n, unsigned *v) { return NGX_OK(((GetU)p->vt->slot[G_U32])(p, n, v)); }
static int p_getf(const NgxParam *p, const char *n, float *v) { return NGX_OK(((GetF)p->vt->slot[G_F])(p, n, v)); }
static int p_getp(const NgxParam *p, const char *n, void **v) { return NGX_OK(((GetP)p->vt->slot[G_P])(p, n, v)); }

#ifdef _WIN32
#define DLSS_MODEL "nvngx_dlss.dll"
#else
#define DLSS_MODEL "libnvidia-ngx-dlss.so.<version>"
#endif

// NGX is brought up only when dlaa is on at start: its device extensions can only be asked for at device creation, and
// loading the driver's NGX core on every NVIDIA machine would cost start time and change the device with DLAA off. So
// dlaa applies after a restart; switched off, nothing else of DLAA runs.
// Frame generation (vk_dlssg.c, vk_fg.cpp) takes the temporal upscaler's depth and motion vectors: asked for, it has
// switched dlaa on in the settings at start (cfg.c cfg_init). FSR 1 has no motion vectors: FSR 3.1 takes its place then.
static int fg_asked(void) {
    const char *v = cfg_value("REKARINA_FRAMEGEN");
    return v && *v && strcmp(v, "off");
}

int vk_dlaa_wanted(void) {
    static int wanted = -1;
    if (wanted < 0) wanted = cfg_bool("REKARINA_DLAA");
    return wanted;
}

// The temporal upscaler behind dlaa (REKARINA_TAA, read once: like dlaa it applies after a restart): NVIDIA DLSS through
// NGX, or AMD FSR 3.1 through amd_fidelityfx_vk.dll (vk_ffx.cpp), which takes the same inputs and needs no device
// extensions. The DLSS mode setting (REKARINA_DLSS) is the render scale for both. taa unset (the table has no fixed
// default: it is the device's own), dlss and any other value take DLSS where it runs and AMD FSR in its place on every
// other card (vk_dlaa_init); the menu names that one (vk_dlaa_dlss_offered).
static int fsr3_on = -1;   // REKARINA_TAA = fsr3, or DLSS cannot run on this card (vk_dlaa_init)
static int fsr3(void) {
    if (fsr3_on < 0) {
        fsr3_on = !strcmp(cfg_value("REKARINA_TAA"), "fsr3");
        if (!fsr3_on && fg_asked() && !strcmp(cfg_value("REKARINA_TAA"), "fsr1")) {
            fsr3_on = 1;
            rt_log("dlaa: FSR 3.1 in place of FSR 1 for frame generation, which needs motion vectors");
        }
    }
    return fsr3_on;
}
// REKARINA_TAA = fsr1: AMD FSR 1, spatial (vk_fsr.c vk_fsr_scene), at the same point of the frame and at the same DLSS mode
// sizes, from the light target alone: no motion vectors, no jitter, no library. For cards where a temporal upscaler
// costs too much (a Radeon RX 6000, a handheld); at the dlaa mode (the scene at the picture's size) it does nothing.
static int fsr1_on = -1;
static int fsr1(void) {
    if (fsr1_on < 0) fsr1_on = !strcmp(cfg_value("REKARINA_TAA"), "fsr1") && !fg_asked();
    return fsr1_on;
}
int vk_dlaa_fsr1(void) { return vk_dlaa_wanted() && fsr1(); }
int vk_dlaa_fsr3(void) { return vk_dlaa_wanted() && fsr3(); }

static int core_load(void) {
    if (N.tried) return N.loaded;
    N.tried = 1;
#ifdef _WIN32
    char dir[MAX_PATH] = {0}, path[MAX_PATH + 32];
    DWORD n = sizeof dir;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", "FullPath", RRF_RT_REG_SZ,
                     NULL, dir, &n) != ERROR_SUCCESS) {
        rt_log("dlaa: the driver has no NGX core (registry NGXCore missing): DLAA off");
        return 0;
    }
    snprintf(path, sizeof path, "%s\\_nvngx.dll", dir);
    N.core = LoadLibraryA(path);
    if (!N.core) {
        rt_log("dlaa: cannot load %s (error %lu): DLAA off", path, GetLastError());
        return 0;
    }
#define FN(f, name) N.f = (void *)GetProcAddress((HMODULE)N.core, name)
#else
    // The driver's NGX core; the dynamic loader finds it where the driver put it (/usr/lib, /usr/lib/x86_64-linux-gnu).
    const char *path = "libnvidia-ngx.so.1";
    N.core = plat_lib_open(path);
    if (!N.core) {
        rt_log("dlaa: cannot load %s (not an NVIDIA driver, or one without NGX): DLAA off", path);
        return 0;
    }
#define FN(f, name) N.f = plat_lib_sym(N.core, name)
#endif
    FN(init, "NVSDK_NGX_VULKAN_Init_Ext2");
    FN(req_ext, "NVSDK_NGX_VULKAN_RequiredExtensions");
    FN(caps, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    FN(alloc_params, "NVSDK_NGX_VULKAN_AllocateParameters");
    FN(destroy_params, "NVSDK_NGX_VULKAN_DestroyParameters");
    FN(create, "NVSDK_NGX_VULKAN_CreateFeature");
    FN(evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature");
    FN(release, "NVSDK_NGX_VULKAN_ReleaseFeature");
#undef FN
    if (!N.init || !N.req_ext || !N.caps || !N.alloc_params || !N.create || !N.evaluate || !N.release) {
        rt_log("dlaa: the NGX core %s lacks Vulkan entry points: DLAA off", path);
        return 0;
    }
    N.loaded = 1;
    rt_log("dlaa: NGX core %s", path);
    return 1;
}

static int listed(const char *const *list, uint32_t n, const char *s) {
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(list[i], s)) return 1;
    return 0;
}

void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!vk_dlaa_wanted() || fsr3() || fsr1() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < ni; i++)
        if (!listed(ext, *n, ie[i]) && *n < max) ext[(*n)++] = ie[i];
}

void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n,
                         uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!vk_dlaa_wanted() || fsr3() || fsr1() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < nd; i++) {
        int ok = 0;
        for (uint32_t k = 0; k < nhave && !ok; k++) ok = !strcmp(have[k].extensionName, de[i]);
        if (!ok) rt_log("dlaa: the device lacks %s, which NGX asks for", de[i]);
        else if (!listed(ext, *n, de[i]) && *n < max) ext[(*n)++] = de[i];
    }
}

static int vtable_ok(void) {
    NgxParam *p = NULL;
    if (!NGX_OK(N.alloc_params(&p)) || !p) return 0;
    int i = 0;
    unsigned u = 0;
    float f = 0;
    void *v = NULL;
    p_seti(p, "TotK.Test.I", -12345);
    p_setu(p, "TotK.Test.U", 4000000000u);
    p_setf(p, "TotK.Test.F", 1.25f);
    p_setp(p, "TotK.Test.P", (void *)p);
    int ok = p_geti(p, "TotK.Test.I", &i) && i == -12345 && p_getu(p, "TotK.Test.U", &u) && u == 4000000000u &&
             p_getf(p, "TotK.Test.F", &f) && f == 1.25f && p_getp(p, "TotK.Test.P", &v) && v == (void *)p;
    if (N.destroy_params) N.destroy_params(p);
    if (!ok) rt_log("dlaa: NGX parameter layout check failed (i=%d u=%u f=%g p=%p): DLAA off", i, u, f, v);
    return ok;
}

#ifndef _WIN32
// UTF-8 to UTF-32 wchar_t, without the C library's locale (the runtime never sets one, so mbstowcs would stop at the
// first non-ASCII byte). Returns 0 on malformed input or when out has no room.
static int utf8_to_wide(const char *in, wchar_t *out, size_t cap) {
    const unsigned char *u = (const unsigned char *)in;
    size_t n = 0;
    while (*u) {
        unsigned c = *u++, more = c < 0x80 ? 0 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 4;
        if (more == 4) return 0;
        if (more) c &= 0x3F >> more;
        for (unsigned k = 0; k < more; k++, u++) {
            if ((*u & 0xC0) != 0x80) return 0;
            c = c << 6 | (*u & 0x3F);
        }
        if (n + 1 >= cap) return 0;
        out[n++] = (wchar_t)c;
    }
    out[n] = 0;
    return 1;
}
#endif

static void dlss_init(void);

// taa = dlss on a card where DLSS cannot run (AMD, Intel, a GeForce GTX, an NVIDIA driver without NGX, a missing model
// file): AMD FSR, which runs on any card, takes its place. Until 2026-11-15 the DLSS / DLAA switch then did nothing, and
// the DLSS mode still made the scene smaller (frame_rate.c scene_share): a soft picture. The launcher writes
// taa = fsr3 for such cards, but "Reset all settings" (taa unset) and an ini older than its presets ask for DLSS.
static int dlss_answer = -1;   // NGX's answer here (dlss_init ran: dlaa on at start, taa not fsr3 / fsr1); -1 none
void vk_dlaa_init(void) {
    if (vk_dlaa_wanted() && fsr1()) {   // nothing to load: the shaders are the runtime's own
        N.available = 1;
        rt_log("dlaa: the upscaler is AMD FSR 1 (spatial, EASU + RCAS)");
        return;
    }
    if (vk_dlaa_wanted() && fsr3()) {
        N.available = vk_ffx_load();
        rt_log("dlaa: the temporal upscaler is AMD FSR%s", N.available ? "" : ", which is missing: the game's own scaling");
        return;
    }
    dlss_init();
    if (vk_dlaa_wanted()) dlss_answer = N.available;   // before FSR may take its place below
    if (vk_dlaa_wanted() && !N.available && vk_ffx_load()) {
        fsr3_on = 1, N.available = 1;
        rt_log("dlaa: DLSS cannot run here: AMD FSR takes its place");
    }
}

static void dlss_init(void) {
    if (!vk_dlaa_wanted() || !core_load()) return;
#ifdef _WIN32
    wchar_t wdir[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, wdir, MAX_PATH);
    while (len && wdir[len - 1] != L'\\') len--;
    wdir[len] = 0;
#else
    // The executable's folder, where NGX looks for libnvidia-ngx-dlss.so and writes its logs, as a wchar_t string:
    // 32-bit code points here, as the Linux core expects.
    char dir[PLAT_PATH_MAX];
    wchar_t wdir[PLAT_PATH_MAX];
    char *cut = plat_exe_path(dir, sizeof dir) ? plat_last_sep(dir) : NULL;
    if (!cut || !utf8_to_wide((cut[1] = 0, dir), wdir, PLAT_PATH_MAX)) {
        rt_log("dlaa: cannot name the executable's folder for NGX: DLAA off");
        return;
    }
#endif
    // 231313132: the application id NVIDIA's DLSS samples use for builds without an NVIDIA-issued id
    const VkCtx *c = vk_ctx();
    NgxResult r = N.init(231313132ull, wdir, c->instance, c->phys, c->device, vkGetInstanceProcAddr,
                         vkGetDeviceProcAddr, NGX_VERSION_API, NULL);
    if (!NGX_OK(r)) {
        rt_log("dlaa: NGX init failed (%08x): DLAA off", (unsigned)r);
        return;
    }
    if (!vtable_ok()) return;
    NgxParam *caps = NULL;
    int avail = 0, driver = 0;
    if (NGX_OK(N.caps(&caps)) && caps) {
        p_geti(caps, "SuperSampling.Available", &avail);
        p_geti(caps, "SuperSampling.NeedsUpdatedDriver", &driver);
    }
    N.available = avail != 0;
    rt_log("dlaa: NGX up; DLSS %s%s", avail ? "available" : "NOT available (is " DLSS_MODEL " next to the executable?)",
           driver ? "; the driver needs an update" : "");
}

int vk_dlaa_available(void) { return vk_dlaa_wanted() && N.available; }

// The menu's upscaler rows (ui/menu.cpp rows_upscale): whether NVIDIA DLSS can run on this device. NGX's own answer
// where vk_dlaa_init asked it; else, NGX not brought up at start, an NVIDIA RTX card with the DLSS model beside the
// game (resolution.c res_dlss_model_present): the cards DLSS runs on and the file NGX loads it from. 1 before the
// device exists.
int vk_dlaa_dlss_offered(void) {
    if (dlss_answer >= 0) return dlss_answer;
    static int guess = -1;   // the card and the files do not change while the game runs
    if (guess < 0) {
        const VkCtx *c = vk_ctx();
        if (!c) return 1;
        guess = c->props.vendorID == 0x10de && strstr(c->props.deviceName, "RTX") && res_dlss_model_present();
        rt_log("dlaa: NVIDIA DLSS %s on %s (NGX not asked at this start: by the card and %s)",
               guess ? "offered" : "not offered", c->props.deviceName, DLSS_MODEL);
    }
    return guess;
}

// ---------------------------------------------------------------- where DLAA runs in the game's frame
// Measured (REKARINA_DUMP, frame 2100 at the first town, 2560x1440 scene): the G-buffer passes draw into five targets with
// the scene depth (d32f at the scene size), one of them the R11G11B10F light target; lighting and the transparents
// then draw into that light target alone, the last time with the scene depth attached; the first pass narrower than a
// quarter of the scene starts the bloom chain, which reads it. After the bloom come the tonemap and post passes, then
// the HUD is drawn into the same target and a last pass copies it to the 8-bit output.
// So: after the G-buffer, a pass at the scene size with exactly one colour target (R11G11B10F or RGBA16F) and the D32F
// depth arms the frame with that pair; the next pass at most a quarter as wide ends the scene (no jitter after it) and,
// when the scene is as wide as the output, runs DLAA on the armed target first. Bloom, tonemap, post and HUD then all
// work on the anti-aliased picture.
// Upscaling (a scene smaller than the output: REKARINA_DLSS quality/balanced/performance, or the game's own 5/6): measured
// at a 960x536 scene, 1920x1080 output, the bloom and its composite write back into the light target at the scene size,
// then one full-screen draw (the FXAA shader below, which also scales) reads it into an output-sized R11G11B10F target
// with no depth, and the HUD is drawn over that target at the output size. DLSS runs at the begin of that pass: it
// reads the light target and its result is blitted into the pass's target, whose scaling draw is then skipped. The
// HUD, drawn afterwards into the same target, is never jittered nor passed through DLSS.
// The scaling draw is not always that FXAA shader: at a 1280x720 scene and 1920x1080 output (1.4.3, dlss = quality)
// the game's tonemap (guest fs 7e114c4330dc212a) reads the light target and writes the output-sized target itself,
// over DLSS's picture, so the jittered scene reached the screen and the whole picture shook. So from DLSS's evaluation
// to the frame's end, draws in passes larger than the light target sample DLSS's output in its place
// (vk_dlaa_swap_img, applied by vk_exec_draw.c tex_info): whichever shader scales, it scales DLSS's picture.
static struct {
    VkExecTarget color, depth;   // the armed pair, valid in the frame it was armed
    int armed, done, gbuf;       // this frame: armed on the light target, DLAA ran, the G-buffer was drawn
    int ended, up;               // this frame: the scene is drawn (jitter over), DLSS wrote the scaled output
    struct Size {                // a DLSS feature and its work images per scene size (dynamic resolution flips it)
        uint32_t w, h, ow, oh;   // render size, output size
        VkImage out, mv;
        VmaAllocation out_mem, mv_mem;
        VkImageView out_view, mv_view;
        VkImage mask, chars[2];  // the bias mask DLSS reads, the character class mask of this and last frame (R8)
        VmaAllocation mask_mem, chars_mem[2];
        VkImageView mask_view, chars_view[2];
        int chars_cur, chars_ok; // chars[chars_cur] is written next; chars_ok: the other holds last frame's
        VkImage dist[2];         // each pixel's view distance, this and last frame (R32F, dlaa_mv.comp depth_out)
        VmaAllocation dist_mem[2];
        VkImageView dist_view[2];
        int dist_cur, dist_ok;   // as chars_cur and chars_ok
        NgxHandle *feat;
        uint64_t used;           // evals count when it last ran
    } sizes[5], *last;           // last: the one the previous DLAA frame ran with
    VkImage last_color;          // the target DLAA ran on last frame: another one means a new history
    NgxParam *params;
    int failed, reset;
    int early_full;              // the pause screens' full-size feature was made
    uint64_t evals, frames_missed;
    // jitter (vk_dlaa_viewport)
    VkImage jdepth;              // the scene depth of the last frame DLAA ran on: passes drawing with it are jittered
    float jx, jy;                // the offset the next scene draws take, render pixels (window x right, y down)
    float ux, uy;                // the offset this frame's scene draws took (DLSS and the motion vectors get these)
    uint32_t jframe;
    int jit_ok, jit_used, hold;  // jitter allowed this frame / a draw used it / frames left without it
    // projection jitter (vk_dlaa_pjitter): the scene size DLSS last ran at, the blocks jittered this frame
    uint32_t pj_w, pj_h, pj_n;
    struct { uint64_t addr; float rows[8], dx, dy; } pj[8];
    uint64_t holds;
    // camera (vk_dlaa_draw) and motion vectors (mv_pass)
    uint64_t cam_addr;           // this frame's scene camera block (vk_dlaa_draw), 0: none seen
    uint32_t cam_size, cam_vp;   // its size and the offset of its view-projection rows
    struct { uint64_t addr; uint32_t n; } views[8];   // OoT: this frame's scene contexts of light-target draws
    int nviews;
    VkBuffer camb;               // two CAM_SLOT slots: this frame's block and last frame's
    VmaAllocation camb_mem;
    VkBuffer mvm;                // MVM_SLOTS pairs of blocks for dlaa_mv.comp: the identity and the reprojection (mv_pass)
    VmaAllocation mvm_mem;
    uint8_t *mvm_map;
    uint32_t mvm_slot;
    double cam_prev[16];         // last frame's view-projection (rows 3-6 of its block), for the reprojection
    int cam_slot, cam_prev_ok;   // the slot this frame writes / the other slot holds last frame's camera
    VkDescriptorSetLayout mv_dsl;
    VkPipelineLayout mv_layout;
    VkPipeline mv_pipe;
    VkSampler mv_samp;
    int mv_ok;                   // -1 not built, 0 failed, 1 ready
    uint64_t mv_frames, mv_none, masked;   // masked: frames with the characters' bias mask
    uint64_t why[3];             // history resets: scene size changed, no camera, scene target changed
    uint64_t out_addr;           // the storage of the game's output picture, where DLSS ran at the scaling dispatch
    uint64_t at_dispatch, at_pass;   // evaluations by where they ran (vk_dlaa_dispatch / vk_dlaa_pass)
    int on;                      // the dlaa setting, read at each present (the menu switches it live)
    int preset, preset_dirty;    // the DLSS model features are created with (preset_value); a change pending
    VkExecTarget ids;            // this frame's G-buffer target 0 (object classes in green), valid with ids_ok
    int ids_ok;
    unsigned cfg_seen;           // cfg_version when preset was read
    uint64_t last_eval_ns;       // plat_now_ns of the previous evaluation (FrameTimeDeltaInMsec)
    VkFfxImage fg_depth, fg_mv;  // the last evaluation's depth and motion vectors, for frame generation
    VkImageView fg_depth_view, fg_mv_view;
    VkDlaaCamera fg_cam;         // this frame's camera (mv_pass), fg_cam_ok when known
    int fg_cam_ok;
    float fg_jx, fg_jy;
    int fg_fresh, fg_reset;      // fresh: not handed out yet (vk_dlaa_fg_inputs); reset: this evaluation reset its history
    // the picture without the HUD for frame generation (vk_dlaa_fg_hudless): the game's finished picture before its HUD
    // (hudless_at_pass) encoded to sRGB as the game's last pass encodes its picture, then copied bit for bit into an RGBA8
    // UNORM image, the format the present reads; with HDR on, as RGBA16F, as the game's float picture the present encodes
    // (hl_srgb unused)
    VkImage hl_srgb, hl;
    VmaAllocation hl_srgb_mem, hl_mem;
    VkImageView hl_view;
    uint32_t hl_w, hl_h;
    VkFormat hl_fmt;
    int hl_fresh;
    // where that copy is taken (hudless_at_pass): after the evaluation at the scaling dispatch the game's own passes still
    // run on the picture (in DLAA its anti-aliasing and its scaler's dispatches), so the copy waits for the first render
    // pass that draws into the picture (the HUD's) or into the window texture (a frame without HUD)
    int hl_later;                // set by vk_dlaa_dispatch around its evaluation: the copy may wait
    int hl_wait;                 // this frame's copy is still to be taken
    const VkTexImage *hl_pic;    // the output-sized colour image a dispatch wrote last since the evaluation, NULL: none yet
    VkImage hl_pic_image;
    uint64_t hl_pic_addr;        // its storage: the HUD's pass may draw into it through another entry of that storage
    uint32_t hl_ow, hl_oh;       // the output's size: the picture's where the upscaler's output is smaller
    uint32_t hl_eval_w, hl_eval_h;   // the upscaler's output size at the evaluation this copy waits after
    uint64_t hl_taken, hl_window, hl_early, hl_missed;   // copies at the HUD's pass, at the window copy, at DLSS, none
    // presents (the present thread) that found a later frame's HUD-less copy or depth and motion already recorded by the
    // replay: hl_fresh and fg_fresh count the frames recorded since the present before
    uint64_t hl_ahead, fg_ahead;
    // the game's pause screens (vk_dlaa_fg_inputs): oot_pass is set while OoT's frame runs the upscaler at an output pass;
    // fg_menu: the evaluation handed to frame generation ran there; fg_menu_on, fg_menu_at, fg_menu_n: the stretch now
    int oot_pass, fg_menu, fg_menu_on;
    uint64_t fg_menu_at, fg_menu_n, fg_menu_frames;
} D = {.mv_ok = -1, .cfg_seen = ~0u};

int vk_dlaa_fg_hudless(VkImage *img, VkImageView *view, uint32_t *w, uint32_t *h, VkFormat *fmt) {
    int n = __atomic_exchange_n(&D.hl_fresh, 0, __ATOMIC_ACQ_REL);
    if (!n) return 0;
    if (n > 1) D.hl_ahead++;
    *img = D.hl, *view = D.hl_view, *w = D.hl_w, *h = D.hl_h, *fmt = D.hl_fmt;
    return 1;
}

int vk_dlaa_fg_views(VkImageView *depth, VkImageView *mv) {
    *depth = D.fg_depth_view, *mv = D.fg_mv_view;
    return D.fg_depth_view && D.fg_mv_view;
}

int vk_dlaa_fg_camera(VkDlaaCamera *c) {
    if (!D.fg_cam_ok) return 0;
    *c = D.fg_cam;
    return 1;
}

// OoT's play frames run the upscaler at the game's scaling dispatch (vk_dlaa_dispatch); its pause screens draw their 3D
// (the hero on the Equipment tab, the items turning) into a scene the game ends at an output pass (vk_dlaa_pass_),
// with a camera of their own. Frame generation given those frames blended the tabs into each other and ghosted the
// turning items (owner, 2026-11-20, DLSS-G), so they give it no inputs: both frame generations go off there (DLSS-G
// keeps its resources, vk_dlssg.c) and the first play frame after them starts generation's history anew.
// REKARINA_FG_MENU_OFF=0: such frames are handed on as before (test).
static int fg_menu_frame(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("FG_MENU_OFF", "1");
    int menu = on && D.fg_menu;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (menu != D.fg_menu_on) {
        if (menu) rt_log("dlaa: frame generation off from frame %llu: the scene is drawn outside the game's scaling dispatch "
                         "(a pause screen)", (unsigned long long)f);
        else rt_log("dlaa: frame generation back at frame %llu after %llu frames of a pause screen (stretch %llu)",
                    (unsigned long long)f, (unsigned long long)(f - D.fg_menu_at), (unsigned long long)D.fg_menu_n);
        if (menu) D.fg_menu_at = f, D.fg_menu_n++;
        else D.fg_reset = 1;   // the frame before is the last one before the pause screen
        D.fg_menu_on = menu;
    }
    if (menu) D.fg_menu_frames++;
    return menu;
}

int vk_dlaa_fg_inputs(VkFfxImage *depth, VkFfxImage *mv, float *jx, float *jy, int *reset) {
    int n = __atomic_exchange_n(&D.fg_fresh, 0, __ATOMIC_ACQ_REL);
    if (!n || D.failed) return 0;
    if (n > 1) D.fg_ahead++;
    if (fg_menu_frame()) return 0;
    // the upscaler's history resets (another scene size, no camera, another scene target) are frame generation's too:
    // its last frame's depth and motion are of another picture
    *depth = D.fg_depth, *mv = D.fg_mv, *jx = D.fg_jx, *jy = D.fg_jy, *reset = D.fg_reset;
    D.fg_reset = 0;
    return 1;
}

const VkTexImage *vk_dlaa_swap_img;
VkImageView vk_dlaa_swap_view;

static int dl_active(void) { return N.available && !D.failed && D.on; }

static void dl_fail(const char *what, NgxResult r) {
    rt_log("dlaa: %s failed (%08x): DLAA off for this run", what, (unsigned)r);
    D.failed = 1;
}

static int image2d(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, VkImage *img, VmaAllocation *mem,
                   VkImageView *view) {
    const VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(c->vma, &ii, &ai, img, mem, NULL) != VK_SUCCESS) return 0;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, view) == VK_SUCCESS;
}

static void free_size(struct Size *e) {
    const VkCtx *c = vk_ctx();
    vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();   // a third scene size: the evicted images may still be in flight
    if (e->out_view) vkDestroyImageView(c->device, e->out_view, NULL);
    if (e->mv_view) vkDestroyImageView(c->device, e->mv_view, NULL);
    if (e->out) vmaDestroyImage(c->vma, e->out, e->out_mem);
    if (e->mv) vmaDestroyImage(c->vma, e->mv, e->mv_mem);
    if (e->mask_view) vkDestroyImageView(c->device, e->mask_view, NULL);
    if (e->mask) vmaDestroyImage(c->vma, e->mask, e->mask_mem);
    for (int i = 0; i < 2; i++) {
        if (e->chars_view[i]) vkDestroyImageView(c->device, e->chars_view[i], NULL);
        if (e->chars[i]) vmaDestroyImage(c->vma, e->chars[i], e->chars_mem[i]);
        if (e->dist_view[i]) vkDestroyImageView(c->device, e->dist_view[i], NULL);
        if (e->dist[i]) vmaDestroyImage(c->vma, e->dist[i], e->dist_mem[i]);
    }
    if (e->feat && N.release) N.release(e->feat);
    memset(e, 0, sizeof *e);
}

// The entry for a scene and output size: its output (RGBA16F at the output size, written by DLSS, then blitted into
// the target) and motion vectors (RG16F at the scene size, render pixels), both kept in GENERAL like every image of the
// back end. the game's dynamic resolution switches between a few sizes; each keeps its feature, the least recently used
// goes for a new one.
static struct Size *size_for(VkCommandBuffer cb, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh) {
    struct Size *e = NULL, *lru = &D.sizes[0];
    for (int i = 0; i < 5; i++) {
        if (D.sizes[i].w == w && D.sizes[i].h == h && D.sizes[i].ow == ow && D.sizes[i].oh == oh) return &D.sizes[i];
        if (!D.sizes[i].out && !e) e = &D.sizes[i];
        if (D.sizes[i].used < lru->used) lru = &D.sizes[i];
    }
    if (!e) {
        if (D.last == lru) D.last = NULL;
        free_size(e = lru);
    }
    VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    VkImageUsageFlags u8 = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!image2d(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, u, &e->out, &e->out_mem, &e->out_view) ||
        !image2d(w, h, VK_FORMAT_R16G16_SFLOAT, u | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, &e->mv, &e->mv_mem, &e->mv_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->mask, &e->mask_mem, &e->mask_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->chars[0], &e->chars_mem[0], &e->chars_view[0]) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u8, &e->chars[1], &e->chars_mem[1], &e->chars_view[1]) ||
        !image2d(w, h, VK_FORMAT_R32_SFLOAT, u8, &e->dist[0], &e->dist_mem[0], &e->dist_view[0]) ||
        !image2d(w, h, VK_FORMAT_R32_SFLOAT, u8, &e->dist[1], &e->dist_mem[1], &e->dist_view[1]))
        return NULL;
    VkImageMemoryBarrier2 ib[7];
    VkImage im[7] = {e->out, e->mv, e->mask, e->chars[0], e->chars[1], e->dist[0], e->dist[1]};
    for (int i = 0; i < 7; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 7,
                           .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    e->w = w, e->h = h, e->ow = ow, e->oh = oh;
    return e;
}

static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &di);
}

static NgxResourceVK res_image(VkImageView v, VkImage img, VkFormat f, uint32_t w, uint32_t h, VkImageAspectFlags a,
                               int rw) {
    NgxResourceVK r;
    memset(&r, 0, sizeof r);
    r.r.img = (NgxImageView){v, img, {a, 0, 1, 0, 1}, f, w, h};
    r.type = 0;
    r.rw = rw;
    return r;
}

// ---------------------------------------------------------------- timing (REKARINA_DLAA_TIMES=1)
// GPU timestamps around the camera motion dispatch, the per-object motion pass and DLSS's evaluation, and the CPU
// time of NGX's call and of draining the recorder before it, summed and logged every TIMES_SUMMARY frames:
//   dlaa times: gpu camera motion a ms, object motion b ms, DLSS c ms (frames timed); cpu: recorder drain d ms, NGX
//   evaluate e ms, motion pass recording f ms
// Each frame takes its own slot of TIMES_SLOTS; a slot's results are read when it comes round again (by then the GPU is
// long done with it; not ready: that frame is left out).
enum { T_MV0, T_MV1, T_OBJ, T_DL0, T_DL1, T_N };
#define TIMES_SLOTS 8u
#define TIMES_SUMMARY 600
static struct {
    int on;                      // -1 not read
    VkQueryPool pool;
    uint32_t slot;
    int used[TIMES_SLOTS];       // the slot holds a frame's timestamps (all T_N written)
    double gpu[3];               // ms summed: camera motion, object motion, DLSS
    uint64_t frames, cpu_drain, cpu_ngx, cpu_mv;   // ns summed
} T = {.on = -1};

static int times_on(void) {
    if (T.on < 0) {
        T.on = rt_knob("DLAA_TIMES", "0");
        VkQueryPoolCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                    .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = TIMES_SLOTS * T_N};
        if (T.on && vkCreateQueryPool(vk_ctx()->device, &qi, NULL, &T.pool) != VK_SUCCESS) T.on = 0;
    }
    return T.on;
}

static void times_mark(VkCommandBuffer cb, int which) {
    if (times_on()) vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, T.pool, T.slot * T_N + (uint32_t)which);
}

// At the start of a frame's timing (mv_pass): the slot's last results are read and it is reset.
static void times_begin(VkCommandBuffer cb) {
    if (!times_on()) return;
    T.slot = (T.slot + 1) % TIMES_SLOTS;
    if (T.used[T.slot]) {
        uint64_t q[T_N];
        if (vkGetQueryPoolResults(vk_ctx()->device, T.pool, T.slot * T_N, T_N, sizeof q, q, sizeof q[0],
                                  VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            double ns = vk_ctx()->props.limits.timestampPeriod / 1e6;   // ticks to ms
            T.gpu[0] += (double)(q[T_MV1] - q[T_MV0]) * ns, T.gpu[1] += (double)(q[T_OBJ] - q[T_MV1]) * ns;
            T.gpu[2] += (double)(q[T_DL1] - q[T_DL0]) * ns;
            if (++T.frames % TIMES_SUMMARY == 0) {
                rt_log("dlaa times: gpu camera motion %.3f ms, object motion %.3f ms, DLSS %.3f ms (%llu frames timed); "
                       "cpu: recorder drain %.3f ms, NGX evaluate %.3f ms, motion pass recording %.3f ms",
                       T.gpu[0] / TIMES_SUMMARY, T.gpu[1] / TIMES_SUMMARY, T.gpu[2] / TIMES_SUMMARY,
                       (unsigned long long)T.frames, T.cpu_drain / 1e6 / TIMES_SUMMARY, T.cpu_ngx / 1e6 / TIMES_SUMMARY,
                       T.cpu_mv / 1e6 / TIMES_SUMMARY);
                T.gpu[0] = T.gpu[1] = T.gpu[2] = 0, T.cpu_drain = T.cpu_ngx = T.cpu_mv = 0;
            }
        }
    }
    T.used[T.slot] = 0;
    vkCmdResetQueryPool(cb, T.pool, T.slot * T_N, T_N);
}

// ---------------------------------------------------------------- motion vectors
// The camera's motion first (runtime/shaders/dlaa_mv.comp): this frame's scene camera block is copied out of the
// replay's uniform snapshot (vk_usnap.c, as of the submit call) into one slot of camb, last frame's stays in the other,
// and the compute pass reprojects every pixel's depth through the two (inv4 and mv_pass below). Then the per-object
// pass (vk_exec_draw.c, vk_mvobj_execute) writes the motion of whatever moves on its own over it.
static const float *pj_clean(uint64_t addr, const float *cr, float *out);   // below, with the projection jitter
#define CAM_BYTES 256u   // vec4 rows 0-15: view, view-projection (3-6), projection, inverse view
#define OCAM_BLOCK 0x3500u   // OoT's scene context block (vk_dlaa_draw)
#define OCAM_BYTES 0xb0u     // its rows 0-10: the view and the projection
#define CAM_BLOCK 0x940u   // the whole block, kept for the per-object motion pass's vertex shaders (vk_exec_draw.c)
#define CAM_SLOT 0xa00u    // camb slot stride
#define MVM_SLOTS 16u      // frames the GPU may still be reading the reprojection blocks of

// dlaa_mv.comp's push constants in its layout (std430: dz at offset 32)
typedef struct {
    float size[2], jitter[2], bias, prev_ok, zfit, zprev_ok;
    float dz[4];   // the projection's [2][2], [2][3], [3][2], [3][3]
    float zmask;
} MvPush;

static int mv_init(void) {
    if (D.mv_ok >= 0) return D.mv_ok;
    D.mv_ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[10] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {6, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {7, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 10, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(MvPush)};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_mv_spv,
                                   .pCode = dlaa_mv_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * CAM_SLOT,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &D.mv_dsl) != VK_SUCCESS) goto fail;
    VkBufferCreateInfo mbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = MVM_SLOTS * 2 * CAM_BYTES,
                              .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
    VmaAllocationCreateInfo mai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                   .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                            VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo minfo;
    if (vmaCreateBuffer(c->vma, &mbi, &mai, &D.mvm, &D.mvm_mem, &minfo) != VK_SUCCESS) goto fail;
    D.mvm_map = minfo.pMappedData;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &D.mv_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &D.mv_layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &D.mv_samp) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS ||
        vmaCreateBuffer(c->vma, &bi, &ai, &D.camb, &D.camb_mem, NULL) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = D.mv_layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &D.mv_pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return D.mv_ok = 1;
fail:
    rt_log("dlaa: the motion-vector pass could not be set up: DLAA runs with zero motion");
    return 0;
}

// The reprojection from this frame's clip space to last frame's, last * inverse(this), in double precision: the shader
// took each pixel back to world space through a float inverse of the view-projection, and with the game's world
// coordinates in the thousands and its far plane the result was noise of a fraction of a pixel and more on distant
// surfaces, which DLSS followed into a shimmer like heat haze (roofs and trees, most of all in the upscaling modes).
// The shader is unchanged: its "this frame" block gets the identity and its "last frame" block this matrix, so it
// applies just the one matrix to each pixel. A still camera gives the identity, and zero motion exactly.
static int inv4(const double m[16], double o[16]) {
    double a[4][8];
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 8; k++) a[r][k] = k < 4 ? m[r * 4 + k] : (k - 4 == r);
    for (int col = 0; col < 4; col++) {
        int piv = col;
        for (int r = col + 1; r < 4; r++)
            if (fabs(a[r][col]) > fabs(a[piv][col])) piv = r;
        if (fabs(a[piv][col]) < 1e-300) return 0;
        for (int k = 0; k < 8; k++) { double t = a[col][k]; a[col][k] = a[piv][k]; a[piv][k] = t; }
        double d = a[col][col];
        for (int k = 0; k < 8; k++) a[col][k] /= d;
        for (int r = 0; r < 4; r++)
            if (r != col) {
                double f = a[r][col];
                for (int k = 0; k < 8; k++) a[r][k] -= f * a[col][k];
            }
    }
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) o[r * 4 + k] = a[r][k + 4];
    return 1;
}

// OoT's camera from its scene context block (vk_dlaa_draw): its scene vertex shaders take the world position to
// the camera through rows 0-2 (a 3x4 view) and then to clip space through rows 7-10 (the projection, 4x4), so the
// view-projection is rows 7-10 times rows 0-2.
static void ocam_vp(const float *v, double out[16]) {
    const float *P = v + 7 * 4;
    double V[16] = {v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], 0, 0, 0, 1};
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) {
            double acc = 0;
            for (int j = 0; j < 4; j++) acc += (double)P[r * 4 + j] * V[j * 4 + k];
            out[r * 4 + k] = acc;
        }
}

// Frame generation's camera (vk_dlaa_fg_camera) from the OoT block: the projection is rows 7-10, the view rows 0-2
// (rows: right, up, back; the camera looks down -z), m the reprojection from this frame's clip space to last frame's.
// Each matrix is handed out transposed, for row vectors.
static void fg_store(float out[16], const double m[16]) {
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++) out[r * 4 + k] = (float)m[k * 4 + r];
}
static void fg_camera(const float *v, const double m[16]) {
    double P[16], Pi[16], mi[16];
    for (int i = 0; i < 16; i++) P[i] = v[28 + i];
    if (!inv4(P, Pi) || !inv4(m, mi)) return;
    VkDlaaCamera *c = &D.fg_cam;
    fg_store(c->view_to_clip, P), fg_store(c->clip_to_view, Pi);
    fg_store(c->clip_to_prev_clip, m), fg_store(c->prev_clip_to_clip, mi);
    for (int i = 0; i < 3; i++) {
        c->right[i] = v[i], c->up[i] = v[4 + i], c->fwd[i] = -v[8 + i];
        // the position: -R^T t, R the view's 3x3 and t its last column
        c->pos[i] = -(v[i] * v[3] + v[4 + i] * v[7] + v[8 + i] * v[11]);
    }
    {   // DEBUG-CAMLOG: REKARINA_CAMLOG=1: each frame's camera direction (yaw from +z toward +x, pitch up, degrees) and
        // position, from the view matrix (how the camera answers input: docs/oot-notes.md, "The mouse camera, raw")
        static int on = -1;
        if (on < 0) on = cfg_get("REKARINA_CAMLOG") != NULL;
        if (on)
            rt_log("CAMLOG %llu %.4f %.4f %.3f %.3f %.3f t %.3f", (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                   atan2(c->fwd[0], c->fwd[2]) * 57.29578, asin(fmax(-1.0, fmin(1.0, c->fwd[1]))) * 57.29578, c->pos[0], c->pos[1], c->pos[2],
                   plat_now_ns() / 1e6);
    }
    c->fov_y = P[5] != 0 ? 2.0f * (float)atan(1.0 / fabs(P[5])) : 1.0f;
    c->aspect = P[0] != 0 ? (float)fabs(P[5] / P[0]) : 1.777f;
    D.fg_cam_ok = 1;
}

// The pass, recorded through the recorder like the replay's own commands. 0: no camera this frame (the vectors stay
// zero and DLSS starts a new history). bias > 0 with this frame's G-buffer classes (D.ids) also writes e->mask, the
// bias mask (dlaa_mv.comp); *masked says whether it did.
static int mv_pass(VkExec *ex, struct Size *e, VkImageView zv, float jx, float jy, float bias, int *masked) {
    *masked = 0;
    VkCommandBuffer cb = ex->cb;
    uint32_t w = e->w, h = e->h;
    VkDescriptorBufferInfo cam;
    if (!mv_init() || !D.cam_addr ||
        !vk_usnap_find(D.cam_addr, D.cam_size == OCAM_BLOCK ? OCAM_BYTES : D.cam_size, 4, &cam)) {
        D.mv_none++;
        D.cam_prev_ok = 0;
        e->chars_ok = e->dist_ok = 0;
        return 0;
    }
    // this frame's view-projection as the snapshot holds it, for the reprojection; kept as last frame's for the next
    const float *cr = D.cam_size == OCAM_BLOCK ? (const float *)vk_usnap_bytes(D.cam_addr, OCAM_BYTES)
                                               : (const float *)vk_usnap_bytes(D.cam_addr + D.cam_vp, 64);
    double cur_vp[16], m[16], ci[16];
    int have_m = 0;
    float clean[OCAM_BYTES / 4];
    if (cr && D.cam_size == OCAM_BLOCK) cr = pj_clean(D.cam_addr, cr, clean);
    {   // DEBUG-CAMLOG: REKARINA_DLAA_CAMLOG=1: the camera block's rows 0-10 and the depth convention, a few times
        static int on = -1;
        if (on < 0) on = rt_knob("DLAA_CAMLOG", "0");
        if (on && cr && D.cam_size == OCAM_BLOCK && (D.evals == 300 || D.evals == 301 || D.evals == 900)) {
            rt_log("CAMLOG eval %llu addr %#llx scene %ux%u depth format %d depth_minus_w %d", (unsigned long long)D.evals,
                   (unsigned long long)D.cam_addr, w, h, (int)D.depth.format, nvn_depth_minus_w());
            for (int r = 0; r < 11; r++)
                rt_log("CAMLOG row %2d: %14.7g %14.7g %14.7g %14.7g", r, cr[r * 4], cr[r * 4 + 1], cr[r * 4 + 2], cr[r * 4 + 3]);
        }
    }
    if (cr && D.cam_size == OCAM_BLOCK) ocam_vp(cr, cur_vp);
    else if (cr)
        for (int i = 0; i < 16; i++) cur_vp[i] = cr[i];
    if (cr) {
        if (D.cam_prev_ok && inv4(cur_vp, ci)) {
            for (int r = 0; r < 4; r++)
                for (int k = 0; k < 4; k++) {
                    double v = 0;
                    for (int j = 0; j < 4; j++) v += D.cam_prev[r * 4 + j] * ci[j * 4 + k];
                    m[r * 4 + k] = v;
                }
            have_m = 1;
        }
    }
    D.fg_cam_ok = 0;
    if (cr && have_m && D.cam_size == OCAM_BLOCK) fg_camera(cr, m);
    int s = D.cam_slot, had_prev = D.cam_prev_ok;
    if (D.cam_size == CAM_BLOCK) {   // the whole block, for the per-object motion pass (the deferred engine's only)
        VkBufferCopy bc = {cam.offset, (VkDeviceSize)s * CAM_SLOT, CAM_BLOCK};
        vkCmdCopyBuffer(cb, cam.buffer, D.camb, 1, &bc);
        full_barrier(cb);
    }
    D.cam_slot ^= 1, D.cam_prev_ok = cr != NULL;
    if (cr) memcpy(D.cam_prev, cur_vp, sizeof cur_vp);
    if (!had_prev || !have_m) {   // nothing to reproject into: zero motion, new history
        e->chars_ok = e->dist_ok = 0;
        return 0;
    }
    VkDescriptorImageInfo zi = {D.mv_samp, zv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo oi = {VK_NULL_HANDLE, e->mv_view, VK_IMAGE_LAYOUT_GENERAL};
    uint32_t ms = D.mvm_slot++ % MVM_SLOTS;
    float *blk = (float *)(D.mvm_map + (size_t)ms * 2 * CAM_BYTES);   // rows 3-6 of each block are read
    memset(blk, 0, 2 * CAM_BYTES);
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++)
            blk[12 + r * 4 + k] = r == k ? 1.0f : 0.0f, blk[64 + 12 + r * 4 + k] = (float)m[r * 4 + k];
    vmaFlushAllocation(vk_ctx()->vma, D.mvm_mem, (VkDeviceSize)ms * 2 * CAM_BYTES, 2 * CAM_BYTES);
    VkDescriptorBufferInfo cur = {D.mvm, (VkDeviceSize)ms * 2 * CAM_BYTES, CAM_BYTES};
    VkDescriptorBufferInfo prev = {D.mvm, (VkDeviceSize)ms * 2 * CAM_BYTES + CAM_BYTES, CAM_BYTES};
    // The class mask needs the G-buffer at the scene size; otherwise bindings 4-7 get the mask images as stand-ins
    // (the shader returns before reading them with bias 0).
    const VkExecTarget *ids = &D.ids;
    int use = bias > 0 && D.ids_ok && ids->image && ids->width == w && ids->height == h && !ids->is3d;
    VkImageView iv = use ? vk_exec_target_view(ids->img, ids->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT,
                                               ids->level, ids->base_layer, 1, 0)
                         : e->mask_view;
    int cur_c = e->chars_cur;
    VkDescriptorImageInfo ii = {D.mv_samp, iv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mki = {VK_NULL_HANDLE, e->mask_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo cpi = {VK_NULL_HANDLE, e->chars_view[cur_c ^ 1], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo coi = {VK_NULL_HANDLE, e->chars_view[cur_c], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo dpi = {VK_NULL_HANDLE, e->dist_view[e->dist_cur ^ 1], VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo doi = {VK_NULL_HANDLE, e->dist_view[e->dist_cur], VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[10] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &zi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &cur},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 3, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &prev},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 4, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 5, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &mki},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 6, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &cpi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 7, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &coi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 8, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &dpi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 9, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &doi}};
    times_begin(cb);
    times_mark(cb, T_MV0);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, D.mv_pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, D.mv_layout, 0, 10, wr);
    // The depth check (dlaa_mv.comp, depth_prev) where nothing else gives characters their own motion: OoT's frame,
    // which has neither the per-object pass nor the class buffer. Its distances take the projection's depth terms from
    // rows 7-10 of the scene context (ocam_vp). REKARINA_DLAA_ZFIT=0 (test): the camera's motion alone, as before.
    static int zfit_on = -1;
    if (zfit_on < 0) zfit_on = rt_knob("DLAA_ZFIT", "1");
    int zfit = zfit_on && !use && cr && D.cam_size == OCAM_BLOCK;
    MvPush pc = {{(float)w, (float)h}, {jx, jy}, use ? bias : 0.0f, use && e->chars_ok ? 1.0f : 0.0f,
                 zfit ? 1.0f : 0.0f, zfit && e->dist_ok ? 1.0f : 0.0f,
                 {zfit ? cr[38] : 0.0f, zfit ? cr[39] : 0.0f, zfit ? cr[42] : 0.0f, zfit ? cr[43] : 0.0f},
                 zfit ? bias : 0.0f};
    vkCmdPushConstants(cb, D.mv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(cb);
    times_mark(cb, T_MV1);
    vk_mvcheck_camera(cb, e->mv, w, h, jx, jy);   // REKARINA_MV_CHECK (test)
    // the characters' own motion over the camera's (vk_exec_draw.c, per-object motion)
    uint64_t c0 = T.on > 0 ? kern_now_ns() : 0;
    if (D.cam_size == CAM_BLOCK && vk_mvobj_execute(ex, D.cam_addr, e->mv_view, zv, D.depth.format, w, h)) full_barrier(cb);
    if (T.on > 0) T.cpu_mv += kern_now_ns() - c0;
    times_mark(cb, T_OBJ);
    if (T.on > 0) T.used[T.slot] = 1;   // the DLSS marks follow in evaluate
    vk_mvcheck_final(cb, ex->fence, e->mv, D.color.image, D.color.format, D.color.level, D.color.base_layer, w, h, jx, jy);
    D.mv_frames++;
    if (use) e->chars_cur ^= 1, e->chars_ok = 1, D.masked++;
    else e->chars_ok = 0;
    if (zfit && bias > 0) D.masked++;
    e->dist_cur ^= 1, e->dist_ok = zfit;
    *masked = use || (zfit && bias > 0);
    return 1;
}

// Last frame's camera block for the per-object motion pass, recorded before this frame's mv_pass: that pass writes
// this frame's into slot cam_slot and leaves the other slot, last frame's, as it is. 0: none (no history).
int vk_dlaa_prev_camera(VkDescriptorBufferInfo *out, float jitter[2]) {
    if (!dl_active() || !D.cam_prev_ok || !D.camb) return 0;
    if (D.cam_size != CAM_BLOCK) return 0;   // the per-object pass knows the deferred engine's block only
    *out = (VkDescriptorBufferInfo){D.camb, (VkDeviceSize)(D.cam_slot ^ 1) * CAM_SLOT, CAM_BLOCK};
    jitter[0] = D.jit_ok ? D.jx : 0.0f, jitter[1] = D.jit_ok ? D.jy : 0.0f;
    return 1;
}

// ---------------------------------------------------------------- reactive mask
// Particles, smoke, sparks and other transparents have no motion vectors of their own: the motion image holds the
// surface's behind them, and DLSS carried their old colour along that surface (trails behind sparks, smoke smeared
// with the camera). DLSS takes a mask of where to trust this frame's colour over the history (NGX
// "DLSS.Input.Bias.Current.Color.Mask"). It is made from the picture itself, at no cost on the CPU: the light target is
// copied when the transparents start (the pass that arms DLAA, vk_dlaa_pass) and compared with what DLSS gets
// (runtime/dlaa_mask_spv.h, tools/make_dlaa_mask.py): the share of a pixel's colour that changed, from MASK_THR on,
// times MASK_GAIN. Off by default (REKARINA_DLSS_REACTIVE=1 turns it on, REKARINA_DLAA_MASKDEBUG=1 shows the mask instead of
// the picture): the pass that arms also draws the sky and blended fog layers over the solid scene, and the mask
// covered the sky, sunlit trees and roofs and a wide fog region besides the particles (seen with MASKDEBUG at 19:45 in
// the first save), where DLSS would give up its anti-aliasing. It needs the particle draws alone (drawn again into the
// mask, like the motion draws) before it can be on. In the upscaling modes the light target DLSS reads also holds the
// bloom by then; the copy would have to be compared at the end of the scene instead.
#include "dlaa_mask_spv.h"
#define MASK_THR 0.1f
#define MASK_GAIN 2.5f
#define SNAPS 3

static struct {
    struct Snap {                // per light target size and format: its copy at arming, and the mask
        uint32_t w, h;
        VkFormat f;
        VkImage before, mask;
        VmaAllocation before_mem, mask_mem;
        VkImageView before_view, mask_view;
        uint64_t used;
    } s[SNAPS];
    struct Snap *cur;            // this frame's copy, NULL: none
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    int ok, knob;                // ok: -1 not built, 0 failed, 1 ready; knob: -1 not read
    uint64_t made, missed;       // frames with a mask; frames DLSS ran without the copy
} R = {.ok = -1, .knob = -1};

static int mask_init(void) {
    if (R.knob < 0) R.knob = rt_knob("DLSS_REACTIVE", "0");
    if (!R.knob) return 0;
    if (R.ok >= 0) return R.ok;
    R.ok = 0;
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutBinding b[3] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 3, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof dlaa_mask_spv,
                                   .pCode = dlaa_mask_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &R.dsl) != VK_SUCCESS) goto fail;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &R.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &R.layout) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS)
        goto fail;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = R.layout};
    VkResult r = vkCreateComputePipelines(c->device, VK_NULL_HANDLE, 1, &ci, NULL, &R.pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) goto fail;
    return R.ok = 1;
fail:
    rt_log("dlaa: the reactive mask pass could not be set up: DLSS runs without it");
    return 0;
}

static void free_snap(struct Snap *s) {
    const VkCtx *c = vk_ctx();
    vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();   // a fourth size: the evicted images may still be in flight
    if (s->before_view) vkDestroyImageView(c->device, s->before_view, NULL);
    if (s->mask_view) vkDestroyImageView(c->device, s->mask_view, NULL);
    if (s->before) vmaDestroyImage(c->vma, s->before, s->before_mem);
    if (s->mask) vmaDestroyImage(c->vma, s->mask, s->mask_mem);
    memset(s, 0, sizeof *s);
}

static struct Snap *snap_for(VkCommandBuffer cb, uint32_t w, uint32_t h, VkFormat f) {
    static uint64_t tick;
    struct Snap *e = NULL, *lru = &R.s[0];
    for (int i = 0; i < SNAPS; i++) {
        if (R.s[i].w == w && R.s[i].h == h && R.s[i].f == f) return R.s[i].used = ++tick, &R.s[i];
        if (!R.s[i].before && !e) e = &R.s[i];
        if (R.s[i].used < lru->used) lru = &R.s[i];
    }
    if (!e) free_snap(e = lru);
    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!image2d(w, h, f, u, &e->before, &e->before_mem, &e->before_view) ||
        !image2d(w, h, VK_FORMAT_R8_UNORM, u | VK_IMAGE_USAGE_STORAGE_BIT, &e->mask, &e->mask_mem, &e->mask_view)) {
        free_snap(e);
        return NULL;
    }
    VkImageMemoryBarrier2 ib[2];
    VkImage im[2] = {e->before, e->mask};
    for (int i = 0; i < 2; i++)
        ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 2,
                           .pImageMemoryBarriers = ib};
    vkCmdPipelineBarrier2(cb, &di);
    e->w = w, e->h = h, e->f = f, e->used = ++tick;
    return e;
}

// At arming: the light target as it is before the transparents, outside any pass.
static void mask_snapshot(VkExec *ex) {
    R.cur = NULL;
    if (mask_init() <= 0) return;
    const VkExecTarget *t = &D.color;
    struct Snap *s = snap_for(ex->cb, t->width, t->height, t->format);
    if (!s) return;
    vk_exec_barrier(ex);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {t->width, t->height, 1}};
    vkCmdCopyImage(ex->cb, t->image, VK_IMAGE_LAYOUT_GENERAL, s->before, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    full_barrier(ex->cb);
    ex->recorded += 2;
    R.cur = s;
}

// Before DLSS: the mask from the copy and the light target (view cv). NULL: none this frame.
static struct Snap *mask_pass(VkCommandBuffer cb, VkImageView cv, uint32_t w, uint32_t h) {
    struct Snap *s = R.cur;
    R.cur = NULL;
    if (mask_init() <= 0) return NULL;
    if (!s || s->w != w || s->h != h || s->f != D.color.format) return R.missed++, NULL;
    VkDescriptorImageInfo bi = {D.mv_samp, s->before_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo ai = {D.mv_samp, cv, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo mi = {VK_NULL_HANDLE, s->mask_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wr[3] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &bi},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ai},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &mi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, R.pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, R.layout, 0, 3, wr);
    float pc[4] = {(float)w, (float)h, MASK_THR, MASK_GAIN};
    vkCmdPushConstants(cb, R.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    full_barrier(cb);
    R.made++;
    return s;
}

// ---------------------------------------------------------------- jitter
// The scene's draws (every pass drawing with the scene depth, until the DLAA point) have their viewport moved by a
// sub-pixel Halton(2,3) offset, which shifts what they rasterise as a jittered projection would; full-screen passes
// that shade by window position are unaffected. Jitter only follows a frame DLSS ran on: a jittered frame that DLSS
// does not resolve shakes on screen, so a missed DLAA point stops the jitter for a second.
// ---------------------------------------------------------------- scene jitter in guest memory (REKARINA_DLAA_PJITTER=2)
// OoT's frame has no jitter of its own, and DLSS without one repeats the same sample of every pixel while the camera
// stands: the picture goes soft, and sharp again at the next camera motion (the "sharpness jump" in dialogues).
// The game copies its camera into many uniform blocks, each renderer its own: the scene context (0x3500 bytes at c3:
// view rows 0-2, view-projection rows 3-6, projection rows 7-10, more copies further down), a 0x3c0-byte view block with
// the projection and its inverse, 0x210-byte blocks with the six matrices transposed (characters, water, particles),
// 0x700-byte blocks of the mesh stages with the view-projection, and others. A jitter in one of them moves one part of
// the picture: the scene context alone left the water, the fog sheets and the characters where they were, and DLSS,
// told that everything had moved, drew a grid over them.
// So the offset goes into every copy, in the game's own memory, before the submission that draws the scene takes its
// uniform and mirror copies: the scan below lists the submission's uniform blocks and finds the frame's camera (the
// scene context of a draw into a D32F depth target of the scene's size); every 16 floats equal to that camera's
// projection, view-projection or one of their inverses, as stored or transposed, get the offset in the form their
// kind takes (J M for a matrix that ends in clip space, M inverse(J) for one that starts there). Shaders that reach the
// bytes through pointers see the same camera, since the bytes themselves change.
// Where the matrices sit is learned per block type (size and binding point): a block of a type is searched whole a few
// times, afterwards only the places found are compared. A slot is jittered from what the game wrote; when it still holds
// what was written here (the game left the block alone since), the clean matrix kept from then is the base again, and
// with jitter off the clean matrices go back.
enum { CJ_P, CJ_VP, CJ_IP, CJ_IVP, CJ_T = 4, CJ_PATTERNS = 8 };   // | CJ_T: stored transposed
#define CJ_TYPES 512u
#define CJ_SLOTS 16384u
#define CJ_BINDS 4096
#define CJ_SEARCHES 6   // whole-block searches per type before only the known places are compared
typedef struct { uint32_t key, searches; uint16_t n; struct { uint16_t off; uint8_t kind; } s[14]; } CjType;
typedef struct { uint64_t at, stamp; float clean[16], wrote[16]; uint8_t kind, have; } CjSlot;
typedef struct { uint64_t addr; uint32_t size, key; } CjBind;
static struct {
    int mode;            // REKARINA_DLAA_PJITTER: 0 off, 1 the scene context's uniform copy only (vk_dlaa_pjitter), 2 this; -1 not read
    int ys;              // REKARINA_DLAA_PJ_YS: the sign of clip y against window y (-1: y up)
    unsigned kinds;      // REKARINA_DLAA_PJ_KINDS: bit per CJ_P..CJ_IVP (default 3: CJ_P and CJ_VP)
    CjType type[CJ_TYPES];
    CjSlot *slot;        // CJ_SLOTS, by address
    CjBind *bind;        // this submission's uniform blocks
    int nbind;
    uint64_t *seen;      // CJ_BINDS * 2 words: (addr, size) already listed
    uint64_t stamp;      // counts frames (vk_dlaa_frame)
    float dx, dy;        // this frame's offset in NDC
    uint64_t ctx[4];     // this frame's scene contexts
    int nctx;
    float pat[CJ_PATTERNS][16], scale[CJ_PATTERNS];
    uint64_t applied, restored, searched, slots_live;
    uint64_t front[256][2];   // the scan's last (addr, size) per bucket: most binds repeat a few blocks
    uint64_t ns_scan, ns_apply, timed;   // time spent, per frame with a scene (PJLOG)
} SJ = {.mode = -1};

static void sj_read(void) {
    if (SJ.mode >= 0) return;
    const char *m = cfg_get("REKARINA_DLAA_PJITTER"), *y = cfg_get("REKARINA_DLAA_PJ_YS"), *k = cfg_get("REKARINA_DLAA_PJ_KINDS");
#ifdef GAME_OOT
    SJ.mode = m && *m ? atoi(m) : 2;   // OoT: every copy of the camera, in the game's memory
#else
    SJ.mode = m && *m ? atoi(m) : 0;
#endif
    SJ.ys = y && *y ? atoi(y) : -1;
    // 3: the projection and the view-projection only. With their inverses jittered too (15) the fog and what lies under
    // water, which rebuild positions through an inverse and blend with their own last frame, changed from frame to
    // frame under a standing camera: mean second difference of consecutive frames in the upper half of the picture
    // 0.44 against 0.21 without jitter (the player saw it as flicker under water and in the fog), 0.31 with 3; the
    // detail measure of the still picture is the same (11.6).
    SJ.kinds = k && *k ? (unsigned)strtoul(k, NULL, 0) : 3u;
    if (SJ.mode == 2) {
        SJ.slot = calloc(CJ_SLOTS, sizeof *SJ.slot), SJ.bind = malloc(sizeof *SJ.bind * CJ_BINDS);
        SJ.seen = malloc(sizeof *SJ.seen * CJ_BINDS * 2 * 2);
        if (!SJ.slot || !SJ.bind || !SJ.seen) SJ.mode = 0;
    }
    if (SJ.mode) rt_log("dlaa: projection jitter mode %d (y sign %d, kinds %#x)", SJ.mode, SJ.ys, SJ.kinds);
}

// The offset applied to 16 floats as stored. To clip (projection, view-projection): rows 0 and 1 take d times row 3.
// From clip (their inverses): column 3 loses d times columns 0 and 1. Transposed storage swaps rows and columns.
static void cj_jit(float *m, int kind, float dx, float dy) {
    int t = kind & CJ_T, k = kind & 3;
    if (k == CJ_P || k == CJ_VP) {
        if (!t) for (int j = 0; j < 4; j++) m[j] += dx * m[12 + j], m[4 + j] += dy * m[12 + j];
        else for (int i = 0; i < 4; i++) m[i * 4] += dx * m[i * 4 + 3], m[i * 4 + 1] += dy * m[i * 4 + 3];
    } else {
        if (!t) for (int i = 0; i < 4; i++) m[i * 4 + 3] -= dx * m[i * 4] + dy * m[i * 4 + 1];
        else for (int j = 0; j < 4; j++) m[12 + j] -= dx * m[j] + dy * m[4 + j];
    }
}

static int cj_match(const float *v, int kind) {
    const float *p = SJ.pat[kind];
    float rel = (kind & 3) >= CJ_IP ? 2e-3f : 3e-5f, abs_ = ((kind & 3) >= CJ_IP ? 2e-4f : 1e-6f) * SJ.scale[kind];
    for (int i = 0; i < 16; i++)
        if (!(fabsf(v[i] - p[i]) <= rel * fabsf(p[i]) + abs_)) return 0;
    return 1;
}

static CjSlot *cj_slot(uint64_t at, int add) {
    uint32_t h = (uint32_t)((at >> 2) * 0x9E3779B97F4A7C15ull >> 50) & (CJ_SLOTS - 1);
    CjSlot *old = NULL;
    for (uint32_t k = 0; k < 24; k++, h = (h + 1) & (CJ_SLOTS - 1)) {
        CjSlot *e = &SJ.slot[h];
        if (e->at == at) return e;
        if (!e->at) { old = e; break; }
        if (!old || e->stamp < old->stamp) old = e;
    }
    if (!add || !old) return NULL;
    VkMemSpan sp;
    if (old->at && old->have && vk_mem_resolve(old->at, 64, &sp)) {   // an evicted slot the game left jittered goes back first
        float *g = (float *)(uintptr_t)old->at;
        if (!memcmp(g, old->wrote, sizeof old->wrote)) memcpy(g, old->clean, sizeof old->clean), SJ.restored++;
    }
    memset(old, 0, sizeof *old);
    old->at = at;
    return old;
}

static CjType *cj_type(uint32_t key) {
    uint32_t h = (key * 2654435761u) >> 23 & (CJ_TYPES - 1);
    for (uint32_t k = 0; k < CJ_TYPES; k++, h = (h + 1) & (CJ_TYPES - 1)) {
        if (SJ.type[h].key == key) return &SJ.type[h];
        if (!SJ.type[h].key) { SJ.type[h].key = key; return &SJ.type[h]; }
    }
    return NULL;
}

// Every place in the block that holds one of the frame's camera matrices joins the type's list.
static void cj_search(CjType *t, const float *v, uint32_t nf) {
    t->searches++, SJ.searched++;
    for (int kind = 0; kind < CJ_PATTERNS; kind++) {
        const float *p = SJ.pat[kind];
        int piv = 0;
        for (int i = 1; i < 16; i++)
            if (fabsf(p[i]) > fabsf(p[piv])) piv = i;
        float tol = ((kind & 3) >= CJ_IP ? 2e-3f : 3e-5f) * fabsf(p[piv]) + 1e-12f;
        for (uint32_t i = 0; i + 16 <= nf; i++) {
            if (!(fabsf(v[i + (uint32_t)piv] - p[piv]) <= tol) || !cj_match(v + i, kind)) continue;
            int k = 0;
            while (k < t->n && !(t->s[k].off == i && t->s[k].kind == kind)) k++;
            if (k == t->n && t->n < 14) t->s[t->n].off = (uint16_t)i, t->s[t->n++].kind = (uint8_t)kind;
        }
    }
}

static void cj_restore_all(void) {
    if (!SJ.slots_live) return;
    for (uint32_t i = 0; i < CJ_SLOTS; i++) {
        CjSlot *e = &SJ.slot[i];
        if (!e->at || !e->have) continue;
        float *g = (float *)(uintptr_t)e->at;
        VkMemSpan sp;
        if (vk_mem_resolve(e->at, 64, &sp) && !memcmp(g, e->wrote, sizeof e->wrote)) memcpy(g, e->clean, sizeof e->clean), SJ.restored++;
        e->have = 0;
    }
    SJ.slots_live = 0;
}

typedef struct { const tex_t *depth; uint64_t c3[6]; } SjScan;
static void sj_note(SjScan *s, const p_bind_buf *b) {
    (void)s;
    uint64_t *fr = SJ.front[(b->addr >> 6 ^ b->addr >> 14) & 255];
    if (fr[0] == b->addr && fr[1] == b->size) return;
    fr[0] = b->addr, fr[1] = b->size;
    if (!b->addr || b->size < 64 || b->size > (64u << 10) || (b->addr & 3) || nvn_gpu_only(b->addr) || SJ.nbind == CJ_BINDS) return;
    uint32_t h = (uint32_t)((b->addr ^ b->size << 40) * 0x9E3779B97F4A7C15ull >> 51) & (CJ_BINDS * 2 - 1);
    for (;; h = (h + 1) & (CJ_BINDS * 2 - 1)) {
        if (SJ.seen[h * 2] == b->addr && SJ.seen[h * 2 + 1] == b->size) return;
        if (!SJ.seen[h * 2]) break;
    }
    SJ.seen[h * 2] = b->addr, SJ.seen[h * 2 + 1] = b->size;
    SJ.bind[SJ.nbind++] = (CjBind){b->addr, (uint32_t)b->size, (uint32_t)b->size << 8 | (uint32_t)(b->stage & 7) << 5 | (uint32_t)(b->index & 31)};
}
static void sj_walk(const op_hdr *h, int depth, SjScan *s) {
    for (;;) {
        const void *a = nvn_op_payload(h);
        switch (h->op) {
        case OP_END: return;
        case OP_JUMP: h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target; continue;
        case OP_CALL:
            if (depth < 16) sj_walk(nvn_op_first(((const p_jump *)a)->target), depth + 1, s);
            break;
        case OP_SET_RT: s->depth = ((const p_set_rt *)a)->depth; break;
        case OP_BIND_UBO: {
            const p_bind_buf *b = a;
            if (b->index == 0 && b->stage >= 0 && b->stage < 6) s->c3[b->stage] = b->size == OCAM_BLOCK ? b->addr : 0;
            sj_note(s, b);
            break;
        }
        case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DRAW_MESH_IND:
            if (SJ.nctx == 4 || !s->depth || s->depth->d.format != NVN_FORMAT_DEPTH32F || s->depth->d.width != D.pj_w ||
                s->depth->d.height != D.pj_h)
                break;
            for (int st = 0; st < 6; st++) {
                uint64_t ad = s->c3[st];
                int k = 0;
                while (k < SJ.nctx && SJ.ctx[k] != ad) k++;
                if (ad && k == SJ.nctx && SJ.nctx < 4 && !nvn_gpu_only(ad)) SJ.ctx[SJ.nctx++] = ad;
            }
            break;
        default: break;
        }
        h = nvn_op_next(h);
    }
}

static int cj_inv4f(const float *m, float *o) {
    double a[16], r[16];
    for (int i = 0; i < 16; i++) a[i] = m[i];
    if (!inv4(a, r)) return 0;
    for (int i = 0; i < 16; i++) o[i] = (float)r[i];
    return 1;
}

// The game's bytes at a slot as the game wrote them: what is there, or the clean copy when what is there was written here.
static const float *cj_clean(uint64_t at) {
    const float *g = (const float *)(uintptr_t)at;
    const CjSlot *e = cj_slot(at, 0);
    return e && e->have && !memcmp(g, e->wrote, sizeof e->wrote) ? e->clean : g;
}

// vk_exec.c vk_exec_record, before the submission's mirror and uniform copies are taken.
void vk_dlaa_scene_jitter(VkExec *ex, const uint64_t *handles, int n) {
    sj_read();
    if (SJ.mode != 2) return;
    if (!dl_active() || D.hold || !D.pj_w || fsr1()) {   // FSR 1 has no history: a jittered frame would shake on screen
        cj_restore_all();
        return;
    }
    if (D.ended || n <= 0 || SJ.nctx) return;   // one submission a frame draws the scene: the first with a scene context
    SjScan s = {.depth = ex->rt.depth};
    uint64_t t0 = plat_now_ns();
    SJ.nbind = 0;
    memset(SJ.seen, 0, sizeof *SJ.seen * CJ_BINDS * 2 * 2);
    memset(SJ.front, 0, sizeof SJ.front);
    for (int st = 0; st < 6; st++) {
        s.c3[st] = ex->ubo[st][0].size == OCAM_BLOCK ? ex->ubo[st][0].addr : 0;
        for (int k = 0; k < 18; k++) sj_note(&s, &ex->ubo[st][k]);   // bindings that carry over from the queue's last submission
    }
    for (int i = 0; i < n && handles[i]; i++) sj_walk(nvn_op_first(handles[i]), 0, &s);
    uint64_t t1 = plat_now_ns();
    SJ.ns_scan += t1 - t0;
    if (!SJ.nctx) return;
    // the frame's camera, as the game wrote it
    const uint64_t c0 = SJ.ctx[0];
    memcpy(SJ.pat[CJ_VP], cj_clean(c0 + 12 * 4), 64);
    memcpy(SJ.pat[CJ_P], cj_clean(c0 + 28 * 4), 64);
    if (!cj_inv4f(SJ.pat[CJ_P], SJ.pat[CJ_IP]) || !cj_inv4f(SJ.pat[CJ_VP], SJ.pat[CJ_IVP])) { SJ.nctx = 0; return; }
    for (int k = 0; k < 4; k++) {
        float mx = 0;
        for (int i = 0; i < 16; i++) {
            SJ.pat[k | CJ_T][i] = SJ.pat[k][(i & 3) * 4 + (i >> 2)];
            if (fabsf(SJ.pat[k][i]) > mx) mx = fabsf(SJ.pat[k][i]);
        }
        SJ.scale[k] = SJ.scale[k | CJ_T] = mx;
    }
    SJ.dx = 2.0f * D.jx / (float)D.pj_w, SJ.dy = (float)SJ.ys * 2.0f * D.jy / (float)D.pj_h;
    for (int i = 0; i < SJ.nbind; i++) {
        const CjBind *b = &SJ.bind[i];
        CjType *t = cj_type(b->key);
        if (!t) continue;
        float *g = (float *)(uintptr_t)b->addr;
        uint32_t nf = b->size / 4;
        // a block whose slots were written here is searched on its clean matrices: put them back for the search
        if (t->searches < CJ_SEARCHES || !((SJ.stamp + (b->addr >> 8)) & 1023)) {
            for (int k = 0; k < t->n; k++) {
                CjSlot *e = t->s[k].off + 16u <= nf ? cj_slot(b->addr + t->s[k].off * 4u, 0) : NULL;
                if (e && e->have && !memcmp(g + t->s[k].off, e->wrote, 64)) memcpy(g + t->s[k].off, e->clean, 64), e->have = 0;
            }
            cj_search(t, g, nf);
        }
        for (int k = 0; k < t->n; k++) {
            uint32_t off = t->s[k].off;
            int kind = t->s[k].kind;
            if (off + 16 > nf || !(SJ.kinds >> (kind & 3) & 1)) continue;
            CjSlot *e = cj_slot(b->addr + off * 4u, 1);
            if (!e || (e->have && e->stamp == SJ.stamp)) continue;   // (two kinds can share a place only by coincidence)
            float w[16];
            if (e->have && !memcmp(g + off, e->wrote, 64)) memcpy(w, e->clean, 64);       // the game left it
            else if (cj_match(g + off, kind)) memcpy(w, g + off, 64), memcpy(e->clean, w, 64);   // written anew: this frame's camera
            else { e->have = 0; continue; }   // another camera's block of the same type, or last frame's matrices
            cj_jit(w, kind, SJ.dx, SJ.dy);
            memcpy(g + off, w, 64);
            memcpy(e->wrote, w, 64);
            e->kind = (uint8_t)kind, e->have = 1, e->stamp = SJ.stamp;
            SJ.applied++, SJ.slots_live = 1;
        }
    }
    D.ux = D.jx, D.uy = D.jy, D.jit_used = 1;
    SJ.ns_apply += plat_now_ns() - t1, SJ.timed++;
}

// DEBUG-UBODUMP: REKARINA_UBODUMP=<frame>:<dir> writes every uniform block the draws of that frame bind (as the draw sees
// it: this submission's copy, else guest memory) to <dir>/ubo_<addr>_<size>.bin, and one line per draw to
// <dir>/index.txt: its number, the pass, the targets, the shaders' input ids and the blocks as stage:index:addr:size.
void vk_dlaa_ubodump(VkExec *ex, const GfxShader *vs, const GfxShader *ms, const GfxShader *fs, int mesh) {
    static int state = -1;
    static uint64_t frame;
    static char dir[400];
    static FILE *idx;
    static struct { uint64_t addr, size; } seen[8192];
    static int nseen;
    static uint32_t draw_no;
    if (state < 0) {
        const char *e = cfg_get("REKARINA_UBODUMP");
        char *end = NULL;
        state = 0;
        if (e && *e) {
            frame = strtoull(e, &end, 10);
            if (end && *end == ':') snprintf(dir, sizeof dir, "%s", end + 1), state = 1;
        }
    }
    if (!state) return;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f < frame) return;
    if (f > frame) {
        if (idx) fclose(idx), idx = NULL, rt_log("ubodump: frame %llu: %u draws, %d blocks in %s", (unsigned long long)frame, draw_no, nseen, dir);
        state = 0;
        return;
    }
    if (!idx) {
        char p[512];
        snprintf(p, sizeof p, "%s/index.txt", dir);
        if (!(idx = fopen(p, "w"))) { state = 0; return; }
    }
    unsigned long long iv = 0, im = 0, iz = 0;
    const uint8_t *a = vs ? gfx_shader_input_id(vs) : NULL, *b = ms ? gfx_shader_input_id(ms) : NULL, *c = fs ? gfx_shader_input_id(fs) : NULL;
    for (int i = 0; i < 8; i++) iv = iv << 8 | (a ? a[i] : 0), im = im << 8 | (b ? b[i] : 0), iz = iz << 8 | (c ? c[i] : 0);
    fprintf(idx, "%u pass %u %ux%u ncolor %d c0 %d %ux%u depth %d %ux%u %s vs %016llx ms %016llx fs %016llx armed %d ended %d :", ++draw_no,
            (unsigned)ex->pass_serial, ex->pass_w, ex->pass_h, ex->pass_ncolor, ex->color[0].image ? (int)ex->color[0].format : 0,
            ex->color[0].width, ex->color[0].height, ex->depth.image ? (int)ex->depth.format : 0, ex->depth.width, ex->depth.height,
            mesh ? "mesh" : "draw", iv, im, iz, D.armed, D.ended);
    for (int st = 0; st < 6; st++)
        for (int k = 0; k < 18; k++) {
            const p_bind_buf *u = &ex->ubo[st][k];
            if (!u->addr || !u->size) continue;
            fprintf(idx, " %d:%d:%llx:%llx", st, k, (unsigned long long)u->addr, (unsigned long long)u->size);
            int j = 0;
            while (j < nseen && !(seen[j].addr == u->addr && seen[j].size == u->size)) j++;
            if (j < nseen || nseen == 8192 || nvn_gpu_only(u->addr)) continue;
            seen[nseen].addr = u->addr, seen[nseen++].size = u->size;
            uint64_t nb = u->size < (64u << 10) ? u->size : (64u << 10);
            const uint8_t *src = vk_usnap_bytes(u->addr, nb);
            if (!src) src = (const uint8_t *)(uintptr_t)u->addr;
            char p[512];
            snprintf(p, sizeof p, "%s/ubo_%llx_%llx.bin", dir, (unsigned long long)u->addr, (unsigned long long)u->size);
            FILE *o = fopen(p, "wb");
            if (o) fwrite(src, 1, nb, o), fclose(o);
        }
    fputc('\n', idx);
}

static float halton(uint32_t i, uint32_t b) {
    float f = 1, r = 0;
    for (; i; i /= b) f /= (float)b, r += f * (float)(i % b);
    return r;
}

void vk_dlaa_viewport(VkExec *ex, VkViewport *v) {
    if (!D.jit_ok || D.ended || !ex->depth.image || ex->depth.image != D.jdepth) return;
    v->x += D.jx, v->y += D.jy;
    D.ux = D.jx, D.uy = D.jy, D.jit_used = 1;
}

static int scene_color(VkFormat f);

void vk_dlaa_draw(VkExec *ex) {
    if (!dl_active() || D.ended) return;
    static int survey = -1;   // REKARINA_DLAA_SURVEY=1 (test): what is drawn into the armed light target
    if (survey < 0) survey = rt_knob("DLAA_SURVEY", "0");
    static uint64_t dfn[16];   // scene draws writing depth, by depth test (reversed depth: GREATER/GEQUAL)
    if (survey && ex->depth.image && ex->depth.image == D.jdepth && ex->pipe.ds.dt && ex->pipe.ds.dw)
        dfn[ex->pipe.ds.df & 15]++;
    if (survey && D.armed && ex->color[0].image == D.color.image) {
        static uint64_t n[2][2][2], arms, frames, last_frame;   // [blend][depth write][depth test]
        const VkPipeState *s = &ex->pipe;
        n[s->color.blend_en & 1][s->ds.dw][s->ds.dt]++;
        uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        if (f != last_frame) last_frame = f, frames++;
        static uint64_t ps;
        if (ex->pass_serial != ps) ps = ex->pass_serial, arms++;
        if (frames % 300 == 0) {
            static uint64_t logged;
            if (logged != frames) {
                logged = frames;
                rt_log("dlaa survey: scene draws writing depth by depth test (NVN func 1-8: never less equal lequal "
                       "greater notequal gequal always): %llu %llu %llu %llu %llu %llu %llu %llu",
                       (unsigned long long)dfn[1], (unsigned long long)dfn[2], (unsigned long long)dfn[3],
                       (unsigned long long)dfn[4], (unsigned long long)dfn[5], (unsigned long long)dfn[6],
                       (unsigned long long)dfn[7], (unsigned long long)dfn[8]);
                rt_log("dlaa survey: %llu frames, %.1f passes a frame into the light target after arming; draws a frame "
                       "(blend/depth write/depth test): 000 %.1f 001 %.1f 010 %.1f 011 %.1f 100 %.1f 101 %.1f 110 %.1f 111 %.1f",
                       (unsigned long long)frames, (double)arms / frames, (double)n[0][0][0] / frames, (double)n[0][0][1] / frames,
                       (double)n[0][1][0] / frames, (double)n[0][1][1] / frames, (double)n[1][0][0] / frames,
                       (double)n[1][0][1] / frames, (double)n[1][1][0] / frames, (double)n[1][1][1] / frames);
            }
        }
    }
    // The scene camera of a draw into the scene depth: the deferred engine binds a 0x940-byte block at c4 with the
    // view-projection in rows 3-6 (0x30); OoT's opaque scene draws bind a 0x3500-byte scene context at c3, whose
    // rows 0-2 and 7-10 their vertex shaders use as the view and the projection (ocam_vp). Its full-screen passes bind
    // a 0x200-byte block at c3 instead, which is not the camera. Without a camera there is no camera motion and no
    // jitter (next_jitter), so DLSS runs on each frame alone without shaking the picture.
    const p_bind_buf *b = &ex->ubo[0][1];   // c4: the replay keeps user banks from c3 on
    const VkExecTarget *z = &ex->depth;
    if (!z->image || z->width < DLAA_SCENE_MIN_W || z->format != VK_FORMAT_D32_SFLOAT || (D.jdepth && z->image != D.jdepth))
        return;
    if (b->size == CAM_BLOCK && b->addr) D.cam_addr = b->addr, D.cam_size = CAM_BLOCK, D.cam_vp = 0x30;
    else if (ex->ubo[0][0].size == OCAM_BLOCK && ex->ubo[0][0].addr && ex->color[0].image &&
             scene_color(ex->color[0].format)) {   // OoT: the scene context most light-target draws use this frame
        uint64_t a = ex->ubo[0][0].addr;
        int i = 0, best = 0;
        // the count is one for the frame, whichever thread records the draw (vk_exec.c par_try); evaluate reads it
        // after the chunks are in
        static char views_lock;
        while (__atomic_test_and_set(&views_lock, __ATOMIC_ACQUIRE)) _mm_pause();
        while (i < D.nviews && D.views[i].addr != a) i++;
        if (i == D.nviews && D.nviews < 8) D.views[D.nviews].addr = a, D.views[D.nviews++].n = 0;
        if (i < D.nviews) D.views[i].n++;
        for (int k = 1; k < D.nviews; k++)
            if (D.views[k].n > D.views[best].n) best = k;
        D.cam_addr = D.views[best].addr, D.cam_size = OCAM_BLOCK, D.cam_vp = 0;
        __atomic_clear(&views_lock, __ATOMIC_RELEASE);
    }
}

// The jitter moves on right after DLAA ran, not at the present: the replay can record the next frame's scene before
// the present of this one is handled, and a step taken there landed in the middle of a frame (worse after an off/on
// switch, which shifted that order). Jitter needs a frame DLSS ran on; a frame without the DLAA point stops it.
// The sequence is as long as NVIDIA's DLSS guide asks for the upscaling ratio, 8 x (output / scene)^2 phases (18 in
// Quality, 24 in Balanced, 32 in Performance, 72 in Ultra Performance), and 16 at least, the length DLAA has used from the start.
// REKARINA_DLAA_PJITTER=1: OoT's frame gets its sub-pixel offsets through the projection in its scene context block
// (rows 7-10 of the 0x3500-byte block at c3), in this submission's uniform copy, so every pass that takes the camera from
// the block sees the same offset: the depth pre-pass, the lit passes that test EQUAL against it and the material passes
// that shade from the visibility data. A viewport offset moved only what the viewport rasterises: the texture detail the
// material passes shade stayed where it was, DLSS was told it had moved, and the standing picture went soft. Only blocks
// drawn into a depth target of the scene's size are touched, so the shadow cascades keep their own camera. The row
// form Pn += d * P3 shifts clip space by d NDC units whatever the projection's convention.
void vk_dlaa_pjitter(VkExec *ex, int stage) {
    sj_read();
    int on = SJ.mode == 1, ys = SJ.ys;
    if (!on || !dl_active() || fsr1() || D.ended || D.hold || !D.pj_w) return;
    const VkExecTarget *z = &ex->depth;
    const p_bind_buf *b = &ex->ubo[stage][0];
    if (b->size != OCAM_BLOCK || !b->addr || !z->image || z->format != VK_FORMAT_D32_SFLOAT || z->width != D.pj_w || z->height != D.pj_h)
        return;
    const float *cr = (const float *)vk_usnap_bytes(b->addr, OCAM_BYTES);
    if (!cr) return;
    uint32_t i = 0;
    while (i < D.pj_n && D.pj[i].addr != b->addr) i++;
    if (i < D.pj_n && !memcmp(cr + 28, D.pj[i].rows, sizeof D.pj[i].rows)) return;   // this copy has it already
    if (i == D.pj_n) {
        if (D.pj_n == 8) return;
        D.pj[D.pj_n++].addr = b->addr;
    }
    float dx = 2.0f * D.jx / (float)z->width, dy = (float)ys * 2.0f * D.jy / (float)z->height, r[8];
    for (int j = 0; j < 4; j++) r[j] = cr[28 + j] + dx * cr[40 + j], r[4 + j] = cr[32 + j] + dy * cr[40 + j];
    if (!vk_usnap_poke(b->addr + 28 * 4, r, sizeof r)) return;
    memcpy(D.pj[i].rows, r, sizeof r);
    D.pj[i].dx = dx, D.pj[i].dy = dy;
    D.ux = D.jx, D.uy = D.jy, D.jit_used = 1;
}

// The block without this frame's projection jitter: the camera for the motion vectors and frame generation.
static const float *pj_clean(uint64_t addr, const float *cr, float *out) {
    if (SJ.mode == 2) {   // the scene context's rows 3-6 and 7-10 as the game wrote them (vk_dlaa_scene_jitter)
        const CjSlot *vp = cj_slot(addr + 12 * 4, 0), *p = cj_slot(addr + 28 * 4, 0);
        int jv = vp && vp->have && vp->stamp == SJ.stamp, jp = p && p->have && p->stamp == SJ.stamp;
        if (!jv && !jp) return cr;
        memcpy(out, cr, OCAM_BYTES);
        if (jv) memcpy(out + 12, vp->clean, 64);
        if (jp) memcpy(out + 28, p->clean, 64);
        return out;
    }
    for (uint32_t i = 0; i < D.pj_n; i++)
        if (D.pj[i].addr == addr) {
            memcpy(out, cr, OCAM_BYTES);
            for (int j = 0; j < 4; j++) out[28 + j] -= D.pj[i].dx * cr[40 + j], out[32 + j] -= D.pj[i].dy * cr[40 + j];
            return out;
        }
    return cr;
}

static void next_jitter(uint32_t w, uint32_t ow) {
    static int nj = -1;
    if (nj < 0) nj = !rt_knob("DLAA_JITTER", "1");   // REKARINA_DLAA_JITTER=0: no jitter (test)
    double r = w ? (double)ow / w : 1.0;
    uint32_t phases = (uint32_t)ceil(8.0 * r * r - 1e-6);
    if (phases < 16) phases = 16;
    if (phases > 72) phases = 72;
    uint32_t i = D.jframe++ % phases + 1;
    D.jx = halton(i, 2) - 0.5f, D.jy = halton(i, 3) - 0.5f;
    // Jitter only where the camera is known (vk_dlaa_draw), and not on OoT's frame: with it the picture went white
    // within seconds (no matter the motion vectors; without it the same frames look right), so DLSS there keeps its
    // history along the camera's motion but samples the same spot of each pixel.
    D.jit_ok = !D.hold && !nj && D.cam_size == CAM_BLOCK && !fsr1();   // FSR 1 keeps no history to fill
}

// DEBUG-FEATFLAGS: REKARINA_DLAA_FEAT_OR=<bits> adds NGX feature flags (4: the motion vectors include the jitter)
static int dbg_feat_flags(void) {
    static int f = -1;
    if (f < 0) { const char *v = cfg_get("REKARINA_DLAA_FEAT_OR"); f = v ? atoi(v) : 0; }
    return f;
}

// The DLSS model (REKARINA_DLSS_PRESET, live): default takes NVIDIA's model per mode (evaluate: K for DLAA, Quality and
// Balanced, M for Performance, L for Ultra Performance), 0 here. A letter a..m takes that model in every mode: k pins
// K, j is the other transformer model, which NVIDIA describes as slightly less ghosting at the cost of extra flicker, e
// the older CNN model, cheaper on slower RTX cards. The value is an NVSDK_NGX_DLSS_Hint_Render_Preset (1 A ... 13 M),
// read when a feature is created; a change recreates the features (preset_check).
static int preset_value(void) {
    const char *v = cfg_get("REKARINA_DLSS_PRESET");
    int c = v && v[0] && !v[1] ? v[0] | 0x20 : 0;
    return c >= 'a' && c <= 'm' ? c - 'a' + 1 : 0;
}

// How strongly DLSS favours the current frame on characters and where they just were (REKARINA_DLSS_CHAR_MASK, percent,
// live; 0 off). Where a character's vectors are the camera's only (dlaa_objmv = 0, or a draw the per-object pass
// skips), one that moves on its own drags a faint copy of itself through DLSS's history; the bias mask makes DLSS take
// less of the history there, at the cost of some of its anti-aliasing on those pixels. OoT's frame has no class
// buffer to find characters by: there the mask covers the pixels whose depth the camera's motion does not explain
// (dlaa_mv.comp, the depth check).
static float char_bias(void) {
    const char *v = cfg_get("REKARINA_DLSS_CHAR_MASK");
    long n = v && *v ? strtol(v, NULL, 10) : 65;
    return n <= 0 ? 0.0f : n >= 100 ? 1.0f : (float)n / 100.0f;
}

// The quality setting DLSS is created with, from the scene's share of the output width.
static int perf_quality(uint32_t w, uint32_t ow) {
    if (w >= ow) return NGX_PERFQ_DLAA;
    double k = (double)w / ow;
    return k >= 0.66 ? 2 : k >= 0.57 ? 1 : k >= 0.49 ? 0 : 3;
}

// The HUD-less picture's copy of src (w x h, a colour image in GENERAL), and the log of the copies, below.
static void hudless(VkCommandBuffer cb, VkImage src, uint32_t w, uint32_t h);
static void hudless_log(void);

// Creates the DLSS feature of a size; 0 when NGX refuses. The parameter object is the frame's (evaluate).
static int feature_make(VkCommandBuffer cb, NgxParam *p, struct Size *e, uint32_t w, uint32_t h, uint32_t ow, uint32_t oh,
                        VkFormat cf, VkFormat zf) {
    p_setu(p, "CreationNodeMask", 1);
    p_setu(p, "VisibilityNodeMask", 1);
    p_setu(p, "Width", w);
    p_setu(p, "Height", h);
    p_setu(p, "OutWidth", ow);
    p_setu(p, "OutHeight", oh);
    p_seti(p, "PerfQualityValue", perf_quality(w, ow));
    // IsHDR | MVLowRes | AutoExposure: linear scene light, motion vectors at the render size, no exposure texture
    p_seti(p, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 1) | (1 << 6) | dbg_feat_flags());
    p_seti(p, "DLSS.Enable.Output.Subrects", 0);
    // The model per mode (NVSDK_NGX_DLSS_Hint_Render_Preset: 1 A ... 11 K, 12 L, 13 M), as NVIDIA recommends for
    // DLSS 4.5 (310.x): K (transformer) for DLAA, Quality and Balanced, M for Performance, L for Ultra Performance.
    // M and L cost more on cards without FP8 (RTX 20/30). dlss_preset (D.preset, preset_check) takes one model for
    // every mode instead.
    int pk = D.preset ? D.preset : 11, pm = D.preset ? D.preset : 13, pl = D.preset ? D.preset : 12;
    p_setu(p, "DLSS.Hint.Render.Preset.DLAA", (unsigned)pk);
    p_setu(p, "DLSS.Hint.Render.Preset.UltraQuality", (unsigned)pk);
    p_setu(p, "DLSS.Hint.Render.Preset.Quality", (unsigned)pk);
    p_setu(p, "DLSS.Hint.Render.Preset.Balanced", (unsigned)pk);
    p_setu(p, "DLSS.Hint.Render.Preset.Performance", (unsigned)pm);
    p_setu(p, "DLSS.Hint.Render.Preset.UltraPerformance", (unsigned)pl);
    NgxResult r = N.create(cb, NGX_FEATURE_SUPERSAMPLING, p, &e->feat);
    if (!NGX_OK(r) || !e->feat) return 0;
    D.reset = 1;
    int q = perf_quality(w, ow), pr = q == 0 ? pm : q == 3 ? pl : pk;
    rt_log("dlaa: DLSS feature created at %ux%u -> %ux%u, quality value %d, preset %c (scene format %d, depth format "
           "%d)", w, h, ow, oh, q, 'A' + pr - 1, (int)cf, (int)zf);
    return 1;
}

static void evaluate(VkExec *ex, const VkExecTarget *dst) {
    const VkExecTarget *t = &D.color, *z = &D.depth;
    if (!dst) dst = t;
    uint32_t w = t->width, h = t->height, ow = dst->width, oh = dst->height;
    // the scene's draws may still be recorded by the chunk threads (vk_exec.c par_try): the camera they count
    // (vk_dlaa_draw) is read from here on
    vk_exec_par_join();
    VkCommandBuffer cb = ex->cb;
    vk_exec_barrier(ex);   // what drew the scene is done (no pass is open here)
    if (D.preset_dirty) {   // another model: features are created with it, so every size gets a new one
        for (int i = 0; i < 3; i++)
            if (D.sizes[i].out) free_size(&D.sizes[i]);
        D.last = NULL, D.preset_dirty = 0;
    }
    struct Size *e = size_for(cb, w, h, ow, oh);
    if (!e) return dl_fail("work image creation", 0);
    if (e != D.last) {   // another size's history is from another moment
        D.reset = 1, D.why[0]++, e->chars_ok = 0;
        rt_log("dlaa: the scene is %ux%u now (output %ux%u, %llu frames so far)", w, h, ow, oh, (unsigned long long)D.evals);
    }
    int spatial = fsr1();
    if (spatial && dst == t) return;   // FSR 1 at the picture's own size: nothing to scale, the scene stays as drawn
    if (!fsr3() && !spatial && !D.params && !NGX_OK(N.alloc_params(&D.params))) return dl_fail("parameter allocation", 0);
    NgxParam *p = D.params;
    VkImageView zv = vk_exec_target_view(z->img, z->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, z->level,
                                         z->base_layer, 1, 0);
    float jx = D.jit_used ? D.ux : 0.0f, jy = D.jit_used ? D.uy : 0.0f;
    D.pj_w = w, D.pj_h = h;
    static int no_mv = -1;
    if (no_mv < 0) no_mv = !rt_knob("DLAA_MV", "1");   // REKARINA_DLAA_MV=0: zero motion (test)
    int masked = 0;
    // FSR 1 reads no motion; frame generation still does (vk_dlaa_fg_inputs)
    int need_mv = !spatial || vk_fg_wanted() || vk_dlssg_wanted();
    if (need_mv && (no_mv || !mv_pass(ex, e, zv, jx, jy, char_bias(), &masked))) {
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, e->mv, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        full_barrier(cb);
        if (!no_mv) D.reset = 1, D.why[1]++;   // no camera: the history cannot be moved along
    }
    VkImageView cv = vk_exec_target_view(t->img, t->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, t->level,
                                         t->base_layer, 1, 0);
    struct Snap *mk = D.mv_samp && !spatial ? mask_pass(cb, cv, w, h) : NULL;
    int timed = T.on > 0 && T.used[T.slot];   // mv_pass began this frame's slot
    if (timed) times_mark(cb, T_DL0);
    uint64_t c0 = timed ? kern_now_ns() : 0;
    if (spatial) {   // FSR 1 (vk_fsr.c vk_fsr_scene): through the recorder like the replay's own commands
        if (!vk_fsr_scene(cb, cv, w, h, e->out_view, ow, oh)) return dl_fail("FSR 1", 0);
        goto evaluated;
    }
    rec_drain();   // NGX records into the command buffer itself: the recorder thread must have made every call so far
    if (timed) T.cpu_drain += kern_now_ns() - c0;
    if (fsr3()) {   // FSR 3.1 (vk_ffx.cpp) in DLSS's place: the same images, then the same blit below
        if (t->level || t->base_layer || z->level || z->base_layer) return dl_fail("FSR 3.1 on a target that is not level 0, layer 0", 0);
        if (D.last_color != t->image) D.reset = 1, D.why[2]++, D.last_color = t->image;
        uint64_t now = plat_now_ns();
        double dt = D.last_eval_ns ? (now - D.last_eval_ns) / 1e6 : 0;
        D.last_eval_ns = now;
        VkFfxImage fc = {t->image, t->format, w, h, 0}, fz = {z->image, z->format, w, h, 0},
                   fm = {e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, 1}, fo = {e->out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, 1};
        if (!vk_ffx_upscale(cb, &fc, &fz, &fm, &fo, jx, jy, D.reset, dt > 0 && dt < 100 ? (float)dt : 16.67f, 0))
            return dl_fail("FSR 3.1", 0);
        static int told;
        if (!told++) rt_log("dlaa: FSR 3.1 at %ux%u -> %ux%u (scene format %d, depth format %d)", w, h, ow, oh,
                            (int)t->format, (int)z->format);
        goto evaluated;
    }
    if (!e->feat && !feature_make(cb, p, e, w, h, ow, oh, t->format, z->format)) return dl_fail("DLSS feature creation", 0);
    if (!D.early_full && w < ow && !fsr3() && !spatial) {
        // The game's pause screens draw the scene at the picture's full size (2560x1440 under a 1707x960 scene): that
        // feature is made now, in the scene's first frame behind the loading screen, not when the inventory first opens.
        D.early_full = 1;
        struct Size *full = size_for(cb, ow, oh, ow, oh);
        if (full && !full->feat) feature_make(cb, p, full, ow, oh, ow, oh, t->format, z->format);
    }
    if (D.last_color != t->image) D.reset = 1, D.why[2]++, D.last_color = t->image;
    NgxResourceVK rc = res_image(cv, t->image, t->format, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK ro = res_image(e->out_view, e->out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, VK_IMAGE_ASPECT_COLOR_BIT, 1);
    NgxResourceVK rz = res_image(zv, z->image, z->format, w, h, VK_IMAGE_ASPECT_DEPTH_BIT, 0);
    NgxResourceVK rm = res_image(e->mv_view, e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    p_setp(p, "Color", &rc);
    p_setp(p, "Output", &ro);
    p_setp(p, "Depth", &rz);
    p_setp(p, "MotionVectors", &rm);
    {   // DEBUG-JSIGN: REKARINA_DLAA_JSIGN bit 0 flips the x offset given to DLSS, bit 1 the y offset, bit 2 swaps nothing
        static int js = -1;
        if (js < 0) { const char *v = cfg_get("REKARINA_DLAA_JSIGN"); js = v ? atoi(v) : 0; }
        p_setf(p, "Jitter.Offset.X", js & 1 ? -jx : jx);
        p_setf(p, "Jitter.Offset.Y", js & 2 ? -jy : jy);
    }
    p_setf(p, "Sharpness", 0.0f);
    p_seti(p, "Reset", D.reset);
    // One bias mask: the reactive one (REKARINA_DLSS_REACTIVE, a test) where it ran, else the characters' (mv_pass), else
    // none. The parameter object is reused, so it is cleared explicitly.
    NgxResourceVK rk = mk ? res_image(mk->mask_view, mk->mask, VK_FORMAT_R8_UNORM, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0)
                          : res_image(e->mask_view, e->mask, VK_FORMAT_R8_UNORM, w, h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    p_setp(p, "DLSS.Input.Bias.Current.Color.Mask", mk || masked ? (void *)&rk : NULL);
    p_setu(p, "DLSS.Input.Bias.Current.Color.Subrect.Base.X", 0);
    p_setu(p, "DLSS.Input.Bias.Current.Color.Subrect.Base.Y", 0);
    p_setf(p, "MV.Scale.X", 1.0f);
    p_setf(p, "MV.Scale.Y", 1.0f);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Width", w);
    p_setu(p, "DLSS.Render.Subrect.Dimensions.Height", h);
    p_setf(p, "DLSS.Pre.Exposure", 1.0f);
    p_setf(p, "DLSS.Exposure.Scale", 1.0f);
    // The time since the previous evaluation, which DLSS weighs its history by; 60 fps before the first and after a
    // gap (a pause, a load), where no history carries over anyway.
    uint64_t now = plat_now_ns();
    double dt = D.last_eval_ns ? (now - D.last_eval_ns) / 1e6 : 0;
    D.last_eval_ns = now;
    p_setf(p, "FrameTimeDeltaInMsec", dt > 0 && dt < 100 ? (float)dt : 16.67f);
    c0 = timed ? kern_now_ns() : 0;
    NgxResult r = N.evaluate(cb, e->feat, p, NULL);
    if (timed) T.cpu_ngx += kern_now_ns() - c0;
    if (!NGX_OK(r)) return dl_fail("DLSS evaluation", r);
evaluated:
    if (timed) times_mark(cb, T_DL1);   // through the recorder, after NGX's own commands
    D.fg_reset |= D.reset;
    D.fg_menu = D.oot_pass;
    D.reset = 0;
    D.last = e, e->used = D.evals + 1;
    full_barrier(cb);
    {   // DEBUG-RAW: REKARINA_DLAA_RAW=1 shows the light target itself, scaled bilinearly, in place of DLSS's picture (what
        // the jitter moves and what it leaves); REKARINA_DLAA_PJLOG=<frame>:<frames> logs each frame's offset
        static int raw = -1;
        static uint64_t lf, ln;
        if (raw < 0) {
            raw = rt_knob("DLAA_RAW", "0");
            const char *l = cfg_get("REKARINA_DLAA_PJLOG");
            if (l && sscanf(l, "%llu:%llu", (unsigned long long *)&lf, (unsigned long long *)&ln) != 2) ln = 0;
        }
        uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
        if (ln && f >= lf && f < lf + ln)
            rt_log("PJLOG frame %llu jitter %.5f %.5f used %d scene %ux%u out %ux%u applied %llu restored %llu searched %llu blocks %d contexts %d; "
                   "per frame: scan %.1f us, apply %.1f us, %.1f slots; DLSS ran at the scaling dispatch %llu times, at a pass %llu",
                   (unsigned long long)f, jx, jy, D.jit_used, w, h, ow, oh, (unsigned long long)SJ.applied,
                   (unsigned long long)SJ.restored, (unsigned long long)SJ.searched, SJ.nbind, SJ.nctx,
                   SJ.timed ? SJ.ns_scan / 1e3 / (double)SJ.timed : 0.0, SJ.timed ? SJ.ns_apply / 1e3 / (double)SJ.timed : 0.0,
                   SJ.timed ? (double)SJ.applied / (double)SJ.timed : 0.0, (unsigned long long)D.at_dispatch, (unsigned long long)D.at_pass);
        if (raw) {
            VkImageBlit rb = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, t->level, t->base_layer, 1},
                              .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .dstOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}}};
            vkCmdBlitImage(cb, t->image, VK_IMAGE_LAYOUT_GENERAL, e->out, VK_IMAGE_LAYOUT_GENERAL, 1, &rb, VK_FILTER_LINEAR);
            full_barrier(cb);
        }
    }
    vk_mvcheck_output(cb, e->out, ow, oh);   // REKARINA_MV_CHECK (test)
    // the result into the scene target (DLAA: the bloom, the post passes and the HUD read it and draw over it) or into
    // the scaling pass's target (the HUD draws over it)
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .srcOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst->level, dst->base_layer, 1},
                     .dstOffsets = {{0, 0, 0}, {(int32_t)ow, (int32_t)oh, 1}}};
    // REKARINA_DLAA_MVDEBUG=1 (test): the motion vectors in place of the picture, x in red and y in green, render pixels
    // as scene light (the post passes still run over them)
    static int mvdebug = -1;
    if (mvdebug < 0) mvdebug = rt_knob("DLAA_MVDEBUG", "0");
    static int maskdebug = -1;
    if (maskdebug < 0) maskdebug = rt_knob("DLAA_MASKDEBUG", "0");
    // (REKARINA_DLAA_MASKDEBUG=1 shows whichever bias mask DLSS got: the reactive one, or the characters')
    VkImage shown = mvdebug ? e->mv : maskdebug && mk ? mk->mask : maskdebug && masked ? e->mask : e->out;
    if (shown != e->out) b.srcOffsets[1] = (VkOffset3D){(int32_t)w, (int32_t)h, 1};
    vkCmdBlitImage(cb, shown, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    full_barrier(cb);
    if (dst != t) vk_dlaa_swap_img = t->img, vk_dlaa_swap_view = e->out_view;   // the scaling draw reads DLSS's picture
    if (vk_dlaa_hudless_wanted) {   // frame generation keeps the HUD out of its generated frames
        // At the scaling dispatch the copy waits for the HUD's first pass (hudless_at_pass): the game's anti-aliasing
        // and its scaler still run on the picture in DLAA, the window copy encodes it. At an output pass the HUD is
        // drawn into the same pass, so the copy is DLSS's output now.
        static int at_dlss = -1;
        if (at_dlss < 0) at_dlss = rt_knob("FG_HUDLESS_AT_DLSS", "0");   // REKARINA_FG_HUDLESS_AT_DLSS=1: the old copy point (test)
        // The present takes a HUD-less picture of the game picture's size only (gfx_present.c hudless_record, which
        // says that size here). Where the upscaler's output is smaller (its scene at the render scale with the game's
        // own scaler after it: a Radeon with FSR 3.1 at 67 %, 1707x960 under a 2560x1440 picture), a copy of it was
        // refused at every present and frame generation drew the HUD into its frames. Then the copy waits for the
        // game's picture of that size, as after the scaling dispatch.
        uint32_t ww = __atomic_load_n(&vk_dlaa_hl_want_w, __ATOMIC_RELAXED), wh = __atomic_load_n(&vk_dlaa_hl_want_h, __ATOMIC_RELAXED);
        int smaller = ww && wh && ow < ww && oh < wh;
        if ((D.hl_later || smaller) && !at_dlss) {
            D.hl_wait = 1, D.hl_ow = smaller ? ww : ow, D.hl_oh = smaller ? wh : oh;
            D.hl_pic = dst != t && !smaller ? dst->img : NULL, D.hl_pic_image = dst != t && !smaller ? dst->image : VK_NULL_HANDLE;
            D.hl_pic_addr = D.hl_pic ? D.hl_pic->addr : 0;
            D.hl_eval_w = ow, D.hl_eval_h = oh;
        } else {
            hudless(cb, e->out, ow, oh);
            D.hl_early++, D.hl_ow = ow, D.hl_oh = oh;
            hudless_log();
        }
    }
    ex->recorded += 4;
    vk_exec_draw_new_cb();   // NGX bound pipelines and descriptor sets of its own: the next draw binds everything again
    D.jdepth = z->image;
    // for frame generation at this frame's present (vk_dlaa_fg_inputs)
    D.fg_depth = (VkFfxImage){z->image, z->format, w, h, 0};
    D.fg_mv = (VkFfxImage){e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, 1};
    D.fg_depth_view = zv, D.fg_mv_view = e->mv_view;
    D.fg_jx = jx, D.fg_jy = jy;
    __atomic_add_fetch(&D.fg_fresh, 1, __ATOMIC_ACQ_REL);
    next_jitter(w, ow);
    if (++D.evals == 1 || D.evals == 300 || D.evals % 3600 == 0)   // 300: one early line with the frames counted
        rt_log("dlaa: %llu frames anti-aliased (scene %ux%u, output %ux%u; %llu frames without the DLAA point, %llu with camera "
               "motion, %llu with the characters' mask, %llu without a camera, %llu jitter holds; resets: %llu size, %llu "
               "camera, %llu target; reactive mask %llu, without its copy %llu)",
               (unsigned long long)D.evals, w, h, ow, oh, (unsigned long long)D.frames_missed,
               (unsigned long long)D.mv_frames, (unsigned long long)D.masked, (unsigned long long)D.mv_none,
               (unsigned long long)D.holds, (unsigned long long)D.why[0], (unsigned long long)D.why[1],
               (unsigned long long)D.why[2], (unsigned long long)R.made, (unsigned long long)R.missed);
}

// The HUD-less picture (vk_dlaa_fg_hudless): the game's picture before its HUD (hudless_at_pass; DLSS's output where
// the HUD follows in the same pass), through the encode the game's last pass gives its picture (linear to sRGB), as
// RGBA8 UNORM bytes like the picture the present reads. With HDR (REKARINA_HDR = 1) the game's picture stays float and
// linear up to the present, which encodes it to PQ (vk_hdr_encode): the copy is kept as RGBA16F for the same encode.
// The game's own HDR (native) encodes inside the game, which this cannot follow: no HUD-less picture there.
int vk_dlaa_hudless_wanted;
uint32_t vk_dlaa_hl_want_w, vk_dlaa_hl_want_h;   // the game picture's size the present takes the copy at (gfx_present.c)
static void hudless(VkCommandBuffer cb, VkImage src, uint32_t w, uint32_t h) {
    const VkCtx *c = vk_ctx();
    int hdr = vk_hdr_wanted() && !vk_hdr_native();
    if (vk_hdr_native()) return;
    VkFormat fmt = hdr ? VK_FORMAT_R16G16B16A16_SFLOAT : VK_FORMAT_R8G8B8A8_UNORM;
    if (D.hl && (D.hl_w != w || D.hl_h != h || D.hl_fmt != fmt)) {
        vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();
        vkDestroyImageView(c->device, D.hl_view, NULL);
        vmaDestroyImage(c->vma, D.hl, D.hl_mem);
        if (D.hl_srgb) vmaDestroyImage(c->vma, D.hl_srgb, D.hl_srgb_mem);
        D.hl = D.hl_srgb = VK_NULL_HANDLE;
    }
    if (!D.hl) {
        VkImageView v2 = VK_NULL_HANDLE;
        VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if ((!hdr && !image2d(w, h, VK_FORMAT_R8G8B8A8_SRGB, u, &D.hl_srgb, &D.hl_srgb_mem, &v2)) ||
            !image2d(w, h, fmt, u | VK_IMAGE_USAGE_STORAGE_BIT, &D.hl, &D.hl_mem, &D.hl_view)) {
            rt_log("dlaa: the HUD-less picture's images could not be made: frame generation sees the HUD");
            vk_dlaa_hudless_wanted = 0;
            return;
        }
        if (v2) vkDestroyImageView(c->device, v2, NULL);
        D.hl_w = w, D.hl_h = h, D.hl_fmt = fmt;
        VkImageMemoryBarrier2 ib[2];
        VkImage im[2] = {D.hl, D.hl_srgb};
        int nim = D.hl_srgb ? 2 : 1;
        for (int i = 0; i < nim; i++)
            ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                                            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = im[i],
                                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = (uint32_t)nim,
                               .pImageMemoryBarriers = ib};
        vkCmdPipelineBarrier2(cb, &di);
    }
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
    vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, hdr ? D.hl : D.hl_srgb, VK_IMAGE_LAYOUT_GENERAL, 1, &b,
                   VK_FILTER_NEAREST);
    full_barrier(cb);
    if (hdr) {
        __atomic_add_fetch(&D.hl_fresh, 1, __ATOMIC_ACQ_REL);
        return;
    }
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {w, h, 1}};
    vkCmdCopyImage(cb, D.hl_srgb, VK_IMAGE_LAYOUT_GENERAL, D.hl, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    full_barrier(cb);
    __atomic_add_fetch(&D.hl_fresh, 1, __ATOMIC_ACQ_REL);
}

static int scene_color(VkFormat f) {
    return f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || f == VK_FORMAT_R16G16B16A16_SFLOAT;
}

// Two frame shapes. A deferred frame (the G-buffer, several colour targets at the scene size) arms on the light target
// drawn after it and ends the scene at the first pass a quarter as wide (the bloom), as described above. OoT's
// frame has no G-buffer: its light target (B10G11R11 at the scene size, with the D32F scene depth) is drawn into from the
// first opaque pass on, half- and quarter-size effect passes come and go in between, and the scene ends at the pass
// that tonemaps the light target into the 8-bit output target. So without a G-buffer the frame arms on the first
// scene-size light pass and ends at that output pass: at the output size and without depth when DLSS scales up
// (DLSS writes the output and the tonemap samples it through vk_dlaa_swap_img), an sRGB target of the scene size in
// DLAA (DLSS's picture goes back into the light target, which the tonemap then reads).
static int srgb8(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB; }

// The output target DLAA runs at. With the game's own HDR (vk_hdr.c vk_hdr_native) the same pass, at the same point of
// the frame, tonemaps into its PQ picture (vk_hdr.c vk_hdr_native_picture) instead of the 8-bit sRGB one; matching sRGB
// alone left DLAA off for the whole run there (no frame anti-aliased) and with it the frame generation that takes
// DLAA's depth and motion.
static int output_target(VkFormat f) { return srgb8(f) || vk_hdr_native_picture(f); }

// DEBUG-PATHLOG: REKARINA_DLAA_PATHLOG=<frame>:<frames>[,<frame>:<frames>]: the passes of those frames from the scene's
// arming on (targets, and where DLSS ran), and what the draws of passes without depth sample (vk_exec_draw.c tex_info)
int vk_dlaa_pathlog(void) {
    static int state = -1;
    static uint64_t lo[4], n[4];
    static int nw;
    if (state < 0) {
        const char *e = cfg_get("REKARINA_DLAA_PATHLOG");
        state = 0;
        for (const char *p = e; p && *p && nw < 4;) {
            char *end;
            lo[nw] = strtoull(p, &end, 10), n[nw] = *end == ':' ? strtoull(end + 1, &end, 10) : 1;
            nw++, state = 1;
            p = *end == ',' ? end + 1 : "";
        }
    }
    if (!state) return 0;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    for (int i = 0; i < nw; i++)
        if (f >= lo[i] && f < lo[i] + n[i]) return 1;
    return 0;
}

// Frame generation's picture without the HUD is the game's finished picture right before its HUD: frame generation
// tells the HUD apart by what differs between it and the presented frame, and keeps that out of the frames it makes.
// The copy at DLSS's evaluation was taken before passes that still change the picture (OoT in DLAA: the game's own
// anti-aliasing, three dispatches, and its scaler's dispatch run after DLSS, measured in a frame dump), so the
// presented frame differed from it over the whole scene and generation took parts of the scene for interface. So the
// evaluation at the scaling dispatch leaves the copy for later (hl_wait): every dispatch after it that writes a colour
// image of the output's size names the picture (the last one is the one the HUD is drawn into), and the copy is taken
// at the first render pass that draws into that picture (the HUD's) or, in a frame without HUD, into the window texture
// the picture is copied into. A frame that reaches neither has none: frame generation then goes without one for it.
static void hudless_track(VkExec *ex, const GfxShader *cs) {
    const GfxShaderRes *r;
    int n = gfx_shader_resources(cs, GFX_RES_IMG, &r);
    vk_texture_lock();
    for (int i = 0; i < n; i++) {
        if (r[i].slot < 0 || r[i].slot >= 32) continue;
        uint64_t h = ex->img[5][r[i].slot];   // the compute stage's images (NVN_STAGE_CS)
        const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) : NULL;
        // the picture is float (B10G11R11 or RGBA16F, as the scene); the game's anti-aliasing also writes its blend
        // weights into an RGBA8 image of the output's size (black with coloured edges), which taken for the picture
        // gave frame generation green and yellow slabs and black areas with dots (owner, FSR 3 FG, 2026-11-20)
        if (img && (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && img->width == D.hl_ow && img->height == D.hl_oh &&
            img->image && scene_color(img->format))
            D.hl_pic = img, D.hl_pic_image = img->image, D.hl_pic_addr = img->addr;
    }
    vk_texture_unlock();
}

// The HUD-less copies so far, in the log at the first and every 1800th.
static void hudless_log(void) {
    uint64_t n = D.hl_taken + D.hl_window + D.hl_early;
    if (n != 1 && n % 1800) return;
    rt_log("dlaa: frame generation's HUD-less picture %ux%u: %llu taken before the HUD's pass, %llu at the window copy, "
           "%llu at DLSS, %llu frames without one; presents that found a later frame's copy already recorded %llu, "
           "its depth and motion %llu", D.hl_ow, D.hl_oh, (unsigned long long)D.hl_taken,
           (unsigned long long)D.hl_window, (unsigned long long)D.hl_early, (unsigned long long)D.hl_missed,
           (unsigned long long)D.hl_ahead, (unsigned long long)D.fg_ahead);
}

static void hudless_at_pass(VkExec *ex) {
    const VkExecTarget *c = &ex->color[0];
    if (ex->pass_ncolor < 1 || !c->image) return;
    int pic = D.hl_pic && c->img && (c->img == D.hl_pic || (D.hl_pic_addr && c->img->addr == D.hl_pic_addr)) &&
              c->width == D.hl_ow && c->height == D.hl_oh;
    int window = !pic && ex->pass_ncolor == 1 && !ex->depth.image && output_target(c->format) && c->width == D.hl_ow &&
                 c->height == D.hl_oh;
    if (!pic && !window) return;
    D.hl_wait = 0;
    // without the picture found, the upscaler's own output, only where it has the size the copy is taken at
    VkImage src = pic ? c->image : D.hl_pic ? D.hl_pic_image
                : D.last && D.hl_eval_w == D.hl_ow && D.hl_eval_h == D.hl_oh ? D.last->out : VK_NULL_HANDLE;
    if (!src) return;
    vk_exec_par_join();
    vk_exec_barrier(ex);   // the dispatches that wrote the picture are done (no pass is open here)
    VkCommandBuffer cb = ex->cb;
    full_barrier(cb);
    hudless(cb, src, D.hl_ow, D.hl_oh);
    ex->recorded += 2;
    if (pic) D.hl_taken++;
    else D.hl_window++;
    hudless_log();
}

static void vk_dlaa_pass_(VkExec *ex);
void vk_dlaa_pass(VkExec *ex) {
    int armed0 = D.armed, done0 = D.done, ended0 = D.ended;
    if (D.hl_wait) hudless_at_pass(ex);
    vk_dlaa_pass_(ex);
    if (vk_dlaa_pathlog()) {
        const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
        rt_log("PATHLOG f %llu pass %u ncolor %d c0 %llx %ux%u fmt %d depth %llx %ux%u fmt %d | armed %d->%d ended %d->%d done %d->%d up %d light %llx",
               (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), (unsigned)ex->pass_serial, ex->pass_ncolor,
               c->img ? (unsigned long long)c->img->addr : 0ull, c->width, c->height, c->image ? (int)c->format : 0,
               z->img ? (unsigned long long)z->img->addr : 0ull, z->width, z->height, z->image ? (int)z->format : 0, armed0, D.armed,
               ended0, D.ended, done0, D.done, D.up, D.color.img ? (unsigned long long)D.color.img->addr : 0ull);
    }
}
static int deferred;   // a scene-size G-buffer was seen: the deferred shape

// OoT scales its picture in compute: after the scene's last pass three dispatches read the light target, the third
// writing the output-sized picture as a storage image; the HUD is then drawn into that picture and it is copied to the
// window. The pass rule above (the first pass larger than the scene runs DLSS) only met the HUD's pass: in a frame with
// no HUD at all (a dialogue between two lines, a cut-scene) no such pass exists, DLSS ran at the window copy, which
// drew the game's own scaled picture over it, and the picture changed between DLSS's and the game's every time the
// interface came or went (the sharpness jump in dialogues). So DLSS runs at the scaling dispatch itself and takes its
// place: the dispatch is not run, DLSS's picture goes into its storage image. The dispatch is known by a storage image
// larger than the armed light target, or (a scene as large as the output, DLAA) the picture the window copy read last
// frame. 1: the dispatch is replaced.
int vk_dlaa_dispatch(VkExec *ex, const GfxShader *cs) {
    static int on = -1;
    if (on < 0) on = rt_knob("DLAA_AT_DISPATCH", "1");
    if (D.hl_wait && cs) hudless_track(ex, cs);   // after the evaluation: the picture the HUD-less copy is taken of
    if (!on || !dl_active() || D.done || !D.armed || deferred || !cs) return 0;
    const GfxShaderRes *r;
    if (!res_dlss_upscales()) {
        // DLAA, the scene at the output's size: the game's post chain (tone map, its scaler's passes, the HUD) reads the
        // light target from its first compute dispatch on, so DLSS runs in place right before that one and the chain
        // goes on with the anti-aliased picture. At the output pass, where it ran before, the chain had already read
        // the aliased scene and DLSS's picture never reached the screen.
        int nt = gfx_shader_resources(cs, GFX_RES_TEX, &r), reads = 0;
        vk_texture_lock();
        for (int i = 0; i < nt && !reads; i++) {
            if (r[i].slot < 0 || r[i].slot >= 128) continue;
            uint64_t h = ex->tex[5][r[i].slot];
            const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) : NULL;
            reads = img && img == D.color.img;
        }
        vk_texture_unlock();
        if (!reads) return 0;
        vk_exec_pass_end(ex);
        D.ended = D.done = 1, D.up = 0, D.at_dispatch++;
        D.hl_later = 1, evaluate(ex, NULL), D.hl_later = 0;
        return 0;
    }
    int n = gfx_shader_resources(cs, GFX_RES_IMG, &r);
    const VkTexImage *out = NULL;
    vk_texture_lock();
    for (int i = 0; i < n && !out; i++) {
        if (r[i].slot < 0 || r[i].slot >= 32) continue;
        uint64_t h = ex->img[5][r[i].slot];   // the compute stage's images (NVN_STAGE_CS)
        const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) : NULL;
        if (!img || !(img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) || img == D.color.img) continue;
        int larger = img->width > D.color.width && img->height > D.color.height;
        int final = D.out_addr && img->addr == D.out_addr && img->width == D.color.width && img->height == D.color.height;
        if (larger || final) out = img;
    }
    if (out) vk_texture_storage_bound_locked(out);   // the picture is written here, as the dispatch would have
    vk_texture_unlock();
    if (!out) return 0;
    VkExecTarget dst = {.image = out->image, .format = out->format, .view_type = VK_IMAGE_VIEW_TYPE_2D,
                        .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .layers = 1, .width = out->width, .height = out->height,
                        .samples = 1, .img = out};
    vk_exec_pass_end(ex);
    vk_exec_results_point(ex);   // what the CPU can see of the frame is drawn: the scaling and the HUD run beside the next frame
    D.ended = D.done = 1, D.up = out->width > D.color.width;
    D.out_addr = out->addr, D.at_dispatch++;
    if (vk_dlaa_pathlog())
        rt_log("PATHLOG   DLSS at the scaling dispatch: storage %llx %ux%u vkfmt %d, light %llx %ux%u", (unsigned long long)out->addr,
               out->width, out->height, (int)out->format, D.color.img ? (unsigned long long)D.color.img->addr : 0ull, D.color.width,
               D.color.height);
    D.hl_later = 1, evaluate(ex, &dst), D.hl_later = 0;
    return 1;
}

static void vk_dlaa_pass_(VkExec *ex) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (!dl_active() || D.done) return;
    unsigned o[2], s[2];
    res_sizes(o, s);
    // OoT's builds carry no scene or output patch sets, so res_sizes reports placeholders there: the sizes come
    // from the frame itself (the light target's, and the output pass's).
    int scene = z->image && z->format == VK_FORMAT_D32_SFLOAT && z->width >= DLAA_SCENE_MIN_W;
    // The G-buffer: several colour targets with the D32F scene depth. Only the light target drawn after it arms the
    // frame; at night the game draws into the light target alone with the scene depth before the G-buffer too, and
    // DLAA then ran at a small pass ahead of the whole scene, which reached the screen jittered.
    // A pass of that shape smaller than the light target already armed is not one: OoT draws a half-size effect
    // into three targets with a half-size D32F depth after its scene, and taking that for a G-buffer switched every
    // later frame to the deferred shape, where DLSS's and FSR 3.1's smaller modes never found their output pass.
    if (ex->pass_ncolor >= 3 && scene && !(D.armed && (z->width < D.color.width || z->height < D.color.height))) {
        if (!deferred)
            rt_log("dlaa: a G-buffer pass (%d colour targets, depth %ux%u, target 0 format %d): the deferred frame shape",
                   ex->pass_ncolor, z->width, z->height, c->image ? (int)c->format : 0);
        D.gbuf = 1, D.armed = 0, deferred = 1;
        // target 0 is the object-class buffer (RGBA8, the scene size): the characters' bias mask reads its green. A
        // smaller pass of the same shape (640x360, seen while loading) does not replace the scene's in the same frame.
        if (c->image && c->format == VK_FORMAT_R8G8B8A8_UNORM && c->width == z->width && c->height == z->height &&
            c->samples <= 1 && !c->is3d && (!D.ids_ok || c->width >= D.ids.width))
            D.ids = *c, D.ids_ok = 1;
        return;
    }
    // the scene depth is D32F; a D16 target of the scene size also serves one composite pass before the transparents.
    // A smaller pair never takes over an armed one: the camera rune draws a half-size RGBA16F target with a half-size
    // D32F depth after the lighting (852x480 under a 1704x960 scene), and DLSS ran on that and wrote its picture into
    // the scene's own light target, which left every object black.
    if ((D.gbuf || !deferred) && ex->pass_ncolor == 1 && c->image && scene_color(c->format) && scene &&
        c->width == z->width && c->height == z->height &&
        (!D.armed || (c->width >= D.color.width && c->height >= D.color.height)) && c->samples <= 1 && !c->is3d) {
        int first = !D.armed;
        D.color = *c, D.depth = *z, D.armed = 1;
        static int told;
        if (first && !told++)
            rt_log("dlaa: first scene armed: light target %ux%u format %d, depth %ux%u", c->width, c->height, (int)c->format,
                   z->width, z->height);
        if (first) mask_snapshot(ex);   // the lit scene, before the transparents (reactive mask)
        return;
    }
    if (!D.armed) return;
    if (!deferred) {   // OoT's shape: the output pass ends the scene and runs DLSS
        int one = ex->pass_ncolor == 1 && c->image && !z->image && c->image != D.color.image && c->samples <= 1 &&
                  !c->is3d;
        D.oot_pass = 1;   // a pause screen's scene (vk_dlaa_fg_inputs)
        if (one && c->width > D.color.width && c->height > D.color.height) {
            D.ended = D.done = D.up = 1;
            D.at_pass++;
            evaluate(ex, c);
        } else if (one && output_target(c->format) && c->width == D.color.width &&
                   c->height == D.color.height) {
            D.ended = D.done = 1;
            evaluate(ex, NULL);
        }
        D.oot_pass = 0;
        return;
    }
    if (!D.ended) {
        if (!ex->pass_w || ex->pass_w * 4 > D.color.width) return;
        D.ended = 1;
        if (D.color.width >= o[0]) D.done = 1, evaluate(ex, NULL);   // DLAA in place; else wait for the scaling pass
        return;
    }
    // the game's scaling pass: one colour target of the output size, no depth
    if (ex->pass_ncolor == 1 && c->image && !z->image && scene_color(c->format) && c->width > D.color.width &&
        c->width == o[0] && c->height == o[1] && c->samples <= 1 && !c->is3d) {
        D.done = D.up = 1;
        evaluate(ex, c);
    }
}


// OoT's frame takes no jitter (next_jitter), so while the camera stands DLSS's history repeats one sample of each
// pixel and its picture goes soft within a few frames, and sharp again at the next camera motion. The present sharpens
// DLSS's picture on every frame (vk_fsr.c), standing or not: RCAS's limiter narrows that difference from 5.5x to 1.7x.
// Following the camera instead switched the sharpening on and off through a dialogue, which showed as flicker.
int vk_dlaa_sharpens(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("DLAA_SHARPEN", "1");
    return on && dl_active() && !fsr3() && !fsr1();   // FSR 1 runs its own RCAS (vk_fsr_scene)
}

// The first DLSS feature of a process costs seconds, the model loading and its shaders compiling, and it fell into the
// first frame of the scene (2.3 s measured). One feature made and dropped before the guest starts leaves the next
// creations some 100 ms (the guest is not running: the graphics queue is free, this thread submits alone).
void vk_dlaa_warm(void) {
    if (!vk_dlaa_available() || fsr3() || fsr1() || !cfg_bool("REKARINA_DLAA") || !rt_knob("DLAA_WARM", "1")) return;
    VkCtx *c = vk_ctx();
    uint64_t t0 = plat_now_ns();
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = c->gfx_family};
    VkCommandPool pool = VK_NULL_HANDLE;
    if (vkCreateCommandPool(c->device, &pi, NULL, &pool) != VK_SUCCESS) return;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    NgxParam *p = NULL;
    NgxHandle *feat = NULL;
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (vkAllocateCommandBuffers(c->device, &ai, &cb) == VK_SUCCESS && vkBeginCommandBuffer(cb, &bi) == VK_SUCCESS &&
        NGX_OK(N.alloc_params(&p)) && vkCreateFence(c->device, &fi, NULL, &fence) == VK_SUCCESS) {
        int pv = preset_value(), pk = pv ? pv : 11;
        p_setu(p, "CreationNodeMask", 1);
        p_setu(p, "VisibilityNodeMask", 1);
        p_setu(p, "Width", 1707);
        p_setu(p, "Height", 960);
        p_setu(p, "OutWidth", 2560);
        p_setu(p, "OutHeight", 1440);
        p_seti(p, "PerfQualityValue", 2);
        p_seti(p, "DLSS.Feature.Create.Flags", (1 << 0) | (1 << 1) | (1 << 6) | dbg_feat_flags());
        p_seti(p, "DLSS.Enable.Output.Subrects", 0);
        p_setu(p, "DLSS.Hint.Render.Preset.Quality", (unsigned)pk);
        NgxResult r = N.create(cb, NGX_FEATURE_SUPERSAMPLING, p, &feat);
        vkEndCommandBuffer(cb);
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        if (vkQueueSubmit(c->gfx_queue, 1, &si, fence) == VK_SUCCESS)
            vkWaitForFences(c->device, 1, &fence, VK_TRUE, UINT64_MAX);
        rt_log("dlaa: DLSS warmed before the guest starts in %llu ms (result %#x)",
               (unsigned long long)((plat_now_ns() - t0) / 1000000), (unsigned)r);
        if (feat) N.release(feat);
    }
    if (fence) vkDestroyFence(c->device, fence, NULL);
    vkDestroyCommandPool(c->device, pool, NULL);
}

// FSR 1's texture bias: log2 of the scene's share of the picture, AMD's figure for FSR 1 (-0.58 at the quality mode's
// 67 %). A temporal upscaler takes one level more (res_dlss_lod_bias); FSR 1 has no history to hide the shimmer that
// would bring. OoT's share comes from frame_rate.c (res_fixed_scene_share), TotK's from resolution.c.
double res_fixed_scene_share(void);
static float fsr1_bias(void) {
    double s = res_fixed_scene_share();
    if (s > 0) return s < 1 ? (float)log2(s) : 0.0f;
    return res_dlss_upscales() ? res_dlss_lod_bias() + 1.0f : 0.0f;
}

// REKARINA_DLSS, read at each present (the menu switches it live): the scene size of the mode (resolution.c) and the
// texture bias that goes with it while DLSS runs.
static void dlss_mode(void) {
    static char mode[32];
    static int bias_on = -1;
    const char *m = cfg_value("REKARINA_DLSS");
    if (strcmp(m, mode)) {
        snprintf(mode, sizeof mode, "%s", m);
        res_dlss_mode(m);
        bias_on = -1;
    }
    int b = dl_active();
    if (b != bias_on) bias_on = b, vk_sampler_dlss_bias(b ? (fsr1() ? fsr1_bias() : res_dlss_lod_bias()) : 0.0f);
    // The sharpness slider below its default (80 %) takes back the game's own texture sharpening as well, all of it at
    // 0 % (vk_sampler_sharpness): at a native picture no RCAS runs, and 0 % still showed the game's sharp textures.
    // At the default and above the game's textures stay as they are.
    {   // DEBUG-SHARPAT: REKARINA_SHARPNESS_AT=<frame>:<value> sets the slider at that present (an A/B in one run)
        static int at = -2, val;
        static uint64_t frame;
        if (at == -2) {
            const char *e = cfg_get("REKARINA_SHARPNESS_AT");
            if (!e || sscanf(e, "%d:%d", &at, &val) != 2) at = -1;
        }
        if (at >= 0 && ++frame == (uint64_t)at) {
            char v[16];
            snprintf(v, sizeof v, "%d", val);
            cfg_set("REKARINA_SHARPNESS", v);
        }
    }
    int s = cfg_int("REKARINA_SHARPNESS");
    float take = s >= 80 ? 0.0f : s <= 0 ? 0.5f : 0.5f * (float)(80 - s) / 80.0f;
    static float took = -1.0f;
    if (take != took) {
        took = take;
        vk_sampler_sharpness(take);
        rt_log("dlaa: the game's texture sharpening (LOD bias -0.5) %s at sharpness %d %%", take == 0 ? "as the game has it" :
               take == 0.5f ? "taken back to 0" : "partly taken back", s < 0 ? 0 : s > 100 ? 100 : s);
    }
}


// The preset, read again when a setting changed (the menu); a different one recreates the features at the next DLAA run.
static void preset_check(void) {
    unsigned v = cfg_version();
    if (v == D.cfg_seen) return;
    D.cfg_seen = v;
    int p = preset_value();
    if (p == D.preset) return;
    if (D.evals) {
        if (p) rt_log("dlaa: DLSS preset %c in every mode; the features are created again", 'A' + p - 1);
        else rt_log("dlaa: DLSS presets per mode; the features are created again");
    }
    D.preset = p, D.preset_dirty = 1, D.reset = 1;
}

void vk_dlaa_frame(void) {
    vk_dlaa_swap_img = NULL, vk_dlaa_swap_view = VK_NULL_HANDLE;
    dlss_mode();
    preset_check();
    int on = N.available && cfg_bool("REKARINA_DLAA");
    if (on != D.on) {
        rt_log("dlaa: %s", on ? "on" : "off");
        D.on = on;
        // either way the next DLAA frame starts a new history from an unjittered frame
        D.reset = 1, D.cam_prev_ok = 0, D.jit_ok = D.jit_used = D.armed = D.done = D.gbuf = D.ended = D.up = 0;
        D.hold = 0;
        return;
    }
    if (D.hl_wait) D.hl_missed++, D.hl_wait = 0;   // no pass of the HUD or the window copy came: no HUD-less picture
    D.hl_pic = NULL, D.hl_pic_image = VK_NULL_HANDLE, D.hl_pic_addr = 0;
    if (!dl_active()) return;
    if (!D.done) D.frames_missed++;
    if (D.jit_used && !D.done) D.hold = 60, D.holds++;   // jittered but not resolved: that frame shook
    else if (D.hold) D.hold--;
    if (!D.done) D.jit_ok = 0;
    D.armed = D.done = D.jit_used = D.gbuf = D.ended = D.up = D.ids_ok = 0;
    D.pj_n = 0;
    SJ.stamp++, SJ.nctx = 0;
    D.cam_addr = 0, D.nviews = 0;
}

// ---------------------------------------------------------------- the game's FXAA (REKARINA_FXAA, live)
// the game's FXAA is two full-screen passes after the bloom, just before the HUD: one copies the scene target into a
// scratch target, the other draws the anti-aliased result back over the scene (found by diffing frame dumps with the
// game's own switch, ModelSceneExtensionParam EnableFXAA, on and off). With fxaa = 0 the draws of that second pass's
// fragment shader are skipped, so the scene reaches the HUD as it was. Shaders are known by the FNV-1a hash of their
// SPIR-V, as vk_dump.c names them; a translator change gives new hashes and the switch then does nothing.
// With a scene smaller than the output (the game's own 5/6 render scale, or a DLSS mode) the same shader draws the
// scaled picture into the output-sized target, in a pass without the depth attachment the in-place FXAA has: there it
// is always drawn, whatever fxaa says (skipping it would leave the 3D picture out), unless DLSS already wrote that
// target this frame.
// The stock translator's hash, the one with tools/xlate patch 0010 (PCSS, PR #89) applied, the one with patches 0010
// and 0011 (the shadow filter spread) applied, and that one with the zero_locals job flag (Mesa, vk_caps.c).
// A scaling draw this list misses still scales DLSS's picture, not
// the jittered scene: after DLSS ran, passes larger than the light target sample DLSS's output (vk_dlaa_swap_img).
static const uint64_t FXAA_FS[] = {0xf450003ebeb3dc52ull, 0x0a12f4bc2a9a4fbeull, 0x5c43ae18948d52cbull,
                                   0xaad42238801d31d8ull};

static uint64_t spirv_hash(const GfxShader *s) {
    // per thread: the draws of a stretch come from several (vk_exec.c par_try), and an entry is two words
    static _Thread_local struct { const GfxShader *s; uint64_t h; } tab[8192];
    uintptr_t k = ((uintptr_t)s >> 4) * 0x9E3779B97F4A7C15ull;
    for (uint32_t i = 0, j = (uint32_t)(k >> 51); i < 8192; i++, j = (j + 1) & 8191) {
        if (tab[j].s == s) return tab[j].h;
        if (!tab[j].s) {
            uint64_t words = 0, h = 0xcbf29ce484222325ull;
            const uint8_t *b = (const uint8_t *)gfx_shader_spirv(s, &words);
            for (uint64_t n = 0; b && n < words * 4; n++) h = (h ^ b[n]) * 0x100000001b3ull;
            tab[j].s = s, tab[j].h = h;
            return h;
        }
    }
    return 0;   // table full: no skip
}

int vk_dlaa_skip_draw(VkExec *ex, const GfxShader *fs) {
    static uint64_t frame_read = ~0ull;
    static int fxaa = 1;
    // fxaa = 0 reports once whether it found the game's FXAA draw: the first skip, or a minute of frames (3600) with
    // none, which is what a translator change that moves FXAA_FS looks like on every GPU, with or without DLSS
    static uint64_t fx_off_frames;
    static int fx_found, fx_reported;
    uint64_t f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (f != frame_read) {   // once a frame: the menu switches it live
        frame_read = f, fxaa = cfg_bool("REKARINA_FXAA");
        if (!fxaa && !fx_found && !fx_reported && ++fx_off_frames == 3600) {
            fx_reported = 1;
            rt_log("dlaa: fxaa = 0 found no draw of the game's FXAA in %llu frames (its fragment shader is not in "
                   "FXAA_FS): the FXAA stays on", (unsigned long long)fx_off_frames);
        }
    }
    if (fxaa && !D.up) return 0;   // nothing to skip: no shader lookup per draw at the defaults
    if (!fs) return 0;
    uint64_t h = spirv_hash(fs);
    int known = 0;
    for (size_t i = 0; i < sizeof FXAA_FS / sizeof FXAA_FS[0]; i++) known |= h == FXAA_FS[i];
    if (!known) return 0;
    if (!ex->depth.image) {   // the scaling pass, which DLSS replaced
        static int told;
        if (D.up && !told++) rt_log("dlaa: the game's scaling draw left out, DLSS wrote it (fragment shader %016llx)",
                                    (unsigned long long)h);
        return D.up;
    }
    if (!fxaa && !fx_found) {
        fx_found = 1;
        rt_log("dlaa: fxaa = 0 skips the game's FXAA (fragment shader %016llx)", (unsigned long long)h);
    }
    return !fxaa;
}

