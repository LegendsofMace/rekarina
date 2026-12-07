// DLSS Frame Generation (REKARINA_FRAMEGEN = dlss; applies after a restart) through rekarina_dlssg.dll
// (runtime/dlssg/nx2_sl.cpp), which drives NVIDIA Streamline. Like AMD's frame generation (vk_fg.cpp) it needs DLSS or
// FSR 3.1 upscaling on, whose depth, motion vectors and camera it hands over, and an RTX 40 or 50 GPU.
//
// The DLL and Streamline (sl.interposer.dll and its plugins, nvngx_dlssg.dll) sit next to the game. The instance and
// device are created through Streamline's proxies (vk_device.c), so it can add the extensions, features and queues
// DLSS-G needs; the present path calls Streamline's swapchain functions (gfx_present.c), and every present records the
// frame's constants and tags first (vk_dlssg_frame). Generation pauses while the menu is open and in the game's frames
// without a camera (its pause screens).
//
// DLSS-G needs Reflex, whose low-latency mode paces the game (always on with it; REKARINA_REFLEX=2 adds boost): the
// game's frame sleeps in Reflex where it starts (its acquire of a window image), and each frame carries the latency
// markers from that start to the host present, all with the frame's number, the count of the game's presents up to it.
// The mode is the swapchain's, so it is set again after each one (vk_dlssg_create_swapchain).
#ifdef _WIN32
#define COBJMACROS
#include <windows.h>
#include <dxgi.h>
#else
#include <dirent.h>
#include <math.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "hw_policy.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_dlssg.h"
#include "vk_fg.h"
#include "platform/platform.h"
#include "report.h"
#include "dlssg/nx2_sl.h"
#include "ui/menu.h"

static struct {
    int wanted, loaded, active;
    int asked;          // REKARINA_FRAMEGEN was dlss at start (vk_dlssg_wanted)
    int retains;        // the library keeps generation's resources while it is off (interface version 4 and later)
    int avail;          // Streamline's DLSS-G plugin runs on this card (vk_dlssg_device_ready; 0 before)
    const char *why;    // why it is not running although asked, for the menu's row (vk_dlssg_off_why)
    PFN_nx2sl_init init;
    PFN_nx2sl_instance_proc gipa;
    PFN_nx2sl_device_proc gdpa;
    PFN_nx2sl_available available;
    PFN_nx2sl_frame frame;
    PFN_nx2sl_frame_with_interface frame_with_interface;
    PFN_nx2sl_present_marker marker;
    PFN_nx2sl_sleep sleep;
    PFN_nx2sl_submit_end submit_end;
    PFN_nx2sl_shown shown;
    PFN_nx2sl_reflex reflex;
    uint32_t game;   // the game's presents (vk_dlssg_game_present)
    uint32_t cur;    // the frame the present thread blits and presents next (vk_dlssg_present_frame)
    uint32_t started;      // the last frame vk_dlssg_frame_start started
    uint64_t hosted_ns;    // kern_now_ns after the last host present
    PFN_nx2sl_shutdown shutdown;
    PFN_nx2sl_multiplier multiplier;   // version 5 (NULL before: one generated frame)
    PFN_nx2sl_caps caps;
    int max_frames, dynamic_ok;        // the card's (vk_dlssg_device_ready); 1 and 0 without a version 5 library
    volatile int generating;           // the last frame went out with generation on (vk_dlssg_frame)
    volatile int mult;                 // the multiplier in use: 2, 3 or 4
    PFN_vkCreateSwapchainKHR create_sc;
    PFN_vkDestroySwapchainKHR destroy_sc;
    PFN_vkGetSwapchainImagesKHR images;
    PFN_vkAcquireNextImageKHR acquire;
    PFN_vkQueuePresentKHR present;
    volatile int ngx_on;   // NGX's path (vk_dlssg_ngx_path): vk_ngxsc.c's swapchain runs (vk_dlssg_ngx_frame)
} S = {.wanted = -1};

// Where DLSS Frame Generation runs through NGX itself (vk_dlaa.c vk_ngxfg_*, vk_ngxsc.c) instead of
// NVIDIA Streamline: the Linux build, which has no Streamline, and Windows with REKARINA_DLSSG_NGX=1 (a test of that path
// on an RTX card; Streamline is then not loaded).
int vk_dlssg_ngx_path(void) {
#ifdef _WIN32
    static int v = -1;
    if (v < 0) v = rt_knob("DLSSG_NGX", "0") != 0;
    return v;
#else
    return 1;
#endif
}

static void sl_line(const char *line) { rt_log("%s", line); }

static int reflex_mode(void) {
    static int m = -1;
    if (m < 0) {
        const char *s = cfg_get("REKARINA_REFLEX");
        m = s && *s ? atoi(s) : 1;
        if (m < 1 || m > 2) m = 1;   // the Reflex row's Off is the native path's (vk_reflex.c): generation needs Reflex
    }
    return m;
}

