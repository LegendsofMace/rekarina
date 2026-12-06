// AMD FSR 3.1's temporal upscaler run as this runtime's own compute passes. AMD ships its FidelityFX API library
// (vk_ffx.cpp) for Windows only, so until now Linux, the Deck included, had only FSR 1 wherever the Linux FSR 4
// library cannot run (vk_dlaa.c vk_dlaa_init). The upscaler's GPU side is published as source: these are AMD's own
// passes (FidelityFX SDK 1.1.4, MIT, runtime/third_party/fidelityfx_sdk), compiled unedited by tools/build_shaders.py
// from the recipes runtime/shaders/fsr3_*.ffx. What AMD's library does on the CPU around them is written here: the
// internal images, the constants, the order of the passes and the clears between them. They need nothing but Vulkan,
// so they run on Windows as well (REKARINA_FSR3_OWN=1 picks them over AMD's library, a test).
//
// The inputs are vk_ffx_upscale's, and the recipes make the same promises about them as vk_ffx.cpp context_for makes
// to AMD's library: HDR colour, depth not inverted with the far plane at infinity, motion at the render size without
// the jitter, the exposure computed by FSR itself. Every image stays in GENERAL. The render-size images are made at the
// output size, the largest render size there is, so the scene's size may change from frame to frame without new images
// (FSR's own dynamic resolution: the render size in the constants, the maximum in its image size); a new output size
// makes them again after the device is idle, as vk_dlaa.c free_size does for DLSS.
//
// Per frame: the constants go into a small device buffer with vkCmdUpdateBuffer (ordered after the previous frame's
// reads by the first barrier), then the eight passes of FSR 3.1.4 with a barrier after each: prepare inputs, the luma
// pyramid (the single-pass downsampler, which also computes the exposure), the shading change pyramid, the shading
// change, prepare reactivity, luma instability, accumulate, and AMD's RCAS when the sharpness is above 0.
#include "vk.h"

#include <float.h>
#include <math.h>
#include <string.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#include "vk_fsr3own.h"

#include "fsr3_accumulate_spv.h"
#include "fsr3_accumulate_sharpen_spv.h"
#include "fsr3_luma_instability_spv.h"
#include "fsr3_luma_pyramid_spv.h"
#include "fsr3_luma_pyramid_nowave_spv.h"
#include "fsr3_prepare_inputs_spv.h"
#include "fsr3_prepare_reactivity_spv.h"
#include "fsr3_rcas_spv.h"
#include "fsr3_shading_change_spv.h"
#include "fsr3_shading_change_pyramid_spv.h"
#include "fsr3_shading_change_pyramid_nowave_spv.h"

// A pass's descriptors in the order its pass file numbers them (FSR3UPSCALER_BIND_*): S a sampled image, I a storage
// image, U a uniform buffer. Every pass also declares the point and linear clamp samplers at bindings 1000 and 1001.
enum { S, I, U };
static const uint8_t K_PREPARE_INPUTS[] = {S, S, S, I, I, I, I, I, U};
static const uint8_t K_PYRAMID[] = {S, S, I, I, I, I, I, I, I, I, I, U, U};               // luma pyramid
static const uint8_t K_SHADING_PYRAMID[] = {S, S, S, S, I, I, I, I, I, I, I, U, U};
static const uint8_t K_SHADING_CHANGE[] = {S, I, U};
static const uint8_t K_REACTIVITY[] = {S, S, S, S, S, S, S, S, S, I, I, I, U};
static const uint8_t K_INSTABILITY[] = {S, S, S, S, S, S, S, I, I, U};
static const uint8_t K_ACCUMULATE[] = {S, S, S, S, S, S, S, S, S, I, I, I, U};
static const uint8_t K_RCAS[] = {S, S, I, U, U};

enum { P_INPUTS, P_PYRAMID, P_PYRAMID_NW, P_SHADING_PYRAMID, P_SHADING_PYRAMID_NW, P_SHADING, P_REACTIVITY,
       P_INSTABILITY, P_ACCUMULATE, P_ACCUMULATE_SHARP, P_RCAS, P_N };
