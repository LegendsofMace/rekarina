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
#ifndef _WIN32
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "hw_policy.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "scene_replay.h"
#include "vk_exec.h"
#include "vk_dlssg.h"
#include "vk_fg.h"
#include "vk_ffx.h"
#include "vk_fsr3own.h"
#if __has_include("layout.h")
#include "layout.h"
#endif
#ifndef MOD_MAIN_BASE
#define MOD_MAIN_BASE 0x7000000000ull
#endif

// Native HDR output is not in this port: the scene always goes through the game's own tonemap.
static int vk_hdr_native(void) { return 0; }
static int vk_hdr_native_picture(VkFormat f) { (void)f; return 0; }
#include "vk_rec.h"
#ifdef GAME_NS2
#include "ov.h"
#endif
#include "tex.h"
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
    // NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements / ...DeviceExtensionRequirements: the extensions DLSS Frame
    // Generation through NGX asks for (vk_ngxfg_wanted); NULL where the core lacks them
    void *feat_inst_req, *feat_dev_req;
    NgxParam *capsp;   // GetCapabilityParameters' map (dlss_init)
    int tried, loaded, available;
    int wanted;   // -1 not read yet
} N = {.wanted = -1};

// DLSS Frame Generation through NGX (vk_ngxfg_*, at the end of this file)
static struct {
    int max;            // generated frames per rendered one NGX allows (MultiFrameCountMax, at most 3), 0: none
    NgxHandle *feat;
    NgxParam *p;
    uint32_t w, h;      // the picture the feature was made for
    VkFormat fmt;
    int failed, reset;
    uint64_t evals;
} FG;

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
#define DLSSG_MODEL "nvngx_dlssg.dll"
#else
#define DLSS_MODEL "libnvidia-ngx-dlss.so.<version>"
#define DLSSG_MODEL "libnvidia-ngx-dlssg.so.<version>"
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
// FSR 3.1 as the runtime's own passes (vk_fsr3own.c) in place of AMD's library: where no library runs (Linux without the
// Linux FSR 4 one, a Windows folder without AMD's DLL), on a Windows card of 4.5 GiB or less (fsr3_own_small), or
// REKARINA_FSR3_OWN=1
static int own3;
static int fsr3(void) {
    if (fsr3_on < 0) {
        fsr3_on = !strcmp(cfg_value("REKARINA_TAA"), "fsr3");
        if (!fsr3_on && fg_asked() && !strcmp(cfg_value("REKARINA_TAA"), "fsr1")) {
            fsr3_on = 1;
            rt_log("dlaa: AMD FSR (temporal) in place of FSR 1 for frame generation, which needs motion vectors");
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
    // The core's own dependencies sit beside it in the driver's DriverStore folder. LoadLibraryA with a full path
    // looks for them in the usual places only, not there, and a player's RTX 3060 Laptop (driver 576.88) got error 126
    // (a module not found) where his other games run DLSS. The DLL's own folder joins the search for its dependencies
    // (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR with the default folders); a Windows that refuses those flags (error 87) gets
    // the altered search path, which also starts at the DLL's folder.
    N.core = LoadLibraryExA(path, NULL, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    DWORD err = N.core ? 0 : GetLastError();
    if (!N.core && err == ERROR_INVALID_PARAMETER) {
        N.core = LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        err = N.core ? 0 : GetLastError();
    }
    if (!N.core) {
        DWORD at = GetFileAttributesA(path);
        rt_log("dlaa: cannot load %s (error %lu; the file %s): DLAA off", path, err,
               at == INVALID_FILE_ATTRIBUTES ? "is not there" : "is there (126: a module it needs was not found)");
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
    FN(feat_inst_req, "NVSDK_NGX_VULKAN_GetFeatureInstanceExtensionRequirements");   // optional (vk_ngxfg_wanted)
    FN(feat_dev_req, "NVSDK_NGX_VULKAN_GetFeatureDeviceExtensionRequirements");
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

// DLSS Frame Generation through NGX itself (vk_ngxfg_*, vk_ngxsc.c): asked for at start (REKARINA_FRAMEGEN =
// dlss, vk_dlssg.c vk_dlssg_wanted: not after a start it stopped, nor on a 4 GB card) where NVIDIA Streamline does not
// run, which is the Linux build; on Windows with REKARINA_DLSSG_NGX=1 in Streamline's place (this path tested on an RTX
// card there). DLSS must be the upscaler: NGX is brought up only for it, and its depth and motion vectors are the inputs.
int vk_ngxfg_wanted(void) {
    static int w = -1;
    if (w < 0) w = vk_dlssg_ngx_path() && vk_dlssg_wanted() && vk_dlaa_wanted() && !fsr3() && !fsr1();
    return w;
}

// NVSDK_NGX_FeatureDiscoveryInfo with an application id (the SDK's struct, 64-bit), for the questions which instance and
// device extensions frame generation wants.
typedef struct {
    int sdk, feature;
    struct { int type; union { struct { const char *id; int engine; const char *ver; } project; unsigned long long app; } v; } ident;
    const wchar_t *path;
    const void *info;
} NgxDiscovery;
typedef NgxResult (*PFN_FeatInstReq)(const NgxDiscovery *, uint32_t *, VkExtensionProperties **);
typedef NgxResult (*PFN_FeatDevReq)(VkInstance, VkPhysicalDevice, const NgxDiscovery *, uint32_t *, VkExtensionProperties **);
#define NGX_FEATURE_FRAME_GENERATION 11   // NVSDK_NGX_Feature_FrameGeneration
#define NGX_APP_ID 231313132ull           // the application id NVIDIA's DLSS samples use for builds without an issued one
static void fg_discovery(NgxDiscovery *d) {
    static const wchar_t here[] = L".";
    memset(d, 0, sizeof *d);
    d->sdk = NGX_VERSION_API, d->feature = NGX_FEATURE_FRAME_GENERATION;
    d->ident.type = 0, d->ident.v.app = NGX_APP_ID;   // NVSDK_NGX_Application_Identifier_Type_Application_Id
    d->path = here;
}
// The names NGX lists are copied: its list may not outlive the call, and the instance and device creation keep the
// pointers.
static char fg_names[16][VK_MAX_EXTENSION_NAME_SIZE];
static int fg_nnames;
static const char *fg_keep(const char *name) {
    for (int i = 0; i < fg_nnames; i++)
        if (!strcmp(fg_names[i], name)) return fg_names[i];
    if (fg_nnames >= 16) return NULL;
    snprintf(fg_names[fg_nnames], sizeof fg_names[0], "%s", name);
    return fg_names[fg_nnames++];
}

void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max) {
    unsigned ni = 0, nd = 0;
    const char **ie = NULL, **de = NULL;
    if (!vk_dlaa_wanted() || fsr3() || fsr1() || !core_load() || !NGX_OK(N.req_ext(&ni, &ie, &nd, &de))) return;
    for (unsigned i = 0; i < ni; i++)
        if (!listed(ext, *n, ie[i]) && *n < max) ext[(*n)++] = ie[i];
    if (vk_ngxfg_wanted() && N.feat_inst_req) {   // frame generation's own, where the core names any
        NgxDiscovery d;
        fg_discovery(&d);
        uint32_t k = 0;
        VkExtensionProperties *pr = NULL;
        NgxResult r = ((PFN_FeatInstReq)N.feat_inst_req)(&d, &k, &pr);
        if (!NGX_OK(r)) rt_log("ngxfg: NGX names no instance extensions for frame generation (%08x)", (unsigned)r);
        for (uint32_t i = 0; NGX_OK(r) && pr && i < k; i++) {
            const char *nm = fg_keep(pr[i].extensionName);
            if (nm && !listed(ext, *n, nm) && *n < max) ext[(*n)++] = nm, rt_log("ngxfg: instance extension %s", nm);
        }
    }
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
    // Frame generation's device extensions, where NGX answers this question (a driver may say it does not implement it:
    // NGX's general list above is then all it gets, and the feature is asked for with that).
    const VkCtx *c = vk_ctx();
    if (vk_ngxfg_wanted() && N.feat_dev_req && c && c->instance && c->phys) {
        NgxDiscovery d;
        fg_discovery(&d);
        uint32_t k = 0;
        VkExtensionProperties *pr = NULL;
        NgxResult r = ((PFN_FeatDevReq)N.feat_dev_req)(c->instance, c->phys, &d, &k, &pr);
        if (!NGX_OK(r)) rt_log("ngxfg: NGX names no device extensions for frame generation (%08x)", (unsigned)r);
        for (uint32_t i = 0; NGX_OK(r) && pr && i < k; i++) {
            int ok = 0;
            for (uint32_t j = 0; j < nhave && !ok; j++) ok = !strcmp(have[j].extensionName, pr[i].extensionName);
            const char *nm = ok ? fg_keep(pr[i].extensionName) : NULL;
            if (!ok) rt_log("ngxfg: the device lacks %s, which frame generation asks for", pr[i].extensionName);
            else if (nm && !listed(ext, *n, nm) && *n < max) ext[(*n)++] = nm, rt_log("ngxfg: device extension %s", nm);
        }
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

#ifndef _WIN32
// NGX's Linux library turns the wide paths it is given back into bytes in the "C" locale, which fails on any letter past
// ASCII (the path comes out empty), and its driver part loads NVIDIA's libraries by their real path, which must be ASCII
// too: both found by the Longshot project (gpu/vk/vk_dlss.cpp wide, GPL-3.0, read for what it does). A player's game in
// "~/Transferências" got "DLSS NOT available" with libnvidia-ngx-dlss.so beside the game (a player's report,
// 2026-12-02). So where the game's folder is not all ASCII, NVIDIA's libraries there (libnvidia-ngx-dlss.so.<version>,
// libnvidia-ngx-dlssg.so.<version>) are hard-linked, or copied where a link cannot be made, into a folder of ours whose
// path is ASCII, kept in step with the game's (a library gone from the game's folder goes from it too), and NGX is
// given that folder: $XDG_DATA_HOME/rekarina/ngx, ~/.local/share/rekarina/ngx, $XDG_RUNTIME_DIR/rekarina-ngx or
// /tmp/rekarina-ngx-<uid>, the first that is ASCII and works.
static int ascii_path(const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80) return 0;
    return 1;
}

static int ngx_lib(const char *name) {
    return !strncmp(name, "libnvidia-ngx-dlss.so.", 22) || !strncmp(name, "libnvidia-ngx-dlssg.so.", 23);
}

static int mkdirs(char *path) {   // like mkdir -p; path is restored
    for (char *p = path + 1; *p; p++)
        if (*p == '/') {
            *p = 0;
            int r = mkdir(path, 0755);
            *p = '/';
            if (r && errno != EEXIST) return 0;
        }
    return !mkdir(path, 0755) || errno == EEXIST;
}

static int copy_file(const char *from, const char *to) {   // through a temporary name, so a half copy is never taken
    char tmp[PLAT_PATH_MAX + 8];
    snprintf(tmp, sizeof tmp, "%s.part", to);
    int in = open(from, O_RDONLY | O_CLOEXEC), out = in < 0 ? -1 : open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0755);
    int ok = in >= 0 && out >= 0;
    static char buf[1 << 16];
    for (ssize_t n; ok && (n = read(in, buf, sizeof buf)) != 0;) {
        if (n < 0 && errno == EINTR) continue;
        ok = n > 0;
        for (ssize_t w = 0; ok && w < n;) {
            ssize_t k = write(out, buf + w, (size_t)(n - w));
            if (k < 0 && errno == EINTR) continue;
            ok = k > 0, w += k > 0 ? k : 0;
        }
    }
    if (in >= 0) close(in);
    if (out >= 0 && close(out)) ok = 0;
    ok = ok && !rename(tmp, to);
    if (!ok) unlink(tmp);
    return ok;
}

// NVIDIA's libraries of game into dir (made if missing); 1 when every one is there.
static int ngx_mirror_into(const char *game, char *dir) {
    if (!ascii_path(dir) || !mkdirs(dir)) return 0;
    DIR *d = opendir(game);
    if (!d) return 0;
    int ok = 1, n = 0;
    for (struct dirent *e; ok && (e = readdir(d));) {
        if (!ngx_lib(e->d_name)) continue;
        char src[PLAT_PATH_MAX], dst[PLAT_PATH_MAX];
        struct stat ss, ds;
        snprintf(src, sizeof src, "%s/%s", game, e->d_name);
        snprintf(dst, sizeof dst, "%s/%s", dir, e->d_name);
        if (stat(src, &ss) || !S_ISREG(ss.st_mode)) continue;
        n++;
        if (!stat(dst, &ds) && ds.st_size == ss.st_size && (ds.st_ino == ss.st_ino || ds.st_mtime >= ss.st_mtime)) continue;
        unlink(dst);
        ok = !link(src, dst) || copy_file(src, dst);
        if (ok) rt_log("dlaa: %s %s for NGX into %s", e->d_name, stat(dst, &ds) || ds.st_ino != ss.st_ino ? "copied" : "linked", dir);
    }
    closedir(d);
    if (ok && (d = opendir(dir))) {   // a library the game's folder no longer has (an older version) goes
        for (struct dirent *e; (e = readdir(d));) {
            char src[PLAT_PATH_MAX], dst[PLAT_PATH_MAX];
            snprintf(src, sizeof src, "%s/%s", game, e->d_name);
            snprintf(dst, sizeof dst, "%s/%s", dir, e->d_name);
            if (ngx_lib(e->d_name) && !plat_file_exists(src)) unlink(dst);
        }
        closedir(d);
    }
    if (ok && !n) rt_log("dlaa: the game's folder has no NVIDIA DLSS library (libnvidia-ngx-dlss.so.<version>)");
    return ok;
}

// The folder NGX is given, in out (UTF-8): the game's own when its path is ASCII, else an ASCII mirror (above), else the
// game's as it is (NGX may then find nothing: the log says why).
static void ngx_folder(const char *game, char *out, size_t cap) {
    snprintf(out, cap, "%s", game);
    if (ascii_path(game)) return;
    const char *xd = getenv("XDG_DATA_HOME"), *home = getenv("HOME"), *run = getenv("XDG_RUNTIME_DIR");
    char cand[4][PLAT_PATH_MAX];
    int nc = 0;
    if (xd && *xd == '/') snprintf(cand[nc++], PLAT_PATH_MAX, "%s/rekarina/ngx", xd);
    if (home && *home == '/') snprintf(cand[nc++], PLAT_PATH_MAX, "%s/.local/share/rekarina/ngx", home);
    if (run && *run == '/') snprintf(cand[nc++], PLAT_PATH_MAX, "%s/rekarina-ngx", run);
    snprintf(cand[nc++], PLAT_PATH_MAX, "/tmp/rekarina-ngx-%u", (unsigned)getuid());
    for (int i = 0; i < nc; i++)
        if (ngx_mirror_into(game, cand[i])) {
            rt_log("dlaa: the game's folder %s is not all ASCII, which NVIDIA's Linux NGX cannot open: NGX is given %s",
                   game, cand[i]);
            snprintf(out, cap, "%s", cand[i]);
            return;
        }
    rt_log("dlaa: the game's folder %s is not all ASCII, which NVIDIA's Linux NGX cannot open, and no ASCII folder could "
           "take its libraries: DLSS may not start (a folder with plain letters only fixes it)", game);
}
#endif

// NGX's own log lines into ours (NVSDK_NGX_LoggingInfo's callback, at its level ON): on by default on Linux, where its
// failures say little otherwise (REKARINA_NGX_LOG=0 off), and with REKARINA_NGX_LOG=1 on Windows. At most NGX_LOG_MAX lines.
#define NGX_LOG_MAX 300
static volatile int32_t ngx_log_n;
static void ngx_log_line(const char *msg, int level, int feature) {
    (void)level;
    if (plat_inc32(&ngx_log_n) > NGX_LOG_MAX) return;
    char line[512];
    size_t n = msg ? strlen(msg) : 0;
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r' || msg[n - 1] == ' ')) n--;
    snprintf(line, sizeof line, "%.*s", (int)(n < sizeof line - 1 ? n : sizeof line - 1), msg ? msg : "");
    rt_log("ngx(%d): %s", feature, line);
}
typedef struct {   // NVSDK_NGX_FeatureCommonInfo (SDK version 0x14 and later)
    struct { const wchar_t *const *path; unsigned len; } paths;
    void *internal;
    struct { void (*cb)(const char *, int, int); int min_level; _Bool other_sinks_off; } log;
} NgxCommonInfo;

static void dlss_init(void);
static void dlss5_probe(NgxParam *caps);   // vk_dlss5.inc

// DEBUG-NGXCMDS: REKARINA_NGX_COUNT=1: NGX gets its Vulkan functions through ngx_gipa / ngx_gdpa, which hand it counting
// stand-ins for the commands it records; each feature creation then logs how many commands NGX recorded into the command
// buffer it was given (feature_make), a refused creation included, and the command functions NGX asked for that are not
// counted are logged once. Off: NGX gets the loader's functions, as before.
static VkCommandBuffer ngx_watch;   // the command buffer of the creation being made
static int ngx_cmds, ngx_asked;
static char ngx_uncounted[512];
static void ngx_count(VkCommandBuffer cb) {
    if (cb == ngx_watch) __atomic_fetch_add(&ngx_cmds, 1, __ATOMIC_RELAXED);
}
#define NGXC(fn, params, args)                                                                                          \
    static PFN_vkVoidFunction ngxr_##fn;                                                                                \
    static VKAPI_ATTR void VKAPI_CALL ngxw_##fn params {                                                                \
        ngx_count(cb);                                                                                                  \
        ((PFN_##fn)ngxr_##fn) args;                                                                                     \
    }
NGXC(vkCmdBindPipeline, (VkCommandBuffer cb, VkPipelineBindPoint a, VkPipeline b), (cb, a, b))
NGXC(vkCmdBindDescriptorSets, (VkCommandBuffer cb, VkPipelineBindPoint a, VkPipelineLayout b, uint32_t c, uint32_t d,
                               const VkDescriptorSet *e, uint32_t f, const uint32_t *g), (cb, a, b, c, d, e, f, g))
NGXC(vkCmdPushConstants, (VkCommandBuffer cb, VkPipelineLayout a, VkShaderStageFlags b, uint32_t c, uint32_t d,
                          const void *e), (cb, a, b, c, d, e))
NGXC(vkCmdPushDescriptorSetKHR, (VkCommandBuffer cb, VkPipelineBindPoint a, VkPipelineLayout b, uint32_t c, uint32_t d,
                                 const VkWriteDescriptorSet *e), (cb, a, b, c, d, e))
NGXC(vkCmdDispatch, (VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c), (cb, a, b, c))
NGXC(vkCmdDispatchIndirect, (VkCommandBuffer cb, VkBuffer a, VkDeviceSize b), (cb, a, b))
NGXC(vkCmdPipelineBarrier, (VkCommandBuffer cb, VkPipelineStageFlags a, VkPipelineStageFlags b, VkDependencyFlags c,
                            uint32_t d, const VkMemoryBarrier *e, uint32_t f, const VkBufferMemoryBarrier *g, uint32_t h,
                            const VkImageMemoryBarrier *i), (cb, a, b, c, d, e, f, g, h, i))
NGXC(vkCmdPipelineBarrier2, (VkCommandBuffer cb, const VkDependencyInfo *a), (cb, a))
NGXC(vkCmdCopyBuffer, (VkCommandBuffer cb, VkBuffer a, VkBuffer b, uint32_t c, const VkBufferCopy *d), (cb, a, b, c, d))
NGXC(vkCmdCopyBufferToImage, (VkCommandBuffer cb, VkBuffer a, VkImage b, VkImageLayout c, uint32_t d,
                              const VkBufferImageCopy *e), (cb, a, b, c, d, e))
NGXC(vkCmdCopyImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, VkImage c, VkImageLayout d, uint32_t e,
                      const VkImageCopy *f), (cb, a, b, c, d, e, f))
NGXC(vkCmdCopyImageToBuffer, (VkCommandBuffer cb, VkImage a, VkImageLayout b, VkBuffer c, uint32_t d,
                              const VkBufferImageCopy *e), (cb, a, b, c, d, e))
NGXC(vkCmdFillBuffer, (VkCommandBuffer cb, VkBuffer a, VkDeviceSize b, VkDeviceSize c, uint32_t d), (cb, a, b, c, d))
NGXC(vkCmdUpdateBuffer, (VkCommandBuffer cb, VkBuffer a, VkDeviceSize b, VkDeviceSize c, const void *d), (cb, a, b, c, d))
NGXC(vkCmdClearColorImage, (VkCommandBuffer cb, VkImage a, VkImageLayout b, const VkClearColorValue *c, uint32_t d,
                            const VkImageSubresourceRange *e), (cb, a, b, c, d, e))
NGXC(vkCmdResetQueryPool, (VkCommandBuffer cb, VkQueryPool a, uint32_t b, uint32_t c), (cb, a, b, c))
NGXC(vkCmdWriteTimestamp, (VkCommandBuffer cb, VkPipelineStageFlagBits a, VkQueryPool b, uint32_t c), (cb, a, b, c))
static int ngx_kernels;   // of ngx_cmds: launches of DLSS's own kernels
static PFN_vkVoidFunction ngxr_vkCmdCuLaunchKernelNVX;
static VKAPI_ATTR void VKAPI_CALL ngxw_vkCmdCuLaunchKernelNVX(VkCommandBuffer cb, const VkCuLaunchInfoNVX *a) {
    if (cb == ngx_watch) __atomic_fetch_add(&ngx_kernels, 1, __ATOMIC_RELAXED);
    ngx_count(cb);
    ((PFN_vkCmdCuLaunchKernelNVX)ngxr_vkCmdCuLaunchKernelNVX)(cb, a);
}
NGXC(vkCmdBeginDebugUtilsLabelEXT, (VkCommandBuffer cb, const VkDebugUtilsLabelEXT *a), (cb, a))
NGXC(vkCmdEndDebugUtilsLabelEXT, (VkCommandBuffer cb), (cb))
#undef NGXC
#define NGXT(fn, name) {name, (PFN_vkVoidFunction)ngxw_##fn, &ngxr_##fn}
static const struct { const char *name; PFN_vkVoidFunction w; PFN_vkVoidFunction *real; } ngx_tab[] = {
    NGXT(vkCmdBindPipeline, "vkCmdBindPipeline"), NGXT(vkCmdBindDescriptorSets, "vkCmdBindDescriptorSets"),
    NGXT(vkCmdPushConstants, "vkCmdPushConstants"), NGXT(vkCmdPushDescriptorSetKHR, "vkCmdPushDescriptorSetKHR"),
    NGXT(vkCmdDispatch, "vkCmdDispatch"), NGXT(vkCmdDispatchIndirect, "vkCmdDispatchIndirect"),
    NGXT(vkCmdPipelineBarrier, "vkCmdPipelineBarrier"), NGXT(vkCmdPipelineBarrier2, "vkCmdPipelineBarrier2"),
    NGXT(vkCmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR"), NGXT(vkCmdCopyBuffer, "vkCmdCopyBuffer"),
    NGXT(vkCmdCopyBufferToImage, "vkCmdCopyBufferToImage"), NGXT(vkCmdCopyImage, "vkCmdCopyImage"),
    NGXT(vkCmdCopyImageToBuffer, "vkCmdCopyImageToBuffer"), NGXT(vkCmdFillBuffer, "vkCmdFillBuffer"),
    NGXT(vkCmdUpdateBuffer, "vkCmdUpdateBuffer"), NGXT(vkCmdClearColorImage, "vkCmdClearColorImage"),
    NGXT(vkCmdResetQueryPool, "vkCmdResetQueryPool"), NGXT(vkCmdWriteTimestamp, "vkCmdWriteTimestamp"),
    NGXT(vkCmdCuLaunchKernelNVX, "vkCmdCuLaunchKernelNVX"),
    NGXT(vkCmdBeginDebugUtilsLabelEXT, "vkCmdBeginDebugUtilsLabelEXT"),
    NGXT(vkCmdEndDebugUtilsLabelEXT, "vkCmdEndDebugUtilsLabelEXT"),
};
#undef NGXT
// NGX's memory: its allocations, binds and buffer addresses go through these stand-ins (ngx_mem_tab), which count them
// by the call of ours they came in (ngx_phase: 1 a feature's creation, 2 an evaluation) with the driver's refusals and
// the buffer addresses it answered 0 for. A creation NGX reports as made after the driver refused one of its own
// allocations is not used (feature_make, REKARINA_NGX_ALLOC_GUARD, default on).
static int ngx_phase;
static struct { int n, refused, zero; uint64_t bytes; VkResult first; char what[48]; } ngx_mem;
static void ngx_mem_note(VkResult r, uint64_t bytes, const char *what) {
    if (!ngx_phase) return;
    ngx_mem.n++, ngx_mem.bytes += bytes;
    if (r != VK_SUCCESS && !ngx_mem.refused++) ngx_mem.first = r, snprintf(ngx_mem.what, sizeof ngx_mem.what, "%s", what);
}
static PFN_vkVoidFunction ngxr_alloc, ngxr_cbuf, ngxr_cimg, ngxr_bbuf, ngxr_bimg, ngxr_bbuf2, ngxr_bimg2, ngxr_bda;
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_alloc(VkDevice d, const VkMemoryAllocateInfo *i, const VkAllocationCallbacks *a,
                                                 VkDeviceMemory *m) {
    VkResult r = ((PFN_vkAllocateMemory)ngxr_alloc)(d, i, a, m);
    ngx_mem_note(r, i ? i->allocationSize : 0, "vkAllocateMemory");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_cbuf(VkDevice d, const VkBufferCreateInfo *i, const VkAllocationCallbacks *a,
                                                VkBuffer *b) {
    VkResult r = ((PFN_vkCreateBuffer)ngxr_cbuf)(d, i, a, b);
    ngx_mem_note(r, 0, "vkCreateBuffer");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_cimg(VkDevice d, const VkImageCreateInfo *i, const VkAllocationCallbacks *a,
                                                VkImage *im) {
    VkResult r = ((PFN_vkCreateImage)ngxr_cimg)(d, i, a, im);
    ngx_mem_note(r, 0, "vkCreateImage");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_bbuf(VkDevice d, VkBuffer b, VkDeviceMemory m, VkDeviceSize o) {
    VkResult r = ((PFN_vkBindBufferMemory)ngxr_bbuf)(d, b, m, o);
    ngx_mem_note(r, 0, "vkBindBufferMemory");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_bimg(VkDevice d, VkImage im, VkDeviceMemory m, VkDeviceSize o) {
    VkResult r = ((PFN_vkBindImageMemory)ngxr_bimg)(d, im, m, o);
    ngx_mem_note(r, 0, "vkBindImageMemory");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_bbuf2(VkDevice d, uint32_t n, const VkBindBufferMemoryInfo *i) {
    VkResult r = ((PFN_vkBindBufferMemory2)ngxr_bbuf2)(d, n, i);
    ngx_mem_note(r, 0, "vkBindBufferMemory2");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_bimg2(VkDevice d, uint32_t n, const VkBindImageMemoryInfo *i) {
    VkResult r = ((PFN_vkBindImageMemory2)ngxr_bimg2)(d, n, i);
    ngx_mem_note(r, 0, "vkBindImageMemory2");
    return r;
}
static VKAPI_ATTR VkDeviceAddress VKAPI_CALL ngxw_bda(VkDevice d, const VkBufferDeviceAddressInfo *i) {
    VkDeviceAddress a = ((PFN_vkGetBufferDeviceAddress)ngxr_bda)(d, i);
    if (!a && ngx_phase) ngx_mem.zero++;
    return a;
}
// The addresses and handles of image views DLSS's kernels read and write (VK_NVX_image_view_handle) and its kernels'
// modules (VK_NVX_binary_import): a failure or a 0 there counts as a refused memory call.
static PFN_vkVoidFunction ngxr_vaddr, ngxr_vh, ngxr_vh64, ngxr_cumod, ngxr_cufn;
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_vaddr(VkDevice d, VkImageView v, VkImageViewAddressPropertiesNVX *p) {
    VkResult r = ((PFN_vkGetImageViewAddressNVX)ngxr_vaddr)(d, v, p);
    ngx_mem_note(r, 0, "vkGetImageViewAddressNVX");
    if (r == VK_SUCCESS && p && !p->deviceAddress && ngx_phase) ngx_mem.zero++;
    return r;
}
static VKAPI_ATTR uint32_t VKAPI_CALL ngxw_vh(VkDevice d, const VkImageViewHandleInfoNVX *i) {
    uint32_t h = ((PFN_vkGetImageViewHandleNVX)ngxr_vh)(d, i);
    ngx_mem_note(VK_SUCCESS, 0, "vkGetImageViewHandleNVX");
    if (!h && ngx_phase) ngx_mem.zero++;
    return h;
}
static VKAPI_ATTR uint64_t VKAPI_CALL ngxw_vh64(VkDevice d, const VkImageViewHandleInfoNVX *i) {
    uint64_t h = ((PFN_vkGetImageViewHandle64NVX)ngxr_vh64)(d, i);
    ngx_mem_note(VK_SUCCESS, 0, "vkGetImageViewHandle64NVX");
    if (!h && ngx_phase) ngx_mem.zero++;
    return h;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_cumod(VkDevice d, const VkCuModuleCreateInfoNVX *i, const VkAllocationCallbacks *a,
                                                 VkCuModuleNVX *m) {
    VkResult r = ((PFN_vkCreateCuModuleNVX)ngxr_cumod)(d, i, a, m);
    ngx_mem_note(r, 0, "vkCreateCuModuleNVX");
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL ngxw_cufn(VkDevice d, const VkCuFunctionCreateInfoNVX *i, const VkAllocationCallbacks *a,
                                                VkCuFunctionNVX *f) {
    VkResult r = ((PFN_vkCreateCuFunctionNVX)ngxr_cufn)(d, i, a, f);
    ngx_mem_note(r, 0, "vkCreateCuFunctionNVX");
    return r;
}
static const struct { const char *name; PFN_vkVoidFunction w; PFN_vkVoidFunction *real; } ngx_mem_tab[] = {
    {"vkGetImageViewAddressNVX", (PFN_vkVoidFunction)ngxw_vaddr, &ngxr_vaddr},
    {"vkGetImageViewHandleNVX", (PFN_vkVoidFunction)ngxw_vh, &ngxr_vh},
    {"vkGetImageViewHandle64NVX", (PFN_vkVoidFunction)ngxw_vh64, &ngxr_vh64},
    {"vkCreateCuModuleNVX", (PFN_vkVoidFunction)ngxw_cumod, &ngxr_cumod},
    {"vkCreateCuFunctionNVX", (PFN_vkVoidFunction)ngxw_cufn, &ngxr_cufn},
    {"vkAllocateMemory", (PFN_vkVoidFunction)ngxw_alloc, &ngxr_alloc},
    {"vkCreateBuffer", (PFN_vkVoidFunction)ngxw_cbuf, &ngxr_cbuf},
    {"vkCreateImage", (PFN_vkVoidFunction)ngxw_cimg, &ngxr_cimg},
    {"vkBindBufferMemory", (PFN_vkVoidFunction)ngxw_bbuf, &ngxr_bbuf},
    {"vkBindImageMemory", (PFN_vkVoidFunction)ngxw_bimg, &ngxr_bimg},
    {"vkBindBufferMemory2", (PFN_vkVoidFunction)ngxw_bbuf2, &ngxr_bbuf2},
    {"vkBindBufferMemory2KHR", (PFN_vkVoidFunction)ngxw_bbuf2, &ngxr_bbuf2},
    {"vkBindImageMemory2", (PFN_vkVoidFunction)ngxw_bimg2, &ngxr_bimg2},
    {"vkBindImageMemory2KHR", (PFN_vkVoidFunction)ngxw_bimg2, &ngxr_bimg2},
    {"vkGetBufferDeviceAddress", (PFN_vkVoidFunction)ngxw_bda, &ngxr_bda},
    {"vkGetBufferDeviceAddressKHR", (PFN_vkVoidFunction)ngxw_bda, &ngxr_bda},
    {"vkGetBufferDeviceAddressEXT", (PFN_vkVoidFunction)ngxw_bda, &ngxr_bda},
};
static int ngx_count_on(void);
static PFN_vkVoidFunction ngx_hook(const char *name, PFN_vkVoidFunction real) {
    if (!real) return real;
    for (size_t i = 0; i < sizeof ngx_mem_tab / sizeof ngx_mem_tab[0]; i++)
        if (!strcmp(name, ngx_mem_tab[i].name)) {
            if (!*ngx_mem_tab[i].real) *ngx_mem_tab[i].real = real;
            return ngx_mem_tab[i].w;
        }
    if (strncmp(name, "vkCmd", 5) || !ngx_count_on()) return real;
    __atomic_fetch_add(&ngx_asked, 1, __ATOMIC_RELAXED);
    for (size_t i = 0; i < sizeof ngx_tab / sizeof ngx_tab[0]; i++)
        if (!strcmp(name, ngx_tab[i].name)) {
            if (!*ngx_tab[i].real) *ngx_tab[i].real = real;
            return ngx_tab[i].w;
        }
    size_t n = strlen(ngx_uncounted), k = strlen(name);
    if (!strstr(ngx_uncounted, name) && n + k + 2 < sizeof ngx_uncounted)
        snprintf(ngx_uncounted + n, sizeof ngx_uncounted - n, "%s%s", n ? " " : "", name);
    return real;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ngx_gdpa(VkDevice d, const char *name) {
    return ngx_hook(name, vkGetDeviceProcAddr(d, name));
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL ngx_gipa(VkInstance i, const char *name) {
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)ngx_gdpa;
    return ngx_hook(name, vkGetInstanceProcAddr(i, name));
}
static int ngx_count_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = cfg_get("REKARINA_NGX_COUNT");
        on = v && atoi(v) > 0;
    }
    return on;
}

// taa = dlss on a card where DLSS cannot run (AMD, Intel, a GeForce GTX, an NVIDIA driver without NGX, a missing model
// file): AMD FSR, which runs on any card, takes its place. Until 2026-11-15 the DLSS / DLAA switch then did nothing, and
// the DLSS mode still made the scene smaller (frame_rate.c scene_share): a soft picture. The launcher writes
// taa = fsr3 for such cards, but "Reset all settings" (taa unset) and an ini older than its presets ask for DLSS.
static int dlss_answer = -1;   // NGX's answer here (dlss_init ran: dlaa on at start, taa not fsr3 / fsr1); -1 none

// REKARINA_FSR3_OWN unset (auto) on Windows: FSR 3.1 as the runtime's own passes on a card of 4.5 GiB of its own video
// memory or less, AMD's library elsewhere. The library asks for one 256 MiB block when it makes its context: a
// tester's GTX 1060 3GB (2.0.10-rc.18, 960x540 to 1280x720, its budget 2.4 GB) had it refused again and again, and
// every refusal sent the texture cache into giving memory back as at a full budget, while the frame went without
// FSR. The own passes make their images at the output's size (195 MiB at 2560x1440, about a quarter of that at
// 1280x720) as separate allocations; FSR 4 needs an RDNA 4 card, none of which is that small. Linux keeps its own
// order (vk_dlaa_init). 0 and 1 choose.
double vk_mem_card_gib(void);   // vk_memory.c: the card's own video memory, 0 on an integrated GPU, -1 before the device
static int fsr3_own_small(void) {
#ifdef _WIN32
    const char *e = cfg_get("REKARINA_FSR3_OWN");
    if (e && *e && strcmp(e, "auto")) return 0;   // set: the caller's rule
    double gib = vk_mem_card_gib();
    if (!(gib > 0 && gib <= 4.5) || !vk_fsr3own_ready()) return 0;
    rt_log("dlaa: FSR 3.1 as the runtime's own passes on a card of %.1f GiB: AMD's library asks for one 256 MiB block "
           "for its context (REKARINA_FSR3_OWN=0: the library)", gib);
    return 1;
#else
    return 0;
#endif
}

void vk_dlaa_init(void) {
    if (vk_dlaa_wanted() && fsr1()) {   // nothing to load: the shaders are the runtime's own
        N.available = 1;
        rt_log("dlaa: the upscaler is AMD FSR 1 (spatial, EASU + RCAS)");
        return;
    }
    if (vk_dlaa_wanted() && fsr3()) {
        const char *oe = cfg_get("REKARINA_FSR3_OWN");
        own3 = oe && *oe && strcmp(oe, "auto") ? rt_knob("FSR3_OWN", "0") && vk_fsr3own_ready() : fsr3_own_small();
        N.available = own3 || vk_ffx_load();
        // no AMD library here (always so on Linux without the Linux FSR 4 one, vk_ffx_load): FSR 3.1's own passes
        if (!N.available && vk_fsr3own_ready()) own3 = N.available = 1;
#ifndef _WIN32
        if (!N.available) {   // not even those (a device without what they need, vk_fsr3own.c init): FSR 1, the runtime's own shaders
            fsr3_on = 0, fsr1_on = 1, N.available = 1;
            rt_log("dlaa: the upscaler is AMD FSR 1 (spatial, EASU + RCAS): no Linux FSR 4 runs here (vk_ffx.cpp) and FSR 3.1's own passes cannot run (vk_fsr3own.c)");
            return;
        }
#endif
        rt_log("dlaa: the temporal upscaler is AMD FSR%s", own3 ? " 3.1 as the runtime's own passes (vk_fsr3own.c)"
                                                           : N.available ? "" : ", which is missing: the game's own scaling");
        return;
    }
    dlss_init();
    if (vk_dlaa_wanted()) dlss_answer = N.available;   // before FSR may take its place below
    if (vk_dlaa_wanted() && !N.available && fsr3_own_small()) {   // a small card: the own passes, not the library
        fsr3_on = 1, own3 = 1, N.available = 1;
        rt_log("dlaa: DLSS cannot run here: AMD FSR 3.1 as the runtime's own passes (vk_fsr3own.c) takes its place");
    } else if (vk_dlaa_wanted() && !N.available && vk_ffx_load()) {
        fsr3_on = 1, N.available = 1;
        rt_log("dlaa: DLSS cannot run here: AMD FSR takes its place");
    }
    // AMD's library missing or refused (a damaged install): FSR 3.1's own passes. On Linux only for frame generation,
    // which needs motion vectors: there the device's own stays FSR 1 below (cheaper on a handheld; FSR 3.1 runs when
    // chosen, taa = fsr3), as menu.cpp taa_in_effect names it
#ifdef _WIN32
    else if (vk_dlaa_wanted() && !N.available && vk_fsr3own_ready()) {
#else
    else if (vk_dlaa_wanted() && !N.available && fg_asked() && vk_fsr3own_ready()) {
#endif
        fsr3_on = 1, own3 = 1, N.available = 1;
        rt_log("dlaa: DLSS cannot run here: AMD FSR 3.1 as the runtime's own passes (vk_fsr3own.c) takes its place");
    }
#ifndef _WIN32
    // Linux on a card without DLSS: until 2.0.5-rc.8 the switch and the mode did nothing there (an RX 9070 XT under
    // CachyOS: "FSR / upscaling in the menu does nothing"); the menu offers FSR 1 in their place (menu.cpp rows_upscale)
    else if (vk_dlaa_wanted() && !N.available) {
        fsr1_on = 1, N.available = 1;
        rt_log("dlaa: DLSS cannot run here and FSR 3 and 4 do not run on Linux: AMD FSR 1 (spatial) takes its place");
    }
#endif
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
    // (an ASCII folder: ngx_folder)
    char dir[PLAT_PATH_MAX], folder[PLAT_PATH_MAX];
    wchar_t wdir[PLAT_PATH_MAX];
    char *cut = plat_exe_path(dir, sizeof dir) ? plat_last_sep(dir) : NULL;
    if (cut) *cut = 0, ngx_folder(dir, folder, sizeof folder);
    if (!cut || !utf8_to_wide(folder, wdir, PLAT_PATH_MAX)) {
        rt_log("dlaa: cannot name the executable's folder for NGX: DLAA off");
        return;
    }
#endif
    const VkCtx *c = vk_ctx();
    // The folder NGX looks for NVIDIA's libraries in, besides the application's (which it finds itself), and its log
    const wchar_t *paths[1] = {wdir};
    NgxCommonInfo info;
    memset(&info, 0, sizeof info);
    info.paths.path = paths, info.paths.len = 1;
#ifdef _WIN32
    int nlog = rt_knob("NGX_LOG", "0");
    const void *pinfo = nlog ? &info : NULL;   // (the application's folder is the one NGX looks in anyway)
#else
    int nlog = rt_knob("NGX_LOG", "1");
    const void *pinfo = &info;
#endif
    if (nlog) info.log.cb = ngx_log_line, info.log.min_level = 1;   // NVSDK_NGX_LOGGING_LEVEL_ON
    // NGX's Vulkan functions through ngx_gipa / ngx_gdpa (ngx_hook): its memory calls counted, its commands too with
    // REKARINA_NGX_COUNT. REKARINA_NGX_GETTERS=0: the loader's, as before.
    int wrap = rt_knob("NGX_GETTERS", "1") || ngx_count_on();
    NgxResult r = N.init(NGX_APP_ID, wdir, c->instance, c->phys, c->device, wrap ? ngx_gipa : vkGetInstanceProcAddr,
                         wrap ? ngx_gdpa : vkGetDeviceProcAddr, NGX_VERSION_API, pinfo);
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
    N.capsp = caps;
    rt_log("dlaa: NGX up; DLSS %s%s", avail ? "available" : "NOT available (is " DLSS_MODEL " next to the executable?)",
           driver ? "; the driver needs an update" : "");
    if (N.available) dlss5_probe(caps);   // DLSS 5, with NVIDIA's file beside the executable (vk_dlss5.inc)
    if (vk_ngxfg_wanted() && caps) {
        int fga = 0, fgdrv = 0;
        unsigned mx = 0;
        p_geti(caps, "FrameGeneration.Available", &fga);
        p_geti(caps, "FrameGeneration.NeedsUpdatedDriver", &fgdrv);
        if (!p_getu(caps, "DLSSG.MultiFrameCountMax", &mx)) mx = 1;
        // the menu's multiplier goes to 4x (vk_dlssg.c mult_wanted): at most three generated frames
        FG.max = fga && N.available ? (mx > 3 ? 3 : mx < 1 ? 1 : (int)mx) : 0;
        rt_log("ngxfg: DLSS Frame Generation through NGX %s%s", fga ? "available" : "NOT available (is " DLSSG_MODEL
               " next to the executable? an RTX 40 or 50 card?)", fgdrv ? "; the driver needs an update" : "");
        if (FG.max) rt_log("ngxfg: up to %dx (MultiFrameCountMax %u)", FG.max + 1, mx);
#ifdef _WIN32
        else vk_fg_take_over("NGX's frame generation is not available");   // AMD's, as for Streamline (vk_dlssg.c)
#endif
    }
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
        guess = hw_pol.rtx && res_dlss_model_present();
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
enum { PRIVATE_BLOOM_TARGET_COUNT = 16, PRIVATE_POST_TARGET_COUNT = 22 };
struct PrivateBloomTarget {
    VkImage image;
    VkImageView view;
    VmaAllocation allocation;
    uint32_t width, height;
    VkFormat format;
};
typedef struct { double vp[16]; int valid; } ProjectionHistory;
enum SceneEvaluation { EVALUATE_NORMAL, EVALUATE_PREBLOOM };

static struct {
    VkExecTarget color, depth;   // the armed pair, valid in the frame it was armed
    int armed, done, gbuf;       // this frame: armed on the light target, DLAA ran, the G-buffer was drawn
    int ended, up;               // this frame: the scene is drawn (jitter over), DLSS wrote the scaled output
    int prebloom_active, early_attempted, bloom_seen, bloom_written;
    int dof_next, dof_started, dof_discarded;
    struct BloomGuestSubresource {
        uint32_t image_serial, level, layer;
    } bloom_guest_subresources[PRIVATE_POST_TARGET_COUNT];
    VkImage tonemapped, packed;
    SceneReplay replay;
    SceneReplayKey capture_key;
    VkImage capture_source, capture_copy;
    uint64_t capture_copy_address;
    // A checked scaler output can be the final picture if nothing writes it again before the encode.
    VkImage clean_output;
    uint64_t clean_output_address;
    int capture_hdr;
    uint32_t tonemap_serial, packed_serial;
    const VkTexImage *stock_pack, *stock_output;
    uint64_t hl_generation;
    // Present validates the submitted frame and HUD-less generation after replay resets.
    struct {
        SceneReplayKey key;
        uint64_t hudless_generation;
        VkImage target, copy;
        uint64_t target_address, copy_address;
        const char *rejection;
        int hdr;
    } coverage;
    struct Size {                // a DLSS feature and its work images per scene size (dynamic resolution flips it)
        uint32_t w, h, ow, oh;   // render size, output size
        struct PrivateBloomTarget bloom_targets[PRIVATE_POST_TARGET_COUNT], dof_color, dof_depth, dof_pyramid;
        VkImage out, mv, tonemap;
        VkImageView tonemap_view;
        VmaAllocation tonemap_mem;
        VkFormat tonemap_format;
        VmaAllocation out_mem, mv_mem;
        VkImageView out_view, mv_view;
        VkImage sharp;           // the output sharpened before the HUD (sharpen_out), made at its first use
        VmaAllocation sharp_mem;
        VkImageView sharp_view;
        int sharp_failed;        // it could not be made: the output goes unsharpened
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
    int scene_full;              // the last evaluation's scene was the picture's size: no upscaling texture bias (dlss_mode)
    uint64_t last_addr;          // last_color's storage address and image serial (target_changed)
    uint32_t last_serial;
    NgxParam *params;
    int failed, reset;
    int paused, pause_load, fails;   // dl_pause: the game's own scaling until the next try; failures since one worked
    uint64_t pause_until_ns;
    uint64_t pause_frame;            // gfx_counters.frames at the refusal (retry_safe: no try within RETRY_FRAMES)
    int pause_final;                 // retry_safe: not NGX's out of memory: no try until a DLSS setting changes
    NgxResult feat_res;          // NGX's answer to the last feature creation (feature_make)
    int early_full;              // the pause screens' full-size feature was made
    uint64_t evals, frames_missed;
    uint32_t jw, jh, ev_w, ev_h, ev_ow, ev_oh;
    uint64_t prebloom_evals;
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
    p_scene_projection projection;
    SceneProjection projection_history;
    uint64_t projection_history_frame;
    int projection_conflict, projection_resolved;
    uint64_t dof_rejected_owner, dof_rejected_generation, dof_retry_frame;
    uint32_t cam_size, cam_vp;   // its size and the offset of its view-projection rows
    // OoT: this frame's scene contexts of light-target draws (vk_dlaa_draw); bytes: the block's first OCAM_BYTES as a
    // draw of it saw them (have), for an evaluation that no longer finds the block in the snapshot (mv_pass)
    struct { uint64_t addr; uint32_t n, have; float bytes[44]; } views[8];
    int nviews;
    int cam_taken;               // an evaluation took this frame's camera since the last present (views_reset)
    // frames without a camera (mv_none): no scene context seen, or its snapshot copy gone; cam_saved: evaluations that
    // took the camera from a draw's copy because the snapshot had lost it
    uint64_t cam_none_seen, cam_none_snap, cam_saved;
    // presents that found scene contexts already collected after the frame's evaluation: the next frame's scene was
    // replayed before this frame's present (the game submits it first), and a reset there wiped its camera
    uint64_t cam_early;
    // frames without a camera that held the last one (mv_pass, CAM_HOLD): cam_held in a row now, cam_holds in all
    int cam_held;
    uint64_t cam_holds;
    // since the last reset of the scene contexts (views_reset), for the "no camera" line: a draw into the scene depth
    // was seen (sd_same), a draw into another D32 depth target of a scene's width (sd_other)
    int sd_same, sd_other;
    // scene contexts of draws into another depth target of the last evaluation's size, by draws (vk_dlaa_draw): the
    // camera of a frame whose scene went there alone (mv_pass); cam_alt: evaluations that took it
    uint64_t alt_addr[4];
    uint32_t alt_n[4];
    int nalt;
    uint64_t cam_alt;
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
    uint64_t cuts;               // of the "no camera" resets: camera cuts (camera_cut)
    uint64_t out_addr;           // the storage of the game's output picture, where DLSS ran at the scaling dispatch
    // DLAA's picture past the game's anti-aliasing and scaler (past_scaler): the scaler's compute shader, learnt from the
    // frame before (the last dispatch of the frame that wrote a picture of the scene's size), and this frame's
    const GfxShader *past_cs, *past_seen;
    int past_wait;               // this frame's picture (pic) waits for the scaler's dispatch
    uint64_t past_done, past_missed;   // frames the scaler's dispatch took DLAA's picture / evaluated frames it did not
    uint64_t past_stale;               // of the missed: the light target drawn into after DLSS ran (past_stale_pass)
    VkImage pic;                 // the picture the last evaluation showed (DLSS's output or its sharpened copy), pic_w x pic_h
    uint32_t pic_w, pic_h;
    uint64_t at_dispatch, at_pass;   // evaluations by where they ran (vk_dlaa_dispatch / vk_dlaa_pass)
    int on;                      // the dlaa setting, read at each present (the menu switches it live)
    int preset, preset_dirty;    // the DLSS model features are created with (preset_value); a change pending
    VkExecTarget ids;            // this frame's G-buffer target 0 (object classes in green), valid with ids_ok
    int ids_ok;
    unsigned cfg_seen;           // cfg_version when preset was read
    uint64_t last_eval_ns;       // plat_now_ns of the previous evaluation (FrameTimeDeltaInMsec)
    VkFfxImage fg_depth, fg_mv;  // the last evaluation's depth and motion vectors, for frame generation
    VkImageView fg_depth_view, fg_mv_view;
    VkDlaaCamera fg_cam;         // this frame's camera (mv_pass), fg_cam_ok when known; fg_cam_any: filled once
    int fg_cam_ok, fg_cam_any;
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

static struct {
    SceneReplay replay;
    int hudless;
    SceneUiAlpha coverage;
} sealed_scene;

static uint64_t replay_submission_frame(void) {
    return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
}

static int replay_scene_live(void) {
    return !D.projection_conflict && scene_replay_matches(D.replay.key,
        (SceneReplayKey){replay_submission_frame(), D.projection.sample.token});
}

static void replay_scene_start(void) {
    if (replay_scene_live()) return;
    D.replay = (SceneReplay){.key = {replay_submission_frame(), D.projection.sample.token},
        .rw = D.color.width, .rh = D.color.height,
        .uw = D.color.width, .uh = D.color.height,
        .light = D.color.img ? D.color.img->serial : 0};
}

static void replay_scene_complete(const VkExec *ex, const VkExecTarget *target) {
    if (!replay_scene_live() || !target->img) return;
    D.replay.completed = 1;
    D.replay.output = target->img->serial;
    if (ex->interface_coverage) {
        D.clean_output = target->image;
        D.clean_output_address = target->img->addr;
    }
}

void vk_dlaa_seal_scene(uint64_t frame, VkImage guest, VkImage source, uint32_t serial) {
    sealed_scene.replay = D.replay.key.frame == frame && !D.projection_conflict ?
        D.replay : (SceneReplay){.key.frame = frame};
    int direct = scene_replay_direct_present(&sealed_scene.replay, serial);
    if (direct) {
        sealed_scene.replay.completed = 1;
        sealed_scene.replay.output = sealed_scene.replay.window = serial;
    }
    // Match the checked output directly or carry the capture through the verified guest encode.
    int source_matches = source && (source == D.capture_source ||
        (source == guest && source == D.capture_copy));
    sealed_scene.hudless = !direct && source_matches && sealed_scene.replay.completed && D.capture_hdr == vk_hdr_active() &&
        scene_replay_matches(sealed_scene.replay.key, D.capture_key);
    if (source_matches) sealed_scene.replay.window = serial;
    int coverage_matches = scene_replay_matches(sealed_scene.replay.key, D.coverage.key) &&
        (source == D.coverage.target || source == D.coverage.copy);
    int empty = coverage_matches && D.clean_output && D.clean_output == D.capture_source;
    sealed_scene.coverage = scene_replay_ui_alpha(sealed_scene.hudless, D.coverage.rejection != NULL,
        empty, coverage_matches && !empty);
    if (vk_interface_coverage_enabled()) {
        const char *reason = direct ? "scene already composited" :
            !sealed_scene.replay.completed ? "no completed scene" :
            D.coverage.rejection ? D.coverage.rejection :
            !sealed_scene.hudless ? "no matching HUD-less checkpoint" :
            !sealed_scene.coverage ? "no coverage for present source" : NULL;
        static const char *previous;
        static uint64_t last_log;
        if (reason != previous && (vk_dlaa_pathlog() || !last_log || frame - last_log >= 120)) {
            rt_log("interface coverage: frame %llu %s%s", (unsigned long long)frame,
                   reason ? "withheld: " : "ready to fit", reason ? reason : "");
            previous = reason;
            last_log = frame;
        }
    }
    if (vk_dlaa_pathlog())
        rt_log("PATHLOG scene seal f %llu key %llu/%llu route %d complete %d source match %d hudless %d coverage %d | tonemap %u packed %u output %u present %u",
               (unsigned long long)frame, (unsigned long long)sealed_scene.replay.key.frame,
               (unsigned long long)sealed_scene.replay.key.view, (int)sealed_scene.replay.route,
               sealed_scene.replay.completed, source_matches, sealed_scene.hudless, sealed_scene.coverage != SCENE_UI_ALPHA_NONE,
               sealed_scene.replay.tonemap, sealed_scene.replay.packed, sealed_scene.replay.output, serial);
}

int vk_dlaa_fg_hudless(uint64_t frame, VkImage *img, VkImageView *view, uint32_t *w, uint32_t *h, VkFormat *fmt) {
    int n = __atomic_exchange_n(&D.hl_fresh, 0, __ATOMIC_ACQ_REL);
    if (!n) return 0;
    if (n > 1) D.hl_ahead++;
#ifdef GAME_OOT
    if ((vk_dlaa_prebloom_enabled() || vk_interface_coverage_enabled()) &&
        (sealed_scene.replay.key.frame != frame || !sealed_scene.hudless)) return 0;
#else
    (void)frame;
#endif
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

static int dl_active(void) { return N.available && !D.failed && D.on && !D.paused; }
int vk_dlaa_active(void) { return dl_active(); }
static int deferred;   // a scene-size G-buffer was seen: the deferred shape

static void dl_fail(const char *what, NgxResult r) {
    rt_log("dlaa: %s failed (%08x): DLAA off for this run", what, (unsigned)r);
    D.failed = 1;
    D.projection_history.token = 0;
    scene_projection_feedback(NULL, 0, 0, 0);
}

// A DLSS feature (or its work images, or FSR 3.1's context) that could not be made: a 4 GB RTX 3050 was refused it in
// about half of its runs, at the first scene or later at another output size (2026-11-22/23), and dl_fail then left the
// game's own scaling of its 960x540 scene for the rest of the run, the "grainy" picture, also from the middle of a
// session on. NGX's answer is logged (13 in the low bits is FAIL_OutOfGPUMemory); the frames take the game's own path
// (dl_active is 0) until the next try, DL_TRIES of them after 1, 2, 4, 8 and 16 s and then every 30 s, or sooner after
// the next loading screen. Before a try the texture cache gives memory back (vk_mem_give_back). DLSS's first frames
// after a pause are not jittered (D.hold), so a try that fails again shows no shake. REKARINA_DLSS_RETRY=0: dl_fail.
#define DL_TRIES 12
// DEBUG-DLSSRELOAD: REKARINA_DLSS_RELOAD=1: at each loading screen every DLSS feature and its images are freed
// (vk_dlaa_frame), so the scene's first frame after it makes the feature again, under the pressure of a map's arrival:
// one creation a map change instead of one a run (the second report's loss came at such a creation, the one right
// after NGX had refused one). =2: also a refused creation is tried again in the next frame instead of after the pause.
// =3: the scene's creation waits 6 s into the scene (the memory full), unless the last one was refused: then it is
// tried in the scene's first frame, after the loading screen, as when the loss came.
static int reload_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *v = cfg_get("REKARINA_DLSS_RELOAD");
        m = v ? atoi(v) : 0;
    }
    return m;
}
static int reload_quick;   // DEBUG-DLSSRELOAD =2: the next frame's try was given (until a creation is made)
static int reload_refused;   // DEBUG-DLSSRELOAD =3: NGX refused the last creation
// Longshot 3.2 (refs/longshot-now, its DLSS retry) tries a refused creation again only when NGX said out of GPU memory,
// never at once (600 frames later), and leaves DLSS off for any other answer until a setting changes. Ours tried
// any answer again, in the scene's first frame after a loading screen even when the refusal was a frame before it:
// the second report's loss came at such a try (bad00002, then made at the loading screen's end, then "write
// invalid at 0"). REKARINA_DLSS_RETRY_SAFE=1 (default) takes Longshot's rule for those two; =0 as before.
#define RETRY_FRAMES 600
static int retry_safe(void) {
    static int on = -1;
    if (on < 0) on = rt_knob("DLSS_RETRY_SAFE", "1");
    return on;
}
// mem: the creation was refused for want of video memory: NGX's FAIL_OutOfGPUMemory, or FSR's context refused with
// FFX_API_RETURN_ERROR_RUNTIME_ERROR or _MEMORY (vk_ffx_create_refused), which a driver refusing an allocation gives.
// Such a refusal is tried again after the texture cache gives memory back; any other is final until a setting changes
// (retry_safe). FSR's refusal was final too until 2.0.10: a 3 GB card, its memory over the budget by the time the scene
// came, had the native-size context of the Native AA it chose refused in four of its five runs (2.0.6 to 2.0.9), and
// the game's own picture for the rest of each session.
static void dl_pause_mem(const char *what, NgxResult r, int mem) {
    D.fails++;
    if (D.fails > DL_TRIES || !rt_knob("DLSS_RETRY", "1")) {
        dl_fail(what, r);
        return;
    }
    int s = D.fails <= 5 ? 1 << (D.fails - 1) : 30;
    D.paused = 1, D.pause_load = 0;
    D.projection_history.token = 0;
    scene_projection_feedback(NULL, 0, 0, 0);
    D.pause_until_ns = plat_now_ns() + (uint64_t)s * 1000000000ull;
    if (reload_mode() == 2 && !reload_quick) D.pause_until_ns = plat_now_ns(), reload_quick = 1;   // DEBUG-DLSSRELOAD
    int oom = mem;
    D.pause_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    D.pause_final = retry_safe() && !oom;
    if (D.pause_final) {
        rt_log("dlaa: %s failed (%08x, not an out of GPU memory answer): the game's own scaling until a DLSS setting "
               "changes", what, (unsigned)r);
        return;
    }
    vk_mem_give_back(oom ? "DLSS or FSR (out of GPU memory)" : "DLSS", 256ull << 20);
    rt_log("dlaa: %s failed (%08x%s): the game's own scaling until it is tried again in %d s or after the next loading "
           "screen (try %d of %d)", what, (unsigned)r, oom ? ", out of GPU memory" : "", s, D.fails + 1, DL_TRIES + 1);
}
static void dl_pause(const char *what, NgxResult r) {
    dl_pause_mem(what, r, ((unsigned)r & 0xFFF00000u) == 0xBAD00000u && ((unsigned)r & 0xFFFFF) == 13);
}

static void dl_resume_check(void) {   // vk_dlaa_frame, while paused
    int no_scene = perf_scene_frames_ago() >= 30;   // a loading screen (vk_texture.c)
    if (no_scene) D.pause_load = 1;
    if (D.pause_final) return;   // retry_safe: until a DLSS setting changes (vk_dlaa_frame)
    if (retry_safe() && __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) - D.pause_frame < RETRY_FRAMES) return;
    if (plat_now_ns() < D.pause_until_ns && !(D.pause_load && !no_scene)) return;
    D.paused = 0;
    rt_log("dlaa: DLSS is tried again (%s)", D.pause_load && !no_scene ? "a loading screen ended" : "its pause is over");
    D.reset = 1, D.cam_prev_ok = 0, D.jit_ok = D.jit_used = D.armed = D.done = D.gbuf = D.ended = D.up = 0;
    D.hold = 4;   // the try's frames unjittered
}

static int image2d_levels(uint32_t w, uint32_t h, uint32_t levels, VkFormat f, VkImageUsageFlags usage,
                          VkImage *img, VmaAllocation *mem, VkImageView *view) {
    const VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = f,
                            .extent = {w, h, 1}, .mipLevels = levels, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateImage(c->vma, &ii, &ai, img, mem, NULL) != VK_SUCCESS) return 0;
    VkImageAspectFlags aspect = f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = f,
                                .subresourceRange = {aspect, 0, levels, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, view) == VK_SUCCESS;
}

static int image2d(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags usage, VkImage *img, VmaAllocation *mem,
                   VkImageView *view) {
    return image2d_levels(w, h, 1, f, usage, img, mem, view);
}

static void destroy_private_target(const VkCtx *c, struct PrivateBloomTarget *t) {
    if (t->view) vkDestroyImageView(c->device, t->view, NULL);
    if (t->image) vmaDestroyImage(c->vma, t->image, t->allocation);
    *t = (struct PrivateBloomTarget){0};
}

static void skin_pose_forget(const struct Size *e);   // REKARINA_SKIN_MOTION (end of file)

static void free_size(struct Size *e) {
    const VkCtx *c = vk_ctx();
    vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();   // a third scene size: the evicted images may still be in flight
    for (unsigned i = 0; i < PRIVATE_POST_TARGET_COUNT; i++) destroy_private_target(c, &e->bloom_targets[i]);
    destroy_private_target(c, &e->dof_color);
    destroy_private_target(c, &e->dof_depth);
    destroy_private_target(c, &e->dof_pyramid);
    if (e->tonemap_view) vkDestroyImageView(c->device, e->tonemap_view, NULL);
    if (e->tonemap) vmaDestroyImage(c->vma, e->tonemap, e->tonemap_mem);
    if (e->out_view) vkDestroyImageView(c->device, e->out_view, NULL);
    if (e->mv_view) vkDestroyImageView(c->device, e->mv_view, NULL);
    if (e->sharp_view) vkDestroyImageView(c->device, e->sharp_view, NULL);
    if (e->sharp) vmaDestroyImage(c->vma, e->sharp, e->sharp_mem);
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
    skin_pose_forget(e);   // REKARINA_SKIN_MOTION: last frame's view distances may be the views just destroyed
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
#define CAM_HOLD 8           // play frames in a row without a camera that hold the last one (mv_pass)
_Static_assert(sizeof D.views[0].bytes == OCAM_BYTES, "a view's saved bytes are the block's first OCAM_BYTES");

// The frame's scene contexts (D.views, D.cam_addr): the threads that record draws add to them (vk_dlaa_draw), the
// evaluation reads and resets them.
static char views_lock;
static void views_take(void) {
    while (__atomic_test_and_set(&views_lock, __ATOMIC_ACQUIRE)) _mm_pause();
}
static void views_give(void) { __atomic_clear(&views_lock, __ATOMIC_RELEASE); }

static void views_reset(void) {
    views_take();
    D.cam_addr = 0, D.nviews = 0, D.sd_same = D.sd_other = 0, D.nalt = 0;
    views_give();
}

// The bytes a draw saw of the scene context at addr; 0 when none was kept.
static int views_saved(uint64_t addr, float *out) {
    int ok = 0;
    views_take();
    for (int i = 0; i < D.nviews && !ok; i++)
        if (D.views[i].addr == addr && D.views[i].have) memcpy(out, D.views[i].bytes, OCAM_BYTES), ok = 1;
    views_give();
    return ok;
}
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
    VkResult r = vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &D.mv_pipe);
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

// A camera cut: a cutscene's next shot, or a turn or jump no history can follow. The reprojection alone never says so
// (inv4 fails only on a singular matrix), so DLSS, FSR and frame generation kept the last shot's history and moved it
// along as if the camera had flown there: a ghost of the last shot over the first frames of the next, and a generated
// frame that mixed both. The test (after the Longshot project's camera cut, read for its rule; our code): 75 points of
// this frame's view, 5 x 5 across the screen at 2, 8 and 32 units from the camera (the game's units are metres), are
// taken to last frame's screen through its view-projection. A point is seen when it lands on that screen at about the
// same depth (its clip w within 1.25 times). Fewer than 15 seen: a cut. Longshot measured this game's camera with the
// same points: a cutscene's next shot leaves 0 to 5 seen; the quick swing behind the hero (up to 60 degrees a frame)
// 25 to 36; a walk, a side step and the hookshot's pull nearly all. A cut is a turn of more than about 65 degrees in one
// frame or a jump of about 8 m along the view. cur_inv is the inverse of cur. REKARINA_DLSS_CUT=0: no test.
static int camera_cut(const double prev[16], const double cur[16], const double cur_inv[16], int *seen_out) {
    // the camera's centre: the one point the view-projection takes to (0, 0, z, 0)
    double c4[4];
    for (int r = 0; r < 4; r++) c4[r] = cur_inv[r * 4 + 2];
    *seen_out = -1;
    if (fabs(c4[3]) < 1e-12) return 0;   // no centre (not a perspective view): no test
    double C[3] = {c4[0] / c4[3], c4[1] / c4[3], c4[2] / c4[3]};
    static const double grid[5] = {-0.8, -0.4, 0.0, 0.4, 0.8}, dist[3] = {2.0, 8.0, 32.0};
    int seen = 0, tested = 0;
    for (int gy = 0; gy < 5; gy++)
        for (int gx = 0; gx < 5; gx++) {
            // a point of this pixel's ray: the middle of the depth range in every depth convention
            double n[4] = {grid[gx], grid[gy], 0.5, 1.0}, a[4];
            for (int r = 0; r < 4; r++) a[r] = cur_inv[r * 4] * n[0] + cur_inv[r * 4 + 1] * n[1] + cur_inv[r * 4 + 2] * n[2] + cur_inv[r * 4 + 3];
            if (fabs(a[3]) < 1e-12) continue;
            double dir[3] = {a[0] / a[3] - C[0], a[1] / a[3] - C[1], a[2] / a[3] - C[2]};
            double len = sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
            if (!(len > 1e-9)) continue;
            for (int k = 0; k < 3; k++) {
                double X[4] = {C[0] + dir[0] / len * dist[k], C[1] + dir[1] / len * dist[k], C[2] + dir[2] / len * dist[k], 1.0};
                double wc = cur[12] * X[0] + cur[13] * X[1] + cur[14] * X[2] + cur[15];
                if (!(wc > 1e-6)) continue;   // behind this camera (the ray's point was): not a test of the old one
                tested++;
                double px = prev[0] * X[0] + prev[1] * X[1] + prev[2] * X[2] + prev[3];
                double py = prev[4] * X[0] + prev[5] * X[1] + prev[6] * X[2] + prev[7];
                double pw = prev[12] * X[0] + prev[13] * X[1] + prev[14] * X[2] + prev[15];
                if (pw > 1e-6 && fabs(px) <= pw && fabs(py) <= pw && pw <= wc * 1.25 && pw * 1.25 >= wc) seen++;
            }
        }
    *seen_out = seen;
    return tested >= 60 && seen * 5 < tested;   // under a fifth (15 of 75)
}

// For the shadow mask's temporal filter (vk_maskfilter.c): the same view-projection and inverse.
void vk_dlaa_ocam_vp(const float *rows, double out[16]) { ocam_vp(rows, out); }
int vk_dlaa_inv4(const double m[16], double out[16]) { return inv4(m, out); }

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
    D.fg_cam_ok = D.fg_cam_any = 1;
}

// The pass, recorded through the recorder like the replay's own commands. 0: no camera this frame (the vectors stay
// zero and DLSS starts a new history). bias > 0 with this frame's G-buffer classes (D.ids) also writes e->mask, the
// bias mask (dlaa_mv.comp); *masked says whether it did.
static void skin_pose_note(const struct Size *e, int zfit, float jx, float jy);   // REKARINA_SKIN_MOTION (end of file)
static int mv_pass(VkExec *ex, struct Size *e, VkImageView zv, float jx, float jy, float bias, int *masked,
                   const float *projection_camera, ProjectionHistory *next) {
    *masked = 0;
    VkCommandBuffer cb = ex->cb;
    uint32_t w = e->w, h = e->h;
    VkDescriptorBufferInfo cam = {0};
    const float *cr = NULL;
    float saved[OCAM_BYTES / 4];
    float clean[OCAM_BYTES / 4];
    if (projection_camera) {
        if (!mv_init()) {
            D.mv_none++;
            e->chars_ok = e->dist_ok = 0;
            if (!next) D.cam_prev_ok = 0;
            D.fg_cam_ok = 0;
            return 0;
        }
        D.cam_held = 0;
        cr = projection_camera;
    } else {
        // A frame whose scene went into another depth target of its size alone (vk_dlaa_draw): the scene context most of
        // those draws bound. REKARINA_DLAA_CAM_ALT=0: such a frame has no camera, as before (a test).
        static int alt_on = -1;
        if (alt_on < 0) alt_on = rt_knob("DLAA_CAM_ALT", "1");
        if (alt_on && !D.cam_addr && !D.sd_same && D.nalt) {
            views_take();
            int best = 0;
            for (int k = 1; k < D.nalt; k++)
                if (D.alt_n[k] > D.alt_n[best]) best = k;
            D.cam_addr = D.alt_addr[best], D.cam_size = OCAM_BLOCK, D.cam_vp = 0;
            views_give();
            if (D.cam_alt++ < 8)
                rt_log("dlaa: the camera at frame %llu from the scene drawn into another depth target of its size (%llu so far)",
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), (unsigned long long)D.cam_alt);
        }
        int found = D.cam_addr && vk_usnap_find(D.cam_addr, D.cam_size == OCAM_BLOCK ? OCAM_BYTES : D.cam_size, 4, &cam);
        // OoT's camera is only read here (the shader gets the matrices from D.mvm): a block the snapshot lost since its draws
        // (a later write into its range drops the copy, vk_usnap_drop) is taken as a draw of it saw it
        int have_saved = !found && D.cam_addr && D.cam_size == OCAM_BLOCK && views_saved(D.cam_addr, saved);
        if (!mv_init() || !D.cam_addr || (!found && !have_saved)) {
            D.mv_none++;
            if (!D.cam_addr) D.cam_none_seen++;
            else if (!found) D.cam_none_snap++;
            static int hold_on = -1;
            if (hold_on < 0) hold_on = rt_knob("DLAA_CAM_HOLD", "1");
            int hold = hold_on && D.mv_ok == 1 && D.cam_prev_ok && D.fg_cam_any && D.cam_held < CAM_HOLD;
            if (D.cam_none_seen + D.cam_none_snap <= 8 && (!D.cam_addr || !found))
                rt_log("dlaa: no camera at frame %llu: %s (%llu such frames; scenes begun before the last frame's present %llu; "
                       "since the last evaluation draws into the scene depth %s, into another depth of a scene's width %s): %s",
                       (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                       !D.cam_addr ? "no draw into the scene depth bound a scene context since the last reset"
                                   : "the scene context's copy left the snapshot and no draw's copy was kept",
                       (unsigned long long)(D.cam_none_seen + D.cam_none_snap), (unsigned long long)D.cam_early,
                       D.sd_same ? "yes" : "no", D.sd_other ? "yes" : "no",
                       hold ? "the last camera held, zero motion, the history kept (REKARINA_DLAA_CAM_HOLD)" : "a new history");
            e->chars_ok = e->dist_ok = 0;
            if (hold) {
                // the last camera stays the previous one (cam_prev, cam_slot); frame generation gets it unmoved
                D.cam_held++, D.cam_holds++;
                VkDlaaCamera *c = &D.fg_cam;
                for (int i = 0; i < 16; i++) c->clip_to_prev_clip[i] = c->prev_clip_to_clip[i] = (i % 5 == 0) ? 1.0f : 0.0f;
                D.fg_cam_ok = 1;
                return 2;
            }
            D.cam_prev_ok = 0, D.fg_cam_ok = 0;
            return 0;
        }
        D.cam_held = 0;
        if (have_saved && D.cam_saved++ < 8)
            rt_log("dlaa: the camera at frame %llu from a draw's copy: the snapshot lost the scene context %#llx (%llu so far)",
                   (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), (unsigned long long)D.cam_addr,
                   (unsigned long long)D.cam_saved);
        // this frame's view-projection as the snapshot holds it, for the reprojection; kept as last frame's for the next
        cr = have_saved ? saved
             : D.cam_size == OCAM_BLOCK ? (const float *)vk_usnap_bytes(D.cam_addr, OCAM_BYTES)
                                        : (const float *)vk_usnap_bytes(D.cam_addr + D.cam_vp, 64);
        if (cr && D.cam_size == OCAM_BLOCK) cr = pj_clean(D.cam_addr, cr, clean);
    }
    double cur_vp[16], m[16], ci[16];
    int have_m = 0;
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
            static int cut_on = -1;
            if (cut_on < 0) cut_on = rt_knob("DLSS_CUT", "1");
            int seen;
            if (cut_on && camera_cut(D.cam_prev, cur_vp, ci, &seen)) {   // a new shot: zero motion, a new history
                have_m = 0;
                if (D.cuts++ < 40)
                    rt_log("dlaa: a camera cut at frame %llu (%d of 75 points of the view were on the last frame's screen): "
                           "the temporal history starts again (REKARINA_DLSS_CUT)",
                           (unsigned long long)__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), seen);
            }
        }
    }
    D.fg_cam_ok = 0;
    if (cr && have_m && D.cam_size == OCAM_BLOCK) fg_camera(cr, m);
    int s = D.cam_slot, had_prev = D.cam_prev_ok;
    if (!projection_camera && D.cam_size == CAM_BLOCK) {   // the whole block, for the per-object motion pass (the deferred engine's only)
        VkBufferCopy bc = {cam.offset, (VkDeviceSize)s * CAM_SLOT, CAM_BLOCK};
        vkCmdCopyBuffer(cb, cam.buffer, D.camb, 1, &bc);
        full_barrier(cb);
    }
    if (next) {
        next->valid = cr != NULL;
        if (cr) memcpy(next->vp, cur_vp, sizeof cur_vp);
    } else {
        D.cam_slot ^= 1, D.cam_prev_ok = cr != NULL;
        if (cr) memcpy(D.cam_prev, cur_vp, sizeof cur_vp);
    }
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
#ifdef GAME_OOT
    // REKARINA_SKIN_MOTION (docs/skin-motion.md): OoT's skinned draws over the camera's motion, from their last-frame
    // pose (vk_exec_draw.c, vk_skin_motion.inc). Off: vk_dlaa_model_motion is 0 and nothing here runs.
    if (vk_dlaa_model_motion() && D.cam_size == OCAM_BLOCK && cr) {
        uint64_t skin_token = projection_camera ? D.projection.sample.token : 0;
        if (vk_fg_pose_prepare(ex, D.cam_addr, D.depth.image, w, h, skin_token) && !D.reset &&
            vk_mvobj_execute_tok(ex, D.cam_addr, e->mv_view, zv, D.depth.format, w, h, skin_token))
            full_barrier(cb);
    }
#endif
    if (T.on > 0) T.cpu_mv += kern_now_ns() - c0;
    times_mark(cb, T_OBJ);
    if (T.on > 0) T.used[T.slot] = 1;   // the DLSS marks follow in evaluate
    vk_mvcheck_final(cb, ex->fence, e->mv, D.color.image, D.color.format, D.color.level, D.color.base_layer, w, h, jx, jy);
    D.mv_frames++;
    if (use) e->chars_cur ^= 1, e->chars_ok = 1, D.masked++;
    else e->chars_ok = 0;
    if (zfit && bias > 0) D.masked++;
    e->dist_cur ^= 1, e->dist_ok = zfit;
    skin_pose_note(e, zfit, jx, jy);   // REKARINA_SKIN_MOTION: returns at once when off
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
    VkResult r = vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &R.pipe);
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

// vk_backend.c: the submitting thread takes a submission's copies itself only while no jitter goes into them: the
// jitter reads the replay's bound state (VkExec), which is the submissions' before it.
int vk_dlaa_scene_jitter_live(void) {
    if (scene_projection_enabled()) return 0;
    sj_read();
    return SJ.mode == 2 && dl_active();
}

// vk_exec.c vk_exec_record, before the submission's mirror and uniform copies are taken.
void vk_dlaa_scene_jitter(VkExec *ex, const uint64_t *handles, int n) {
    sj_read();
    if (scene_projection_enabled()) {
        cj_restore_all();
        return;
    }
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
    if (scene_projection_enabled() || ex->scene_projection.sample.token) return;
    if (!D.jit_ok || D.ended || !ex->depth.image || ex->depth.image != D.jdepth) return;
    v->x += D.jx, v->y += D.jy;
    D.ux = D.jx, D.uy = D.jy, D.jit_used = 1;
}

static int scene_color(VkFormat f);

void vk_dlaa_scene_projection(const p_scene_projection *p) {
    if (vk_dlaa_pathlog())
        rt_log("PATHLOG   projection complete token %llx color %llu depth %llu", (unsigned long long)p->sample.token,
               (unsigned long long)p->color_serial, (unsigned long long)p->depth_serial);
    if (D.projection.sample.token && D.projection.sample.token != p->sample.token)
        D.projection_conflict = 1;
    if (!D.projection.sample.token) D.projection = *p;
}

void vk_dlaa_draw(VkExec *ex) {
    if (scene_projection_enabled() || !dl_active() || D.ended) return;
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
    if (!z->image || z->width < DLAA_SCENE_MIN_W || z->format != VK_FORMAT_D32_SFLOAT) return;
    // for the "no camera" line (mv_pass): plain stores, once a frame each, so the recording threads share the line
    if (D.jdepth && z->image != D.jdepth) {
        if (!D.sd_other) D.sd_other = 1;
        // The scene drawn into another depth target of the last evaluation's size: its scene context is kept aside for a
        // frame that draws nothing into the old one (mv_pass), where the game's scene went to a depth target of its own.
        // A player's RTX 5090 (2.0.10-rc.22, DLSS Quality, DLSS-G 2x) had 14 frames in the village with no draw into the
        // last frame's scene depth and draws into another one of the scene's width: each took the last camera with zero
        // motion and showed as a hitch the frame times did not.
        if (ex->ubo[0][0].size == OCAM_BLOCK && ex->ubo[0][0].addr && ex->color[0].image && scene_color(ex->color[0].format) &&
            z->width == D.fg_depth.width && z->height == D.fg_depth.height) {
            uint64_t a = ex->ubo[0][0].addr;
            views_take();
            int i = 0;
            while (i < D.nalt && D.alt_addr[i] != a) i++;
            if (i == D.nalt && D.nalt < 4) D.alt_addr[D.nalt] = a, D.alt_n[D.nalt++] = 0;
            if (i < D.nalt) D.alt_n[i]++;
            views_give();
        }
        return;
    }
    if (!D.sd_same) D.sd_same = 1;
    if (b->size == CAM_BLOCK && b->addr) D.cam_addr = b->addr, D.cam_size = CAM_BLOCK, D.cam_vp = 0x30;
    else if (ex->ubo[0][0].size == OCAM_BLOCK && ex->ubo[0][0].addr && ex->color[0].image &&
             scene_color(ex->color[0].format)) {   // OoT: the scene context most light-target draws use this frame
        uint64_t a = ex->ubo[0][0].addr;
        int i = 0, best = 0;
        // the count is one for the frame, whichever thread records the draw (vk_exec.c par_try); evaluate reads it
        // after the chunks are in
        views_take();
        while (i < D.nviews && D.views[i].addr != a) i++;
        if (i == D.nviews && D.nviews < 8) D.views[D.nviews].addr = a, D.views[D.nviews].have = 0, D.views[D.nviews++].n = 0;
        if (i < D.nviews) {
            // the block's camera as this draw sees it, at the 1st, 2nd, 4th, 8th ... draw of it: a few reads a frame,
            // the last from well inside the scene (the frame before's late draws may have bound the same block)
            uint32_t n = ++D.views[i].n;
            if (!(n & (n - 1)) && vk_usnap_read(a, D.views[i].bytes, OCAM_BYTES)) D.views[i].have = 1;
        }
        for (int k = 1; k < D.nviews; k++)
            if (D.views[k].n > D.views[best].n) best = k;
        D.cam_addr = D.views[best].addr, D.cam_size = OCAM_BLOCK, D.cam_vp = 0;
        views_give();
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
    if (scene_projection_enabled()) return;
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

static uint32_t jitter_phases(uint32_t w, uint32_t ow) {   // 8 x the area ratio, 16 to 72
    double r = w ? (double)ow / w : 1.0;
    uint32_t phases = (uint32_t)ceil(8.0 * r * r - 1e-6);
    return phases < 16 ? 16 : phases > 72 ? 72 : phases;
}

// Another scene target than last frame's: its history is from another picture, so it starts again (frame generation's
// too, through D.reset). A player's village sessions with DLSS-G at 4K counted 28 to 223 such changes where the Market
// on older builds had 2 to 5, and he saw hitches with frame generation at the same spots every time: the line says
// whether the game drew into other storage (another address) or the same storage got another image here (the same
// address, another serial).
static void target_changed(const VkExecTarget *t) {
    const VkTexImage *im = t->img;
    uint64_t a = im ? im->addr : 0;
    uint32_t s = im ? im->serial : 0;
    D.reset = 1, D.why[2]++;
    if (D.why[2] <= 40 || D.why[2] % 100 == 0)
        rt_log("dlaa: the scene target changed at frame %llu (%llu so far): storage %#llx -> %#llx, image serial %u -> %u, "
               "%ux%u format %d: the history starts again", (unsigned long long)__atomic_load_n(&gfx_counters.frames,
               __ATOMIC_RELAXED), (unsigned long long)D.why[2], (unsigned long long)D.last_addr, (unsigned long long)a,
               D.last_serial, s, t->width, t->height, (int)t->format);
    D.last_color = t->image, D.last_addr = a, D.last_serial = s;
}

static void next_jitter(uint32_t w, uint32_t ow) {
    if (scene_projection_enabled()) { D.jit_ok = 0; return; }
    static int nj = -1;
    if (nj < 0) nj = !rt_knob("DLAA_JITTER", "1");   // REKARINA_DLAA_JITTER=0: no jitter (test)
    uint32_t phases = jitter_phases(w, ow);
    uint32_t i = D.jframe++ % phases + 1;
    D.jx = halton(i, 2) - 0.5f, D.jy = halton(i, 3) - 0.5f;
    // The OoT scene's jitter (vk_dlaa_scene_jitter, REKARINA_DLAA_PJITTER mode 2) takes D.jx and D.jy without asking
    // jit_ok, so the switch zeroes the offset itself: a player's dlaa_jitter = 0 left that jitter on.
    if (nj) D.jx = D.jy = 0.0f;
    // Jitter only where the camera is known (vk_dlaa_draw), and not on OoT's frame: with it the picture went white
    // within seconds (no matter the motion vectors; without it the same frames look right), so DLSS there keeps its
    // history along the camera's motion but samples the same spot of each pixel.
    D.jit_ok = !D.hold && !nj && D.cam_size == CAM_BLOCK && !fsr1();   // FSR 1 keeps no history to fill
}

// DEBUG-FEATFLAGS: REKARINA_DLAA_FEAT_OR=<bits> adds NGX feature flags (4: the motion vectors include the jitter, 8: the
// depth is inverted); REKARINA_DLAA_FEAT_CLR=<bits> takes flags away (1: IsHDR, 64: AutoExposure)
static int dbg_feat_flags(void) {
    static int f = -1;
    if (f < 0) { const char *v = cfg_get("REKARINA_DLAA_FEAT_OR"); f = v ? atoi(v) : 0; }
    return f;
}
static int dbg_feat_clear(void) {
    static int f = -1;
    if (f < 0) { const char *v = cfg_get("REKARINA_DLAA_FEAT_CLR"); f = v ? atoi(v) : 0; }
    return f;
}

// The DLSS model (REKARINA_DLSS_PRESET, live): default takes NVIDIA's model per mode (evaluate: K for DLAA, Quality and
// Balanced, M for Performance, L for Ultra Performance), 0 here. A letter a..m takes that model in every mode: k pins
// K, j is the other transformer model, which NVIDIA describes as slightly less ghosting at the cost of extra flicker, e
// the older CNN model, cheaper on slower RTX cards. The value is an NVSDK_NGX_DLSS_Hint_Render_Preset (1 A ... 13 M),
// read when a feature is created; a change recreates the features (preset_check).
// On a card with under 7 GiB of its own video memory (cards of 4 and 6 GB, the line Texture quality's Automatic and the
// far shadow map take) default is E in every mode: a tester's RTX 3060 Laptop (6 GB, 2560x1440, 2.0.0-rc.4) crashed
// often and slowed down with K and ran stable with E at the same settings, and the transformer models cost such cards
// several times E's time a frame. In video memory the two are close (the Market at 1080p with DLAA on the RTX 5070: the
// driver holds about 30 MiB more outside the allocator with K, NGX's own allocations 81.5 against 54.2 MiB), so it is
// the card's time, not its memory, that E spares. A letter in the setting still takes that model on any card.
double vk_mem_card_gib(void);   // vk_memory.c: the card's own video memory, 0 on an integrated GPU, -1 before the device
static int preset_value(void) {
    const char *v = cfg_get("REKARINA_DLSS_PRESET");
    int c = v && v[0] && !v[1] ? v[0] | 0x20 : 0;
    if (c >= 'a' && c <= 'm') return c - 'a' + 1;
    static int small = -1, said;
    if (small < 0) {
        double gib = vk_mem_card_gib();
        if (gib < 0) return 0;   // no device yet: asked again
        small = gib > 0 && gib < 7.0;
        if (small && !said++)
            rt_log("dlaa: DLSS model E in every mode on this card (%.1f GiB of video memory, REKARINA_DLSS_PRESET=default; "
                   "k, j, m or l in the setting take those models)", gib);
    }
    return small ? 5 : 0;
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

// The feature's creation in a command buffer of its own (REKARINA_DLSS_OWN_CREATE, default on). NGX records the new
// feature's first commands into the command buffer it is given, and a creation that NGX refused could leave commands
// recorded before it gave up (on a 4 GB card under memory pressure: bad00002, a Vulkan allocation refused inside NGX).
// Recorded into the frame's command buffer, they went to the GPU with the frame. In its own command buffer a refused
// creation's commands are dropped unsubmitted; a made one's are queued at once, in queue order before the part being
// recorded (vk_sync.c vk_sync_submit_upload: through the submitter thread, behind every part queued before), and a full
// barrier in the frame's command buffer puts the frame's DLSS work after them. The command buffers are freed once
// their fence has signalled, looked at with the next creation; the CPU never waits for them. With all CR_N in flight
// (several sizes made in a few frames) the creation takes the frame's command buffer, as before.
// REKARINA_DLSS_OWN_CREATE=0: always the frame's command buffer, as before.
#define CR_N 4
static struct { VkCommandPool pool; VkCommandBuffer cb[CR_N]; VkFence fence[CR_N]; int slot; } CR;
int vk_sync_submit_upload(VkCommandBuffer cb, VkFence vkfence);   // vk_sync.c

static void create_reap(void) {
    const VkCtx *c = vk_ctx();
    for (int i = 0; i < CR_N; i++)
        if (CR.fence[i] && vkGetFenceStatus(c->device, CR.fence[i]) == VK_SUCCESS) {
            vkFreeCommandBuffers(c->device, CR.pool, 1, &CR.cb[i]);
            vkDestroyFence(c->device, CR.fence[i], NULL);
            CR.cb[i] = VK_NULL_HANDLE, CR.fence[i] = VK_NULL_HANDLE;
        }
}

static VkCommandBuffer create_cb(void) {   // VK_NULL_HANDLE: take the frame's
    static int on = -1;
    if (on < 0) on = rt_knob("DLSS_OWN_CREATE", "1");
    const VkCtx *c = vk_ctx();
    if (!on) return VK_NULL_HANDLE;
    if (!CR.pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                      .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, .queueFamilyIndex = c->gfx_family};
        if (vkCreateCommandPool(c->device, &pi, NULL, &CR.pool) != VK_SUCCESS) return CR.pool = VK_NULL_HANDLE, VK_NULL_HANDLE;
    }
    create_reap();
    int i = 0;
    while (i < CR_N && (CR.cb[i] || CR.fence[i])) i++;
    if (i == CR_N) return VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = CR.pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if (vkAllocateCommandBuffers(c->device, &ai, &CR.cb[i]) != VK_SUCCESS) return CR.cb[i] = VK_NULL_HANDLE, VK_NULL_HANDLE;
    if (vkBeginCommandBuffer(CR.cb[i], &bi) != VK_SUCCESS) {
        vkFreeCommandBuffers(c->device, CR.pool, 1, &CR.cb[i]);
        return CR.cb[i] = VK_NULL_HANDLE, VK_NULL_HANDLE;
    }
    CR.slot = i;
    return CR.cb[i];
}

static void create_drop(VkCommandBuffer cb) {   // a refused creation's command buffer, never submitted
    vkFreeCommandBuffers(vk_ctx()->device, CR.pool, 1, &cb);
    CR.cb[CR.slot] = VK_NULL_HANDLE;
    static int told;
    if (told++ < 8) rt_log("dlaa: the refused creation's command buffer is dropped without being submitted");
}

static int create_submit(VkCommandBuffer cb) {   // 1: queued
    const VkCtx *c = vk_ctx();
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f = VK_NULL_HANDLE;
    if (vkEndCommandBuffer(cb) != VK_SUCCESS || vkCreateFence(c->device, &fi, NULL, &f) != VK_SUCCESS) {
        create_drop(cb);
        return 0;
    }
    if (!vk_sync_submit_upload(cb, f)) {   // no submitter thread: in queue order under the queue lock
        VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
        vk_queue_lock();
        VkResult r = vkQueueSubmit(c->gfx_queue, 1, &si, f);
        vk_queue_unlock();
        if (r != VK_SUCCESS) {
            vkDestroyFence(c->device, f, NULL);
            create_drop(cb);
            rt_log("dlaa: the DLSS creation's commands were refused by the queue (%d)", (int)r);
            return 0;
        }
    }
    CR.fence[CR.slot] = f;
    return 1;
}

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
    p_seti(p, "DLSS.Feature.Create.Flags", ((1 << 0) | (1 << 1) | (1 << 6) | dbg_feat_flags()) & ~dbg_feat_clear());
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
    // DEBUG-DLSSREFUSE: REKARINA_DLSS_CREATE_REFUSE=<n>: the first n creations are answered as NGX's FAIL_OutOfGPUMemory
    // without asking NGX, to see dl_pause's path on any RTX card
    static int refuse = -1;
    if (refuse < 0) { const char *v = cfg_get("REKARINA_DLSS_CREATE_REFUSE"); refuse = v ? atoi(v) : 0; }
    if (refuse > 0) {
        refuse--;
        D.feat_res = (NgxResult)0xBAD0000Du;
        return 0;
    }
    VkCommandBuffer own = create_cb();
    if (ngx_count_on()) ngx_watch = own ? own : cb, ngx_cmds = ngx_kernels = 0;   // DEBUG-NGXCMDS
    memset(&ngx_mem, 0, sizeof ngx_mem);
    ngx_phase = 1;
    NgxResult r = N.create(own ? own : cb, NGX_FEATURE_SUPERSAMPLING, p, &e->feat);
    ngx_phase = 0;
    D.feat_res = r;
    {
        static int told;
        if (ngx_mem.refused || ngx_mem.zero || told++ < 4)
            rt_log("dlaa: NGX's creation (%08x): %d memory calls, %.1f MiB allocated; the driver refused %d (the first: %s, "
                   "%d), %d buffer addresses came back 0", (unsigned)r, ngx_mem.n, ngx_mem.bytes / 1048576.0,
                   ngx_mem.refused, ngx_mem.refused ? ngx_mem.what : "-", (int)ngx_mem.first, ngx_mem.zero);
    }
    if (own && NGX_OK(r) && e->feat && (ngx_mem.refused || ngx_mem.zero) && rt_knob("NGX_ALLOC_GUARD", "1")) {
        // made by NGX's account, but without memory the driver refused it: its first evaluation wrote through a null
        // address (two lost devices on the RTX 5070 with 8 GiB held, "write invalid at 0" from DLSS's kernel): not used.
        // Its first commands are in its own command buffer, dropped unsubmitted (create_drop below).
        rt_log("dlaa: NGX reported the feature made although the driver refused %d of its memory calls: not used",
               ngx_mem.refused + ngx_mem.zero);
        N.release(e->feat);
        e->feat = NULL;
        r = (NgxResult)0xBAD0000Du;   // as NGX's own out of GPU memory (dl_pause)
        D.feat_res = r;
    }
    if (ngx_count_on()) {   // DEBUG-NGXCMDS
        ngx_watch = VK_NULL_HANDLE;
        rt_log("dlaa: NGX's %screation (%08x) recorded %d commands, %d of them kernel launches, into the %s command "
               "buffer (NGX asked for %d command functions; not counted: %s)", NGX_OK(r) && e->feat ? "" : "refused ",
               (unsigned)r, ngx_cmds, ngx_kernels, own ? "creation's own" : "frame's", ngx_asked,
               ngx_uncounted[0] ? ngx_uncounted : "none");
    }
    if (!NGX_OK(r) || !e->feat) {
        if (own) create_drop(own);   // never submitted: whatever NGX recorded before it gave up does not reach the GPU
        reload_refused = 1;          // DEBUG-DLSSRELOAD
        return 0;
    }
    reload_refused = 0;
    if (own && !create_submit(own)) {   // not submitted: the feature's first commands never ran, so it goes too
        N.release(e->feat);
        e->feat = NULL;
        D.feat_res = (NgxResult)0xBAD00001u;
        return 0;
    }
    if (own) full_barrier(cb);   // the frame's DLSS work after the creation's commands (earlier in queue order)
    reload_quick = 0;            // DEBUG-DLSSRELOAD
    D.reset = 1;
    int q = perf_quality(w, ow), pr = q == 0 ? pm : q == 3 ? pl : pk;
    rt_log("dlaa: DLSS feature created at %ux%u -> %ux%u, quality value %d, preset %c (scene format %d, depth format "
           "%d)%s", w, h, ow, oh, q, 'A' + pr - 1, (int)cf, (int)zf, D.fails ? " after a failed try" : "");
    return 1;
}

// The upscalers' own sharpness (REKARINA_UPSCALER_SHARPNESS, live), -1 for auto. 0..100 sharpens the 3D picture of
// DLSS, DLAA and FSR at its own size before the HUD is drawn over it, whatever "Scaling to the window" says: RCAS on
// DLSS's output (sharpen_out), FSR 3.1's and FSR 4's own RCAS (vk_ffx.cpp), FSR 1's RCAS (vk_fsr.c vk_fsr_scene); 0
// none. auto, the default, keeps each where it was: FSR's and FSR 1's at the Sharpness row's value, DLSS's at the
// present on the finished picture, its HUD included, and only while the window's scaling is FSR (vk_fsr.c
// vk_fsr_record), so with Bilinear the row sharpened nothing of DLSS's picture.
int vk_dlaa_up_sharpness(void) {
    const char *v = cfg_get("REKARINA_UPSCALER_SHARPNESS");
    char *end;
    long n = v && *v ? strtol(v, &end, 10) : 0;
    if (!v || !*v || end == v) return -1;   // unset, auto or not a number
    return n < 0 ? 0 : n > 100 ? 100 : (int)n;
}

static void to_general(VkCommandBuffer cb, VkImage img) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

// DLSS's picture sharpened before the HUD at the upscalers' own sharpness: RCAS from its output into a second image of
// its size (made at the first use, 8 bytes a pixel), which then goes where the picture goes (the scaling dispatch's
// image, or the light target in DLAA). FSR 3.1 and FSR 4 sharpen in their own dispatch and FSR 1 in its own chain. The
// picture to show: the output itself where nothing sharpens. With DLAA's picture past the game's scaler (past_on) the
// Sharpness row takes the scaler's sharpening over at auto, whatever "Scaling to the window" says: the present
// sharpened only through FSR 1's scaling, so with Bilinear the row did nothing there (a tester, 2026-11-29).
static int past_on(void);
static int out_sharpness(void) {
    int s = vk_dlaa_up_sharpness();
    return s < 0 && past_on() ? cfg_int("REKARINA_SHARPNESS") : s;
}

static VkImage sharpen_out(VkCommandBuffer cb, struct Size *e, uint32_t ow, uint32_t oh) {
    int s = out_sharpness();
    if (s <= 0 || fsr3() || fsr1() || e->sharp_failed) return e->out;
    if (!e->sharp) {
        VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        if (!image2d(ow, oh, VK_FORMAT_R16G16B16A16_SFLOAT, u, &e->sharp, &e->sharp_mem, &e->sharp_view)) {
            const VkCtx *c = vk_ctx();
            if (e->sharp) vmaDestroyImage(c->vma, e->sharp, e->sharp_mem);
            e->sharp = VK_NULL_HANDLE, e->sharp_view = VK_NULL_HANDLE, e->sharp_failed = 1;
            rt_log("dlaa: the sharpened picture's image (%ux%u) could not be made: DLSS's picture goes unsharpened", ow, oh);
            return e->out;
        }
        to_general(cb, e->sharp);
    }
    if (!vk_fsr_sharpen(cb, e->out_view, e->sharp_view, ow, oh, s)) return e->out;
    full_barrier(cb);
    static int told = -1;
    if (told != s) told = s, rt_log("dlaa: DLSS's picture sharpened before the HUD at %d %% (RCAS, %ux%u)", s, ow, oh);
    return e->sharp;
}

// DLSS 5 (vk_dlss5.inc, included at the end of this file): after DLSS's evaluation, before its picture goes on
static int dlss5_run(VkCommandBuffer cb, VkImage out, VkImageView out_view, uint32_t ow, uint32_t oh, VkImageView zv,
                     VkImageView mv_view, uint32_t w, uint32_t h, int reset);
static int nr_reset_now;   // DLSS's history started over in this evaluation: DLSS 5's does too

static void projection_prepare(const SceneProjection *projection, uint32_t w, uint32_t h) {
    D.cam_addr = projection->camera, D.cam_size = OCAM_BLOCK, D.cam_vp = 0;
    const SceneProjection *last = &D.projection_history;
    if (!last->token || last->owner != projection->owner || last->generation != projection->generation ||
        last->settings != projection->settings ||
        (last->token & ~SCENE_PROJECTION_SHIFTED) + 1 != (projection->token & ~SCENE_PROJECTION_SHIFTED) ||
        w != D.jw || h != D.jh) D.cam_prev_ok = 0, D.reset = 1;
}

static void projection_commit(const SceneProjection *projection, const ProjectionHistory *next) {
    D.cam_prev_ok = next->valid;
    if (next->valid) memcpy(D.cam_prev, next->vp, sizeof next->vp);
    D.projection_history = *projection;
    D.projection_history_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    D.projection_resolved = 1;
}

static int projection_target(const VkExecTarget *t, uint64_t serial, const view_t *view) {
    return t->tex && serial && t->tex->serial == serial && t->layers == 1 &&
           t->level == (view->set_levels ? view->base_level : 0) &&
           t->base_layer == (view->set_layers ? view->min_layer : 0);
}

static const float *projection_rows(const p_scene_projection *p, const VkExecTarget *color,
                                    const VkExecTarget *depth, float *rows) {
    const SceneProjection *s = &p->sample;
    if (!s->token || D.projection_conflict || s->settings != cfg_version() ||
        !projection_target(depth, p->depth_serial, &p->dv) ||
        depth->width != color->width || depth->height != color->height) return NULL;
    if (color->layers != 1) return NULL;
    if (!scene_projection_extent_matches(s, color->width, color->height)) return NULL;
    memset(rows, 0, OCAM_BYTES);
    memcpy(rows, s->view, sizeof s->view);
    memcpy(rows + SCENE_PROJECTION_WORD, s->unjittered, sizeof s->unjittered);
    return rows;
}

static int evaluate(VkExec *ex, const VkExecTarget *dst, enum SceneEvaluation evaluation) {   // 0: nothing written (failed, or paused: dl_pause)
    const VkExecTarget *t = &D.color, *z = &D.depth;
    if (!dst) dst = t;
    uint32_t w = t->width, h = t->height, ow = dst->width, oh = dst->height;
    // the scene's draws may still be recorded by the chunk threads (vk_exec.c par_try): the camera they count
    // (vk_dlaa_draw) is read from here on
    vk_exec_par_join();
    VkCommandBuffer cb = ex->cb;
    vk_exec_barrier(ex);   // what drew the scene is done (no pass is open here)
    if (D.preset_dirty) {   // another model: features are created with it, so every size gets a new one
        for (int i = 0; i < 5; i++)
            if (D.sizes[i].out) free_size(&D.sizes[i]);
        D.last = NULL, D.preset_dirty = 0;
    }
    // FSR 1 at the picture's own size: nothing to scale, the scene stays as drawn. Before the size's entry: taken here,
    // every such frame counted as another size (the history reset, frame generation's too, and the "scene is" line in
    // the log each frame: 70,000 lines in a GTX 1060 player's report at 50 % render scale, 2026-11-30).
    int spatial = fsr1();
    const int projection_attempt = scene_projection_enabled() && !spatial && !D.oot_pass && !deferred;
    D.scene_full = w >= ow && h >= oh;   // OoT's pause screens draw their scene at the picture's size (dlss_mode)
    if (spatial && dst == t) return 0;
    struct Size *e = size_for(cb, w, h, ow, oh);
    if (!e) return dl_pause("work image creation", 0), 0;
    float rows[OCAM_BYTES / sizeof(float)];
    const float *projection_camera = projection_attempt ? projection_rows(&D.projection, t, z, rows) : NULL;
    const SceneProjection *projection = &D.projection.sample;
    ProjectionHistory next = {0};
    if (projection_attempt && (!projection_camera || D.jit_used)) {
        static unsigned rejected;
        if (rejected++ < 12)
            rt_log("dlaa: projection unavailable or stale: token=%#llx input=%ux%u depth match=%d",
                   (unsigned long long)projection->token, w, h,
                   projection_target(z, D.projection.depth_serial, &D.projection.dv));
        scene_projection_feedback(NULL, 0, 0, 0);
        D.cam_prev_ok = 0, D.reset = 1;
        return 0;
    }
    if (projection_camera) {
        projection_prepare(projection, w, h);
        if (ow != D.ev_ow || oh != D.ev_oh) D.cam_prev_ok = 0, D.reset = 1;
    }
    if (e != D.last) {   // another size's history is from another moment
        D.reset = 1, D.why[0]++, e->chars_ok = 0;
        rt_log("dlaa: the scene is %ux%u now (output %ux%u, %llu frames so far)", w, h, ow, oh, (unsigned long long)D.evals);
    }
    if (!fsr3() && !spatial && !D.params && !NGX_OK(N.alloc_params(&D.params))) return dl_pause("parameter allocation", 0), 0;
    NgxParam *p = D.params;
    VkImageView zv = vk_exec_target_view(z->img, z->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_DEPTH_BIT, z->level,
                                         z->base_layer, 1, 0);
    float jx = D.jit_used ? D.ux : 0.0f, jy = D.jit_used ? D.uy : 0.0f;
    if (projection_attempt) {
        jx = projection_camera ? projection->jitter[0] : 0.0f;
        jy = projection_camera ? projection->jitter[1] : 0.0f;
    }
    D.pj_w = w, D.pj_h = h;
    static int no_mv = -1;
    if (no_mv < 0) no_mv = !rt_knob("DLAA_MV", "1");   // REKARINA_DLAA_MV=0: zero motion (test)
    int masked = 0;
    // FSR 1 reads no motion; frame generation still does (vk_dlaa_fg_inputs)
    int need_mv = !spatial || vk_fg_wanted() || vk_dlssg_wanted();
    // mv_pass: 1 the vectors written, 2 a frame without a camera that held the last one (zero motion, the history
    // kept), 0 no camera to move the history along
    int mvr = need_mv && !no_mv ? mv_pass(ex, e, zv, jx, jy, char_bias(), &masked, projection_camera,
                                          projection_camera ? &next : NULL)
                                : 0;
    if (need_mv && mvr != 1) {
        VkClearColorValue zero = {{0, 0, 0, 0}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, e->mv, VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &all);
        full_barrier(cb);
        if (!no_mv && !mvr) D.reset = 1, D.why[1]++;   // no camera: the history cannot be moved along
    }
    VkImageView cv = vk_exec_target_view(t->img, t->format, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, t->level,
                                         t->base_layer, 1, 0);
    struct Snap *mk = D.mv_samp && !spatial ? mask_pass(cb, cv, w, h) : NULL;
    int timed = T.on > 0 && T.used[T.slot];   // mv_pass began this frame's slot
    if (timed) times_mark(cb, T_DL0);
    uint64_t c0 = timed ? kern_now_ns() : 0;
    if (spatial) {   // FSR 1 (vk_fsr.c vk_fsr_scene): through the recorder like the replay's own commands
        if (!vk_fsr_scene(cb, cv, w, h, e->out_view, ow, oh)) return dl_fail("FSR 1", 0), 0;
        goto evaluated;
    }
    rec_drain();   // NGX records into the command buffer itself: the recorder thread must have made every call so far
    if (timed) T.cpu_drain += kern_now_ns() - c0;
    if (__builtin_expect(vk_uc_on_, 0)) {   // DEBUG-USECHECK: the images NGX or FSR 3.1 record their own commands on
        vk_uc_note(cb, (uint64_t)(uintptr_t)t->image, UC_SAMPLED, __builtin_return_address(0));
        vk_uc_note(cb, (uint64_t)(uintptr_t)z->image, UC_SAMPLED, __builtin_return_address(0));
        vk_uc_note(cb, (uint64_t)(uintptr_t)e->mv, UC_SAMPLED, __builtin_return_address(0));
        vk_uc_note(cb, (uint64_t)(uintptr_t)e->out, UC_STORAGE, __builtin_return_address(0));
    }
    if (fsr3()) {   // AMD FSR 4.1 or 3.1 (vk_ffx.cpp) in DLSS's place: the same images, then the same blit below
        if (t->level || t->base_layer || z->level || z->base_layer) return dl_fail("AMD FSR on a target that is not level 0, layer 0", 0), 0;
        if (D.last_color != t->image) target_changed(t);
        uint64_t now = plat_now_ns();
        double dt = D.last_eval_ns ? (now - D.last_eval_ns) / 1e6 : 0;
        D.last_eval_ns = now;
        if (own3) {   // FSR 3.1 as the runtime's own passes (vk_fsr3own.c): the same inputs, by their views
            int sharp = vk_dlaa_up_sharpness();
            if (sharp < 0) sharp = cfg_int("REKARINA_SHARPNESS");
            if (!vk_fsr3own_upscale(cb, cv, zv, e->mv_view, e->out_view, w, h, ow, oh, jx, jy, jitter_phases(w, ow), D.reset,
                                    dt > 0 && dt < 100 ? (float)dt : 16.67f, 0, sharp))
                return dl_pause("AMD FSR 3.1 (the runtime's own passes)", 0), 0;
            static int told_own;
            if (!told_own++) rt_log("dlaa: AMD FSR 3.1 (the runtime's own passes) at %ux%u -> %ux%u (scene format %d, depth format %d)",
                                    w, h, ow, oh, (int)t->format, (int)z->format);
            goto evaluated;
        }
        VkFfxImage fc = {t->image, t->format, w, h, 0}, fz = {z->image, z->format, w, h, 0},
                   fm = {e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, 1}, fo = {e->out, VK_FORMAT_R16G16B16A16_SFLOAT, ow, oh, 1};
        if (!vk_ffx_upscale(cb, &fc, &fz, &fm, &fo, jx, jy, D.reset, dt > 0 && dt < 100 ? (float)dt : 16.67f, 0)) {
            unsigned fr = vk_ffx_create_refused();   // FFX_API_RETURN_ERROR_RUNTIME_ERROR 3, _MEMORY 5
            return dl_pause_mem("AMD FSR", fr, fr == 3 || fr == 5), 0;
        }
        // named by the version the library's context reports (vk_ffx_running): FSR 4.1 runs on this path as well
        static int told;
        const char *ver = vk_ffx_running();
        if (!told++) rt_log("dlaa: AMD FSR %s at %ux%u -> %ux%u (scene format %d, depth format %d)", ver[0] ? ver : "3.1",
                            w, h, ow, oh, (int)t->format, (int)z->format);
        goto evaluated;
    }
    if (!e->feat && !feature_make(cb, p, e, w, h, ow, oh, t->format, z->format)) return dl_pause("DLSS feature creation", D.feat_res), 0;
    if (!D.early_full && w < ow && !fsr3() && !spatial) {
        // The game's pause screens draw the scene at the picture's full size (2560x1440 under a 1707x960 scene): that
        // feature is made now, in the scene's first frame behind the loading screen, not when the inventory first opens.
        D.early_full = 1;
        // this frame's entry counts as used now: as the least recently used one size_for would free it (after a wait
        // for the GPU that does not cover this command buffer, which already holds its motion pass and DLSS's work)
        e->used = D.evals + 1;
        struct Size *full = size_for(cb, ow, oh, ow, oh);
        if (full && !full->feat) feature_make(cb, p, full, ow, oh, ow, oh, t->format, z->format);
    }
    if (D.last_color != t->image) target_changed(t);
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
    memset(&ngx_mem, 0, sizeof ngx_mem);
    ngx_phase = 2;
    NgxResult r = N.evaluate(cb, e->feat, p, NULL);
    ngx_phase = 0;
    if (timed) T.cpu_ngx += kern_now_ns() - c0;
    if (ngx_mem.n || ngx_mem.zero) {   // NGX allocates in an evaluation too (its first, a new size)
        static int told;
        if (ngx_mem.refused || ngx_mem.zero || told++ < 8)
            rt_log("dlaa: NGX's evaluation (%08x): %d memory calls, %.1f MiB allocated; the driver refused %d (the first: %s, "
                   "%d), %d buffer addresses came back 0", (unsigned)r, ngx_mem.n, ngx_mem.bytes / 1048576.0,
                   ngx_mem.refused, ngx_mem.refused ? ngx_mem.what : "-", (int)ngx_mem.first, ngx_mem.zero);
    }
    if (!NGX_OK(r)) return dl_pause("DLSS evaluation", r), 0;
evaluated:
    if (projection_camera) {
        projection_commit(projection, &next);
        uint32_t phases = jitter_phases(w, ow);
        if (!spatial) scene_projection_feedback(projection, w, h, phases);
        static unsigned accepted, shifted;
        int applied = !!(projection->token & SCENE_PROJECTION_SHIFTED);
        if ((!applied && accepted++ < 3) || (applied && shifted++ < 6))
            rt_log("dlaa: projection token=%#llx view=%u input=%ux%u raster jitter=(%.5f,%.5f)",
                   (unsigned long long)projection->token, projection->index, w, h, jx, jy);
    }
    if (timed) times_mark(cb, T_DL1);   // through the recorder, after NGX's own commands
    nr_reset_now = D.reset;
    D.fg_reset |= D.reset;
    D.fg_menu = D.oot_pass;
    D.reset = 0;
    D.last = e, e->used = D.evals + 1;
    D.jw = w, D.jh = h, D.ev_w = w, D.ev_h = h, D.ev_ow = ow, D.ev_oh = oh;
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
    if (!fsr3() && !spatial) dlss5_run(cb, e->out, e->out_view, ow, oh, zv, e->mv_view, w, h, nr_reset_now);
    vk_mvcheck_output(cb, e->out, ow, oh);   // REKARINA_MV_CHECK (test)
    if (evaluation != EVALUATE_PREBLOOM) {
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
        VkImage pic = sharpen_out(cb, e, ow, oh);
        VkImage shown = mvdebug ? e->mv : maskdebug && mk ? mk->mask : maskdebug && masked ? e->mask : pic;
        if (shown != pic) b.srcOffsets[1] = (VkOffset3D){(int32_t)w, (int32_t)h, 1};
        D.pic = pic, D.pic_w = ow, D.pic_h = oh;
        vkCmdBlitImage(cb, shown, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
        full_barrier(cb);
        if (dst != t) vk_dlaa_swap_img = t->img, vk_dlaa_swap_view = e->out_view;   // the scaling draw reads DLSS's picture
        if (vk_dlaa_hudless_wanted) {   // frame generation keeps the HUD out of its generated frames
            static int at_dlss = -1;
            if (at_dlss < 0) at_dlss = rt_knob("FG_HUDLESS_AT_DLSS", "0");   // REKARINA_FG_HUDLESS_AT_DLSS=1: the old copy point (test)
            uint32_t ww = __atomic_load_n(&vk_dlaa_hl_want_w, __ATOMIC_RELAXED), wh = __atomic_load_n(&vk_dlaa_hl_want_h, __ATOMIC_RELAXED);
            int smaller = ww && wh && ow < ww && oh < wh;
            if ((D.hl_later || smaller) && !at_dlss) {
                D.hl_wait = 1, D.hl_ow = smaller ? ww : ow, D.hl_oh = smaller ? wh : oh;
                D.hl_pic = dst != t && !smaller ? dst->img : NULL, D.hl_pic_image = dst != t && !smaller ? dst->image : VK_NULL_HANDLE;
                D.hl_pic_addr = D.hl_pic ? D.hl_pic->addr : 0;
                D.hl_eval_w = ow, D.hl_eval_h = oh;
            } else {
                hudless(cb, pic, ow, oh);
                D.hl_early++, D.hl_ow = ow, D.hl_oh = oh;
                hudless_log();
            }
        }
    } else {
        D.prebloom_evals++;
        if (vk_dlaa_hudless_wanted) {
            D.hl_wait = 1;
            wide_picture(&D.hl_ow, &D.hl_oh);
            D.hl_eval_w = ow, D.hl_eval_h = oh;
        }
    }
    ex->recorded += 4;
    vk_exec_draw_new_cb();   // NGX bound pipelines and descriptor sets of its own: the next draw binds everything again
    D.jdepth = z->image;
    // for frame generation at this frame's present (vk_dlaa_fg_inputs)
    if (!projection_camera) D.projection_history.token = 0;
    D.fg_depth = (VkFfxImage){z->image, z->format, w, h, 0};
    D.fg_mv = (VkFfxImage){e->mv, VK_FORMAT_R16G16_SFLOAT, w, h, 1};
    D.fg_depth_view = zv, D.fg_mv_view = e->mv_view;
    D.fg_jx = projection_camera ? 0.0f : jx, D.fg_jy = projection_camera ? 0.0f : jy;
    __atomic_add_fetch(&D.fg_fresh, 1, __ATOMIC_ACQ_REL);
    next_jitter(w, ow);
    // The scene contexts start again here, where the camera was taken, not at the present (vk_dlaa_frame): the game
    // can submit the next frame's scene before it presents this one, and a reset at the present wiped what the replay
    // had already collected of it. That frame then had no camera: no camera motion, a new DLSS history twice over, and
    // frame generation off for it (a player's RTX 5090 with DLSS-G, 32 such frames in 14400, each a hitch).
    views_reset(), D.cam_taken = 1;
    if (++D.evals == 1 || D.evals == 300 || D.evals % 3600 == 0)   // 300: one early line with the frames counted
        rt_log("dlaa: %llu frames anti-aliased (scene %ux%u, output %ux%u; %llu frames without the DLAA point, %llu with camera "
               "motion, %llu with the characters' mask, %llu without a camera (%llu none seen, %llu snapshot copy gone; "
               "%llu from a draw's copy, %llu scenes begun before the present; %llu held the last camera), %llu jitter holds; "
               "resets: %llu size, %llu "
               "camera (%llu of them cuts), %llu target; reactive mask %llu, without its copy %llu)",
               (unsigned long long)D.evals, w, h, ow, oh, (unsigned long long)D.frames_missed,
               (unsigned long long)D.mv_frames, (unsigned long long)D.masked, (unsigned long long)D.mv_none,
               (unsigned long long)D.cam_none_seen, (unsigned long long)D.cam_none_snap, (unsigned long long)D.cam_saved,
               (unsigned long long)D.cam_early, (unsigned long long)D.cam_holds, (unsigned long long)D.holds,
               (unsigned long long)D.why[0], (unsigned long long)D.why[1],
               (unsigned long long)D.cuts, (unsigned long long)D.why[2], (unsigned long long)R.made, (unsigned long long)R.missed);
    D.fails = 0;   // the next failure has its tries anew (dl_pause)
    return 1;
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
    int hdr = vk_hdr_active() && !vk_hdr_native();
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
        ++D.hl_generation;
        __atomic_add_fetch(&D.hl_fresh, 1, __ATOMIC_ACQ_REL);
        return;
    }
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {w, h, 1}};
    vkCmdCopyImage(cb, D.hl_srgb, VK_IMAGE_LAYOUT_GENERAL, D.hl, VK_IMAGE_LAYOUT_GENERAL, 1, &cp);
    full_barrier(cb);
    ++D.hl_generation;
    __atomic_add_fetch(&D.hl_fresh, 1, __ATOMIC_ACQ_REL);
}

#define INTERFACE_COVERAGE_PRESENT_USAGE (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | \
                                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)

static struct InterfaceCoverageImage {
    VkImage image;
    VkImageView view;
    VmaAllocation allocation;
    VkExtent2D extent;
    VkFormat format;
    VkImageUsageFlags usage;
} interface_coverage_target, interface_coverage_output, interface_overlay;

int vk_interface_coverage_enabled(void) {
#ifdef GAME_OOT
    static int knob = -1;
    if (knob < 0) knob = cfg_bool("REKARINA_DLSS_INTERFACE_RECOMPOSITION") != 0;
    return knob && vk_dlssg_interface_coverage_available();
#else
    return 0;
#endif
}

static int interface_coverage_current(void) {
    return replay_scene_live() && scene_replay_matches(D.coverage.key, D.replay.key);
}

static int interface_coverage_draw_target(VkImage image) {
    return image && !D.coverage.rejection && !D.coverage.copy && image == D.coverage.target;
}

static int interface_checkpoint_target(const VkExecTarget *target) {
    return replay_scene_live() && D.replay.completed && target->img && !target->level && !target->base_layer &&
        target->image == D.hl_pic_image && target->img->serial == D.replay.output;
}

int vk_interface_coverage_serial_required(const VkExec *execution) {
    if (D.capture_source && replay_scene_live()) return 1;
    if (!execution->interface_coverage) return 0;
    // Keep checkpoint and presentation-source tracking on the replay thread.
    return D.hl_wait || D.replay.completed || interface_coverage_current();
}

int vk_interface_coverage_candidate(const VkExec *execution) {
    const VkExecTarget *target = &execution->color[0];
    if (!execution->interface_draw || !execution->interface_coverage || !target->image) return 0;
    if (interface_coverage_current())
        return interface_coverage_draw_target(target->image);
    return interface_checkpoint_target(target);
}

void vk_interface_coverage_reject(const char *reason) {
    if (!interface_coverage_current()) {
        memset(&D.coverage, 0, sizeof D.coverage);
        D.coverage.key = D.replay.key;
    }
    if (!D.coverage.rejection) {
        static unsigned logged;
        if (logged++ < 8) rt_log("interface coverage: rejected frame %llu (%s)", (unsigned long long)D.coverage.key.frame, reason);
        D.coverage.rejection = reason;
    }
}

static int interface_coverage_matches(VkImage image, uint64_t address) {
    return (image && (image == D.coverage.target || image == D.coverage.copy)) ||
           (address && (address == D.coverage.target_address || address == D.coverage.copy_address));
}

static void interface_coverage_invalidate(VkImage image, uint64_t address) {
    if (D.clean_output && (image == D.clean_output || (address && address == D.clean_output_address)))
        D.clean_output = VK_NULL_HANDLE;
    if (interface_coverage_current() && interface_coverage_matches(image, address)) vk_interface_coverage_reject("tracked image overwritten");
    if (D.capture_copy && (image == D.capture_copy || (address && address == D.capture_copy_address)))
        D.capture_copy = VK_NULL_HANDLE;
}

void vk_interface_coverage_write(VkImage image, uint64_t address) {
    interface_coverage_invalidate(image, address);
}

void vk_interface_coverage_check_draw(VkExec *execution) {
    if (!D.clean_output && !D.capture_copy &&
        (!interface_coverage_current() || !D.coverage.target || D.coverage.rejection)) return;
    vk_exec_resolve_targets(execution);
    for (uint32_t attachment = 0; attachment < execution->pass_ncolor; ++attachment) {
        const VkExecTarget *target = &execution->color[attachment];
        if (execution->interface_draw && attachment == 0 && interface_coverage_draw_target(target->image)) continue;
        interface_coverage_invalidate(target->image, target->img ? target->img->addr : 0);
    }
}

int vk_interface_coverage_source(VkImage image) {
    return (interface_coverage_current() && interface_coverage_draw_target(image)) ||
        (image && image == D.capture_source && replay_scene_live() &&
         scene_replay_matches(D.capture_key, D.replay.key));
}

void vk_interface_coverage_copy(VkImage source, VkImage destination, uint64_t address, int full_copy) {
    vk_interface_coverage_write(destination, address);
    if (full_copy && source && source == D.capture_source && !D.capture_copy) {
        D.capture_copy = destination;
        D.capture_copy_address = address;
    }
    if (!interface_coverage_current() || !D.coverage.target || D.coverage.rejection) return;
    if (!D.coverage.rejection && source == D.coverage.target && full_copy && !D.coverage.copy) {
        D.coverage.copy = destination;
        D.coverage.copy_address = address;
    }
}

static void interface_coverage_destroy(struct InterfaceCoverageImage *image) {
    const VkCtx *context = vk_ctx();
    if (image->view) vkDestroyImageView(context->device, image->view, NULL);
    if (image->image) vmaDestroyImage(context->vma, image->image, image->allocation);
    *image = (struct InterfaceCoverageImage){0};
}

static void ui_extract_destroy(void);

void vk_interface_coverage_release(void) {
    ui_extract_destroy();
    interface_coverage_destroy(&interface_coverage_target);
    interface_coverage_destroy(&interface_coverage_output);
    interface_coverage_destroy(&interface_overlay);
    memset(&D.coverage, 0, sizeof D.coverage);
}

static int interface_coverage_allocate(struct InterfaceCoverageImage *destination, VkExtent2D extent, VkFormat format,
                                       VkImageUsageFlags usage, VkFormatFeatureFlags features) {
    const VkCtx *context = vk_ctx();
    if (destination->view && destination->extent.width == extent.width && destination->extent.height == extent.height &&
        destination->format == format && (destination->usage & usage) == usage) return 1;
    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(context->phys, format, &properties);
    if ((properties.optimalTilingFeatures & features) != features) return 0;
    if (destination->image) {
        if (vk_exec_recording_fence()) {
            vk_defer_view(destination->view);
            vk_defer_image(destination->image, destination->allocation);
            *destination = (struct InterfaceCoverageImage){0};
        } else {
            vk_queue_lock(), vkDeviceWaitIdle(context->device), vk_queue_unlock();
            interface_coverage_destroy(destination);
        }
    }
    if (!image2d(extent.width, extent.height, format, usage,
                 &destination->image, &destination->allocation, &destination->view)) {
        if (destination->image) vmaDestroyImage(context->vma, destination->image, destination->allocation);
        *destination = (struct InterfaceCoverageImage){0};
        return 0;
    }
    destination->extent = extent;
    destination->format = format;
    destination->usage = usage;
    return 1;
}

static void interface_coverage_discard(VkCommandBuffer command_buffer, VkImage image,
                                       VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    VkImageMemoryBarrier2 discard = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = stage, .dstAccessMask = access,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = image,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &discard};
    vkCmdPipelineBarrier2(command_buffer, &dependency);
}

VkImageView vk_interface_coverage_overlay(VkCommandBuffer cb, uint64_t frame, VkExtent2D extent, VkFormat format) {
    if (!sealed_scene.coverage || sealed_scene.replay.key.frame != frame) return VK_NULL_HANDLE;
    // Stock ImGui's pipeline must see its usual color format, with full precision alpha.
    if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_B8G8R8A8_UNORM &&
        format != VK_FORMAT_R8G8B8A8_SRGB && format != VK_FORMAT_B8G8R8A8_SRGB) return VK_NULL_HANDLE;
    if (!interface_coverage_allocate(&interface_overlay, extent, format,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return VK_NULL_HANDLE;
    interface_coverage_discard(cb, interface_overlay.image, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    return interface_overlay.view;
}

static void interface_coverage_clear(VkCommandBuffer command_buffer, VkImage image) {
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier2 transition = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = image,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .subresourceRange = range};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &transition};
    vkCmdPipelineBarrier2(command_buffer, &dependency);
    VkClearColorValue transparent = {0};
    vkCmdClearColorImage(command_buffer, image, VK_IMAGE_LAYOUT_GENERAL, &transparent, 1, &range);
    transition.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    transition.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    transition.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    if (image == interface_coverage_target.image) {
        transition.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        transition.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    vkCmdPipelineBarrier2(command_buffer, &dependency);
}

static int capture_hudless_checkpoint(VkCommandBuffer cb, VkImage source, uint32_t w, uint32_t h) {
    uint64_t previous_generation = D.hl_generation;
    hudless(cb, source, w, h);
    if (D.hl_generation == previous_generation || !D.hl_view) return 0;
    if (replay_scene_live() && D.replay.completed && D.hl_pic &&
        D.hl_pic->serial == D.replay.output && source == D.hl_pic_image) {
        D.capture_key = D.replay.key;
        D.capture_source = source;
        D.capture_hdr = vk_hdr_active();
    }
    return 1;
}

static int interface_checkpoint_capture(VkCommandBuffer cb, const VkTexImage *target, uint32_t w, uint32_t h) {
    if (!target || !replay_scene_live() || !(target->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        (target->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && target->format != VK_FORMAT_R16G16B16A16_SFLOAT) ||
        (interface_coverage_current() && D.coverage.rejection)) return 0;
    if (!interface_coverage_allocate(&interface_coverage_target, (VkExtent2D){w, h}, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT))
        return 0;
    if (!capture_hudless_checkpoint(cb, target->image, w, h)) return 0;

    interface_coverage_clear(cb, interface_coverage_target.image);
    memset(&D.coverage, 0, sizeof D.coverage);
    D.coverage.key = D.capture_key;
    D.coverage.target = target->image;
    D.coverage.target_address = target->addr;
    D.coverage.hudless_generation = D.hl_generation;
    D.coverage.hdr = D.capture_hdr;
    static unsigned logged;
    if (logged++ < 8) rt_log("interface coverage: captured frame %llu at %ux%u", (unsigned long long)D.coverage.key.frame, w, h);
    return 1;
}

VkImageView vk_interface_coverage_begin(VkExec *execution) {
    const VkExecTarget *target = &execution->color[0];
    if (interface_coverage_current())
        return interface_coverage_draw_target(target->image) ? interface_coverage_target.view : VK_NULL_HANDLE;
    if (!execution->interface_coverage || !interface_checkpoint_target(target) ||
        target->width != D.hl_ow || target->height != D.hl_oh) return VK_NULL_HANDLE;
    vk_exec_pass_end(execution);
    VkPassMark *mark = vk_pass_mark_begin(execution->cb, VK_MARK_UI_CAPTURE, execution->fence);
    vk_exec_barrier(execution);
    int captured = interface_checkpoint_capture(execution->cb, target->img, target->width, target->height);
    vk_pass_mark_end(execution->cb, mark);
    if (!captured) return VK_NULL_HANDLE;
    D.hl_wait = 0;
    __atomic_store_n(&D.hl_fresh, 1, __ATOMIC_RELEASE);
    execution->recorded += 5;
    return interface_coverage_target.view;
}

#include "ui_replay_extract_spv.h"

static struct {
    VkDescriptorSetLayout descriptors;
    VkPipelineLayout layout;
    VkPipeline pipeline;
    VkSampler sampler;
    PFN_vkCmdPushDescriptorSetKHR push;
} ui_extract;

static void ui_extract_destroy(void) {
    VkDevice device = vk_ctx()->device;
    vkDestroyPipeline(device, ui_extract.pipeline, NULL);
    vkDestroyPipelineLayout(device, ui_extract.layout, NULL);
    vkDestroyDescriptorSetLayout(device, ui_extract.descriptors, NULL);
    vkDestroySampler(device, ui_extract.sampler, NULL);
    memset(&ui_extract, 0, sizeof ui_extract);
}

static int ui_extract_init(void) {
    if (ui_extract.pipeline) return 1;
    VkDevice device = vk_ctx()->device;
    ui_extract.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetKHR");
    VkDescriptorSetLayoutBinding bindings[] = {
        {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
    VkDescriptorSetLayoutCreateInfo descriptors = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = bindings};
    VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 52};
    VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &ui_extract.descriptors, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    VkSamplerCreateInfo sampler = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof ui_replay_extract_spv, .pCode = ui_replay_extract_spv};
    VkShaderModule shader = VK_NULL_HANDLE;
    if (!ui_extract.push || vkCreateDescriptorSetLayout(device, &descriptors, NULL, &ui_extract.descriptors) != VK_SUCCESS ||
        vkCreatePipelineLayout(device, &layout, NULL, &ui_extract.layout) != VK_SUCCESS ||
        vkCreateSampler(device, &sampler, NULL, &ui_extract.sampler) != VK_SUCCESS ||
        vkCreateShaderModule(device, &module, NULL, &shader) != VK_SUCCESS) {
        ui_extract_destroy();
        return 0;
    }
    VkComputePipelineCreateInfo pipeline = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = shader, .pName = "main"}, .layout = ui_extract.layout};
    VkResult result = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline, NULL, &ui_extract.pipeline);
    vkDestroyShaderModule(device, shader, NULL);
    if (result != VK_SUCCESS) ui_extract_destroy();
    return result == VK_SUCCESS;
}

static int ui_extract_fit(VkCommandBuffer cb, VkExtent2D extent, const int crop[4], const int destination[4],
                          VkImageView overlay, const int preview[4], int empty) {
    if (!ui_extract_init()) return 0;
    VkDescriptorImageInfo images[] = {
        {ui_extract.sampler, interface_coverage_target.view, VK_IMAGE_LAYOUT_GENERAL},
        {VK_NULL_HANDLE, interface_coverage_output.view, VK_IMAGE_LAYOUT_GENERAL},
        {ui_extract.sampler, overlay ? overlay : interface_coverage_target.view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &images[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &images[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &images[2]}};
    int32_t fit[13] = {0};
    memcpy(fit, crop, 16);
    memcpy(fit + 4, destination, 16);
    if (preview) memcpy(fit + 8, preview, 16);
    fit[12] = (!empty ? 1 : 0) | (overlay ? 2 : 0) | (preview ? 4 : 0);
    full_barrier(cb);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ui_extract.pipeline);
    ui_extract.push(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ui_extract.layout, 0, 3, writes);
    vkCmdPushConstants(cb, ui_extract.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof fit, fit);
    vkCmdDispatch(cb, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
    return 1;
}

int vk_interface_coverage_present(VkCommandBuffer command_buffer, uint64_t frame, VkImage source, VkExtent2D source_extent,
                                  VkExtent2D presentation_extent, const int rectangle[4], const int destination[4],
                                  VkImageView overlay, const int preview[4], VkImage *image, VkImageView *view) {
    if (!sealed_scene.coverage || sealed_scene.replay.key.frame != frame) return 0;
    int empty = sealed_scene.coverage == SCENE_UI_ALPHA_EMPTY;
    int frame_matches = D.coverage.key.frame == frame;
    int source_matches = source && (source == D.coverage.target || source == D.coverage.copy);
    int checkpoint_matches = D.coverage.hudless_generation == D.hl_generation && D.coverage.hdr == vk_hdr_active();
    if (!empty && (!D.coverage.target || !frame_matches || !source_matches || !checkpoint_matches ||
        source_extent.width != interface_coverage_target.extent.width || source_extent.height != interface_coverage_target.extent.height)) {
        static unsigned logged;
        if (logged++ < 8) rt_log("interface coverage: presentation rejected (frame %llu/%llu, source match=%d, checkpoint match=%d, "
                                 "extent %ux%u/%ux%u)", (unsigned long long)frame, (unsigned long long)D.coverage.key.frame,
                                 source_matches, checkpoint_matches, source_extent.width, source_extent.height,
                                 interface_coverage_target.extent.width, interface_coverage_target.extent.height);
        return 0;
    }
    // Keep the fitted image storage-capable across UI-free frames.
    if (!interface_coverage_allocate(&interface_coverage_output, presentation_extent, VK_FORMAT_R16_SFLOAT,
            INTERFACE_COVERAGE_PRESENT_USAGE | VK_IMAGE_USAGE_STORAGE_BIT,
            VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT |
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) return 0;
    int clear = empty && !overlay;
    if (clear) {
        interface_coverage_clear(command_buffer, interface_coverage_output.image);
    } else {
        interface_coverage_discard(command_buffer, interface_coverage_output.image,
                                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        if (!ui_extract_fit(command_buffer, presentation_extent, rectangle, destination, overlay, preview, empty)) return 0;
    }
    VkImageMemoryBarrier2 fitted = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = clear ? VK_PIPELINE_STAGE_2_TRANSFER_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = clear ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_SHADER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = interface_coverage_output.image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo ready = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &fitted};
    vkCmdPipelineBarrier2(command_buffer, &ready);
    *image = interface_coverage_output.image;
    *view = interface_coverage_output.view;
    static unsigned overlay_logged;
    if (overlay && overlay_logged++ < 8) rt_log("interface coverage: host overlay included via replay frame %llu", (unsigned long long)frame);
    static unsigned logged[2];
    if (logged[empty]++ < 8) rt_log("interface coverage: present frame %llu at %ux%u%s", (unsigned long long)frame,
                                    presentation_extent.width, presentation_extent.height, empty ? " (no game UI)" : "");
    return 1;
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
    int window = !pic && (!D.prebloom_active || D.hl_pic) && ex->pass_ncolor == 1 && !ex->depth.image && output_target(c->format) && c->width == D.hl_ow &&
                 c->height == D.hl_oh;
    if (!pic && !window) return;
    D.hl_wait = 0;
    // without the picture found, the upscaler's own output, only where it has the size the copy is taken at
    VkImage src = pic ? c->image : D.hl_pic ? D.hl_pic_image
                : !D.prebloom_active && D.last && D.pic && D.hl_eval_w == D.hl_ow && D.hl_eval_h == D.hl_oh ? D.pic : VK_NULL_HANDLE;
    if (!src) return;
    vk_exec_par_join();
    vk_exec_barrier(ex);   // the dispatches that wrote the picture are done (no pass is open here)
    VkCommandBuffer cb = ex->cb;
    full_barrier(cb);
    int paired = ex->interface_coverage && (pic ? ex->interface_draw && interface_checkpoint_target(c) :
        replay_scene_live() && src == D.clean_output);
    if (paired) {
        const VkTexImage *target = pic ? c->img : D.hl_pic;
        if (!interface_checkpoint_capture(cb, target, D.hl_ow, D.hl_oh)) return;
        ex->recorded += 3;
    } else {
        if (!capture_hudless_checkpoint(cb, src, D.hl_ow, D.hl_oh)) return;
    }
    ex->recorded += 2;
    if (pic) D.hl_taken++;
    else D.hl_window++;
    hudless_log();
}

// DLAA's picture past the game's anti-aliasing and scaler (REKARINA_DLAA_PAST_SCALER=1; unset, on where the network
// is emulated: past_on). In DLAA DLSS runs in place right before the game's post chain first reads the light target
// (vk_dlaa_dispatch), and the chain then still runs on DLSS's picture: the game's anti-aliasing (three dispatches: edges,
// blend weights, the blend into another picture of the scene's size) and its scaler's network (one dispatch, at the
// picture's own size in DLAA), which sharpens it. In the upscaling modes DLSS takes that dispatch's place. Here the
// scaler's dispatch is known by its compute shader: the one of the last dispatch, after DLSS ran in the frame before
// and before the HUD's pass (the first render pass into that dispatch's picture) or the window copy, that wrote a colour
// picture of the scene's size other than the light target. That dispatch is not run and DLSS's picture (sharpened, where
// the upscalers' sharpness asks) is copied into its image instead, so the HUD is drawn over DLSS's picture as the game
// drew it over its scaler's. Until the shader is known, and in a frame where it does not come, the chain runs as before:
// DLSS's picture went into the light target first in any case.
// Unset (auto): on where the network's matrix multiplies are emulated (gfx_shader_coop_matrix 0: GTX 10 and 16, AMD,
// Intel), where the anti-aliasing is FSR's, as plain_wanted takes the plain scaling there with no upscaler: the network
// costs the most there (8 to 9.4 ms of a GTX 1660 Ti's frame at 1440p) and, on a picture of the scene's own size, adds
// only its sharpening, which the upscalers' Sharpness row gives here. 0 and 1 choose.
static int past_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = cfg_get("REKARINA_DLAA_PAST_SCALER");
        int set = v && *v && strcmp(v, "auto");
        on = set ? rt_knob("DLAA_PAST_SCALER", "0") : !gfx_shader_coop_matrix;
        if (!set)
            rt_log("dlaa: dlaa_past_scaler = auto: the anti-aliased picture %s", on
                   ? "goes past the game's scaler network (its matrix multiplies are emulated here)"
                   : "goes through the game's scaler network (cooperative matrices run it)");
    }
    return on;
}

static const VkTexImage *past_seen_img;   // the picture of the frame's last such dispatch so far (past_scaler)

// The copy past the scaler shows the picture DLSS made, so whatever is drawn into the light target after DLSS ran
// would be lost with it. A player's laptop (RTX 4060 under Linux, DLAA, the forest at dawn, 2026-12-03) showed whole
// frames without the sun's direct light with dlaa_past_scaler = 1, with or without DLSS's own picture (dlaa_raw = 1),
// and never with dlaa_past_scaler = 0: there the light came after the first dispatch that read the light target, where
// DLSS runs. Such a frame now keeps the chain as before (DLSS's picture in the light target, the late light drawn over
// it, the game's own scaler); the log names the first such pass or dispatch and counts the frames.
static void past_stale(const char *what, const VkTexImage *img, uint32_t w, uint32_t h, int fmt) {
    D.past_wait = 0, D.past_stale++, D.past_missed++;
    static int told;
    if (told++ < 3)
        rt_log("dlaa: the light target (%llx) was drawn into by a %s after DLSS ran (%ux%u, format %d): this frame's "
               "picture goes through the game's scaler, not past it (%llu such frames)",
               img ? (unsigned long long)img->addr : 0ull, what, w, h, fmt, (unsigned long long)D.past_stale);
}

static void past_stale_pass(VkExec *ex) {
    for (int i = 0; i < ex->pass_ncolor && i < 8; i++) {
        const VkExecTarget *c = &ex->color[i];
        if (c->image && c->img && c->img == D.color.img) {
            past_stale("render pass", c->img, c->width, c->height, (int)c->format);
            return;
        }
    }
}

static int past_stale_dispatch(VkExec *ex, const GfxShader *cs) {   // 1: cs writes the light target as a storage image
    const GfxShaderRes *r;
    int n = gfx_shader_resources(cs, GFX_RES_IMG, &r), hit = 0;
    vk_texture_lock();
    for (int i = 0; i < n && !hit; i++) {
        if (r[i].slot < 0 || r[i].slot >= 32) continue;
        uint64_t h = ex->img[5][r[i].slot];
        hit = h && D.color.img && vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) == D.color.img;
    }
    vk_texture_unlock();
    if (hit) past_stale("dispatch", D.color.img, D.color.width, D.color.height, (int)D.color.format);
    return hit;
}

static int past_scaler(VkExec *ex, const GfxShader *cs) {   // 1: the dispatch is replaced
    const GfxShaderRes *r;
    int n = gfx_shader_resources(cs, GFX_RES_IMG, &r);
    const VkTexImage *out = NULL;
    vk_texture_lock();
    for (int i = 0; i < n && !out; i++) {
        if (r[i].slot < 0 || r[i].slot >= 32) continue;
        uint64_t h = ex->img[5][r[i].slot];   // the compute stage's images (NVN_STAGE_CS)
        const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) : NULL;
        if (img && img->image && (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && img != D.color.img &&
            scene_color(img->format) && img->width == D.pic_w && img->height == D.pic_h)
            out = img;
    }
    int take = out && cs == D.past_cs;
    if (take) vk_texture_storage_bound_locked(out);   // the picture is written here, as the dispatch would have
    vk_texture_unlock();
    if (!out) return 0;
    D.past_seen = cs, past_seen_img = out;
    if (!take) return 0;
    vk_exec_par_join();
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);
    VkCommandBuffer cb = ex->cb;
    full_barrier(cb);
    VkImageBlit b = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .srcOffsets = {{0, 0, 0}, {(int32_t)D.pic_w, (int32_t)D.pic_h, 1}},
                     .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .dstOffsets = {{0, 0, 0}, {(int32_t)D.pic_w, (int32_t)D.pic_h, 1}}};
    vkCmdBlitImage(cb, D.pic, VK_IMAGE_LAYOUT_GENERAL, out->image, VK_IMAGE_LAYOUT_GENERAL, 1, &b, VK_FILTER_NEAREST);
    full_barrier(cb);
    ex->recorded += 3;
    D.past_wait = 0;
    if (D.projection.sample.token && !D.projection_conflict) {
        replay_scene_start();
        if (replay_scene_live()) {
            VkExecTarget dst = {.img = out, .image = out->image, .width = out->width, .height = out->height};
            D.replay.route = SCENE_ROUTE_LATE;
            D.replay.uw = out->width;
            D.replay.uh = out->height;
            replay_scene_complete(ex, &dst);
        }
    }
    if (!D.past_done++)
        rt_log("dlaa: DLAA's picture goes past the game's anti-aliasing and scaler: their last dispatch (picture %llx %ux%u "
               "format %d) takes it in its place", (unsigned long long)out->addr, out->width, out->height, (int)out->format);
    return 1;
}

// A render pass while DLAA's picture waits for the scaler's dispatch: the HUD's pass into the last dispatch's picture,
// or the window copy, ends the wait for this frame.
static void past_pass(VkExec *ex) {
    const VkExecTarget *c = &ex->color[0];
    if (ex->pass_ncolor < 1 || !c->image) return;
    if ((past_seen_img && c->img == past_seen_img) || (ex->pass_ncolor == 1 && !ex->depth.image && output_target(c->format)))
        D.past_wait = 0;
}

// The game's scaler without DLSS / DLAA / FSR (REKARINA_PLAIN_SCALER=1, live; auto, the default, takes it where the
// network's matrix multiplies are emulated: plain_wanted). With no upscaler the game's own post chain runs as on the console: its anti-aliasing (three dispatches),
// then its scaler's network (one dispatch), which on the console enlarges a 1920x1080 scene and sharpens as it does,
// and here runs on a scene of the picture's own size, where all it adds is that sharpening: halos on hair and leaves
// (a player's shot), the mean luma step between neighbours about 1.7 times the 3D drawn at twice the size and averaged
// down, and the Sharpness row could not take it back. Here the scaler's dispatch is not run: its input (the
// anti-aliased picture) is copied into its output, enlarged by EASU where the scene is smaller than the picture, and
// sharpened by RCAS at the Sharpness row (vk_fsr.c vk_fsr_plain), so the row reaches the picture with no upscaler too,
// before the HUD as the upscalers' sharpening. The dispatch is known as DLAA's (past_scaler): the scene's last pass with
// its depth arms the frame (the composite), and the scaler is the shader of the frame before's last dispatch after it
// that wrote a picture of the scene's size or larger, before the HUD's pass or the window copy. Its input is the image
// of the composite's size and the scene's colour format it samples.
static struct {
    int on;                          // the setting this frame (vk_dlaa_frame)
    int fxaa;                        // REKARINA_EDGE_AA = fxaa this frame (vk_dlaa_frame): the edge smoothing below
    const VkTexImage *comp;          // this frame's composite
    uint32_t w, h;
    int wait;                        // after the composite, before the HUD's pass: the scaler may come
    const GfxShader *cs, *seen;      // the scaler's shader (learnt), this frame's last candidate
    const VkTexImage *seen_img;
    uint64_t done, frames;           // frames whose scaler was replaced / frames with a composite
    uint64_t fx_done;                // frames smoothed (PL.fxaa)
} PL;

static void plain_pass(VkExec *ex) {
    const VkExecTarget *c = &ex->color[0], *z = &ex->depth;
    if (ex->pass_ncolor == 1 && c->img && c->image && scene_color(c->format) && z->image && z->format == VK_FORMAT_D32_SFLOAT &&
        c->width == z->width && c->height == z->height && c->width >= DLAA_SCENE_MIN_W && c->samples <= 1 && !c->is3d) {
        if (!PL.wait) PL.frames++;
        PL.comp = c->img, PL.w = c->width, PL.h = c->height, PL.wait = 1, PL.seen = NULL, PL.seen_img = NULL;
        return;
    }
    if (!PL.wait || ex->pass_ncolor < 1 || !c->image) return;
    if ((PL.seen_img && c->img == PL.seen_img) || (ex->pass_ncolor == 1 && !z->image && output_target(c->format)))
        PL.wait = 0;   // the HUD's pass, or the window copy
}

static int plain_dispatch(VkExec *ex, const GfxShader *cs) {   // 1: the dispatch is replaced
    const GfxShaderRes *r;
    int n = gfx_shader_resources(cs, GFX_RES_IMG, &r);
    const VkTexImage *out = NULL, *in = NULL;
    VkFormat in_fmt = VK_FORMAT_UNDEFINED;   // the format the scaler samples its input through
    vk_texture_lock();
    for (int i = 0; i < n && !out; i++) {
        if (r[i].slot < 0 || r[i].slot >= 32) continue;
        uint64_t h = ex->img[5][r[i].slot];
        const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), NULL, NULL) : NULL;
        if (img && img->image && (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && img != PL.comp && scene_color(img->format) &&
            img->width >= PL.w && img->height >= PL.h)
            out = img;
    }
    int take = out && cs == PL.cs;
    if (take) {   // its input: the picture of the composite's size it samples
        int nt = gfx_shader_resources(cs, GFX_RES_TEX, &r);
        for (int i = 0; i < nt && !in; i++) {
            if (r[i].slot < 0 || r[i].slot >= 128) continue;
            uint64_t h = ex->tex[5][r[i].slot];
            view_t v;
            int hv = 0;
            const VkTexImage *img = h ? vk_texture_by_id_locked((int)(h & 0xfffff), &v, &hv) : NULL;
            if (img && img->image && img != out && (img->aspect & VK_IMAGE_ASPECT_COLOR_BIT) && scene_color(img->format) &&
                img->width == PL.w && img->height == PL.h) {
                TexVkFormat tf;
                in = img, in_fmt = hv && v.set_format && tex_vk_format(v.format, &tf) ? tf.vk : img->format;
            }
        }
        // The anti-aliasing writes the square roots of the light as RGB9E5 words (docs/oot-xlate.md, "integer image
        // views"), which the scaler samples through an E5B9G9R9 view: the one input the square pass understands
        static int told;
        if (in && in_fmt != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 && !told++)
            rt_log("dlaa: the game's scaler samples its input as format %d, not the shared-exponent picture the plain "
                   "scaling reads: the scaler stays", (int)in_fmt);
        if (in && in_fmt != VK_FORMAT_E5B9G9R9_UFLOAT_PACK32) in = NULL;
        if (in && PL.on) vk_texture_storage_bound_locked(out);   // the picture is written here, as the dispatch would have
    }
    vk_texture_unlock();
    if (!out) return 0;
    PL.seen = cs, PL.seen_img = out;
    if (!take || !in) return 0;
    vk_exec_par_join();
    vk_exec_pass_end(ex);
    vk_exec_barrier(ex);
    VkCommandBuffer cb = ex->cb;
    full_barrier(cb);
    int s = cfg_int("REKARINA_SHARPNESS");
    VkImageView iv = vk_exec_target_view(in, in_fmt, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1, 0);
    // Edge smoothing (REKARINA_EDGE_AA = fxaa) over the anti-aliased picture, in place, before the scaler reads it
    if (PL.fxaa && iv && vk_fsr_fxaa(cb, iv, in->image, in->width, in->height)) {
        full_barrier(cb);
        ex->recorded += 4;
        vk_exec_draw_new_cb();   // a pipeline and descriptors of its own: the next draw or dispatch binds everything again
        if (!PL.fx_done++)
            rt_log("dlaa: edge smoothing (FXAA) over the game's anti-aliased picture %ux%u before its scaler",
                   in->width, in->height);
    }
    if (!PL.on) {   // the game's scaler runs, on the smoothed picture
        PL.wait = 0;
        return 0;
    }
    if (!iv || !vk_fsr_plain(cb, iv, in->width, in->height, out->image, out->width, out->height, s)) {
        PL.on = 0;   // no pipeline or view: the scaler runs (this run, until the setting changes)
        return 0;
    }
    full_barrier(cb);
    ex->recorded += 6;
    vk_exec_draw_new_cb();   // RCAS bound a pipeline and descriptors of its own: the next draw binds everything again
    PL.wait = 0;
    if (!PL.done++) {
        const uint8_t *iid = gfx_shader_input_id(cs);
        rt_log("dlaa: the game's scaler (compute program %02x%02x%02x%02x%02x%02x%02x%02x) replaced by a plain scaling: "
               "%ux%u read as format %d -> %ux%u format %d, sharpened at the Sharpness row (%d %%)", iid[0], iid[1], iid[2],
               iid[3], iid[4], iid[5], iid[6], iid[7], in->width, in->height, (int)in_fmt, out->width, out->height,
               (int)out->format, s);
    }
    return 1;
}

static int prebloom_source_matches(const VkTexImage *texture, view_t view, int explicit_view) {
    if (!texture || texture != D.color.img || texture->image != D.color.image) return 0;
    if (explicit_view && view.set_format) {
        TexVkFormat format;
        if (!tex_vk_format(view.format, &format) || format.vk != D.color.format) return 0;
    }
    return D.color.level == (explicit_view && view.set_levels ? view.base_level : 0) &&
           D.color.base_layer == (explicit_view && view.set_layers ? view.min_layer : 0);
}

static int prebloom_source(uint64_t handle) {
    if (!handle || !D.color.img) return 0;
    view_t view = {0};
    int explicit_view = 0;
    const VkTexImage *texture = vk_texture_by_id_locked((int)(handle & 0xfffff), &view, &explicit_view);
    return prebloom_source_matches(texture, view, explicit_view);
}

int vk_dlaa_prebloom_active(void) {
    return D.prebloom_active && (!D.dof_started || D.dof_next == 4);
}

static int bloom_guest_index(uint32_t serial, uint32_t level, uint32_t layer) {
    for (unsigned index = 0; index < PRIVATE_POST_TARGET_COUNT; ++index) {
        const struct BloomGuestSubresource *guest = &D.bloom_guest_subresources[index];
        if (guest->image_serial == serial && guest->level == level && guest->layer == layer) return (int)index;
    }
    return -1;
}

static void bloom_resized_extent(VkExtent2D *resized, const VkTexImage *texture, unsigned level,
                                 uint32_t width, uint32_t height) {
    if (!resized || level >= 32) return;
    const uint32_t w = texture->width >> level, h = texture->height >> level;
    if (width != (w ? w : 1) || height != (h ? h : 1)) *resized = (VkExtent2D){width, height};
}

VkImageView vk_dlaa_prebloom_view(const VkExec *execution, uint64_t handle, VkExtent2D *resized) {
    if (!D.prebloom_active || !D.last || !handle) return VK_NULL_HANDLE;
    const int dof = (execution->draw_role & DRAW_ROLE_DOF) != 0;
    view_t view = {0};
    int explicit_view = 0;
    const VkTexImage *texture = vk_texture_by_id_locked((int)(handle & 0xfffff), &view, &explicit_view);
    if (!texture) return VK_NULL_HANDLE;
    const unsigned level = explicit_view && view.set_levels ? view.base_level : 0;
    if (execution->draw_role == VK_BLOOM_EXTRACT || execution->draw_role == VK_BLOOM_TONEMAP ||
        (execution->draw_role & DRAW_ROLE_DOF)) {
        if (prebloom_source_matches(texture, view, explicit_view)) {
            if (D.dof_next == 4)
                bloom_resized_extent(resized, texture, level, D.last->dof_color.width, D.last->dof_color.height);
            else bloom_resized_extent(resized, texture, level, D.last->ow, D.last->oh);
            return D.dof_next == 4 ? D.last->dof_color.view : D.last->out_view;
        }
    }
    if ((texture->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 && !(dof && texture->format == VK_FORMAT_R8_UNORM)) ||
        (explicit_view && (view.set_swizzle || (view.set_target && view.target != NVN_TEXTURE_TARGET_2D)))) return VK_NULL_HANDLE;
    if (explicit_view && view.set_format) {
        TexVkFormat format;
        if (!tex_vk_format(view.format, &format) || format.vk != texture->format) return VK_NULL_HANDLE;
    }
    int index = bloom_guest_index(texture->serial, view.set_levels ? view.base_level : 0, view.set_layers ? view.min_layer : 0);
    if (index < 0 || dof != (index >= PRIVATE_BLOOM_TARGET_COUNT)) return VK_NULL_HANDLE;
    const struct PrivateBloomTarget *target = &D.last->bloom_targets[index];
    if (target->format != texture->format) return VK_NULL_HANDLE;
    if (dof && execution->color[0].image == D.last->dof_color.image &&
        texture->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
        const unsigned base = view.set_levels ? view.base_level : 0;
        const unsigned levels = view.set_levels && view.nlevels ? view.nlevels : texture->levels - base;
        if (levels > 1) {
            // A single-level substitute clamps the composite shader's explicit LOD to the wrong blur level.
            if (levels != 3 || index + 4 >= PRIVATE_POST_TARGET_COUNT) return VK_NULL_HANDLE;
            for (unsigned i = 1; i < levels; ++i)
                if (bloom_guest_index(texture->serial, base + i, view.set_layers ? view.min_layer : 0) != index + (int)(2 * i))
                    return VK_NULL_HANDLE;
            return D.last->dof_pyramid.view;
        }
    }
    for (int attachment = 0; attachment < execution->pass_ncolor; ++attachment)
        if (execution->color[attachment].image == target->image) return VK_NULL_HANDLE;
    bloom_resized_extent(resized, texture, level, target->width, target->height);
    return target->view;
}

int vk_dlaa_scene_sample(const VkExec *execution, unsigned role, uint64_t handle) {
    (void)execution;
    if (!handle) return 0;
    vk_texture_lock();
    int match = prebloom_source(handle);
    if (!match && D.prebloom_active && D.bloom_written && role == VK_BLOOM_TONEMAP) {
        VkExec sample = {.draw_role = role};
        match = vk_dlaa_prebloom_view(&sample, handle, NULL) != VK_NULL_HANDLE;
    }
    vk_texture_unlock();
    return match;
}

void vk_dlaa_prebloom(VkExec *execution, uint64_t handle, unsigned role) {
    if (!D.armed || D.projection_conflict || !D.projection.sample.token ||
        !projection_target(&D.color, D.projection.color_serial, &D.projection.cv) ||
        !vk_dlaa_scene_sample(execution, role, handle)) return;
    replay_scene_start();
    int bloom = role == VK_BLOOM_EXTRACT;
    SceneReplayRoute route = scene_replay_early_route(bloom, D.replay.bloom_seen);
    D.replay.bloom_seen |= bloom;
    int allow = role == DRAW_ROLE_DOF || (vk_dlaa_prebloom_enabled() && route != SCENE_ROUTE_ORIGINAL);
    D.bloom_seen |= bloom;
    if (!allow || D.early_attempted || D.dof_discarded || !dl_active() || D.done || deferred || fsr1() ||
        !scene_projection_enabled()) return;
    VkExecTarget extent = {0};
    wide_picture(&extent.width, &extent.height);
    if (extent.width < D.color.width || extent.height < D.color.height) return;
    D.early_attempted = 1;
    vk_exec_pass_end(execution);
    uint64_t evaluations_before = D.evals;
    evaluate(execution, &extent, EVALUATE_PREBLOOM);
    if (D.evals == evaluations_before) {
        vk_exec_draw_new_cb();
        return;
    }
    D.prebloom_active = 1;
    D.ended = D.done = 1;
    D.replay.route = route;
    D.replay.uw = extent.width;
    D.replay.uh = extent.height;
    static int first;
    if (!first++ || vk_dlaa_pathlog())
        rt_log("dlaa: pre-bloom %s %ux%u -> %ux%u", fsr3() ? "AMD FSR" : "DLSS",
               D.color.width, D.color.height, extent.width, extent.height);
}

static void bloom_copy(VkExec *execution, const VkExecTarget *source, const VkExecTarget *destination) {
    VkImageBlit region = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, source->level, source->base_layer, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination->level, destination->base_layer, 1},
        .srcOffsets = {{0, 0, 0}, {(int32_t)source->width, (int32_t)source->height, 1}},
        .dstOffsets = {{0, 0, 0}, {(int32_t)destination->width, (int32_t)destination->height, 1}}};
    vkCmdBlitImage(execution->cb, source->image, VK_IMAGE_LAYOUT_GENERAL, destination->image, VK_IMAGE_LAYOUT_GENERAL,
                   1, &region, source->width == destination->width && source->height == destination->height ?
                   VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    execution->recorded++;
}

static int private_post_target_levels(VkExec *execution, struct PrivateBloomTarget *target,
                                      uint32_t width, uint32_t height, VkFormat format, uint32_t levels) {
    if (target->image) return target->width == width && target->height == height && target->format == format;
    const int depth = format == VK_FORMAT_D32_SFLOAT;
    const VkImageUsageFlags usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
        VK_IMAGE_USAGE_SAMPLED_BIT |
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (!image2d_levels(width, height, levels, format, usage,
                 &target->image, &target->allocation, &target->view)) {
        if (target->image) vmaDestroyImage(vk_ctx()->vma, target->image, target->allocation);
        *target = (struct PrivateBloomTarget){0};
        return 0;
    }
    target->width = width, target->height = height, target->format = format;
    VkImageMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = target->image, .subresourceRange = {depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}};
    VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
        .pImageMemoryBarriers = &barrier};
    vkCmdPipelineBarrier2(execution->cb, &dependency);
    execution->recorded++;
    return 1;
}