// A card of 4 GB has no room for DLSS Frame Generation beside the game: an RTX 3050 Ti Laptop (4 GB, the mod
// dlssg_for_sm86, 2.0.6; SuperPieMan, 2026-12-01) held the game at 3.6 GB of a 3.3 GB budget, and as generation began
// Streamline's own textures could not be made (createTexture2DResourceShared failed) and sl.common.dll crashed writing
// address 0x40, or the graphics device was lost: two starts of three. Streamline is loaded before any Vulkan call
// (vk_dlssg_early), so the card's size comes from DXGI: the largest dedicated memory of an NVIDIA adapter (0: unknown,
// nothing is refused). REKARINA_FG_SMALL_VRAM=1 tries it all the same.
#define FG_MIN_VRAM_MIB 4608   // a "4 GB" card reports a little under or over 4 GiB (installer/components.py preset)
static uint64_t nvidia_vram_mib(void) {
#ifdef _WIN32
    static int64_t mib = -1;
    if (mib >= 0) return (uint64_t)mib;
    mib = 0;
    HMODULE d = LoadLibraryW(L"dxgi.dll");   // stays loaded: Streamline and the driver load it anyway
    typedef HRESULT(WINAPI * PFN_create)(REFIID, void **);
    PFN_create create = d ? (PFN_create)(void *)GetProcAddress(d, "CreateDXGIFactory1") : NULL;
    static const GUID iid_factory1 = {0x770aae78, 0xf26f, 0x4dba, {0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87}};
    IDXGIFactory1 *f = NULL;
    if (create && SUCCEEDED(create(&iid_factory1, (void **)&f)) && f) {
        IDXGIAdapter1 *a = NULL;
        for (UINT i = 0; i < 16 && IDXGIFactory1_EnumAdapters1(f, i, &a) == S_OK && a; i++) {
            DXGI_ADAPTER_DESC1 desc;
            if (SUCCEEDED(IDXGIAdapter1_GetDesc1(a, &desc)) && desc.VendorId == 0x10de &&
                (int64_t)(desc.DedicatedVideoMemory >> 20) > mib)
                mib = (int64_t)(desc.DedicatedVideoMemory >> 20);
            IDXGIAdapter1_Release(a);
            a = NULL;
        }
        IDXGIFactory1_Release(f);
    }
    return (uint64_t)mib;
#else
    return 0;
#endif
}
static int vram_too_small(void) {
    uint64_t m = nvidia_vram_mib();
    return m && m < FG_MIN_VRAM_MIB && !rt_knob("FG_SMALL_VRAM", "0");
}
#define SMALL_VRAM_WHY "this card's 4 GB of video memory cannot hold the game and frame generation (it ran out and " \
                       "stopped the game); REKARINA_FG_SMALL_VRAM=1 tries it anyway"

int vk_dlssg_wanted(void) {
    if (S.wanted < 0) {
        S.asked = S.wanted = !strcmp(cfg_value("REKARINA_FRAMEGEN"), "dlss");
        if (S.wanted && fg_guard_blocked()) {   // it stopped the last start while being set up (report.c)
            S.why = FG_GUARD_WHY;
            S.wanted = 0;
        } else if (S.wanted && vram_too_small()) {
            rt_log("dlssg: DLSS Frame Generation off: the NVIDIA card has %llu MiB of video memory, too little for the "
                   "game and generation (REKARINA_FG_SMALL_VRAM=1 tries it anyway)", (unsigned long long)nvidia_vram_mib());
            S.why = SMALL_VRAM_WHY;
            S.wanted = 0;
        } else if (S.wanted && !vk_dlaa_wanted()) {
            rt_log("dlssg: frame generation needs DLSS or FSR 3.1 upscaling (any mode): off");
            S.why = "needs DLSS / DLAA on";
            S.wanted = 0;
        }
    }
    return S.wanted;
}

int vk_dlssg_early(void) {
    if (!vk_dlssg_wanted()) return 0;
    if (S.loaded) return S.loaded > 0;
    S.loaded = -1;
    fg_guard_arm("dlss");   // a crash from here to the first generated frames: the next start goes without (report.c)
    if (vk_dlssg_ngx_path()) {   // NGX's frame generation: nothing to load before the instance
#ifdef _WIN32
        rt_log("dlssg: DLSS Frame Generation through NGX itself (REKARINA_DLSSG_NGX): Streamline is not loaded");
#else
        rt_log("dlssg: DLSS Frame Generation through NGX itself");
#endif
        return 0;
    }
#ifdef _WIN32
    wchar_t dir[MAX_PATH], path[MAX_PATH + 32];
    DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH);
    while (n && dir[n - 1] != L'\\') n--;
    dir[n ? n - 1 : 0] = 0;
    swprintf(path, MAX_PATH + 32, L"%ls\\%hs_dlssg.dll", dir, RT_FILE_STEM);
    HMODULE m = NULL;
    {   // DEBUG-DLSSGDLL: REKARINA_DLSSG_DLL=<path> loads our library from there (a test of a new build of it beside
        // a game folder whose own copy other builds still use); Streamline's files stay the game folder's
        const char *e = cfg_get("REKARINA_DLSSG_DLL");
        if (e && *e) {
            wchar_t w[MAX_PATH];
            if (MultiByteToWideChar(CP_UTF8, 0, e, -1, w, MAX_PATH) > 0 && (m = LoadLibraryW(w)))
                rt_log("dlssg: our library from %s (REKARINA_DLSSG_DLL)", e);
        }
    }
    if (!m) m = LoadLibraryW(path);