#define PASS(name, spv, k) {name, spv, sizeof spv, k, sizeof k}
static const struct {
    const char *name;
    const uint32_t *spv;
    size_t size;
    const uint8_t *kinds;
    uint32_t n;
} PASSES[P_N] = {
    PASS("prepare inputs", fsr3_prepare_inputs_spv, K_PREPARE_INPUTS),
    PASS("luma pyramid", fsr3_luma_pyramid_spv, K_PYRAMID),
    PASS("luma pyramid (no subgroups)", fsr3_luma_pyramid_nowave_spv, K_PYRAMID),
    PASS("shading change pyramid", fsr3_shading_change_pyramid_spv, K_SHADING_PYRAMID),
    PASS("shading change pyramid (no subgroups)", fsr3_shading_change_pyramid_nowave_spv, K_SHADING_PYRAMID),
    PASS("shading change", fsr3_shading_change_spv, K_SHADING_CHANGE),
    PASS("prepare reactivity", fsr3_prepare_reactivity_spv, K_REACTIVITY),
    PASS("luma instability", fsr3_luma_instability_spv, K_INSTABILITY),
    PASS("accumulate", fsr3_accumulate_spv, K_ACCUMULATE),
    PASS("accumulate (for RCAS)", fsr3_accumulate_sharpen_spv, K_ACCUMULATE),
    PASS("RCAS", fsr3_rcas_spv, K_RCAS),
};
#undef PASS
#define MAX_DESC 13

// The internal images, with the formats the pass files declare for them (their storage format qualifiers). The pairs
// swap every frame: one is last frame's, read, the other this frame's, written.
enum { M_ACC0, M_ACC1, M_LUMA0, M_LUMA1, M_HIST0, M_HIST1, M_UP0, M_UP1, M_FARTHEST, M_SHADING, M_LOCKS, M_SPD,
       M_FAR_MIP1, M_DMV, M_DDEPTH, M_PREV_DEPTH, M_DREACTIVE, M_INFO, M_ATOMIC, M_LUT, M_NO_REACTIVE, M_N };
enum { Z_RENDER, Z_HALF, Z_UPSCALE, Z_ONE, Z_LUT };
static const struct {
    VkFormat format;
    uint8_t size;
} IMAGES[M_N] = {
    [M_ACC0] = {VK_FORMAT_R8_UNORM, Z_RENDER},          [M_ACC1] = {VK_FORMAT_R8_UNORM, Z_RENDER},
    [M_LUMA0] = {VK_FORMAT_R16_SFLOAT, Z_RENDER},       [M_LUMA1] = {VK_FORMAT_R16_SFLOAT, Z_RENDER},
    [M_HIST0] = {VK_FORMAT_R8G8B8A8_UNORM, Z_RENDER},   [M_HIST1] = {VK_FORMAT_R8G8B8A8_UNORM, Z_RENDER},
    [M_UP0] = {VK_FORMAT_R16G16B16A16_SFLOAT, Z_UPSCALE}, [M_UP1] = {VK_FORMAT_R16G16B16A16_SFLOAT, Z_UPSCALE},
    // the farthest depth, which prepare inputs writes and the luma pyramid reads; luma instability then writes its
    // own result over it for accumulate, as AMD's library aliases the two
    [M_FARTHEST] = {VK_FORMAT_R16_SFLOAT, Z_RENDER},
    [M_SHADING] = {VK_FORMAT_R8_UNORM, Z_HALF},
    [M_LOCKS] = {VK_FORMAT_R8_UNORM, Z_UPSCALE},
    [M_SPD] = {VK_FORMAT_R16G16_SFLOAT, Z_HALF},        // with its mip chain
    [M_FAR_MIP1] = {VK_FORMAT_R16_SFLOAT, Z_HALF},
    [M_DMV] = {VK_FORMAT_R16G16_SFLOAT, Z_RENDER},
    [M_DDEPTH] = {VK_FORMAT_R32_SFLOAT, Z_RENDER},
    [M_PREV_DEPTH] = {VK_FORMAT_R32_UINT, Z_RENDER},
    [M_DREACTIVE] = {VK_FORMAT_R8G8B8A8_UNORM, Z_RENDER},
    [M_INFO] = {VK_FORMAT_R32G32B32A32_SFLOAT, Z_ONE},  // the exposure and the average luma
    [M_ATOMIC] = {VK_FORMAT_R32_UINT, Z_ONE},           // the downsampler's counter
    [M_LUT] = {VK_FORMAT_R16_SNORM, Z_LUT},             // Lanczos 2 weights, 128 of them
    // the reactive and composition masks nobody gives: zero, at the render size, since the passes read them with
    // texelFetch at the pixel (AMD's library binds a 1x1 image, which only a robust device reads as 0 past its edge)
    [M_NO_REACTIVE] = {VK_FORMAT_R8_UNORM, Z_RENDER},
};
#define SPD_LEVELS 6   // the levels the two pyramids write

