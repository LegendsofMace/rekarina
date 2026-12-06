// Lower input delay from the driver, without the vendors' SDKs: NVIDIA Reflex through VK_NV_low_latency2
// (REKARINA_REFLEX: 0 off, 1 on, 2 on with boost) and AMD Anti-Lag 2 through VK_AMD_anti_lag (REKARINA_ANTILAG: 0 off,
// 1 on). Both are read at start. Streamline's Reflex (vk_dlssg.c) runs only with DLSS Frame Generation, and not on
// Linux; these run whenever no frame generation does, on Windows and Linux alike.
//
// Reflex: the driver measures each frame from the markers it gets (the frame's start, the end of its submissions, the
// present) and its GPU work (the queue submissions carry the frame's present id), and the sleep at the frame's start
// holds it until the GPU will be free for it about when its commands arrive. The game's CPU work then reads its input
// later and its frame does not wait behind the previous one in the render queue. Boost keeps the GPU's clocks up too.
// Anti-Lag 2: the same idea with two points of the frame, its input stage at the frame's start (where the driver waits
// when it wants to) and its present stage before the present, both with the frame's index.
//
// Frames are numbered as vk_dlssg.c numbers them: by the game's presents, frame n ending with the n-th (vk_be_present
// counts them, gfx_counters.frames is the same count), which is also the present id or index of its host present. The
// sleep is once per frame and skipped while no host present went out for HOLD_IDLE_NS (a minimized window:
// gfx_present.c skips the host presents then, and the driver has nothing to time the frame by).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include "vk_dlssg.h"
#include "vk_fg.h"
#include "vk_reflex.h"
#include "platform/platform.h"

#define HOLD_IDLE_NS 200000000ull   // no sleep after this long without a host present
#define SLEEP_WAIT_NS 100000000ull  // the most a sleep waits for the driver's signal (a swapchain made again meanwhile)
#define REPORT_EVERY 3600           // presents between the log's latency lines (a minute at 60 fps)
#define TIMEOUTS_OFF 4              // sleeps waited out in a row that stop the sleeping for the run

enum { NONE, NV, AMD };

static struct {
    int mode;              // REKARINA_REFLEX: 0 off, 1 on, 2 boost; -1 before it was read
    int al_mode;           // REKARINA_ANTILAG: 0 off, 1 on; -1 before it was read
    int offered;           // the driver has VK_NV_low_latency2 / VK_AMD_anti_lag: NV / AMD (vk_reflex_device_exts)
    int exts;              // the extensions vk_reflex_device_exts enabled: NV / AMD
    int on;                // the device runs it (vk_reflex_device): NV / AMD
    VkDevice dev;
    PFN_vkSetLatencySleepModeNV set_mode;
    PFN_vkLatencySleepNV sleep;
    PFN_vkSetLatencyMarkerNV marker;
    PFN_vkGetLatencyTimingsNV timings;
    PFN_vkAntiLagUpdateAMD al_update;
    VkSemaphore sem;       // timeline: the driver signals each sleep's value when the frame may start
    uint64_t sem_val;      // the last value asked for (the game's thread, under lock)
    PlatMutex lock;        // the swapchain between the game's sleep, the markers of three threads and its remakes
    VkSwapchainKHR sc;     // the swapchain with the mode set; NULL while none (NV)
    uint64_t last_id;      // the newest present id or index given out (present thread, under the queue lock)
    uint32_t game;         // the game's presents (vk_reflex_game_present)
    uint32_t started;      // the last frame vk_reflex_frame_start started
    uint64_t hosted_ns;    // kern_now_ns after the last host present
    uint64_t presents;     // host presents with an id (the latency lines)
    uint64_t sleeps, slept_ns, timeouts;
    int late_row;          // sleeps waited out in a row (the game's thread)
    int sleep_off;         // TIMEOUTS_OFF reached: the driver does not signal, the frames start unheld
    int markers_only;      // DEBUG-REFLEXMARK: REKARINA_REFLEX_SLEEP=0: the markers and the driver's timings without
                           // the low-latency mode, the latency without Reflex to set the log's lines against
} R = {.mode = -1, .al_mode = -1, .lock = PLAT_MUTEX_INIT};

static __thread uint64_t t_tag;   // vk_reflex_tag: this thread's submissions belong to that frame

static int setting(const char *name, int def, int most) {
    const char *s = cfg_get(name);
    int m = s && *s ? atoi(s) : def;
    return m < 0 || m > most ? def : m;
}