#ifdef RT_OLD_FILE_STEM   // a folder packaged before the file was renamed, or a build folder
    if (!m) {
        swprintf(path, MAX_PATH + 32, L"%ls\\%hs_dlssg.dll", dir, RT_OLD_FILE_STEM);
        m = LoadLibraryW(path);
    }
#endif
    if (!m) {
        rt_log("dlssg: " RT_FILE_STEM "_dlssg.dll is not next to the game: DLSS Frame Generation off");
        S.why = RT_FILE_STEM "_dlssg.dll is missing (run the setup again)";
        return 0;
    }
    PFN_nx2sl_version ver = (PFN_nx2sl_version)(void *)GetProcAddress(m, "nx2sl_version");
    S.init = (PFN_nx2sl_init)(void *)GetProcAddress(m, "nx2sl_init");
    S.gipa = (PFN_nx2sl_instance_proc)(void *)GetProcAddress(m, "nx2sl_instance_proc");
    S.gdpa = (PFN_nx2sl_device_proc)(void *)GetProcAddress(m, "nx2sl_device_proc");
    S.available = (PFN_nx2sl_available)(void *)GetProcAddress(m, "nx2sl_available");
    S.frame = (PFN_nx2sl_frame)(void *)GetProcAddress(m, "nx2sl_frame");
    S.marker = (PFN_nx2sl_present_marker)(void *)GetProcAddress(m, "nx2sl_present_marker");
    S.sleep = (PFN_nx2sl_sleep)(void *)GetProcAddress(m, "nx2sl_sleep");
    S.submit_end = (PFN_nx2sl_submit_end)(void *)GetProcAddress(m, "nx2sl_submit_end");
    S.shown = (PFN_nx2sl_shown)(void *)GetProcAddress(m, "nx2sl_shown");
    S.shutdown = (PFN_nx2sl_shutdown)(void *)GetProcAddress(m, "nx2sl_shutdown");
    S.reflex = (PFN_nx2sl_reflex)(void *)GetProcAddress(m, "nx2sl_reflex");
    int v = ver ? ver() : 0;
    S.retains = v >= 4;
    if (v >= 5) {
        S.multiplier = (PFN_nx2sl_multiplier)(void *)GetProcAddress(m, "nx2sl_multiplier");
        S.caps = (PFN_nx2sl_caps)(void *)GetProcAddress(m, "nx2sl_caps");
    }
    if (v >= 6) {
        S.frame_with_interface = (PFN_nx2sl_frame_with_interface)(void *)GetProcAddress(m, "nx2sl_frame_with_interface");
    }
    if (v < NX2SL_VERSION_OLDEST || v > NX2SL_VERSION || !S.init || !S.gipa || !S.gdpa || !S.available || !S.frame ||
        !S.marker || !S.sleep || !S.submit_end || !S.shown || !S.reflex) {
        rt_log("dlssg: " RT_FILE_STEM "_dlssg.dll is from another build: DLSS Frame Generation off");
        S.why = RT_FILE_STEM "_dlssg.dll is from another build (run the setup again)";
        return 0;
    }
    if (!S.init(dir, sl_line)) {   // the library said why (sl.interposer.dll missing, slInit failed)
        S.why = "NVIDIA Streamline did not start (the dlssg lines of the log say why)";
        return 0;
    }
    S.loaded = 1;
    return 1;
#else
    return 0;
#endif
}

VkResult vk_dlssg_create_instance(const VkInstanceCreateInfo *ci, VkInstance *out) {
    PFN_vkCreateInstance f = S.loaded > 0 ? (PFN_vkCreateInstance)S.gipa()(VK_NULL_HANDLE, "vkCreateInstance") : NULL;
    return f ? f(ci, NULL, out) : vkCreateInstance(ci, NULL, out);
}

// An instance function through the interposer while Streamline is loaded, else NULL (the caller takes the loader's).
// The window surface goes through it: Streamline learns the window a swapchain shows from vkCreateWin32SurfaceKHR, and
// without that its swapchain hook found "no window corresponding to this application" and generated no frames.
PFN_vkVoidFunction vk_dlssg_instance_proc(VkInstance inst, const char *name) {
    return S.loaded > 0 ? S.gipa()(inst, name) : NULL;
}