// cbFSR3Upscaler as the pass files declare it (std140)
typedef struct {
    int32_t render[2], prev_render[2], upscale[2], prev_upscale[2], max_render[2], max_upscale[2];
    float device_to_view[4], jitter[2], prev_jitter[2], mv_scale[2], downscale[2], mv_jitter_cancel[2];
    float tan_half_fov, jitter_len, dt, delta_pre_exposure, view_to_meters, frame_index, velocity_factor,
        reactiveness_scale, shading_change_scale, accumulation_added, min_disocclusion;
} Cb;
_Static_assert(sizeof(Cb) == 148, "cbFSR3Upscaler is 148 bytes");
typedef struct {
    uint32_t mips, groups, group_offset[2], render[2];
} CbSpd;
// One update a frame: the three constant blocks and, the first time, the Lanczos weights the LUT image is copied from
enum { O_CB = 0, O_SPD = 256, O_RCAS = 512, O_LUT = 768, O_END = 1024 };

typedef struct {
    VkImage img;
    VmaAllocation mem;
    VkImageView view;              // every level
    VkImageView level[SPD_LEVELS]; // M_SPD's levels
} Img;

static struct {
    int tried, ok, wave;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkSampler point, linear;
    VkDescriptorSetLayout dsl[P_N];
    VkPipelineLayout layout[P_N];
    VkPipeline pipe[P_N];
    VkBuffer ubo;
    VmaAllocation ubo_mem;
    Img im[M_N];
    uint32_t ow, oh;               // the size the images were made for (the output; render images the same)
    int fresh;                     // images just made: first layout, cleared, the LUT copied
    int parity;
    uint32_t prev_w, prev_h;
    float prev_jx, prev_jy, frame_index;
    uint64_t bytes;
} G;

static void barrier(VkCommandBuffer cb, VkPipelineStageFlags2 ss, VkAccessFlags2 sa, VkPipelineStageFlags2 ds,
                    VkAccessFlags2 da) {
    VkMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
                          .dstStageMask = ds, .dstAccessMask = da};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}
#define CS VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
#define XFER VK_PIPELINE_STAGE_2_TRANSFER_BIT
#define RW (VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_UNIFORM_READ_BIT)

static int formats_ok(const VkCtx *c) {
    for (int i = 0; i < M_N; i++) {
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(c->phys, IMAGES[i].format, &fp);
        VkFormatFeatureFlags want = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                    (i == M_LUT || i == M_NO_REACTIVE ? 0 : VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
        if ((fp.optimalTilingFeatures & want) != want) {
            rt_log("vk: FSR 3.1 passes: format %d cannot be a %s image here", (int)IMAGES[i].format,
                   want & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT ? "storage and sampled" : "sampled");
            return 0;
        }
    }
    return 1;
}

static VkPipeline make_pipe(const VkCtx *c, int p) {
    VkDescriptorSetLayoutBinding b[MAX_DESC + 2];
    uint32_t n = PASSES[p].n;
    for (uint32_t i = 0; i < n; i++)
        b[i] = (VkDescriptorSetLayoutBinding){.binding = i, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                                              .descriptorType = PASSES[p].kinds[i] == S ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE
                                                                : PASSES[p].kinds[i] == I ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                                                          : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER};
    b[n] = (VkDescriptorSetLayoutBinding){.binding = 1000, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = 1,
                                          .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .pImmutableSamplers = &G.point};
    b[n + 1] = (VkDescriptorSetLayoutBinding){.binding = 1001, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
                                              .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
                                              .pImmutableSamplers = &G.linear};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = n + 2, .pBindings = b};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &G.dsl[p]) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &G.dsl[p]};
    if (vkCreatePipelineLayout(c->device, &li, NULL, &G.layout[p]) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = PASSES[p].size,
                                   .pCode = PASSES[p].spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = G.layout[p]};
    VkPipeline pipe = VK_NULL_HANDLE;
    if (vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    vkDestroyShaderModule(c->device, m, NULL);
    return pipe;
}