static int private_post_target(VkExec *ex, struct PrivateBloomTarget *target, uint32_t w, uint32_t h, VkFormat format) {
    return private_post_target_levels(ex, target, w, h, format, 1);
}

static int dof_blits_supported(void) {
    VkFormatProperties depth, color, mask, output;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_D32_SFLOAT, &depth);
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_B10G11R11_UFLOAT_PACK32, &color);
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R8_UNORM, &mask);
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, VK_FORMAT_R16G16B16A16_SFLOAT, &output);
    const VkFormatFeatureFlags blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const VkFormatFeatureFlags color_blit = blit | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (depth.optimalTilingFeatures & blit) == blit &&
           (color.optimalTilingFeatures & color_blit) == color_blit &&
           (mask.optimalTilingFeatures & color_blit) == color_blit &&
           (output.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT);
}

static int dof_blur_target(const VkExec *ex, const VkExecTarget *target) {
    const VkImageUsageFlags transfer = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return target->img && (target->format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 || target->format == VK_FORMAT_R8_UNORM) &&
           target->img->format == target->format &&
           target->samples == 1 && target->layers == 1 && !target->is3d && !target->blocks && target->scale == 1 &&
           target->width == ex->pass_w && target->height == ex->pass_h && target->image != D.color.image &&
           (target->img->usage & transfer) == transfer;
}