// The interposer's vkCreateDevice finds the device's instance in a map its own vkEnumeratePhysicalDevices fills; a
// physical device enumerated through the loader alone left it a null instance, so the plugins got an empty instance
// table and sl.common called a null GetPhysicalDeviceMemoryProperties while it set up. Enumerate through it as well.
VkResult vk_dlssg_enumerate(VkInstance inst, uint32_t *n, VkPhysicalDevice *pd) {
    PFN_vkEnumeratePhysicalDevices f =
        S.loaded > 0 ? (PFN_vkEnumeratePhysicalDevices)S.gipa()(inst, "vkEnumeratePhysicalDevices") : NULL;
    return f ? f(inst, n, pd) : vkEnumeratePhysicalDevices(inst, n, pd);
}

VkResult vk_dlssg_create_device(VkInstance inst, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out) {
    PFN_vkCreateDevice f = S.loaded > 0 ? (PFN_vkCreateDevice)S.gipa()(inst, "vkCreateDevice") : NULL;
    VkResult r = f ? f(pd, ci, NULL, out) : vkCreateDevice(pd, ci, NULL, out);
    if (r != VK_SUCCESS && f) {
        // Streamline refused the device: it asks for NVIDIA's optical flow extension, which a Radeon or Intel GPU lacks
        // ("Required device extension VK_NV_optical_flow unsupported", -7), and rekarina.ini still says framegen =
        // dlss after a move from an RTX card, on a laptop running on its integrated GPU, or with another GPU chosen.
        // Streamline has to be loaded before the first Vulkan call, so the device was not known then. The game made no
        // device and ended with "no Vulkan device"; now the device is made again through the loader (the instance and
        // the physical device are the loader's: the interposer only passed them on), and AMD FSR frame generation takes
        // DLSS's place (vk_dlssg_device_ready).
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd, &p);
        rt_log("dlssg: NVIDIA Streamline refused a device on %s (%d): DLSS Frame Generation off, the device is made "
               "without Streamline", p.deviceName, (int)r);
        S.loaded = -1;
        S.why = "NVIDIA Streamline refused this GPU: DLSS Frame Generation needs an RTX 40 or 50 card";
        r = vkCreateDevice(pd, ci, NULL, out);
    }
    return r;
}

// REKARINA_DLSSG_UNAVAILABLE=1 (a test knob): DLSS Frame Generation counts as missing on this card, as on an RTX 20 or
// 30 card, so the AMD FSR frame generation that takes its place can be checked on a card that has it.
static int test_unavailable(void) {
    static int v = -1;
    if (v < 0) v = cfg_bool("REKARINA_DLSSG_UNAVAILABLE") != 0;
    return v;
}

void vk_dlssg_device_ready(VkDevice dev) {
    if (vk_dlssg_ngx_path()) return;   // NGX comes up after the device (vk_dlaa.c vk_dlaa_init)
    if (S.loaded <= 0) {   // asked for, and our library or Streamline did not load: AMD's in its place
        if (S.asked && S.wanted) vk_fg_take_over(S.why ? S.why : "DLSS Frame Generation did not load");
        return;
    }
    S.avail = S.available() && !test_unavailable();
    if (!S.avail) {   // Streamline's DLSS-G plugin refused this GPU, driver or system (or the test knob)
        rt_log("dlssg: DLSS Frame Generation off: it needs an RTX 40 or 50 series card, a current NVIDIA driver and "
               "Windows' hardware-accelerated GPU scheduling on (Settings > Display > Graphics)%s",
               test_unavailable() ? " (REKARINA_DLSSG_UNAVAILABLE)" : "");
        S.why = "not available: it needs an RTX 40 / 50 card, a current driver and hardware-accelerated GPU scheduling";
        vk_fg_take_over("no RTX 40 / 50 card, an older driver or GPU scheduling off");
        return;
    }
    PFN_vkGetDeviceProcAddr g = S.gdpa();
    S.create_sc = (PFN_vkCreateSwapchainKHR)g(dev, "vkCreateSwapchainKHR");
    S.destroy_sc = (PFN_vkDestroySwapchainKHR)g(dev, "vkDestroySwapchainKHR");
    S.images = (PFN_vkGetSwapchainImagesKHR)g(dev, "vkGetSwapchainImagesKHR");
    S.acquire = (PFN_vkAcquireNextImageKHR)g(dev, "vkAcquireNextImageKHR");
    S.present = (PFN_vkQueuePresentKHR)g(dev, "vkQueuePresentKHR");
    S.active = S.create_sc && S.destroy_sc && S.images && S.acquire && S.present;
    rt_log("dlssg: %s", S.active ? "DLSS Frame Generation on the swapchain" : "the swapchain hooks are missing: off");
    if (!S.active) S.why = "Streamline's swapchain hooks are missing";
    if (S.active) S.reflex(reflex_mode());
    S.max_frames = 1, S.dynamic_ok = 0;
    if (S.active && (!S.caps || !S.caps(&S.max_frames, &S.dynamic_ok))) S.max_frames = 1, S.dynamic_ok = 0;
}