static int init(const VkCtx *c) {
    G.tried = 1;
    G.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    VkPhysicalDevicePushDescriptorPropertiesKHR pd = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
    VkPhysicalDeviceSubgroupProperties sg = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES, .pNext = &pd};
    VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &sg};
    vkGetPhysicalDeviceProperties2(c->phys, &p2);
    VkPhysicalDeviceFeatures f;
    vkGetPhysicalDeviceFeatures(c->phys, &f);
    const char *why = !G.push                                 ? "no VK_KHR_push_descriptor"
                      : pd.maxPushDescriptors < MAX_DESC + 2   ? "fewer push descriptors than a pass binds"
                      : !f.shaderStorageImageExtendedFormats   ? "no shaderStorageImageExtendedFormats"
                      : !f.shaderStorageImageReadWithoutFormat ? "no shaderStorageImageReadWithoutFormat"
                      : !f.shaderStorageImageWriteWithoutFormat ? "no shaderStorageImageWriteWithoutFormat"
                      : !formats_ok(c)                          ? "an image format is missing"
                                                                : NULL;
    if (why) {
        rt_log("vk: FSR 3.1 passes cannot run here: %s", why);
        return 0;
    }
    // the downsampler's subgroup form wants basic and quad operations in compute; else its form without them
    VkSubgroupFeatureFlags want = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_QUAD_BIT;
    G.wave = (sg.supportedOperations & want) == want && (sg.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT);
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = VK_LOD_CLAMP_NONE};
    if (vkCreateSampler(c->device, &si, NULL, &G.point) != VK_SUCCESS) return 0;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR, si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    if (vkCreateSampler(c->device, &si, NULL, &G.linear) != VK_SUCCESS) return 0;
    uint64_t t0 = plat_now_ns();
    for (int p = 0; p < P_N; p++) {
        if (p == (G.wave ? P_PYRAMID_NW : P_PYRAMID) || p == (G.wave ? P_SHADING_PYRAMID_NW : P_SHADING_PYRAMID)) continue;
        if (!(G.pipe[p] = make_pipe(c, p))) {
            rt_log("vk: FSR 3.1 passes cannot run here: the %s pass's pipeline was not made", PASSES[p].name);
            return 0;
        }
    }
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = O_END,
                             .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateBuffer(c->vma, &bi, &ai, &G.ubo, &G.ubo_mem, NULL) != VK_SUCCESS) {
        G.ubo = VK_NULL_HANDLE;
        rt_log("vk: FSR 3.1 passes cannot run here: no constant buffer");
        return 0;
    }
    rt_log("vk: AMD FSR 3.1 as the runtime's own passes: ready (pipelines in %.0f ms; the downsampler %s subgroup operations)",
           (plat_now_ns() - t0) / 1e6, G.wave ? "with" : "without");
    return G.ok = 1;
}

int vk_fsr3own_ready(void) {
    const VkCtx *c = vk_ctx();
    if (!c || !c->device) return 0;
    if (!G.tried) init(c);
    return G.ok;
}

static void free_images(const VkCtx *c) {
    for (int i = 0; i < M_N; i++) {
        Img *m = &G.im[i];
        for (int l = 0; l < SPD_LEVELS; l++)
            if (m->level[l]) vkDestroyImageView(c->device, m->level[l], NULL);
        if (m->view) vkDestroyImageView(c->device, m->view, NULL);
        if (m->img) vmaDestroyImage(c->vma, m->img, m->mem);
        memset(m, 0, sizeof *m);
    }
    G.ow = G.oh = 0, G.bytes = 0;
}