static int mode(void) {
    // Off unless the player turns it on: on the RTX 5070 (1440p base, mailbox, no frame limit, ABBA, 2026-12-04) the
    // low-latency mode cost 3.5 % of the frame rate (111.1-111.6 against 115.1-115.3 fps, 1 % low 56 against 61) and
    // the driver's start-to-present latency stayed at 11-13 ms: the acquire's sync already keeps frames from queueing.
    if (R.mode < 0) R.mode = setting("REKARINA_REFLEX", 0, 2);
    return R.mode;
}

static int al_mode(void) {
    if (R.al_mode < 0) R.al_mode = setting("REKARINA_ANTILAG", 0, 1);
    return R.al_mode;
}

static int has(const VkExtensionProperties *ep, uint32_t ne, const char *name) {
    for (uint32_t i = 0; i < ne; i++)
        if (!strcmp(ep[i].extensionName, name)) return 1;
    return 0;
}

// Why the driver's low-latency mode is not used though the driver offers it ("" when it is used, NULL to say nothing).
static const char *not_used(int want) {
    return !want                                ? "it is off in the settings"
           : vk_dlssg_wanted()                  ? NULL   // Streamline's Reflex runs with DLSS Frame Generation (vk_dlssg.c)
           : vk_fg_wanted()                     ? "AMD frame generation presents through its own swapchain"
           : cfg_get("REKARINA_PRESENT_TIMING") ? "REKARINA_PRESENT_TIMING takes the present ids"
                                                : "";
}

int vk_reflex_device_exts(const VkExtensionProperties *ep, uint32_t ne, const char **ext, uint32_t *n_ext, uint32_t cap) {
    if (has(ep, ne, VK_NV_LOW_LATENCY_2_EXTENSION_NAME)) {
        R.offered = NV;
        const char *why = not_used(mode());
        if (why && !*why && !has(ep, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME)) why = "the driver lacks VK_KHR_present_id";
        if (why && !*why && *n_ext + 2 > cap) why = "no room in the extension list";
        if (why && *why) rt_log("reflex: NVIDIA Reflex (VK_NV_low_latency2) offered, not used: %s", why);
        if (!why || *why) return NONE;
        ext[(*n_ext)++] = VK_NV_LOW_LATENCY_2_EXTENSION_NAME;
        ext[(*n_ext)++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
        return R.exts = NV;
    }
    if (has(ep, ne, VK_AMD_ANTI_LAG_EXTENSION_NAME)) {
        R.offered = AMD;
        const char *why = not_used(al_mode());
        if (why && !*why && *n_ext + 1 > cap) why = "no room in the extension list";
        if (why && *why) rt_log("reflex: AMD Anti-Lag 2 (VK_AMD_anti_lag) offered, not used: %s", why);
        if (!why || *why) return NONE;
        ext[(*n_ext)++] = VK_AMD_ANTI_LAG_EXTENSION_NAME;
        return R.exts = AMD;
    }
    return NONE;   // neither driver's (Intel, an older driver)
}

void vk_reflex_device(VkDevice dev, int feature) {
    if (!R.exts) return;
    if (!feature) {
        rt_log("reflex: the driver has %s without its feature: off",
               R.exts == NV ? "VK_KHR_present_id" : "VK_AMD_anti_lag");
        return;
    }
    R.dev = dev;
    if (R.exts == AMD) {
        R.al_update = (PFN_vkAntiLagUpdateAMD)vkGetDeviceProcAddr(dev, "vkAntiLagUpdateAMD");
        if (!R.al_update) {
            rt_log("reflex: vkAntiLagUpdateAMD missing: AMD Anti-Lag 2 off");
            return;
        }
        R.on = AMD;
        rt_log("reflex: AMD Anti-Lag 2 through VK_AMD_anti_lag: on (REKARINA_ANTILAG=1)");
        return;
    }
    R.set_mode = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr(dev, "vkSetLatencySleepModeNV");
    R.sleep = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr(dev, "vkLatencySleepNV");
    R.marker = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr(dev, "vkSetLatencyMarkerNV");
    R.timings = (PFN_vkGetLatencyTimingsNV)vkGetDeviceProcAddr(dev, "vkGetLatencyTimingsNV");
    VkSemaphoreTypeCreateInfo tc = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &tc};
    if (!R.set_mode || !R.sleep || !R.marker || vkCreateSemaphore(dev, &ci, NULL, &R.sem) != VK_SUCCESS) {
        rt_log("reflex: VK_NV_low_latency2's functions or the sleep's semaphore missing: off");
        return;
    }
    R.on = NV;
    R.markers_only = !rt_knob("REFLEX_SLEEP", "1");   // DEBUG-REFLEXMARK
    rt_log("reflex: NVIDIA Reflex through VK_NV_low_latency2: %s (REKARINA_REFLEX=%d)",
           R.markers_only ? "markers only, no low-latency mode (REKARINA_REFLEX_SLEEP=0)" : R.mode == 2 ? "on with boost" : "on",
           R.mode);
}