int vk_dlaa_dof_begin(VkExec *ex, unsigned level) {
    if (level) {
        // The guest can go directly from the first blur level to the composite.
        int ready = D.dof_started && D.prebloom_active && D.dof_next > 0 && D.dof_next <= (int)level;
        if (level == 3 && D.dof_started && !ready) {
            static unsigned logged;
            if (logged++ < 8 || vk_dlaa_pathlog())
                rt_log("dlaa: pre-DOF replay mismatch: prebloom %d, next %d", D.prebloom_active, D.dof_next);
        }
        return ready;
    }
    if (D.dof_started || D.early_attempted || D.done || !D.armed ||
        D.color.format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || !D.color.img ||
        !(D.color.img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) ||
        D.depth.format != VK_FORMAT_D32_SFLOAT || !D.depth.img ||
        !(D.depth.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        !projection_target(&D.depth, D.projection.depth_serial, &D.projection.dv)) return 0;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (D.projection.sample.owner == D.dof_rejected_owner &&
        D.projection.sample.generation == D.dof_rejected_generation &&
        frame < D.dof_retry_frame) return 0;
    vk_exec_resolve_targets(ex);
    unsigned attachments = 0;
    for (int i = 0; i < ex->pass_ncolor; ++i) {
        if (!ex->color[i].image) continue;
        if (!dof_blur_target(ex, &ex->color[i]) || ++attachments > 2) return 0;
    }
    if (!attachments) return 0;

    uint64_t color = 0;
    int depth = 0;
    vk_texture_lock();
    for (unsigned slot = 0; slot < 128 && !(color && depth); ++slot) {
        uint64_t handle = ex->tex[NVN_SHADER_STAGE_FRAGMENT][slot];
        if (!handle) continue;
        if (!color && prebloom_source(handle)) color = handle;
        view_t view = {0};
        int explicit_view = 0;
        if (!depth && vk_texture_by_id_locked((int)(handle & 0xfffff), &view, &explicit_view) == D.depth.img &&
            D.depth.level == (view.set_levels ? view.base_level : 0) &&
            D.depth.base_layer == (view.set_layers ? view.min_layer : 0)) depth = 1;
    }
    vk_texture_unlock();
    if (!color || !depth) {
        if (vk_dlaa_pathlog()) rt_log("PATHLOG pre-DOF rejected: scene color %d, scene depth %d", color != 0, depth);
        return 0;
    }
    if (!dof_blits_supported()) {
        if (vk_dlaa_pathlog()) rt_log("PATHLOG pre-DOF rejected: incompatible blit formats");
        return 0;
    }
    vk_dlaa_prebloom(ex, color, DRAW_ROLE_DOF);
    if (!D.prebloom_active) {
        D.early_attempted = 0;
        return 0;
    }
    D.dof_started = 1;
    return 1;
}

static void dof_target(VkExecTarget *target, const struct PrivateBloomTarget *private_target) {
    target->image = private_target->image;
    target->private_attachment_view = private_target->view;
    target->img = NULL;
    target->tex = NULL;
    target->level = target->base_layer = 0;
    target->width = private_target->width;
    target->height = private_target->height;
}

static void dof_pack_pyramid(VkExec *ex, struct Size *size) {
    for (unsigned index = PRIVATE_BLOOM_TARGET_COUNT; index < PRIVATE_BLOOM_TARGET_COUNT + 2; ++index) {
        const struct BloomGuestSubresource *base = &D.bloom_guest_subresources[index];
        const struct PrivateBloomTarget *first = &size->bloom_targets[index];
        if (!base->image_serial || first->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
            bloom_guest_index(base->image_serial, base->level + 1, base->layer) != (int)index + 2 ||
            bloom_guest_index(base->image_serial, base->level + 2, base->layer) != (int)index + 4) continue;
        if (!private_post_target_levels(ex, &size->dof_pyramid, first->width, first->height, first->format, 3)) {
            rt_log("dlaa: failed to allocate the DOF mip chain; composite will use the guest mip view");
            return;
        }
        for (unsigned level = 0; level < 3; ++level) {
            const struct PrivateBloomTarget *src = &size->bloom_targets[index + 2 * level];
            const VkImageCopy region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1}, .extent = {src->width, src->height, 1}};
            vkCmdCopyImage(ex->cb, src->image, VK_IMAGE_LAYOUT_GENERAL, size->dof_pyramid.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
            ex->recorded++;
        }
        return;
    }
}

