// The GPU's clock on the Steam Deck (Linux, AMD's kernel driver amdgpu). On the Deck the driver's automatic clocks fall
// behind this game: the frame waits on reads of GPU results, the GPU looks idle for that moment, and its clock drops for
// the next stretch of work. amdgpu lets a process ask for its stable power state through a context of its own: the
// device's render node (VK_EXT_physical_device_drm) is opened once more beside the driver's file, a context is made on
// it (AMDGPU_CTX_OP_ALLOC_CTX) and asks for the peak stable state (AMDGPU_CTX_OP_SET_STABLE_PSTATE), which the driver
// applies to the whole device. Nothing is submitted on that context, and the file stays open until the process ends:
// the driver then frees the context and puts the level back, whether the game closed or crashed. A level someone chose
// (power_dpm_force_performance_level other than auto, read from sysfs, readable by every user) is left alone.
//
// Another port of the game measured this on a Steam Deck OLED and an LCD (handheld settings, the forest outside the
// hero's house): 11.1 -> 16.2 fps and the 1 % low 6.8 -> 12.1, at the same ~15 W, the APU at its power limit there
// anyway. Here it took about 2 ms (10 %) off the GPU's time per frame and no frame off the rate: a Deck LCD on
// 2.0.7-rc.11, the forest walk, limiter off, held 37.3 / 29.2 fps (mean 33.6) against 38.2 / 29.7 (34.3) with the
// driver's clocks (GavlanWantSoul, 2026-12-01). Its long frames there wait for the game's own cycle, not for the GPU,
// and the APU's CPU and GPU share one power limit, so a GPU held at its peak only takes power from the CPU (and heat
// and battery). REKARINA_GPU_CLOCK / gpu_clock: unset or 0, the driver's own clocks; 1 the peak on any amdgpu device
// under Linux (the Deck's line says so). The ioctl's structures are written out as the kernel's
// include/uapi/drm/amdgpu_drm.h has them, so no libdrm is needed.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "cfg.h"
#include "host.h"
#include "vk.h"

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

typedef struct { uint32_t op, flags, ctx_id; int32_t priority; } AmdCtxIn;   // struct drm_amdgpu_ctx_in
typedef union {                                                               // union drm_amdgpu_ctx_out
    struct { uint32_t ctx_id, pad; } alloc;
    struct { uint64_t flags; uint32_t hangs, reset_status; } state;
    struct { uint32_t flags, pad; } pstate;
} AmdCtxOut;
typedef union { AmdCtxIn in; AmdCtxOut out; } AmdCtx;                         // union drm_amdgpu_ctx
_Static_assert(sizeof(AmdCtx) == 16, "union drm_amdgpu_ctx is 16 bytes");
enum { AMD_CTX_OP_ALLOC = 1, AMD_CTX_OP_SET_STABLE_PSTATE = 6, AMD_PSTATE_PEAK = 4 };
// DRM_IOWR(DRM_COMMAND_BASE + DRM_AMDGPU_CTX, union drm_amdgpu_ctx): the base 'd', the command base 0x40, the call 2
#define AMD_IOCTL_CTX _IOWR('d', 0x40 + 0x02, AmdCtx)

static int read_line(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fgets(out, (int)n, f) != NULL;
    fclose(f);
    out[ok ? strcspn(out, "\r\n") : 0] = 0;
    return ok;
}

void vk_gpu_clock_hold(VkPhysicalDevice pd, int drm_ext) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(pd, &p);
    const char *want = cfg_get("REKARINA_GPU_CLOCK");
    int set = want && *want, on = set && strcmp(want, "0") && strcmp(want, "off");
    int deck_apu = strstr(p.deviceName, "Custom GPU 0405") || strstr(p.deviceName, "Custom GPU 0932");
    int deck = deck_apu || (!strcmp(cfg_device_profile(), "deck") && p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU);
    if (p.vendorID == 0x1002 && deck && !on) {
        rt_log("vk: GPU clock: the driver's own (REKARINA_GPU_CLOCK=1 holds amdgpu's peak power state)");
        return;
    }
    if (p.vendorID != 0x1002 || !on) return;   // no line: another vendor, or off
    VkPhysicalDeviceDrmPropertiesEXT node = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    if (drm_ext) {
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &node};
        vkGetPhysicalDeviceProperties2(pd, &p2);
    }
    if (!node.hasRender) {
        rt_log("vk: GPU clock: the driver's own (the device's render node is not known: no VK_EXT_physical_device_drm)");
        return;
    }
    char path[128], level[48] = "", now[48] = "", dev[48];
    snprintf(path, sizeof path, "/sys/dev/char/%lld:%lld/device/power_dpm_force_performance_level",
             (long long)node.renderMajor, (long long)node.renderMinor);
    if (!read_line(path, level, sizeof level) || strcmp(level, "auto")) {
        rt_log("vk: GPU clock: the driver's own (the power level is %s, not auto: a level someone chose stays)",
               level[0] ? level : "not readable");
        return;
    }
    snprintf(dev, sizeof dev, "/dev/dri/renderD%lld", (long long)node.renderMinor);
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISCHR(st.st_mode) ||
        st.st_rdev != makedev((unsigned)node.renderMajor, (unsigned)node.renderMinor)) {
        rt_log("vk: GPU clock: the driver's own (%s is not the device's render node: %s)", dev,
               fd < 0 ? strerror(errno) : "another device");
        if (fd >= 0) close(fd);
        return;
    }
    AmdCtx a = {.in = {.op = AMD_CTX_OP_ALLOC}};
    if (ioctl(fd, AMD_IOCTL_CTX, &a)) {
        rt_log("vk: GPU clock: the driver's own (no amdgpu context on %s: %s)", dev, strerror(errno));
        close(fd);
        return;
    }
    uint32_t id = a.out.alloc.ctx_id;
    a = (AmdCtx){.in = {.op = AMD_CTX_OP_SET_STABLE_PSTATE, .ctx_id = id, .flags = AMD_PSTATE_PEAK}};
    if (ioctl(fd, AMD_IOCTL_CTX, &a)) {
        rt_log("vk: GPU clock: the driver's own (amdgpu refused the peak power state: %s)", strerror(errno));
        close(fd);   // the context with it
        return;
    }
    read_line(path, now, sizeof now);   // fd stays open, and the context on it, until the process ends
    rt_log("vk: GPU clock: amdgpu's peak power state held while the game runs (REKARINA_GPU_CLOCK; the power level auto "
           "-> %s); REKARINA_GPU_CLOCK=0 leaves the clocks to the driver", now[0] ? now : "not read");
}
#else
void vk_gpu_clock_hold(VkPhysicalDevice pd, int drm_ext) {
    (void)pd, (void)drm_ext;
}
#endif