static int make_images(const VkCtx *c, uint32_t ow, uint32_t oh) {
    if (G.im[0].img && G.ow == ow && G.oh == oh) return 1;
    if (G.im[0].img) {   // another output size: the old images may still be in flight
        vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();
        free_images(c);
    }
    uint32_t hw = ow / 2 ? ow / 2 : 1, hh = oh / 2 ? oh / 2 : 1;
    uint32_t chain = 1;
    for (uint32_t m = hw > hh ? hw : hh; m > 1; m >>= 1) chain++;
    for (int i = 0; i < M_N; i++) {
        Img *m = &G.im[i];
        uint32_t w = 1, h = 1, levels = 1;
        switch (IMAGES[i].size) {
        case Z_RENDER: case Z_UPSCALE: w = ow, h = oh; break;
        case Z_HALF: w = hw, h = hh, levels = i == M_SPD ? chain : 1; break;
        case Z_LUT: w = 128; break;
        }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = IMAGES[i].format, .extent = {w, h, 1}, .mipLevels = levels, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                         (i == M_LUT || i == M_NO_REACTIVE ? 0 : VK_IMAGE_USAGE_STORAGE_BIT)};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
        VmaAllocationInfo info;
        if (vmaCreateImage(c->vma, &ci, &ai, &m->img, &m->mem, &info) != VK_SUCCESS) {
            m->img = VK_NULL_HANDLE;
            rt_log("vk: FSR 3.1 passes: a %ux%u image (format %d) was not made", w, h, (int)IMAGES[i].format);
            free_images(c);
            return 0;
        }
        G.bytes += info.size;
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = m->img,
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = IMAGES[i].format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1}};
        int ok = vkCreateImageView(c->device, &vi, NULL, &m->view) == VK_SUCCESS;
        if (i == M_SPD)
            for (uint32_t l = 0; l < SPD_LEVELS && ok; l++) {   // (a chain shorter than six: its last level again)
                vi.subresourceRange.baseMipLevel = l < levels ? l : levels - 1, vi.subresourceRange.levelCount = 1;
                ok = vkCreateImageView(c->device, &vi, NULL, &m->level[l]) == VK_SUCCESS;
            }
        if (!ok) {
            rt_log("vk: FSR 3.1 passes: an image view was not made");
            free_images(c);
            return 0;
        }
    }
    G.ow = ow, G.oh = oh, G.fresh = 1, G.parity = 0;
    rt_log("vk: FSR 3.1 passes: images for %ux%u output (%.0f MiB)", ow, oh, G.bytes / 1048576.0);
    return 1;
}

uint64_t vk_fsr3own_bytes(void) { return G.bytes; }

void vk_fsr3own_release(void) {
    const VkCtx *c = vk_ctx();
    if (!c || !c->device || !G.tried) return;
    free_images(c);
    for (int p = 0; p < P_N; p++) {
        if (G.pipe[p]) vkDestroyPipeline(c->device, G.pipe[p], NULL);
        if (G.layout[p]) vkDestroyPipelineLayout(c->device, G.layout[p], NULL);
        if (G.dsl[p]) vkDestroyDescriptorSetLayout(c->device, G.dsl[p], NULL);
    }
    if (G.ubo) vmaDestroyBuffer(c->vma, G.ubo, G.ubo_mem);
    if (G.point) vkDestroySampler(c->device, G.point, NULL);
    if (G.linear) vkDestroySampler(c->device, G.linear, NULL);
    memset(&G, 0, sizeof G);
}

// A descriptor of a pass: an image view, or one of the constant blocks (offset into the buffer)
typedef struct {
    VkImageView view;
    int32_t block;   // -1 for an image
} Res;
#define V(v) ((Res){(v), -1})
#define B(o) ((Res){VK_NULL_HANDLE, (o)})

