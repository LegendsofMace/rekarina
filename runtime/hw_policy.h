// What the runtime decides by the PC it runs on, in one place: the GPU's vendor and driver, its memory, the PC's RAM
// and processors. HwFacts is what device creation learns of the PC (vk_caps.c vk_caps_driver, once, before the device
// is made); hw_policy_decide turns the facts into the defaults with no switch read, so each field is what the PC gets
// when nobody sets the switch. The sites keep their switches and their comments on why: they take the field as the
// default (a switch, when set, still wins). hw_policy_line prints every field on one line, logged at the start ("hw:
// policy"), so one log line shows what a PC got for being what it is. Plain C without Vulkan headers, so
// tests/hw_policy_check.c runs it on made-up PCs and pins each field on each.
#pragma once
#include <stddef.h>
#include <stdint.h>

// VkDriverId values (the Vulkan headers' numbers; vk_caps.c checks that they match)
enum {
    HW_DRV_AMD_PROPRIETARY = 1,
    HW_DRV_AMD_OPEN_SOURCE = 2,
    HW_DRV_MESA_RADV = 3,
    HW_DRV_NVIDIA_PROPRIETARY = 4,
    HW_DRV_INTEL_PROPRIETARY_WINDOWS = 5,
    HW_DRV_INTEL_OPEN_SOURCE_MESA = 6,
    HW_DRV_MESA_LLVMPIPE = 13,
    HW_DRV_MESA_NVK = 24,
};

typedef struct HwFacts {
    uint32_t vendor, device;         // PCI ids: 0x10de NVIDIA, 0x1002 AMD, 0x8086 Intel
    uint32_t driver_version, api_version;
    int driver_id;                   // HW_DRV_* (VkPhysicalDeviceDriverProperties)
    const char *name;                // VkPhysicalDeviceProperties.deviceName
    const char *driver_info;         // VkPhysicalDeviceDriverProperties.driverInfo (AMD names its compiler here)
    uint32_t subtexel_bits;          // limits.subTexelPrecisionBits
} HwFacts;

typedef struct HwPolicy {
    // who (derived once, so no rule spells them twice)
    uint8_t nvidia, amd, intel;
    uint8_t amd_prop;                // AMD's Windows driver, either branch
    uint8_t amd_sc;                  // its branch for RDNA 1 and 2 ("AMD proprietary shader compiler")
    uint8_t amd_llpc;                // its branch for RDNA 3 and 4 (LLPC)
    uint8_t mesa;                    // RADV, Intel's Mesa driver, NVK
    uint8_t intel_win;               // Intel's Windows driver
    uint8_t intel_legacy;            // Intel at Vulkan 1.3.215 or older (UHD 630, Ice Lake)
    uint8_t rtx;                     // an NVIDIA RTX card (DLSS)
    uint8_t rtx_fg;                  // an RTX 40 / 50 / Ada / RTX PRO card (DLSS frame generation)
    // device creation (vk_device.c, vk_caps.c, vk_sync.c)
    uint8_t gpl;                     // graphics pipeline libraries (REKARINA_GPL)
    uint8_t coop_khr_allowed;        // VK_KHR_cooperative_matrix may be taken (REKARINA_COOP_MATRIX=khr)
    uint8_t fsr4_exts;               // FSR 4's device extensions asked for (REKARINA_FSR4_EXTS)
    uint8_t feedback_layout;         // feedback loops through the layout extension (REKARINA_FEEDBACK=layout)
    uint8_t nonuniform;              // NonUniform on sampled-image indices (REKARINA_NONUNIFORM)
    uint8_t mesh_whole;              // mesh shaders store whole index vectors (REKARINA_MESH_INDICES)
    uint8_t gather_bias;             // sub-texel bits gather coordinates are biased by (REKARINA_GATHER_BIAS)
    uint8_t async_compute;           // the game's compute queue on a queue of its own
    // pipelines (vk_pipeline.c)
    uint8_t dyn_vertex;              // dynamic vertex input (REKARINA_VK_DYN_VERTEX)
    uint8_t dyn_a2c;                 // dynamic alpha to coverage (REKARINA_VK_DYN_A2C)
    uint8_t mesh_noopt;              // task and mesh stages without the driver's optimizer (REKARINA_MESH_OPT)
    uint8_t mesh_gpl;                // mesh pipelines from stage libraries (REKARINA_MESH_GPL)
    uint8_t cache_fresh;             // a pipeline cache written new from the entry step may skip loading the old
    uint8_t warm_no_app_cache;       // the entry step's variants go into the driver's cache only
    uint16_t cache_reset_mb;         // pipeline-cache.bin over this starts empty once (0: never)
    // draws, memory, textures (vk_exec_draw.c, vk_exec_xfer.c, vk_memory.c, vk_texture.c)
    uint8_t pred_wait;               // predicate copies wait for their queries (REKARINA_PRED_WAIT)
    uint8_t foliage_shadow_off;      // foliage shadow culling off (vk_exec_draw.c foliage_shadow_default)
    uint8_t shadow_noclamp;          // shadow cascades drawn without the device's depth clamp (REKARINA_SHADOW_CLAMP)
    uint8_t mesh_task_cond;          // task-shader draws keep the game's render conditions (REKARINA_MESH_TASK_COND)
    uint8_t mesh_task_emu;           // triangle mesh draws through the mesh emulation (REKARINA_MESH_EMULATE=meshes)
    uint8_t color_tail_refused;      // colour images not bound into a texture's tail (REKARINA_COLOR_TAIL_BIND)
    uint8_t mirror_sparse;           // partial VRAM mirrors on sparse buffers (REKARINA_MIRROR_SPARSE)
    uint16_t import_grace_s;         // seconds imported host memory is kept after its last use (REKARINA_IMPORT_GRACE_S)
} HwPolicy;

void hw_policy_decide(const HwFacts *f, HwPolicy *p);
// Every field as name=value, space separated (the log line and the test's pin). Returns the length written.
size_t hw_policy_line(const HwPolicy *p, char *out, size_t n);

// The policy of the device this process runs on: set by vk_caps_driver before any site reads it.
extern HwPolicy hw_pol;