// REKARINA_FRAMEGEN_MULT (live; the menu's multiplier row): 2, 3 or 4 frames shown for each the game draws. 3 and 4
// where the card runs them (RTX 50: nx2sl_caps); a setting the card lacks takes the nearest it has. The game's own
// frames are then held to the limit divided by the multiplier (frame_rate.c frame_step_cap_ns), so the limit counts the
// frames on the screen. There is no automatic choice (the owner, 2026-11-24: players set the count themselves): an
// "auto" left in a settings file is 2x. Streamline's dynamic mode stays reachable in the library (nx2_sl.cpp
// nx2sl_multiplier) and is not asked for.
static int mult_wanted(void) {
    static unsigned seen;
    static int set = -1, said = -1;   // the setting as read: 2..4
    unsigned v = cfg_version();
    if (set < 0 || v != seen) {
        seen = v;
        const char *s = cfg_value("REKARINA_FRAMEGEN_MULT");
        set = s && *s ? atoi(s) : 2;
        if (set < 2 || set > 4) set = 2;
    }
    int frames = vk_dlssg_ngx_path() ? vk_ngxfg_max() : S.max_frames;
    int most = frames + 1 < 4 ? frames + 1 : 4, w = set > most ? most : set;
    if (w != said)
        rt_log("dlssg: multiplier %s%s", w == 2 ? "2x" : w == 3 ? "3x" : "4x", w != set ? " (the nearest this card runs)" : "");
    said = w;
    return w;
}

int vk_dlssg_generating(void) { return (S.active || S.ngx_on) && __atomic_load_n(&S.generating, __ATOMIC_RELAXED); }

// NGX's path (vk_ngxsc.c vk_ngxsc_frame), each present while it runs: whether generation is on for this frame (not with
// the menu open, nor on a pause screen); returns the multiplier the player asked for, within the card's (mult_wanted).
// on < 0: the presenter stopped (its frames go out the plain way).
int vk_dlssg_ngx_frame(int on) {
    if (on < 0) {
        __atomic_store_n(&S.ngx_on, 0, __ATOMIC_RELAXED), __atomic_store_n(&S.generating, 0, __ATOMIC_RELAXED);
        return 1;
    }
    static uint64_t generating;
    if (on) fg_guard_running(++generating);
    int m = mult_wanted();
    __atomic_store_n(&S.ngx_on, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&S.generating, on, __ATOMIC_RELAXED);
    __atomic_store_n(&S.mult, m, __ATOMIC_RELAXED);
    return m;
}

int vk_dlssg_running(void) { return S.active || S.ngx_on; }

// The game's frames per frame on the screen while DLSS generates: the multiplier.
int vk_dlssg_divisor(void) {
    int m = __atomic_load_n(&S.mult, __ATOMIC_RELAXED);
    return m >= 2 ? m : 2;
}

// For the menu's row: the most frames the card shows per drawn one (2 to 4; 0 while DLSS-G is not running).
int vk_dlssg_mult_caps(void) {
    if (vk_dlssg_ngx_path()) return vk_ngxfg_wanted() && vk_ngxfg_max() ? (vk_ngxfg_max() + 1 > 4 ? 4 : vk_ngxfg_max() + 1) : 0;
    if (!S.active) return 0;
    return S.max_frames + 1 > 4 ? 4 : S.max_frames + 1;
}

int vk_dlssg_active(void) { return S.active; }
int vk_dlssg_interface_coverage_available(void) {
    return (S.active && S.frame_with_interface != NULL) || (vk_dlssg_ngx_path() && vk_ngxfg_max() > 0);
}
int vk_dlssg_loaded(void) { return S.loaded > 0; }   // Streamline is the Vulkan loader of this run