static void run(VkCommandBuffer cb, int p, const Res *r, uint32_t gx, uint32_t gy) {
    VkWriteDescriptorSet w[MAX_DESC];
    VkDescriptorImageInfo ii[MAX_DESC];
    VkDescriptorBufferInfo bi[MAX_DESC];
    for (uint32_t i = 0; i < PASSES[p].n; i++) {
        uint8_t k = PASSES[p].kinds[i];
        w[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1};
        if (k == U) {
            bi[i] = (VkDescriptorBufferInfo){G.ubo, (VkDeviceSize)r[i].block, r[i].block == O_CB ? sizeof(Cb) : r[i].block == O_SPD ? sizeof(CbSpd) : 16};
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, w[i].pBufferInfo = &bi[i];
        } else {
            ii[i] = (VkDescriptorImageInfo){VK_NULL_HANDLE, r[i].view, VK_IMAGE_LAYOUT_GENERAL};
            w[i].descriptorType = k == S ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            w[i].pImageInfo = &ii[i];
        }
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, G.pipe[p]);
    G.push(cb, VK_PIPELINE_BIND_POINT_COMPUTE, G.layout[p], 0, PASSES[p].n, w);
    vkCmdDispatch(cb, gx ? gx : 1, gy ? gy : 1, 1);
    barrier(cb, CS, VK_ACCESS_2_SHADER_WRITE_BIT, CS, RW);   // every pass reads what the ones before it wrote
}

static void clear(VkCommandBuffer cb, int i, const VkClearColorValue *v) {
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
    vkCmdClearColorImage(cb, G.im[i].img, VK_IMAGE_LAYOUT_GENERAL, v, 1, &all);
}

static uint16_t half_of(float f) {   // IEEE half, rounded toward zero (RCAS's paired constant)
    uint32_t u;
    memcpy(&u, &f, 4);
    uint32_t s = (u >> 16) & 0x8000, e = (u >> 23) & 0xff, m = u & 0x7fffff;
    if (e < 113) return (uint16_t)s;
    if (e > 142) return (uint16_t)(s | 0x7c00);
    return (uint16_t)(s | ((e - 112) << 10) | (m >> 13));
}