int vk_dlaa_dof_composite(VkExec *ex, const VkExecTarget *guest_color) {
    struct Size *size = D.last;
    const char *rejected = NULL;
    if (!size || ex->pass_ncolor != 1 || !guest_color->img || guest_color->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
        guest_color->samples != 1 || guest_color->layers != 1 || guest_color->scale != 1 ||
        !(guest_color->img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) rejected = "unsupported color attachment";
    else if (!projection_target(guest_color, D.projection.color_serial, &D.projection.cv)) rejected = "color is not the camera attachment";
    else if (!projection_target(&ex->depth, D.projection.depth_serial, &D.projection.dv)) rejected = "depth is not the camera attachment";
    else if (ex->depth.format != VK_FORMAT_D32_SFLOAT || ex->depth.samples != 1 || ex->depth.layers != 1 ||
        !ex->depth.img || !(ex->depth.img->usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) || ex->pipe.ds.dw || ex->pipe.ds.st)
        rejected = "unsupported depth attachment or write state";
    else if (!private_post_target(ex, &size->dof_color, size->ow, size->oh, guest_color->format) ||
        !private_post_target(ex, &size->dof_depth, size->ow, size->oh, VK_FORMAT_D32_SFLOAT)) rejected = "private attachment allocation failed";
    if (rejected) {
        static unsigned logged;
        if (logged++ < 8 || vk_dlaa_pathlog())
            rt_log("dlaa: pre-DOF composite: %s (colors %d, format %d/%d, depth write %u, stencil %u)", rejected,
                   ex->pass_ncolor, (int)guest_color->format, (int)ex->depth.format, ex->pipe.ds.dw, ex->pipe.ds.st);
        return 0;
    }
    vk_exec_barrier(ex);
    full_barrier(ex->cb);
    dof_pack_pyramid(ex, size);
    const VkExecTarget resolved = {.image = size->out, .width = size->ow, .height = size->oh};
    dof_target(&ex->color[0], &size->dof_color);
    bloom_copy(ex, &resolved, &ex->color[0]);
    VkImageBlit copy = {
        .srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, ex->depth.level, ex->depth.base_layer, 1},
        .srcOffsets = {{0, 0, 0}, {(int32_t)ex->depth.width, (int32_t)ex->depth.height, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
        .dstOffsets = {{0, 0, 0}, {(int32_t)size->ow, (int32_t)size->oh, 1}}};
    vkCmdBlitImage(ex->cb, ex->depth.image, VK_IMAGE_LAYOUT_GENERAL, size->dof_depth.image, VK_IMAGE_LAYOUT_GENERAL,
                   1, &copy, VK_FILTER_NEAREST);
    ex->recorded++;
    dof_target(&ex->depth, &size->dof_depth);
    full_barrier(ex->cb);
    return 1;
}

void vk_dlaa_dof_finish(VkExec *ex, const VkExecTarget *guest_targets, unsigned level, int drew) {
    if (!D.dof_started || D.dof_next == 4) return;
    if (!drew) {
        static unsigned rejected;
        if (rejected++ < 8 || vk_dlaa_pathlog())
            rt_log("dlaa: pre-DOF chain rejected at stage %u; using normal reconstruction for this view before retrying", level);
        D.prebloom_active = 0;
        D.done = 0;
        D.ended = 1;
        D.dof_discarded = 1;
        D.dof_rejected_owner = D.projection.sample.owner;
        D.dof_rejected_generation = D.projection.sample.generation;
        D.dof_retry_frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 120;
        D.dof_started = D.dof_next = 0;
        D.replay.route = SCENE_ROUTE_ORIGINAL;
        D.replay.uw = D.replay.rw;
        D.replay.uh = D.replay.rh;
        D.cam_prev_ok = D.projection_resolved = 0;
        D.reset = 1;
        return;
    }
    if (level != 3) {
        vk_dlaa_bloom_finish(ex, guest_targets, 1);
    } else {
        vk_exec_barrier(ex);
        full_barrier(ex->cb);
        bloom_copy(ex, &ex->color[0], &guest_targets[0]);
        full_barrier(ex->cb);
        vk_texture_gpu_written(guest_targets[0].tex);
        static int logged;
        if (!logged) {
            logged = 1;
            rt_log("dlaa: pre-DOF composite completed at %ux%u", ex->pass_w, ex->pass_h);
        }
    }
    D.dof_next = (int)level + 1;
    if (vk_dlaa_pathlog()) rt_log("PATHLOG DOF stage %u: %ux%u", level, ex->pass_w, ex->pass_h);
}

int vk_dlaa_is_dof_pyramid_view(VkImageView view) {
    return view && D.last && view == D.last->dof_pyramid.view;
}

int vk_dlaa_bloom_targets(VkExec *execution, unsigned role, unsigned level, const VkExecTarget *guest_targets) {
    int target_indices[8];
    uint32_t reserved = 0;
    uint32_t guest_width = execution->pass_w, guest_height = execution->pass_h;
    const int dof = (role & DRAW_ROLE_DOF) != 0;
    if (!D.last || (dof ? level > 2 : level < 2 || level > 6) || !execution->pass_ncolor) return 0;
    uint32_t shift = dof ? level + 1 : level;
    uint32_t width = D.last->ow >> shift, height = D.last->oh >> shift;
    if (!width || !height) return 0;
    if (role == VK_BLOOM_PYRAMID) {
        // The scheduler also records unrelated work. Only follow dependencies from a known bloom draw.
        int follows_bloom = 0;
        vk_texture_lock();
        for (unsigned slot = 0; slot < 128 && !follows_bloom; ++slot)
            follows_bloom = vk_dlaa_prebloom_view(execution, execution->tex[NVN_SHADER_STAGE_FRAGMENT][slot], NULL) != VK_NULL_HANDLE;
        vk_texture_unlock();
        for (int index = 0; index < execution->pass_ncolor && !follows_bloom; ++index) {
            const VkExecTarget *guest = &guest_targets[index];
            follows_bloom = guest->img && bloom_guest_index(guest->img->serial, guest->level, guest->base_layer) >= 0;
        }
        if (!follows_bloom) return 0;
    }
    for (int index = 0; index < execution->pass_ncolor; ++index) {
        const VkExecTarget *guest = &guest_targets[index];
        target_indices[index] = -1;
        if (!guest->image) continue;
        if (dof ? !dof_blur_target(execution, guest) :
            (!guest->img || guest->format != VK_FORMAT_B10G11R11_UFLOAT_PACK32 || guest->img->format != guest->format ||
            guest->samples != 1 || guest->layers != 1 || guest->is3d || guest->blocks || guest->scale != 1 ||
            guest->width != guest_width || guest->height != guest_height || guest->image == D.color.image)) return 0;
        int target_index = bloom_guest_index(guest->img->serial, guest->level, guest->base_layer);
        const unsigned begin = dof ? PRIVATE_BLOOM_TARGET_COUNT + 2 * level : 0;
        const unsigned end = dof ? begin + 2 : PRIVATE_BLOOM_TARGET_COUNT;
        if (target_index < 0) {
            for (unsigned candidate = begin; candidate < end; ++candidate) {
                if (D.bloom_guest_subresources[candidate].image_serial || (reserved & (1u << candidate))) continue;
                const struct PrivateBloomTarget *target = &D.last->bloom_targets[candidate];
                if (!target->image || (target->width == width && target->height == height && target->format == guest->format)) {
                    target_index = (int)candidate;
                    break;
                }
            }
        }
        if (target_index < (int)begin || target_index >= (int)end || (reserved & (1u << target_index)) ||
            !private_post_target(execution, &D.last->bloom_targets[target_index], width, height, guest->format)) return 0;
        target_indices[index] = target_index;
        reserved |= 1u << target_index;
    }
    if (!reserved) return 0;
    vk_exec_barrier(execution);
    full_barrier(execution->cb);
    for (int index = 0; index < execution->pass_ncolor; ++index) {
        int target_index = target_indices[index];
        if (target_index < 0) continue;
        const struct PrivateBloomTarget *target = &D.last->bloom_targets[target_index];
        VkExecTarget *attachment = &execution->color[index];
        attachment->image = target->image;
        attachment->private_attachment_view = target->view;
        attachment->img = NULL;
        attachment->level = attachment->base_layer = 0;
        attachment->width = width, attachment->height = height;
        // Seed a new private subresource with the guest's clear/load contents before blending into it.
        if (!D.bloom_guest_subresources[target_index].image_serial)
            bloom_copy(execution, &guest_targets[index], attachment);
    }
    full_barrier(execution->cb);
    return 1;
}

void vk_dlaa_bloom_finish(VkExec *execution, const VkExecTarget *guest_targets, int drew) {
    vk_exec_barrier(execution);
    full_barrier(execution->cb);
    for (int index = 0; index < execution->pass_ncolor; ++index) {
        const VkExecTarget *guest = &guest_targets[index];
        const VkExecTarget *attachment = &execution->color[index];
        if (!attachment->private_attachment_view) continue;
        for (unsigned target_index = 0; target_index < PRIVATE_POST_TARGET_COUNT; ++target_index) {
            if (D.last->bloom_targets[target_index].image != attachment->image) continue;
            if (drew) {
                D.bloom_guest_subresources[target_index] = (struct BloomGuestSubresource){guest->img->serial, guest->level, guest->base_layer};
                // Unclassified reads still see the guest image, without changing its allocation or dimensions.
                bloom_copy(execution, attachment, guest);
                if (target_index >= PRIVATE_BLOOM_TARGET_COUNT) vk_texture_gpu_written(guest->tex);
            } else {
                D.bloom_guest_subresources[target_index] = (struct BloomGuestSubresource){0};
            }
            break;
        }
    }
    full_barrier(execution->cb);
}

static int prebloom_blit_supported(const struct Size *reconstruction, VkFormat source_format, const VkExecTarget *destination) {
    if (!reconstruction || !destination->image || !destination->img || destination->image == reconstruction->tonemap ||
        !scene_color(source_format) || destination->format != source_format || destination->img->format != source_format ||
        destination->view_type != VK_IMAGE_VIEW_TYPE_2D || destination->is3d || destination->samples != 1 ||
        destination->layers != 1 || destination->level || destination->base_layer ||
        !destination->width || !destination->height || !(destination->img->usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return 0;
    VkFormatProperties properties;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, source_format, &properties);
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if (reconstruction->ow != destination->width || reconstruction->oh != destination->height)
        required |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    return (properties.optimalTilingFeatures & required) == required;
}

int vk_dlaa_prebloom_tonemap(VkExec *execution, VkExecTarget *target) {
    struct Size *reconstruction = D.last;
    if (!D.prebloom_active || !prebloom_blit_supported(reconstruction, target->format, target) ||
        (D.bloom_seen && !D.bloom_written)) return 0;
    if (reconstruction->tonemap && reconstruction->tonemap_format != target->format) {
        vk_defer_view(reconstruction->tonemap_view);
        vk_defer_image(reconstruction->tonemap, reconstruction->tonemap_mem);
        reconstruction->tonemap = VK_NULL_HANDLE;
        reconstruction->tonemap_view = VK_NULL_HANDLE;
        reconstruction->tonemap_mem = NULL;
    }
    if (!reconstruction->tonemap) {
        if (!image2d(reconstruction->ow, reconstruction->oh, target->format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                     &reconstruction->tonemap, &reconstruction->tonemap_mem, &reconstruction->tonemap_view)) {
            if (reconstruction->tonemap) vmaDestroyImage(vk_ctx()->vma, reconstruction->tonemap, reconstruction->tonemap_mem);
            reconstruction->tonemap = VK_NULL_HANDLE;
            return 0;
        }
        reconstruction->tonemap_format = target->format;
        VkImageMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
            .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = reconstruction->tonemap, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkDependencyInfo dependency_info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                               .pImageMemoryBarriers = &barrier};
        vkCmdPipelineBarrier2(execution->cb, &dependency_info);
    }
    target->image = reconstruction->tonemap;
    target->private_attachment_view = reconstruction->tonemap_view;
    target->img = NULL;
    target->width = reconstruction->ow, target->height = reconstruction->oh;
    target->level = target->base_layer = target->blocks = 0;
    target->scale = 1;
    target->view_type = VK_IMAGE_VIEW_TYPE_2D;
    return 1;
}

static void prebloom_blit(VkExec *execution, const VkExecTarget *destination) {
    const struct Size *reconstruction = D.last;
    VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{0, 0, 0}, {(int32_t)reconstruction->ow, (int32_t)reconstruction->oh, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, destination->level, destination->base_layer, 1},
        .dstOffsets = {{0, 0, 0}, {(int32_t)destination->width, (int32_t)destination->height, 1}}};
    vk_exec_barrier(execution);
    full_barrier(execution->cb);
    vkCmdBlitImage(execution->cb, reconstruction->tonemap, VK_IMAGE_LAYOUT_GENERAL, destination->image, VK_IMAGE_LAYOUT_GENERAL, 1, &region,
                   reconstruction->ow == destination->width && reconstruction->oh == destination->height ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    full_barrier(execution->cb);
    execution->recorded++;
}

void vk_dlaa_direct_draw(const VkExecTarget *target, uint32_t source, int encode) {
    SceneReplay *scene = &D.replay;
    if (!replay_scene_live() || !scene->tonemap || !target->img || !source) return;
    uint32_t destination = target->img->serial;
    if (destination == source) return;
    if (!encode && source == scene->tonemap) {
        scene->direct_composite = destination;
        scene->direct_window = 0;
    } else if (encode && source == scene->direct_composite) {
        scene->direct_window = destination;
        scene->direct_w = target->width;
        scene->direct_h = target->height;
    }
}

static void scene_tonemap(const VkExecTarget *target, int reconstructed) {
    if (!replay_scene_live() || !target->img || target->level || target->base_layer || target->layers != 1 ||
        target->samples != 1 || target->is3d || !scene_color(target->format)) return;
    if (!reconstructed) {
        D.replay.route = SCENE_ROUTE_ORIGINAL;
        D.replay.uw = D.replay.rw;
        D.replay.uh = D.replay.rh;
    }
    D.replay.direct_composite = D.replay.direct_window = 0;
    D.tonemapped = target->image;
    D.tonemap_serial = D.replay.tonemap = target->img->serial;
    D.packed = VK_NULL_HANDLE;
    D.packed_serial = D.replay.packed = 0;
}

void vk_dlaa_scene_bloom(const VkExec *execution, int reconstructed) {
    D.bloom_seen = 1;
    D.bloom_written = reconstructed;
    if (!replay_scene_live()) return;
    D.replay.bloom_seen = 1;
    D.replay.bloom_written = reconstructed;
    if (reconstructed && D.dof_next == 4) D.replay.route = SCENE_ROUTE_BLOOM;
    D.replay.bw = execution->pass_w;
    D.replay.bh = execution->pass_h;
}

void vk_dlaa_prebloom_finish_tonemap(VkExec *execution, const VkExecTarget *guest_tonemap_target) {
    // Keep the guest chain valid even when the scaler handoff cannot be used.
    prebloom_blit(execution, guest_tonemap_target);
    vk_texture_gpu_written(guest_tonemap_target->tex);
    scene_tonemap(guest_tonemap_target, 1);
    if (vk_dlaa_pathlog())
        rt_log("PATHLOG pre-bloom tonemap private %ux%u, guest_tonemap_target fallback %ux%u",
               D.last->ow, D.last->oh, guest_tonemap_target->width, guest_tonemap_target->height);
}

static void prebloom_scaler_handoff(VkExec *ex, const VkExecTarget *dst) {
    prebloom_blit(ex, dst);
    replay_scene_complete(ex, dst);
    D.stock_output = NULL;
    D.tonemapped = D.packed = VK_NULL_HANDLE;
    if (vk_dlaa_hudless_wanted) {
        D.hl_wait = 1;
        D.hl_ow = dst->width;
        D.hl_oh = dst->height;
        D.hl_pic = dst->img;
        D.hl_pic_image = dst->image;
        D.hl_pic_addr = dst->img ? dst->img->addr : 0;
        D.hl_eval_w = dst->width;
        D.hl_eval_h = dst->height;
    }
}

void vk_dlaa_dispatch_recorded(VkExec *ex) {
    const VkTexImage *pack = D.stock_pack, *output = D.stock_output;
    D.stock_pack = D.stock_output = NULL;
    if (pack) {
        D.packed = pack->image;
        D.packed_serial = pack->serial;
        if (replay_scene_live()) D.replay.packed = pack->serial;
    }
    if (!output) return;
    VkExecTarget dst = {.img = output, .image = output->image, .width = output->width, .height = output->height};
    replay_scene_complete(ex, &dst);
    D.tonemapped = D.packed = VK_NULL_HANDLE;
    if (vk_dlaa_hudless_wanted) {
        D.hl_wait = 1;
        D.hl_ow = output->width;
        D.hl_oh = output->height;
        D.hl_pic = output;
        D.hl_pic_image = output->image;
        D.hl_pic_addr = output->addr;
        D.hl_eval_w = output->width;
        D.hl_eval_h = output->height;
    }
}

static void vk_dlaa_pass_(VkExec *ex);
void vk_dlaa_pass(VkExec *ex) {
    int armed0 = D.armed, done0 = D.done, ended0 = D.ended;
    if (D.hl_wait) hudless_at_pass(ex);
    if (D.past_wait) past_stale_pass(ex);   // before past_pass: a pass into the light target, not the HUD's
    if (D.past_wait) past_pass(ex);
    if ((PL.on || PL.fxaa) && !dl_active()) plain_pass(ex);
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

// OoT scales its picture in compute: after the scene's last pass three dispatches read the light target, the third
// writing the output-sized picture as a storage image; the HUD is then drawn into that picture and it is copied to the
// window. The pass rule above (the first pass larger than the scene runs DLSS) only met the HUD's pass: in a frame with
// no HUD at all (a dialogue between two lines, a cut-scene) no such pass exists, DLSS ran at the window copy, which
// drew the game's own scaled picture over it, and the picture changed between DLSS's and the game's every time the
// interface came or went (the sharpness jump in dialogues). So DLSS runs at the scaling dispatch itself and takes its
// place: the dispatch is not run, DLSS's picture goes into its storage image. The dispatch is known by a storage image
// larger than the armed light target, or (a scene as large as the output, DLAA) the picture the window copy read last
// frame. 1: the dispatch is replaced.
int vk_dlaa_dispatch(VkExec *ex, const GfxShader *cs, uint64_t caller) {
    static int on = -1;
    if (on < 0) on = rt_knob("DLAA_AT_DISPATCH", "1");
    D.stock_pack = D.stock_output = NULL;
    if (D.hl_wait && cs) hudless_track(ex, cs);   // after the evaluation: the picture the HUD-less copy is taken of
    if (D.past_wait && cs) past_stale_dispatch(ex, cs);   // the light target written after DLSS: no copy this frame
    if (D.past_wait && cs && dl_active() && past_scaler(ex, cs)) return 1;   // DLAA's picture in place of the game's scaler's
    if ((PL.on || PL.fxaa) && PL.wait && cs && !dl_active() && plain_dispatch(ex, cs)) return 1;   // no upscaler: a plain scaling
    if (D.dof_discarded) return 0;
    const int checked = D.tonemapped != VK_NULL_HANDLE;
    const int prebloom = checked && D.prebloom_active;
    const int packs_prebloom = checked && caller == MOD_MAIN_BASE + 0x14e3b24;
    const int scales_prebloom = checked && caller == MOD_MAIN_BASE + 0x251bc0 && D.packed;
    if (packs_prebloom) {
        D.packed = VK_NULL_HANDLE;
        D.packed_serial = 0;
    }
    if (!cs || (!packs_prebloom && !scales_prebloom && (!on || !dl_active() || D.done || !D.armed || deferred))) return 0;
    if (scene_projection_enabled() && !fsr1() && !D.projection.sample.token) return 0;
    const GfxShaderRes *r;
    if (packs_prebloom || scales_prebloom) {
        int nt = gfx_shader_resources(cs, GFX_RES_TEX, &r);
        int reads_tonemap = 0, reads_prebloom_packed = 0;
        const VkTexImage *out = NULL;
        vk_texture_lock();
        for (int i = 0; i < nt; i++) {
            if (r[i].slot < 0 || r[i].slot >= 128) continue;
            uint64_t h = ex->tex[5][r[i].slot];
            if (!h) continue;
            view_t v;
            int hv = 0;
            const VkTexImage *img = vk_texture_by_id_locked((int)(h & 0xfffff), &v, &hv);
            if (!img) continue;
            const int base = !hv || ((!v.set_levels || !v.base_level) && (!v.set_layers || !v.min_layer));
            if (base && img->image == D.tonemapped && img->serial == D.tonemap_serial) reads_tonemap = 1;
            TexVkFormat sampled_format;
            if (base && img->image == D.packed && img->serial == D.packed_serial &&
                img->format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                (!hv || !v.set_format || (tex_vk_format(v.format, &sampled_format) && sampled_format.vk == img->format)))
                reads_prebloom_packed = 1;
            if (hv && v.set_format) {
                TexVkFormat tvf;
                if (tex_vk_format(v.format, &tvf) && tvf.vk == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 &&
                    base && img->image == D.packed && img->serial == D.packed_serial)
                    reads_prebloom_packed = 1;
            }
        }
        int n = gfx_shader_resources(cs, GFX_RES_IMG, &r);
        if (vk_dlaa_pathlog())
            rt_log("PATHLOG scene compute caller %#llx: color match %d packed match %d images %d",
                   (unsigned long long)caller, reads_tonemap, reads_prebloom_packed, n);
        if (n != 1) {
            vk_texture_unlock();
            return 0;
        }
        for (int i = 0; i < n && !out; i++) {
            if (r[i].slot < 0 || r[i].slot >= 32) continue;
            uint64_t h = ex->img[5][r[i].slot];
            if (!h) continue;
            view_t v;
            int hv = 0;
            const VkTexImage *img = vk_texture_by_id_locked((int)(h & 0xfffff), &v, &hv);
            if (!img || !(img->aspect & VK_IMAGE_ASPECT_COLOR_BIT)) continue;
            if (hv && ((v.set_levels && v.base_level) || (v.set_layers && v.min_layer) ||
                       (v.set_target && v.target != NVN_TEXTURE_TARGET_2D) || v.set_swizzle)) continue;
            TexVkFormat storage_format;
            if (packs_prebloom && reads_tonemap && img->image != D.tonemapped) {
                const int packed = hv && v.set_format && tex_vk_format(v.format, &storage_format) &&
                                   storage_format.vk == VK_FORMAT_R32_UINT;
                const int float_blend = img->format == VK_FORMAT_R16G16B16A16_SFLOAT &&
                    img->type == VK_IMAGE_TYPE_2D && img->layers == 1 && img->samples == 1 &&
                    (!hv || !v.set_format || (tex_vk_format(v.format, &storage_format) && storage_format.vk == img->format));
                if (packed || float_blend) D.stock_pack = img;
            }
            if (scales_prebloom && reads_prebloom_packed && (!hv || !v.set_format ||
                (tex_vk_format(v.format, &storage_format) && storage_format.vk == img->format)) &&
                img->image != D.tonemapped && img->image != D.packed &&
                img->type == VK_IMAGE_TYPE_2D && img->view_type == VK_IMAGE_VIEW_TYPE_2D &&
                scene_color(img->format) && img->layers == 1 && img->samples == 1) {
                D.stock_output = img;
                VkExecTarget destination = {.image = img->image, .format = img->format, .view_type = img->view_type,
                    .layers = img->layers, .width = img->width, .height = img->height, .samples = img->samples, .img = img};
                if (on && prebloom && D.last && prebloom_blit_supported(D.last, D.last->tonemap_format, &destination))
                    out = img;
            }
        }
        if (out) vk_texture_storage_bound_locked(out);
        vk_texture_unlock();
        if (scales_prebloom && !out && vk_dlaa_pathlog())
            rt_log("PATHLOG pre-bloom scaler handoff rejected: packed source or destination did not match");
        if (!out) return 0;
        VkExecTarget dst = {.image = out->image, .format = out->format, .view_type = VK_IMAGE_VIEW_TYPE_2D,
                            .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .layers = 1, .width = out->width, .height = out->height,
                            .samples = 1, .img = out};
        vk_exec_pass_end(ex);
        vk_exec_results_point(ex);
        prebloom_scaler_handoff(ex, &dst);
        static int first;
        if (!first++ || vk_dlaa_pathlog())
            rt_log("dlaa: pre-bloom scaler handoff %ux%u -> %ux%u", D.last->ow, D.last->oh, dst.width, dst.height);
        return 1;
    }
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
        D.hl_later = 1;
        int wrote = evaluate(ex, NULL, EVALUATE_NORMAL);
        D.hl_later = 0;
        if (wrote && past_on() && D.pic) D.past_wait = 1, past_seen_img = NULL;   // past_scaler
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
    D.hl_later = 1;
    int wrote = evaluate(ex, &dst, EVALUATE_NORMAL);
    D.hl_later = 0;
    if (wrote) {
        if (D.projection.sample.token && !D.projection_conflict) replay_scene_start();
        if (replay_scene_live()) {
            D.replay.route = SCENE_ROUTE_LATE;
            D.replay.uw = dst.width;
            D.replay.uh = dst.height;
            replay_scene_complete(ex, &dst);
        }
    }
    return wrote;   // nothing written (dl_pause): the game's own dispatch scales this frame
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
        if (scene_projection_enabled() && !fsr1() && D.projection.sample.token) return;
        int one = ex->pass_ncolor == 1 && c->image && !z->image && c->image != D.color.image && c->samples <= 1 &&
                  !c->is3d;
        D.oot_pass = 1;   // a pause screen's scene (vk_dlaa_fg_inputs)
        if (one && c->width > D.color.width && c->height > D.color.height) {
            D.ended = D.done = D.up = 1;
            D.at_pass++;
            VkExecTarget sub = *c;
#ifdef GAME_NS2
            // Handheld (REKARINA_OPERATION_MODE=handheld): the pause screen's scene goes straight into the 2560x1440
            // window target, whose top left 3/4 is the picture the present shows (nvn_api_obj.c). DLSS made the whole
            // target from a 1920x1080 scene: 1.8 times the pixels for nothing on a laptop's RTX 3050 (41-54 ms a frame,
            // 20 fps in the menu, a tester's log, rc.12), and the shown quarter was the scene's top left enlarged.
            if (ov_handheld() && c->width * 3 / 4 >= D.color.width && c->height * 3 / 4 >= D.color.height)
                sub.width = c->width * 3 / 4, sub.height = c->height * 3 / 4;
#endif
            evaluate(ex, &sub, EVALUATE_NORMAL);
        } else if (one && output_target(c->format) && c->width == D.color.width &&
                   c->height == D.color.height) {
            D.ended = D.done = 1;
            evaluate(ex, NULL, EVALUATE_NORMAL);
        }
        D.oot_pass = 0;
        return;
    }
    if (!D.ended) {
        if (!ex->pass_w || ex->pass_w * 4 > D.color.width) return;
        D.ended = 1;
        if (D.color.width >= o[0]) D.done = 1, evaluate(ex, NULL, EVALUATE_NORMAL);   // DLAA in place; else wait for the scaling pass
        return;
    }
    // the game's scaling pass: one colour target of the output size, no depth
    if (ex->pass_ncolor == 1 && c->image && !z->image && scene_color(c->format) && c->width > D.color.width &&
        c->width == o[0] && c->height == o[1] && c->samples <= 1 && !c->is3d) {
        D.done = D.up = 1;
        evaluate(ex, c, EVALUATE_NORMAL);
    }
}


// OoT's frame takes no jitter (next_jitter), so while the camera stands DLSS's history repeats one sample of each
// pixel and its picture goes soft within a few frames, and sharp again at the next camera motion. The present sharpens
// DLSS's picture on every frame (vk_fsr.c), standing or not: RCAS's limiter narrows that difference from 5.5x to 1.7x.
// Following the camera instead switched the sharpening on and off through a dialogue, which showed as flicker.
// With the upscalers' own sharpness set (vk_dlaa_up_sharpness) DLSS's picture is sharpened before the HUD instead
// (sharpen_out), and the present leaves it alone.
int vk_dlaa_sharpens(void) {
    static int forced = -2;   // -1: unset, else the explicit REKARINA_DLAA_SHARPEN value
    if (forced == -2) {
        const char *set = cfg_get("REKARINA_DLAA_SHARPEN");
        forced = set && *set ? rt_knob("DLAA_SHARPEN", "1") : -1;
    }
    // The CPU projection jitter (scene_projection_enabled) gives DLSS real sub-pixel samples, so the standing-camera
    // softness this sharpening evens out is gone and the 1:1 RCAS only over-sharpens DLSS's picture (crunchy grass,
    // shimmer). Unset, it is off while that jitter runs, checked every call so a live jitter toggle or a late patch
    // set registration is followed; REKARINA_DLAA_SHARPEN=1 or 0 still decides when given.
    int on = forced >= 0 ? forced : !scene_projection_enabled();
    // FSR 1 runs its own RCAS (vk_fsr_scene); past the game's scaler sharpen_out does (out_sharpness)
    return on && dl_active() && !fsr3() && !fsr1() && vk_dlaa_up_sharpness() < 0 && !past_on();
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
    {   // DEBUG-UPSHARPCYCLE: REKARINA_UPSCALER_SHARPNESS_CYCLE (or REKARINA_SHARPNESS_CYCLE, the Sharpness row's)
        // =<v1>,<v2>,...:<presents> steps that sharpness through the values, each for that many presents (one camera,
        // several values in one run)
        static struct { const char *knob, *key; int nv, vals[8], cur; unsigned per; } cy[2] = {
            {"REKARINA_UPSCALER_SHARPNESS_CYCLE", "REKARINA_UPSCALER_SHARPNESS", -1, {0}, -1, 0},
            {"REKARINA_SHARPNESS_CYCLE", "REKARINA_SHARPNESS", -1, {0}, -1, 0}};
        uint64_t presents = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);   // the frame the shots log
        for (int k = 0; k < 2; k++) {
            if (cy[k].nv < 0) {
                cy[k].nv = 0;
                const char *e = cfg_get(cy[k].knob), *colon = e ? strchr(e, ':') : NULL;
                for (const char *p = e; colon && p < colon && cy[k].nv < 8; p++) {
                    cy[k].vals[cy[k].nv++] = atoi(p);
                    while (p < colon && *p != ',') p++;
                }
                cy[k].per = colon ? (unsigned)atoi(colon + 1) : 0;
                if (!cy[k].per) cy[k].nv = 0;
            }
            if (!cy[k].nv) continue;
            int want = cy[k].vals[(presents / cy[k].per) % (unsigned)cy[k].nv];
            if (want == cy[k].cur) continue;
            char v[16];
            snprintf(v, sizeof v, "%d", cy[k].cur = want);
            cfg_set(cy[k].key, v);
            rt_log("dlaa: test cycle: %s %d from frame %llu", cy[k].key, want, (unsigned long long)presents);
        }
    }
    // The texture bias. REKARINA_DLSS_BIAS_FOLLOW=1 (a test): the upscaling modes' extra level below log2(render /
    // output), NVIDIA's -1, is taken by the upscalers' sharpness (the Sharpness row's at auto) in quarter levels: none at
    // 0 %, all of it at 100 %.
    // A scene drawn at the picture's own size takes no upscaling bias: OoT's pause screens draw the hero on the
    // Equipment tab at the picture's size in every mode (vk_dlaa_pass_), and Quality's -1.58 there sampled the hair's
    // textures one and a half levels too fine; DLAA's history could not settle it and the hair stayed grainy and jagged
    // on a standing hero, where DLAA's own picture (bias 0) was smooth (a player at Quality 4K; n48 eq6/eq7, 2026-12-05).
    // The evaluation of the frame before decides (D.scene_full): the first frame of a pause screen still has the bias.
    // REKARINA_DLSS_BIAS_FULL=1: the mode's bias there as before (test).
    static int full_keep = -1;
    if (full_keep < 0) full_keep = rt_knob("DLSS_BIAS_FULL", "0");
    int b = dl_active(), full = b && D.scene_full && !full_keep && (fsr1() || res_dlss_upscales());
    static float bias_now = 0.0f;
    float bias = 0.0f;
    if (full) bias = 0.0f;   // (DLAA keeps its own: REKARINA_DLAA_BIAS below)
    else if (b && fsr1()) bias = fsr1_bias();
    else if (b) {
        static int follow = -1;
        if (follow < 0) follow = rt_knob("DLSS_BIAS_FOLLOW", "0");
        int up = vk_dlaa_up_sharpness();
        float share = !follow ? 1.0f : (float)(up >= 0 ? up : cfg_int("REKARINA_SHARPNESS")) / 100.0f;
        bias = res_dlss_lod_bias_share(share < 0 ? 0.0f : share > 1 ? 1.0f : share);
        if (follow) bias = roundf(bias * 4.0f) / 4.0f;
        // DEBUG-DLAABIAS: REKARINA_DLAA_BIAS=<levels>: a texture bias in DLAA too, where log2(render / output) is 0 and
        // the extra level of the upscaling modes is not taken (the 3D drawn at twice the size samples one level finer)
        static float dlaa_bias = 1e9f;
        if (dlaa_bias > 1e8f) { const char *e = cfg_get("REKARINA_DLAA_BIAS"); dlaa_bias = e && *e ? (float)atof(e) : 0.0f; }
        if (!res_dlss_upscales()) bias += dlaa_bias;
    }
    static int full_was;
    if (b != bias_on || bias != bias_now) {
        static unsigned full_told;
        if (b == bias_on && full != full_was) {
            if (full_told++ < 4)
                rt_log("dlaa: texture bias %.2f: the scene is drawn at %s (switch %u)", bias,
                       full ? "the picture's size (a pause screen)" : "the mode's size again", full_told);
        } else if (b == bias_on && bias != bias_now) rt_log("dlaa: texture bias %.2f with the sharpness", bias);
        bias_on = b, bias_now = bias, vk_sampler_dlss_bias(bias);
    }
    full_was = full;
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

// REKARINA_PLAIN_SCALER = auto (the default): the plain scaling where the game's scaler network has no tensor cores to
// run on. Its matrix multiplies (HMMA.16816) run on cooperative matrices where the device has them
// (gfx_shader_coop_matrix, vk_device.c) and are emulated in shared memory everywhere else: GTX 10 and 16 cards, AMD's
// RDNA 1 and 2, older cards. There that one dispatch took 8.0 to 9.4 ms of a GTX 1660 Ti's frame of about 28.5 ms of GPU
// work at 2560x1440 (a tester's pass timings, rc.18), against 0.53 ms on an RTX 5070's tensor cores, while the plain
// scaling and its RCAS cost a fraction of a millisecond. With no upscaler the scene has the picture's own size and
// all the network adds is its sharpening, which RCAS gives here at the Sharpness row (a touch softer at the row's
// default, docs/oot-notes.md), as the handheld profiles have had it since 2026-11-29 (cfg.c). 0 and 1 choose.
static int plain_wanted(void) {
    const char *v = cfg_value("REKARINA_PLAIN_SCALER");
    if (strcmp(v, "auto")) return strcmp(v, "0") != 0;
    int on = !gfx_shader_coop_matrix;
    static int told = -1;
    if (told != on)
        told = on, rt_log("dlaa: plain_scaler = auto: the game's scaler network %s", on
                          ? "gives way to a plain scaling where there is no upscaler (its matrix multiplies are emulated here)"
                          : "stays (cooperative matrices run its matrix multiplies)");
    return on;
}

void vk_dlaa_frame(void) {
    D.replay = (SceneReplay){0};
    D.capture_key = (SceneReplayKey){0};
    D.capture_source = D.capture_copy = VK_NULL_HANDLE;
    D.capture_copy_address = 0;
    D.clean_output = VK_NULL_HANDLE;
    D.clean_output_address = 0;
    D.stock_pack = D.stock_output = NULL;
    D.prebloom_active = D.early_attempted = D.bloom_seen = D.bloom_written = 0;
    D.dof_started = D.dof_next = D.dof_discarded = 0;
    memset(D.bloom_guest_subresources, 0, sizeof D.bloom_guest_subresources);
    D.tonemapped = D.packed = VK_NULL_HANDLE;
    D.tonemap_serial = D.packed_serial = 0;
    vk_dlaa_swap_img = NULL, vk_dlaa_swap_view = VK_NULL_HANDLE;
    dlss_mode();
    preset_check();
    // the game's scaler with no upscaler (plain_dispatch): the frame's last candidate is the scaler from now on
    if (PL.seen && PL.seen != PL.cs) PL.cs = PL.seen;
    PL.wait = 0, PL.seen = NULL, PL.seen_img = NULL, PL.comp = NULL;
    PL.on = plain_wanted();
    PL.fxaa = !strcmp(cfg_value("REKARINA_EDGE_AA"), "fxaa");
    if (PL.on && (PL.frames == 300 || (PL.frames && PL.frames % 18000 == 0))) {
        static uint64_t told;
        if (told != PL.frames)
            told = PL.frames, rt_log("dlaa: the game's scaler replaced by a plain scaling in %llu of %llu frames with a scene",
                                     (unsigned long long)PL.done, (unsigned long long)PL.frames);
    }
    int on = N.available && cfg_bool("REKARINA_DLAA");
    if (on != D.on) {
        rt_log("dlaa: %s", on ? "on" : "off");
        D.on = on;
        scene_projection_feedback(NULL, 0, 0, 0);
        D.projection_history.token = 0;
        D.projection = (p_scene_projection){0};
        D.projection_resolved = D.projection_conflict = 0;
        // either way the next DLAA frame starts a new history from an unjittered frame
        D.reset = 1, D.cam_prev_ok = 0, D.jit_ok = D.jit_used = D.armed = D.done = D.gbuf = D.ended = D.up = 0;
        D.hold = 0;
        D.paused = 0, D.fails = 0, D.pause_final = 0;   // switched on again: tried at once (dl_pause)
        D.past_wait = 0, D.past_seen = NULL, past_seen_img = NULL;
        return;
    }
    if (D.hl_wait) D.hl_missed++, D.hl_wait = 0;   // no pass of the HUD or the window copy came: no HUD-less picture
    D.hl_pic = NULL, D.hl_pic_image = VK_NULL_HANDLE, D.hl_pic_addr = 0;
    // DLAA past the game's scaler (past_scaler): the frame's last dispatch of a picture is the scaler's from now on
    if (D.past_seen && D.past_seen != D.past_cs) {
        if (D.past_cs) D.past_missed++;
        D.past_cs = D.past_seen;
    }
    if (D.past_wait) D.past_missed++, D.past_wait = 0;
    D.past_seen = NULL, past_seen_img = NULL;
    if (past_on() && (D.past_done == 300 || (D.past_done && D.past_done % 18000 == 0))) {
        static uint64_t told;
        if (told != D.past_done)
            told = D.past_done, rt_log("dlaa: %llu frames past the game's scaler, %llu evaluated frames not (%llu of them "
                                       "with the light target drawn into after DLSS)", (unsigned long long)D.past_done,
                                       (unsigned long long)D.past_missed, (unsigned long long)D.past_stale);
    }
    if (D.paused && D.on && !D.failed) {   // a failed creation's pause (dl_pause)
        dl_resume_check();
        return;
    }
    if (!dl_active() && !D.projection.sample.token) return;
    if (__builtin_expect(reload_mode() > 0, 0)) {   // DEBUG-DLSSRELOAD
        static int was;
        int no_scene = perf_scene_frames_ago() >= 30;   // a loading screen (vk_texture.c)
        if (no_scene && !was) {
            int n = 0;
            for (int i = 0; i < 5; i++)
                if (D.sizes[i].out || D.sizes[i].feat) free_size(&D.sizes[i]), n++;   // waits for the GPU first
            D.last = NULL, D.early_full = 0, D.fails = 0;
            static int reloads;
            rt_log("dlaa: DEBUG-DLSSRELOAD: a loading screen: %d sizes freed (reload %d)", n, ++reloads);
        }
        if (!no_scene && was && reload_mode() == 3 && !reload_refused) {   // =3: the scene's creation 6 s into it
            D.paused = 1, D.pause_load = 0, D.pause_until_ns = plat_now_ns() + 6000000000ull;
            rt_log("dlaa: DEBUG-DLSSRELOAD: the scene's DLSS is made 6 s into it");
        }
        was = no_scene;
    }
    if (dl_active() && !D.done) D.frames_missed++;
    if (D.jit_used && !D.done) D.hold = 60, D.holds++;   // jittered but not resolved: that frame shook
    else if (D.hold) D.hold--;
    if (!D.done) D.jit_ok = 0;
    D.armed = D.done = D.jit_used = D.gbuf = D.ended = D.up = D.ids_ok = 0;
    if ((D.projection.sample.token || D.projection_history.token) && !D.projection_resolved) {
        scene_projection_feedback(NULL, 0, 0, 0);
        D.projection_history.token = 0;
        D.cam_prev_ok = 0, D.reset = 1;
        D.fg_fresh = D.fg_cam_ok = 0;
    }
    D.projection = (p_scene_projection){0};
    D.projection_resolved = D.projection_conflict = 0;
    D.pj_n = 0;
    SJ.stamp++, SJ.nctx = 0;
    // a frame whose evaluation took the camera reset the scene contexts there (evaluate): what is collected now is the
    // next frame's; a frame without an evaluation resets them here, as before
    if (D.cam_taken && D.nviews) D.cam_early++;
    if (!D.cam_taken) views_reset();
    D.cam_taken = 0;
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

// ---------------------------------------------------------------- DLSS Frame Generation through NGX (vk_ngxfg)
// vk_ngxsc.c's swapchain records this at the end of a frame's present command buffer, the frame's picture with its HUD
// in `frame`: NVIDIA's frame generation makes `count` pictures between the previous call's frame and this one into
// out[0..count-1], one evaluation each (MultiFrameIndex 1 to count of MultiFrameCount count). The parameters are the
// ones NVIDIA's helper NGX_VK_EVALUATE_DLSSG sets (DLSS SDK, nvsdk_ngx_helpers_dlssg_vk.h), from what the Streamline
// path tags (vk_dlssg.c vk_dlssg_frame): the depth and motion vectors of the frame DLSS last ran on, its jitter and
// camera, and the picture without the HUD (gfx_present.c hudless_record).
int vk_ngxfg_max(void) { return vk_ngxfg_wanted() && N.available && !FG.failed ? FG.max : 0; }
void vk_ngxfg_reset(void) { FG.reset = 1; }

// The feature for the frame's size and format: made at the first evaluation, again after a resize.
static int fg_feature(VkCommandBuffer cb, const VkNgxImage *frame, uint32_t dw, uint32_t dh) {
    if (FG.feat && FG.w == frame->w && FG.h == frame->h && FG.fmt == frame->fmt) return 1;
    if (!FG.p && !NGX_OK(N.alloc_params(&FG.p))) {
        FG.p = NULL, FG.failed = 1;
        rt_log("ngxfg: NGX gave no parameter block: frame generation off for this run");
        return 0;
    }
    if (FG.feat) N.release(FG.feat), FG.feat = NULL;   // the old size's evaluations are done (vk_ngxsc.c drained first)
    p_setu(FG.p, "CreationNodeMask", 1);
    p_setu(FG.p, "VisibilityNodeMask", 1);
    p_setu(FG.p, "Width", frame->w);
    p_setu(FG.p, "Height", frame->h);
    p_setu(FG.p, "DLSSG.BackbufferFormat", (unsigned)frame->fmt);   // NVSDK_NGX_DLSSG_Create_Params: a VkFormat
    NgxResult r = N.create(cb, NGX_FEATURE_FRAME_GENERATION, FG.p, &FG.feat);
    if (!NGX_OK(r) || !FG.feat) {
        FG.feat = NULL, FG.failed = 1;
        rt_log("ngxfg: NGX refused the frame generation feature (%08x): frame generation off for this run", (unsigned)r);
        return 0;
    }
    FG.w = frame->w, FG.h = frame->h, FG.fmt = frame->fmt, FG.reset = 1;
    rt_log("ngxfg: frame generation feature for %ux%u pictures (format %d); depth and motion vectors %ux%u", frame->w,
           frame->h, (int)frame->fmt, dw, dh);
    return 1;
}

// A subrectangle from the top left corner: DLSSG.<what>SubrectBaseX/BaseY/Width/Height.
static void fg_rect(const char *what, uint32_t w, uint32_t h) {
    static const char *const part[4] = {"BaseX", "BaseY", "Width", "Height"};
    const unsigned v[4] = {0, 0, w, h};
    char k[96];
    for (int i = 0; i < 4; i++) snprintf(k, sizeof k, "DLSSG.%sSubrect%s", what, part[i]), p_setu(FG.p, k, v[i]);
}

int vk_ngxfg_evaluate(VkCommandBuffer cb, const VkNgxImage *frame, const VkNgxImage *hudless,
                      const VkNgxImage *ui_alpha, const VkNgxImage *out, int count) {
    if (!vk_ngxfg_max() || count < 1) return 0;
    if (count > FG.max) count = FG.max;
    VkFfxImage d, m;
    VkImageView dv, mv;
    VkDlaaCamera cam;
    float jx = 0, jy = 0;
    int reset = 0;
    if (!vk_dlaa_fg_inputs(&d, &m, &jx, &jy, &reset) || !vk_dlaa_fg_views(&dv, &mv) || !vk_dlaa_fg_camera(&cam)) {
        FG.reset = 1;   // no inputs for this frame (a pause screen, no DLSS this frame): the next one starts afresh
        return 0;
    }
    if (!fg_feature(cb, frame, d.width, d.height)) return 0;
    NgxParam *p = FG.p;
    NgxResourceVK rframe = res_image(frame->view, frame->img, frame->fmt, frame->w, frame->h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK rdepth = res_image(dv, d.image, d.format, d.width, d.height, VK_IMAGE_ASPECT_DEPTH_BIT, 0);
    NgxResourceVK rmv = res_image(mv, m.image, m.format, m.width, m.height, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK rhl, ruia;
    if (hudless) rhl = res_image(hudless->view, hudless->img, hudless->fmt, hudless->w, hudless->h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    if (ui_alpha) ruia = res_image(ui_alpha->view, ui_alpha->img, ui_alpha->fmt, ui_alpha->w, ui_alpha->h, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    const struct { const char *k; void *v; } ptrs[] = {
        {"DLSSG.Backbuffer", &rframe}, {"DLSSG.MVecs", &rmv}, {"DLSSG.Depth", &rdepth},
        {"DLSSG.HUDLess", hudless ? &rhl : NULL}, {"DLSSG.UI", NULL}, {"DLSSG.UIAlpha", ui_alpha ? &ruia : NULL},
        {"DLSSG.BidirectionalDistortionField", NULL}, {"DLSSG.OutputReal", NULL},
        {"DLSSG.OutputDisableInterpolation", NULL},
        {"DLSSG.CameraViewToClip", cam.view_to_clip}, {"DLSSG.ClipToCameraView", cam.clip_to_view},
        {"DLSSG.ClipToLensClip", NULL}, {"DLSSG.ClipToPrevClip", cam.clip_to_prev_clip},
        {"DLSSG.PrevClipToClip", cam.prev_clip_to_clip}};
    for (size_t i = 0; i < sizeof ptrs / sizeof *ptrs; i++) p_setp(p, ptrs[i].k, ptrs[i].v);
    const struct { const char *k; float v; } floats[] = {
        {"DLSSG.JitterOffsetX", jx}, {"DLSSG.JitterOffsetY", jy},
        {"DLSSG.MvecScaleX", 1.0f / (float)m.width}, {"DLSSG.MvecScaleY", 1.0f / (float)m.height},   // render pixels
        {"DLSSG.CameraPinholeOffsetX", 0}, {"DLSSG.CameraPinholeOffsetY", 0},
        {"DLSSG.CameraNear", 0.1f}, {"DLSSG.CameraFar", 1e8f},   // OoT's projection, as vk_dlssg.c gives Streamline
        {"DLSSG.CameraFOV", cam.fov_y}, {"DLSSG.CameraAspectRatio", cam.aspect}};
    for (size_t i = 0; i < sizeof floats / sizeof *floats; i++) p_setf(p, floats[i].k, floats[i].v);
    static const char axis[3] = {'X', 'Y', 'Z'};
    const struct { const char *k; const float *v; } vecs[] = {
        {"Pos", cam.pos}, {"Up", cam.up}, {"Right", cam.right}, {"Fwd", cam.fwd}};
    for (size_t i = 0; i < sizeof vecs / sizeof *vecs; i++)
        for (int a = 0; a < 3; a++) {
            char k[48];
            snprintf(k, sizeof k, "DLSSG.Camera%s%c", vecs[i].k, axis[a]);
            p_setf(p, k, vecs[i].v[a]);
        }
    const struct { const char *k; unsigned v; } uints[] = {
        {"DLSSG.ColorBuffersHDR", 0}, {"DLSSG.DepthInverted", 0}, {"DLSSG.CameraMotionIncluded", 1},
        {"DLSSG.Reset", (unsigned)(reset || FG.reset)}, {"DLSSG.AutomodeOverrideReset", 0},
        {"DLSSG.NotRenderingGameFrames", 0}, {"DLSSG.OrthoProjection", 0}, {"DLSSG.MvecDilated", 0},
        {"DLSSG.MenuDetectionEnabled", 0}, {"DLSSG.MultiFrameCount", (unsigned)count}};
    for (size_t i = 0; i < sizeof uints / sizeof *uints; i++) p_setu(p, uints[i].k, uints[i].v);
    fg_rect("MVecs", m.width, m.height);
    fg_rect("Depth", d.width, d.height);
    fg_rect("HUDLess", frame->w, frame->h);
    fg_rect("InputBackbuffer", frame->w, frame->h);
    fg_rect("OutputInterpolated", frame->w, frame->h);
    int made = 0;
    for (; made < count; made++) {
        NgxResourceVK ro = res_image(out[made].view, out[made].img, out[made].fmt, out[made].w, out[made].h,
                                     VK_IMAGE_ASPECT_COLOR_BIT, 1);
        p_setp(p, "DLSSG.OutputInterpolated", &ro);
        p_setu(p, "DLSSG.MultiFrameIndex", (unsigned)(made + 1));
        NgxResult r = N.evaluate(cb, FG.feat, p, NULL);
        if (!NGX_OK(r)) {
            static int said;
            if (said++ < 8) rt_log("ngxfg: frame generation's evaluation %d of %d failed (%08x)", made + 1, count, (unsigned)r);
            break;
        }
    }
    full_barrier(cb);   // the pictures are read by the presenter's copies; NGX's own work stays inside the barrier
    FG.reset = 0;
    FG.evals++;
    if (made && (FG.evals == 1 || FG.evals % 3600 == 0))
        rt_log("ngxfg: %llu frames generated for so far, %d per rendered frame now", (unsigned long long)FG.evals, made);
    return made;
}

// The feature and its parameters go once the device is idle (vk_ngxsc.c vk_ngxsc_release); the next evaluation makes
// them again.
void vk_ngxfg_release(void) {
    if (FG.feat && N.release) N.release(FG.feat);
    if (FG.p && N.destroy_params) N.destroy_params(FG.p);
    FG.feat = NULL, FG.p = NULL, FG.w = FG.h = 0, FG.fmt = VK_FORMAT_UNDEFINED, FG.reset = 1;
}

#include "vk_dlss5.inc"

// ---- REKARINA_SKIN_MOTION (docs/skin-motion.md): the model motion controls the skinned motion pass reads.
// Adapted from arnaudcouturier/rekarina 269486e/c3e6f9c (GPL-3.0), after ShortFuse's NX2navi (MIT). Off by default:
// vk_dlaa_model_motion is 0 and nothing below changes a frame.
static int skin_motion_setting(void) {
    static int on = -1;
    if (on < 0) on = cfg_bool("REKARINA_SKIN_MOTION");
    return on;
}
static MotionVectorsMode skin_mv_mode = MOTION_VECTORS_HYBRID;
static int skin_reverse_only;
MotionVectorsMode vk_dlaa_motion_vectors(void) { return __atomic_load_n(&skin_mv_mode, __ATOMIC_RELAXED); }
void vk_dlaa_set_motion_vectors(MotionVectorsMode mode) {
    if (mode >= MOTION_VECTORS_OFF && mode <= MOTION_VECTORS_HYBRID) __atomic_store_n(&skin_mv_mode, mode, __ATOMIC_RELAXED);
}
int vk_dlaa_model_motion(void) { return skin_motion_setting() && motion_vectors_models(vk_dlaa_motion_vectors()); }
int vk_dlaa_record_model_motion(void) { return vk_dlaa_model_motion() && dl_active() && !fsr1(); }
int vk_dlaa_reverse_only_requested(void) { return __atomic_load_n(&skin_reverse_only, __ATOMIC_RELAXED); }
void vk_dlaa_set_reverse_only(int enabled) { __atomic_store_n(&skin_reverse_only, !!enabled, __ATOMIC_RELAXED); }
int vk_dlaa_reverse_only(void) { return vk_dlaa_reverse_only_requested(); }
int vk_dlaa_fg_only(void) { return 0; }

const SceneProjection *vk_dlaa_previous_projection(uint64_t frame) {
    return frame && D.projection_history.token && D.projection_history_frame == frame - 1 ? &D.projection_history : NULL;
}

// Last frame's view distances (mv_pass's depth_out with REKARINA_DLAA_ZFIT) for the depth-guarded model motion
// shader, noted by skin_pose_note at the end of mv_pass.
static struct {
    uint64_t frame;
    uint32_t w, h;
    VkImageView view;
    float history[4];   // last frame's jitter, its projection's clip.w terms (view_to_clip[11], [15])
    int valid;
} SKP;

static void skin_pose_note(const struct Size *e, int zfit, float jx, float jy) {
    if (!skin_motion_setting()) return;
    SKP.valid = zfit && D.fg_cam_ok;
    SKP.frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    SKP.w = e->w, SKP.h = e->h;
    SKP.view = e->dist_view[e->dist_cur ^ 1];   // after mv_pass's flip: the one it just wrote
    SKP.history[0] = jx, SKP.history[1] = jy;
    SKP.history[2] = D.fg_cam.view_to_clip[11], SKP.history[3] = D.fg_cam.view_to_clip[15];
}

// free_size: forget last frame's view distances when they belong to the size being freed, so a size rebuilt at
// the same w x h never hands mo_pose_depth a destroyed view.
static void skin_pose_forget(const struct Size *e) {
    if (SKP.view && (SKP.view == e->dist_view[0] || SKP.view == e->dist_view[1])) SKP.valid = 0, SKP.view = VK_NULL_HANDLE;
}

int vk_dlaa_pose_depth(uint64_t frame, uint32_t w, uint32_t h, VkDescriptorImageInfo *image, float history[4]) {
    if (!SKP.valid || !SKP.view || SKP.w != w || SKP.h != h || !frame || SKP.frame != frame - 1 ||
        fabsf(SKP.history[2]) < 1e-6f) return 0;
    *image = (VkDescriptorImageInfo){D.mv_samp, SKP.view, VK_IMAGE_LAYOUT_GENERAL};
    memcpy(history, SKP.history, sizeof SKP.history);
    return 1;
}