// The menu's frame generation row: whether DLSS Frame Generation can run here. Streamline's own answer when it was
// loaded at start; else an NVIDIA RTX card from the RTX 20 series on (hw_policy.c rtx_fg: Turing and Ampere only where
// the player's setup lets NVIDIA's runtime run there; a Quadro RTX 4000 is not one) with our library and
// Streamline's beside the game. 0 with *why.
int vk_dlssg_offered(const char **why) {
    if (test_unavailable() || (S.loaded > 0 && !S.avail)) {
        *why = "NVIDIA's runtime does not run DLSS frame generation on this card";
        return 0;
    }
    if (S.loaded > 0) return 1;
    if (vk_dlssg_ngx_path() && vk_ngxfg_wanted()) {   // NGX was asked at start (vk_dlaa.c dlss_init): its answer
        if (vk_ngxfg_max() > 0) return 1;
        *why = "NVIDIA's driver does not run DLSS frame generation on this card (an RTX 40 or 50 card and a current "
               "driver are needed)";
        return 0;
    }
    const VkCtx *c = vk_ctx();
    const char *name = c ? c->props.deviceName : "";
    int rtx = c && hw_pol.rtx_fg;
    if (!rtx) {
        *why = "DLSS frame generation needs an RTX 40 or 50 card";
        return 0;
    }
    if (vram_too_small()) {
        *why = "DLSS frame generation needs more than 4 GB of video memory";
        return 0;
    }
    static int have = -1;   // the files do not change while the game runs: looked at once
    if (have < 0) {
        char dir[PLAT_PATH_MAX], path[PLAT_PATH_MAX + 64];
        int n = plat_exe_path(dir, sizeof dir);
        char *cut = n ? plat_last_sep(dir) : NULL;
        have = 1;
        if (cut && vk_dlssg_ngx_path()) {   // through NGX: NVIDIA's frame generation library alone
            *cut = 0;
#ifdef _WIN32
            snprintf(path, sizeof path, "%s/nvngx_dlssg.dll", dir);
            have = plat_file_exists(path);
#else
            have = 0;
            DIR *dd = opendir(dir);
            for (struct dirent *e; dd && !have && (e = readdir(dd));)
                have = !strncmp(e->d_name, "libnvidia-ngx-dlssg.so.", 23);
            if (dd) closedir(dd);
#endif
        } else if (cut) {
            *cut = 0;
            static const char *const files[] = {"sl.interposer.dll", "sl.dlss_g.dll", "nvngx_dlssg.dll"};
            for (size_t i = 0; i < sizeof files / sizeof *files && have; i++)
                snprintf(path, sizeof path, "%s/%s", dir, files[i]), have = plat_file_exists(path);
            snprintf(path, sizeof path, "%s/" RT_FILE_STEM "_dlssg.dll", dir);
            int ours = plat_file_exists(path);
#ifdef RT_OLD_FILE_STEM
            snprintf(path, sizeof path, "%s/" RT_OLD_FILE_STEM "_dlssg.dll", dir);
            ours = ours || plat_file_exists(path);
#endif
            have = have && ours;
        }
    }
    if (have) return 1;
    *why = "DLSS frame generation's libraries are missing (run the setup again)";
    return 0;
}

const char *vk_dlssg_off_why(void) {
    if (!S.asked || S.active || (vk_fg_instead() && vk_fg_active())) return NULL;
    if (vk_dlssg_ngx_path() && S.wanted > 0) {   // through NGX (vk_ngxsc.c): NGX's own answer at start
        if (vk_ngxfg_max() > 0) return NULL;
        return vk_ngxfg_wanted() ? "NVIDIA's driver does not run DLSS frame generation on this card (the ngxfg lines of "
                                   "the log say why)"
                                 : "it did not start (the ngxfg lines of the log say why)";
    }
    return S.why ? S.why : "it did not start (the dlssg lines of the log say why)";
}

VkResult vk_dlssg_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    VkResult r = S.create_sc(d, ci, NULL, sc);
    if (r == VK_SUCCESS) S.reflex(reflex_mode());
    return r;
}
void vk_dlssg_destroy_swapchain(VkDevice d, VkSwapchainKHR sc) { S.destroy_sc(d, sc, NULL); }
VkResult vk_dlssg_get_images(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *img) { return S.images(d, sc, n, img); }
VkResult vk_dlssg_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t t, VkSemaphore sem, uint32_t *idx) {
    return S.acquire(d, sc, t, sem, VK_NULL_HANDLE, idx);
}

// What each frame handed generation (vk_dlssg_frame), by its frame number, for the presents that showed fewer frames
// than the multiplier asked while generation was on (vk_dlssg_present): a player's RTX 5090 hitched with DLSS-G 2x at
// the same spots every time the camera crossed them, never without generation, while every game frame took 16.7 ms,
// and the log had nothing for a generated frame the library did not show. The jump is the camera's move since the
// frame before in the game's units, the turn the angle between the two frames' forward vectors.
#define GS_RING 8
static struct { uint32_t frame; int have, reset, on; float jump, turn; } GS[GS_RING];
static struct { uint64_t shown, skipped, presents; float pos[3], fwd[3]; int cam_ok; } GSK;