int vk_reflex_on(void) { return R.on == NV; }
int vk_reflex_offered(void) { return R.offered == NV; }
int vk_antilag_offered(void) { return R.offered == AMD; }

void vk_reflex_swapchain(VkSwapchainKHR sc) {
    if (R.on != NV) return;
    plat_mutex_lock(&R.lock);
    R.sc = VK_NULL_HANDLE;
    R.last_id = 0;
    if (sc) {
        VkLatencySleepModeInfoNV m = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = !R.markers_only,
                                      .lowLatencyBoost = R.mode == 2 && !R.markers_only, .minimumIntervalUs = 0};
        VkResult r = R.set_mode(R.dev, sc, &m);
        if (r == VK_SUCCESS) R.sc = sc;
        static int said;
        if (r != VK_SUCCESS || !said++)
            rt_log("reflex: the swapchain's low-latency mode%s: %d", R.mode == 2 ? " with boost" : "", (int)r);
    }
    plat_mutex_unlock(&R.lock);
}

static void mark(uint64_t id, VkLatencyMarkerNV m) {
    VkSetLatencyMarkerInfoNV mi = {.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = m};
    R.marker(R.dev, R.sc, &mi);
}

// Anti-Lag 2's stage of frame f (the input stage may wait in the driver: no lock held)
static void al_stage(VkAntiLagStageAMD s, uint64_t f) {
    VkAntiLagPresentationInfoAMD p = {.sType = VK_STRUCTURE_TYPE_ANTI_LAG_PRESENTATION_INFO_AMD, .stage = s, .frameIndex = f};
    VkAntiLagDataAMD d = {.sType = VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD, .mode = VK_ANTI_LAG_MODE_ON_AMD, .maxFPS = 0,
                          .pPresentationInfo = &p};   // no rate limit of its own: the game's frame limit paces
    R.al_update(R.dev, &d);
}

// The latency of the last frames as the driver measured them, for the log: from the frame's start to its present's end,
// the GPU's time on it, and the sleep's share.
static void report(void) {
    if (!R.timings) return;
    enum { N = 64 };
    static VkLatencyTimingsFrameReportNV t[N];
    for (int i = 0; i < N; i++) t[i] = (VkLatencyTimingsFrameReportNV){.sType = VK_STRUCTURE_TYPE_LATENCY_TIMINGS_FRAME_REPORT_NV};
    VkGetLatencyMarkerInfoNV gi = {.sType = VK_STRUCTURE_TYPE_GET_LATENCY_MARKER_INFO_NV, .timingCount = N, .pTimings = t};
    R.timings(R.dev, R.sc, &gi);
    double sim_present = 0, gpu = 0, queue = 0;
    int n = 0;
    for (uint32_t i = 0; i < gi.timingCount && i < N; i++) {
        const VkLatencyTimingsFrameReportNV *f = &t[i];
        if (!f->simStartTimeUs || f->presentEndTimeUs < f->simStartTimeUs || f->gpuRenderEndTimeUs < f->gpuRenderStartTimeUs) continue;
        sim_present += (double)(f->presentEndTimeUs - f->simStartTimeUs);
        gpu += (double)(f->gpuRenderEndTimeUs - f->gpuRenderStartTimeUs);
        if (f->osRenderQueueEndTimeUs >= f->osRenderQueueStartTimeUs)
            queue += (double)(f->osRenderQueueEndTimeUs - f->osRenderQueueStartTimeUs);
        n++;
    }
    uint64_t sleeps = __atomic_load_n(&R.sleeps, __ATOMIC_RELAXED), ns = __atomic_load_n(&R.slept_ns, __ATOMIC_RELAXED);
    if (n)
        rt_log("reflex: the last %d frames: start to present %.2f ms, GPU %.2f ms, render queue %.2f ms; slept %.2f ms a "
               "frame over %llu sleeps (%llu waited out)", n, sim_present / n / 1000.0, gpu / n / 1000.0,
               queue / n / 1000.0, sleeps ? ns / 1e6 / (double)sleeps : 0.0, (unsigned long long)sleeps,
               (unsigned long long)__atomic_load_n(&R.timeouts, __ATOMIC_RELAXED));
    else
        rt_log("reflex: no frame timings from the driver yet (%u returned)", gi.timingCount);
}