int vk_fsr3own_upscale(VkCommandBuffer cb, VkImageView color, VkImageView depth, VkImageView mv, VkImageView out,
                       uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, float jx, float jy, uint32_t phases, int reset,
                       float dt_ms, float fov_y, int sharpness) {
    const VkCtx *c = vk_ctx();
    if (!vk_fsr3own_ready() || !w || !h || w > ow || h > oh || !make_images(c, ow, oh)) return 0;
    int fresh = G.fresh;
    G.fresh = 0;
    reset = reset || fresh;
    int p = G.parity, q = p ^ 1;

    // The constants, as AMD's library computes them for these inputs (ffx_fsr3upscaler.cpp fsr3upscalerDispatch)
    uint8_t blocks[O_END];
    memset(blocks, 0, sizeof blocks);
    Cb k = {.render = {(int32_t)w, (int32_t)h}, .upscale = {(int32_t)ow, (int32_t)oh},
            .max_render = {(int32_t)G.ow, (int32_t)G.oh}, .max_upscale = {(int32_t)G.ow, (int32_t)G.oh}};
    k.prev_render[0] = fresh ? (int32_t)w : (int32_t)G.prev_w, k.prev_render[1] = fresh ? (int32_t)h : (int32_t)G.prev_h;
    k.prev_upscale[0] = (int32_t)ow, k.prev_upscale[1] = (int32_t)oh;
    k.jitter[0] = jx, k.jitter[1] = jy;
    k.prev_jitter[0] = fresh ? jx : G.prev_jx, k.prev_jitter[1] = fresh ? jy : G.prev_jy;
    // depth to view space: not inverted, far plane at infinity (setupDeviceDepthToViewSpaceDepthParams), with the
    // camera vk_ffx_upscale describes (near 0.1, the vertical field of view, 1 radian when unknown)
    float fov = fov_y > 0 ? fov_y : 1.0f, near = 0.1f, cot = cosf(0.5f * fov) / sinf(0.5f * fov);
    float aspect = (float)w / (float)h;
    k.device_to_view[0] = -1.0f * (-1.0f - FLT_EPSILON);
    k.device_to_view[1] = -near - FLT_EPSILON;
    k.device_to_view[2] = aspect / cot;
    k.device_to_view[3] = 1.0f / cot;
    k.mv_scale[0] = 1.0f / (float)w, k.mv_scale[1] = 1.0f / (float)h;   // render pixels to UV
    k.downscale[0] = (float)w / (float)ow, k.downscale[1] = (float)h / (float)oh;
    k.tan_half_fov = tanf(0.5f * fov);
    k.jitter_len = (float)(phases ? phases : 16);
    k.dt = dt_ms > 0 ? (dt_ms < 1000.0f ? dt_ms / 1000.0f : 1.0f) : 0.0f;
    k.delta_pre_exposure = 1.0f;
    k.view_to_meters = 0.01f;   // the game's units are centimetres (as vk_ffx_upscale tells AMD's library)
    G.frame_index = reset ? 0.0f : G.frame_index + 1.0f;
    k.frame_index = G.frame_index;
    k.velocity_factor = 1.0f, k.reactiveness_scale = 1.0f, k.shading_change_scale = 1.0f;   // the library's defaults
    k.accumulation_added = 1.0f / 3.0f, k.min_disocclusion = -1.0f / 3.0f;
    memcpy(blocks + O_CB, &k, sizeof k);
    uint32_t sx = (w - 1) / 64 + 1, sy = (h - 1) / 64 + 1;   // the downsampler over the render size (ffxSpdSetup)
    uint32_t big = w > h ? w : h, mips = 0;
    while (mips < 12 && (2u << mips) <= big) mips++;      // floor(log2(big)), at most 12
    CbSpd spd = {.mips = mips, .groups = sx * sy, .render = {w, h}};
    memcpy(blocks + O_SPD, &spd, sizeof spd);
    // RCAS: the 0..1 sharpness as AMD's library maps it (2 - 2 s stops), then FsrRcasCon
    float s = sharpness > 100 ? 1.0f : sharpness / 100.0f;
    float rs = exp2f(-(2.0f - 2.0f * s));
    uint32_t rcas[4] = {0, (uint32_t)half_of(rs) | ((uint32_t)half_of(rs) << 16), 0, 0};
    memcpy(&rcas[0], &rs, 4);
    memcpy(blocks + O_RCAS, rcas, sizeof rcas);
    uint32_t bytes = O_LUT;
    if (fresh) {   // Lanczos 2 over [0, 2], 128 signed-normalized taps (the library's lanczos2 table)
        int16_t lut[128];
        for (int i = 0; i < 128; i++) {
            float x = 2.0f * (float)i / 127.0f, px = 3.14159265358979f * x;
            float y = x < FLT_EPSILON ? 1.0f : (sinf(px) / px) * (sinf(0.5f * px) / (0.5f * px));
            lut[i] = (int16_t)lrintf(y * 32767.0f);
        }
        memcpy(blocks + O_LUT, lut, sizeof lut);
        bytes = O_END;
    }

    // What drew the scene and the motion is written, and the previous frame's passes are done with the constants
    barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, XFER | CS,
            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | RW);
    vkCmdUpdateBuffer(cb, G.ubo, 0, bytes, blocks);
    if (fresh) {
        VkImageMemoryBarrier2 ib[M_N];
        for (int i = 0; i < M_N; i++)
            ib[i] = (VkImageMemoryBarrier2){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = XFER,
                                            .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = G.im[i].img,
                                            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1}};
        VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = M_N,
                               .pImageMemoryBarriers = ib};
        vkCmdPipelineBarrier2(cb, &di);
        VkClearColorValue zero = {{0}};
        for (int i = 0; i < M_N; i++)
            if (i != M_LUT) clear(cb, i, &zero);
        barrier(cb, XFER, VK_ACCESS_2_TRANSFER_WRITE_BIT, XFER, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy bc = {.bufferOffset = O_LUT, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {128, 1, 1}};
        vkCmdCopyBufferToImage(cb, G.ubo, G.im[M_LUT].img, VK_IMAGE_LAYOUT_GENERAL, 1, &bc);
    }
    // Every frame: the reconstructed previous depth starts at the far plane (1.0: the pass keeps the nearest with an
    // atomic minimum), and the downsampler's counter at 0. On a reset the history's weight and the exposure start over
    // (the exposure's log luminance above the smoothing threshold: this frame's average is taken as it is).
    VkClearColorValue far = {.uint32 = {0x3f800000u, 0, 0, 0}}, zero = {{0}};
    clear(cb, M_PREV_DEPTH, &far);
    clear(cb, M_ATOMIC, &zero);
    // a new render size inside the same images: the levels outside the new rectangle would hold the old frame's
    if (!fresh && (w != G.prev_w || h != G.prev_h)) clear(cb, M_SPD, &zero);
    if (reset) {
        VkClearColorValue info = {.float32 = {-1.0f, 1e8f, 0.0f, 0.0f}};
        clear(cb, M_ACC0 + p, &zero);
        clear(cb, M_INFO, &info);
    }
    barrier(cb, XFER, VK_ACCESS_2_TRANSFER_WRITE_BIT, CS, RW);