static void gs_note(uint32_t frame, int have, int reset, int on, const float pos[3], const float fwd[3]) {
    float jump = -1.0f, turn = -1.0f;
    if (have && GSK.cam_ok) {
        float dx = pos[0] - GSK.pos[0], dy = pos[1] - GSK.pos[1], dz = pos[2] - GSK.pos[2];
        float dot = fwd[0] * GSK.fwd[0] + fwd[1] * GSK.fwd[1] + fwd[2] * GSK.fwd[2];
        jump = sqrtf(dx * dx + dy * dy + dz * dz);
        turn = acosf(dot > 1.0f ? 1.0f : dot < -1.0f ? -1.0f : dot) * 57.29578f;
    }
    if (have) memcpy(GSK.pos, pos, 12), memcpy(GSK.fwd, fwd, 12), GSK.cam_ok = 1;
    GS[frame % GS_RING] = (typeof(GS[0])){frame, have, reset, on, jump, turn};
}

static void gs_check(uint32_t frame) {
    uint64_t shown = S.shown ? S.shown() : 0, d = shown - GSK.shown;
    GSK.shown = shown, GSK.presents++;
    int m = __atomic_load_n(&S.mult, __ATOMIC_RELAXED);
    const typeof(GS[0]) *g = &GS[frame % GS_RING];
    if (g->frame != frame || !g->on || m < 2 || GSK.presents < 4 || d >= (uint64_t)m) return;
    GSK.skipped++;
    if (GSK.skipped <= 24 || GSK.skipped % 500 == 0)
        rt_log("dlssg: frame %u showed %llu of %d frames with generation on (%llu such presents in %llu): depth and motion "
               "%s, reset %d, camera jump %.2f, turn %.2f degrees (-1: no camera before)", frame, (unsigned long long)d, m,
               (unsigned long long)GSK.skipped, (unsigned long long)GSK.presents, g->have ? "yes" : "no", g->reset,
               (double)g->jump, (double)g->turn);
}

VkResult vk_dlssg_present(VkQueue q, const VkPresentInfoKHR *pi) {
    uint32_t f = S.cur;
    S.marker(0, f);
    VkResult r = S.present(q, pi);
    S.marker(1, f);
    __atomic_store_n(&S.hosted_ns, kern_now_ns(), __ATOMIC_RELAXED);
    gs_check(f);
    return r;
}

// Reflex holds the frame's start until the time the driver computes from the measured render and queue times, so the
// game's CPU work ends about when the GPU is free for it; then the frame's first markers. Once a frame: the game may
// acquire again before it presents. No hold while no host present went out for HOLD_IDLE_NS (the window minimized:
// gfx_present.c skips the host presents while the game runs on): the driver then has no present to time the frame by,
// and the sleep would wait out Streamline's half-second timeout each frame.
#define HOLD_IDLE_NS 200000000ull
#define FG_CAM_BRIDGE 8   // play frames in a row without a camera that generation stays on through (vk_dlssg_frame)
void vk_dlssg_frame_start(void) {
    if (!S.active) return;
    uint32_t f = __atomic_load_n(&S.game, __ATOMIC_RELAXED) + 1;
    if (f == S.started) return;
    S.started = f;
    uint64_t hosted = __atomic_load_n(&S.hosted_ns, __ATOMIC_RELAXED);
    S.sleep(f, hosted && kern_now_ns() - hosted < HOLD_IDLE_NS);
}

void vk_dlssg_game_present(void) { __atomic_add_fetch(&S.game, 1, __ATOMIC_RELAXED); }

void vk_dlssg_submitted(uint64_t frame) {
    if (S.active) S.submit_end((uint32_t)frame);
}

void vk_dlssg_present_frame(uint64_t frame) { S.cur = (uint32_t)frame; }

uint64_t vk_dlssg_shown(void) { return S.active ? S.shown() : 0; }