uint64_t vk_reflex_present_id(uint64_t frame) {
    if (!R.on || (R.on == NV && !R.sc) || frame <= R.last_id) return 0;   // a present again of a frame has none
    return R.last_id = frame;
}

int vk_reflex_present_ids(void) { return R.on == NV; }

void vk_reflex_present_marker(uint64_t id, int end) {
    if (!id) return;
    if (R.on == AMD) {
        if (!end) al_stage(VK_ANTI_LAG_STAGE_PRESENT_AMD, id);
        else __atomic_store_n(&R.hosted_ns, kern_now_ns(), __ATOMIC_RELAXED);
        return;
    }
    plat_mutex_lock(&R.lock);
    if (R.sc) mark(id, end ? VK_LATENCY_MARKER_PRESENT_END_NV : VK_LATENCY_MARKER_PRESENT_START_NV);
    int due = end && R.sc && !(++R.presents % REPORT_EVERY);
    if (due) report();
    plat_mutex_unlock(&R.lock);
    if (end) __atomic_store_n(&R.hosted_ns, kern_now_ns(), __ATOMIC_RELAXED);
}

void vk_reflex_frame_start(void) {
    if (!R.on) return;
    uint32_t f = __atomic_load_n(&R.game, __ATOMIC_RELAXED) + 1;
    if (f == R.started) return;
    R.started = f;
    uint64_t hosted = __atomic_load_n(&R.hosted_ns, __ATOMIC_RELAXED), t0 = kern_now_ns(), v = 0;
    int hold = hosted && t0 - hosted < HOLD_IDLE_NS;
    if (R.on == AMD) {   // the input stage: the driver's wait, when it wants one
        if (hold) al_stage(VK_ANTI_LAG_STAGE_INPUT_AMD, f);
        return;
    }
    plat_mutex_lock(&R.lock);
    if (R.sc && hold && !R.sleep_off && !R.markers_only) {
        VkLatencySleepInfoNV si = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = R.sem,
                                   .value = R.sem_val + 1};
        if (R.sleep(R.dev, R.sc, &si) == VK_SUCCESS) v = ++R.sem_val;
    }
    plat_mutex_unlock(&R.lock);
    if (v) {   // the driver signals the value when the frame may start: the wait is outside the lock
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                  .pSemaphores = &R.sem, .pValues = &v};
        if (vkWaitSemaphores(R.dev, &wi, SLEEP_WAIT_NS) == VK_TIMEOUT) {
            __atomic_add_fetch(&R.timeouts, 1, __ATOMIC_RELAXED);
            if (++R.late_row >= TIMEOUTS_OFF) {   // a driver that never signals would hold every frame for the timeout
                R.sleep_off = 1;
                rt_log("reflex: %d sleeps in a row not signalled within %llu ms: the sleep is off for this run, the markers "
                       "stay", R.late_row, (unsigned long long)(SLEEP_WAIT_NS / 1000000));
            }
        } else {
            R.late_row = 0;
        }
        __atomic_add_fetch(&R.sleeps, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&R.slept_ns, kern_now_ns() - t0, __ATOMIC_RELAXED);
    }
    // The guest's simulation and its recording of the frame's commands cannot be told apart: the simulation markers sit
    // at the frame's start (its input read follows) and the render submission runs until its submissions went out
    // (vk_reflex_submitted).
    plat_mutex_lock(&R.lock);
    if (R.sc) {
        mark(f, VK_LATENCY_MARKER_SIMULATION_START_NV);
        mark(f, VK_LATENCY_MARKER_INPUT_SAMPLE_NV);
        mark(f, VK_LATENCY_MARKER_SIMULATION_END_NV);
        mark(f, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
    }
    plat_mutex_unlock(&R.lock);
}

void vk_reflex_game_present(void) {
    if (R.on) __atomic_add_fetch(&R.game, 1, __ATOMIC_RELAXED);
}

void vk_reflex_submitted(uint64_t frame) {
    if (R.on != NV) return;
    plat_mutex_lock(&R.lock);
    if (R.sc) mark(frame, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
    plat_mutex_unlock(&R.lock);
}

// A submission between the game's presents n-1 and n is frame n's work: the replay thread replays it before present
// n counts (asynchronous replay), the game's thread submits it before its present (synchronous). The present thread's
// blit of frame n tags itself (vk_backend.c present_main).
uint64_t vk_reflex_submit_id(void) {
    if (R.on != NV) return 0;
    return t_tag ? t_tag : __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) + 1;
}

void vk_reflex_tag(uint64_t frame) { t_tag = frame; }