#define IM(i) V(G.im[i].view)
    Res exposure = IM(M_INFO), luma = IM(M_LUMA0 + p);
    uint32_t gx = (w + 7) / 8, gy = (h + 7) / 8;
    run(cb, P_INPUTS, (Res[]){V(mv), V(depth), V(color), IM(M_DMV), IM(M_DDEPTH), IM(M_PREV_DEPTH), IM(M_FARTHEST), luma,
                              B(O_CB)}, gx, gy);
    Res lv[SPD_LEVELS];
    for (int l = 0; l < SPD_LEVELS; l++) lv[l] = V(G.im[M_SPD].level[l]);
    run(cb, G.wave ? P_PYRAMID : P_PYRAMID_NW,
        (Res[]){luma, IM(M_FARTHEST), IM(M_ATOMIC), IM(M_INFO), lv[0], lv[1], lv[2], lv[3], lv[4], lv[5], IM(M_FAR_MIP1),
                B(O_CB), B(O_SPD)}, sx, sy);
    // the downsampler puts its counter back to 0 itself; cleared again so that a dispatch cut short cannot leave the
    // next one waiting for a count it never reaches
    barrier(cb, CS, VK_ACCESS_2_SHADER_WRITE_BIT, XFER, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    clear(cb, M_ATOMIC, &zero);
    barrier(cb, XFER, VK_ACCESS_2_TRANSFER_WRITE_BIT, CS, RW);
    run(cb, G.wave ? P_SHADING_PYRAMID : P_SHADING_PYRAMID_NW,
        (Res[]){luma, IM(M_LUMA0 + q), IM(M_DMV), exposure, IM(M_ATOMIC), lv[0], lv[1], lv[2], lv[3], lv[4], lv[5],
                B(O_CB), B(O_SPD)}, sx, sy);
    run(cb, P_SHADING, (Res[]){IM(M_SPD), IM(M_SHADING), B(O_CB)}, (w / 2 + 7) / 8, (h / 2 + 7) / 8);
    run(cb, P_REACTIVITY,
        (Res[]){IM(M_PREV_DEPTH), IM(M_DMV), IM(M_DDEPTH), IM(M_NO_REACTIVE), IM(M_NO_REACTIVE), IM(M_ACC0 + p),
                IM(M_SHADING), luma, exposure, IM(M_DREACTIVE), IM(M_LOCKS), IM(M_ACC0 + q), B(O_CB)}, gx, gy);
    run(cb, P_INSTABILITY,
        (Res[]){exposure, IM(M_DREACTIVE), IM(M_DMV), IM(M_INFO), IM(M_HIST0 + p), IM(M_FAR_MIP1), luma, IM(M_HIST0 + q),
                IM(M_FARTHEST), B(O_CB)}, gx, gy);
    int sharp = sharpness > 0;
    run(cb, sharp ? P_ACCUMULATE_SHARP : P_ACCUMULATE,
        (Res[]){exposure, IM(M_DREACTIVE), IM(M_DMV), IM(M_UP0 + p), IM(M_LUT), IM(M_FAR_MIP1), luma, IM(M_FARTHEST),
                V(color), IM(M_UP0 + q), V(out), IM(M_LOCKS), B(O_CB)}, (ow + 7) / 8, (oh + 7) / 8);
    if (sharp)
        run(cb, P_RCAS, (Res[]){exposure, IM(M_UP0 + q), V(out), B(O_CB), B(O_RCAS)}, (ow + 15) / 16, (oh + 15) / 16);
#undef IM
    // the picture is written for whatever reads it next (the caller's blit or sharpening)
    barrier(cb, CS, VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    G.parity = q, G.prev_w = w, G.prev_h = h, G.prev_jx = jx, G.prev_jy = jy;
    return 1;
}