int vk_dlssg_frame(VkCommandBuffer cb, VkExtent2D ext, VkImage hudless, VkImageView hudless_view, VkFormat hudless_fmt,
                   VkImage interface_coverage, VkImageView interface_coverage_view) {
    if (!S.active) return 0;
    static int asked;
    if (!asked) asked = 1, vk_dlaa_hudless_wanted = 1;   // the upscaling pass keeps a copy of the picture before the HUD
    VkFfxImage d, m;
    VkImageView dv = VK_NULL_HANDLE, mvv = VK_NULL_HANDLE;
    VkDlaaCamera c;
    float jx = 0, jy = 0;
    int reset = 0;
    int fresh = vk_dlaa_fg_inputs(&d, &m, &jx, &jy, &reset) && vk_dlaa_fg_views(&dv, &mvv);
    int have = fresh && vk_dlaa_fg_camera(&c);
    // A play frame with its depth and motion but no camera (none found, a camera cut, or the frame after either, which
    // has no camera before it) keeps generation on with the last camera and a new history (reset), up to FG_CAM_BRIDGE
    // frames in a row. Off for one frame and on again cost a present each time: the library skipped one at the switch
    // ("Couldn't lock the mutex on sync present - will skip the present"), a hitch every 10-20 s on a player's RTX 5090
    // (2.0.9, DLSS-G 2x). The pause screens give no depth and motion (vk_dlaa_fg_inputs) and still turn it off.
    static VkDlaaCamera last_cam;
    static int last_cam_ok, bridged;
    static uint64_t bridges;
    if (have) last_cam = c, last_cam_ok = 1, bridged = 0;
    else if (fresh && last_cam_ok && bridged < FG_CAM_BRIDGE && !menu_is_open()) {
        c = last_cam, reset = 1, have = 1, bridged++;
        if (++bridges <= 4 || bridges % 1000 == 0)
            rt_log("dlssg: frame generation kept on through a frame without a camera (the last one, a new history; %llu "
                   "such frames)", (unsigned long long)bridges);
    }
    // Off in every frame without the inputs: the game's pause screens have no camera, and generation kept on there
    // blended whole frames of them (a tab switch of a pause screen blinked through the frames between, our overlay's
    // numbers showed twice; owner's report 2026-11-20). The library keeps the resources while it is off (nx2_sl.h
    // version 4), so on again costs nothing, and the first frame back starts generation's history anew (reset): the
    // frame before it is the last one before the pause. A library of version 3 frees them when off (400-750 ms a
    // frame for four or five frames at each inventory opening): with it generation stays on through such frames once
    // it went on, as before.
    int have_hudless = have && hudless && hudless_view;
    int have_coverage = have_hudless && interface_coverage && interface_coverage_view;
    static int went_on, was_on, recomp_seen;
    if (have_coverage && !menu_is_open() && S.retains && S.frame_with_interface) recomp_seen = 1;
    int on = (have || (went_on && !S.retains)) && !menu_is_open();
    if (S.retains && S.frame_with_interface && recomp_seen && !have_coverage) on = 0;
    if (on) went_on = 1;
    if (on && have && S.retains && !was_on) reset = 1;
    was_on = on;
    static uint64_t generating;
    if (on) fg_guard_running(++generating);
    __atomic_store_n(&S.generating, on, __ATOMIC_RELAXED);
    if (S.multiplier) {   // the multiplier asked (version 5): the library hands it on when it changes
        int m = mult_wanted();
        __atomic_store_n(&S.mult, m, __ATOMIC_RELAXED);
        S.multiplier(m - 1, 0, 0.0f);   // generated frames per drawn one; never the dynamic mode (mult_wanted)
    } else {
        __atomic_store_n(&S.mult, 2, __ATOMIC_RELAXED);
    }
    Nx2SlImage zd = {d.image, dv, d.format, d.width, d.height, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
    Nx2SlImage zm = {m.image, mvv, m.format, m.width, m.height, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
    Nx2SlCamera k;
    memset(&k, 0, sizeof k);
    if (have) {
        memcpy(k.view_to_clip, c.view_to_clip, 64), memcpy(k.clip_to_view, c.clip_to_view, 64);
        memcpy(k.clip_to_prev_clip, c.clip_to_prev_clip, 64), memcpy(k.prev_clip_to_clip, c.prev_clip_to_clip, 64);
        memcpy(k.pos, c.pos, 12), memcpy(k.up, c.up, 12), memcpy(k.right, c.right, 12), memcpy(k.fwd, c.fwd, 12);
        k.znear = 0.1f, k.zfar = 1e8f, k.fov_y = c.fov_y, k.aspect = c.aspect;   // OoT's projection (vk_ffx.cpp)
        k.jitter[0] = jx, k.jitter[1] = jy;
        k.mv_scale[0] = 1.0f / (float)d.width, k.mv_scale[1] = 1.0f / (float)d.height;   // render pixels
        k.reset = reset;
    }
    // The picture without the HUD (gfx_present.c hudless_record): without it the generated frames blend the game's
    // interface as if it were the scene, and a dialogue box that changes between two frames blinks in the frames between.
    Nx2SlImage zh = {hudless, hudless_view, hudless_fmt, ext.width, ext.height, VK_IMAGE_LAYOUT_GENERAL,
                     VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                         VK_IMAGE_USAGE_STORAGE_BIT};
    Nx2SlImage zc = {interface_coverage, interface_coverage_view, VK_FORMAT_R16_SFLOAT, ext.width, ext.height,
                     VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT};
    gs_note(S.cur, have, reset, on, k.pos, k.fwd);
    if (S.frame_with_interface) {
        S.frame_with_interface(cb, have ? &zd : NULL, have ? &zm : NULL, have_hudless ? &zh : NULL,
                               have_coverage ? &zc : NULL, have ? &k : NULL, ext.width, ext.height, on, S.cur);
    } else {
        S.frame(cb, have ? &zd : NULL, have ? &zm : NULL, have_hudless ? &zh : NULL, have ? &k : NULL,
                ext.width, ext.height, on, S.cur);
    }
    // Even a failed SDK call may have accepted tags before failing to change options.
    return on && have;
}

void vk_dlssg_release(void) {
    if (S.loaded > 0 && S.shutdown) S.shutdown();
    S.active = 0;
}
