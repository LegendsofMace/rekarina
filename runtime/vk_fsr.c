// AMD FidelityFX Super Resolution 1 on the present path (gfx_present.c present_image): when the window is larger than
// the game's output, EASU scales the game's crop rectangle to the swapchain size and RCAS sharpens it, in place of the
// bilinear vkCmdBlitImage. REKARINA_UPSCALER=fsr|bilinear picks it, REKARINA_SHARPNESS (0..100, 0 = no RCAS pass) sets RCAS;
// both apply at the next frame.
//
// Per frame: EASU reads the source through a view of its own format (the same colour conversion the blit does) and
// writes an RGBA16F image of the picture's size on the swapchain (all of it, or the part between black bars,
// gfx_window.c fit_rect); RCAS reads that and writes a second one; a 1:1 blit converts the result into its place in
// the swapchain image, which the caller left in TRANSFER_DST. The shaders (runtime/shaders/fsr_*.comp)
// compute AMD's constants from the push constants. Cost: two compute passes over the swapchain size and one copy per
// present; nothing on the game's draws.
//
// The source view of slot s is destroyed when slot s records again: present_image has waited for that slot's fence.
// The two intermediate images are shared by all slots; each frame's first barrier orders it after the previous
// frame's reads (one queue, so the barrier covers earlier submissions).
#include "vk.h"

#include <string.h>

#include "cfg.h"
#include "vk_dlaa.h"
#include "fsr_easu_spv.h"
#include "fsr_rcas_spv.h"
#include "host.h"
#include "gfx.h"

#define SLOTS 8

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline easu, rcas;
    VkSampler sampler;
    VkImage img[2];                // EASU output, RCAS output
    VmaAllocation alloc[2];
    VkImageView view[2];
    uint32_t w, h;                 // their size
    VkImageView src_view[SLOTS];   // the source view each slot's last frame read
    int logged;
} F;

static VkPipeline make_pipeline(VkCtx *c, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = F.layout};
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(c->device, m, NULL);
    return p;
}

static int init(VkCtx *c) {
    F.tried = 1;
    F.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    if (!F.push) {
        rt_log("vk: FSR off: no VK_KHR_push_descriptor; the present scales bilinearly");
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &F.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &F.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &F.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &F.sampler) != VK_SUCCESS ||
        !(F.easu = make_pipeline(c, fsr_easu_spv, sizeof fsr_easu_spv)) ||
        !(F.rcas = make_pipeline(c, fsr_rcas_spv, sizeof fsr_rcas_spv))) {
        rt_log("vk: FSR off: its pipelines could not be created; the present scales bilinearly");
        return 0;
    }
    rt_log("vk: FSR 1 (EASU + RCAS) ready for the present");
    return F.ok = 1;
}

static void free_images(VkCtx *c) {
    for (int i = 0; i < 2; i++) {
        if (F.view[i]) vkDestroyImageView(c->device, F.view[i], NULL);
        if (F.img[i]) vmaDestroyImage(c->vma, F.img[i], F.alloc[i]);
        F.view[i] = VK_NULL_HANDLE;
        F.img[i] = VK_NULL_HANDLE;
    }
    F.w = F.h = 0;
}

static int ensure_images(VkCtx *c, uint32_t w, uint32_t h) {
    if (F.img[0] && F.w == w && F.h == h) return 1;
    // A swapchain size change: earlier presents may still read the old images. vkDeviceWaitIdle needs every queue
    // externally synchronized, so it holds the queue lock like a submission.
    vk_queue_lock();
    vkDeviceWaitIdle(c->device);
    vk_queue_unlock();
    free_images(c);
    for (int i = 0; i < 2; i++) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {w, h, 1}, .mipLevels = 1,
                                .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
        if (vmaCreateImage(c->vma, &ci, &ai, &F.img[i], &F.alloc[i], NULL) != VK_SUCCESS) {
            F.img[i] = VK_NULL_HANDLE;
            free_images(c);
            return 0;
        }
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = F.img[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &F.view[i]) != VK_SUCCESS) {
            F.view[i] = VK_NULL_HANDLE;
            free_images(c);
            return 0;
        }
    }
    F.w = w;
    F.h = h;
    return 1;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 ss,
                    VkAccessFlags2 sa, VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
                               .dstStageMask = ds, .dstAccessMask = da, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

static void bind_pass(VkCommandBuffer cb, VkPipeline p, VkImageView in, VkImageView out, const float pc[8]) {
    VkDescriptorImageInfo ii = {F.sampler, in, VK_IMAGE_LAYOUT_GENERAL}, oi = {VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    rec_push(F.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, F.layout, 0, 2, w);
    vkCmdPushConstants(cb, F.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
}

int vk_fsr_record(VkCommandBuffer cb, unsigned slot, VkImage src, VkFormat fmt, int sw, int sh, const int crop[4],
                  VkImage dst, const int out[4]) {
    int cw = crop[2], ch = crop[3];
    uint32_t dw = (uint32_t)out[2], dh = (uint32_t)out[3];
    int rcas_only = dw == (uint32_t)cw && dh == (uint32_t)ch && !crop[0] && !crop[1] && vk_dlaa_sharpens() && cfg_int("REKARINA_SHARPNESS") > 0;
    {   // DEBUG-RCASWHY
        static int n;
        static uint64_t f;
        f++;
        if (f > 1500 && n < 3) n++, rt_log("RCASWHY frame %llu: dst %ux%u crop %d,%d %dx%d src %dx%d fmt %d sharpens %d sharpness %d upscaler %s",
                                           (unsigned long long)f, dw, dh, crop[0], crop[1], cw, ch, sw, sh, (int)fmt, vk_dlaa_sharpens(),
                                           cfg_int("REKARINA_SHARPNESS"), cfg_value("REKARINA_UPSCALER"));
    }
    if (strcmp(cfg_value("REKARINA_UPSCALER"), "fsr") || ((dw <= (uint32_t)cw && dh <= (uint32_t)ch) && !rcas_only) || !fmt) return 0;
    VkCtx *c = vk_ctx();
    if (!F.tried) init(c);
    if (!F.ok || !ensure_images(c, dw, dh)) return 0;
    slot %= SLOTS;
    if (F.src_view[slot]) vkDestroyImageView(c->device, F.src_view[slot], NULL);
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = src,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                               VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_ONE},
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &F.src_view[slot]) != VK_SUCCESS) {
        F.src_view[slot] = VK_NULL_HANDLE;
        return 0;
    }
    int sharp = cfg_int("REKARINA_SHARPNESS");
    if (sharp < 0) sharp = 0;
    if (sharp > 100) sharp = 100;
    if (!F.logged && (dw != (uint32_t)cw || dh != (uint32_t)ch)) {
        F.logged = 1;
        rt_log("vk: FSR upscales %dx%d to %ux%u (sharpness %d)", cw, ch, dw, dh, sharp);
    }
    const VkPipelineStageFlags2 CS = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, XF = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    // the game's writes to the source become visible to the compute read; the earlier frame's reads of the
    // intermediates finish before this frame writes them
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_WRITE_BIT, CS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    for (int i = 0; i < 2; i++)
        barrier(cb, F.img[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, CS | XF, 0, CS,
                VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    uint32_t gx = (dw + 15) / 16, gy = (dh + 15) / 16;
    if (rcas_only) {
        // A picture of the window's size from DLSS: RCAS alone, at the slider's strength (vk_dlaa_sharpens). 2: no scaling
        // happened, for the overlay. RCAS's stops: 0 the strongest, each stop halves it.
        float pc[8] = {(float)dw, (float)dh, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
        bind_pass(cb, F.rcas, F.src_view[slot], F.view[1], pc);
        vkCmdDispatch(cb, gx, gy, 1);
        barrier(cb, F.img[1], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                XF, VK_ACCESS_2_TRANSFER_READ_BIT);
        barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
        VkImageBlit r1 = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int)dw, (int)dh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstOffsets = {{out[0], out[1], 0}, {out[0] + (int)dw, out[1] + (int)dh, 1}}};
        vkCmdBlitImage(cb, F.img[1], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r1, VK_FILTER_NEAREST);
        return 2;
    }
    float easu[8] = {(float)cw, (float)ch, (float)sw, (float)sh, (float)dw, (float)dh, (float)crop[0], (float)crop[1]};
    bind_pass(cb, F.easu, F.src_view[slot], F.view[0], easu);
    vkCmdDispatch(cb, gx, gy, 1);
    int last = 0;
    if (sharp > 0) {
        barrier(cb, F.img[0], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                CS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        float rcas[8] = {(float)dw, (float)dh, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
        bind_pass(cb, F.rcas, F.view[0], F.view[1], rcas);
        vkCmdDispatch(cb, gx, gy, 1);
        last = 1;
    }
    barrier(cb, F.img[last], VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            XF, VK_ACCESS_2_TRANSFER_READ_BIT);
    // later submissions that write the source wait for the compute read
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, CS, 0, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    VkImageBlit region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .srcOffsets = {{0, 0, 0}, {(int)dw, (int)dh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstOffsets = {{out[0], out[1], 0}, {out[0] + (int)dw, out[1] + (int)dh, 1}}};
    vkCmdBlitImage(cb, F.img[last], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   VK_FILTER_NEAREST);
    return 1;
}

// ---- FSR 1 on the 3D scene (REKARINA_TAA = fsr1; vk_dlaa.c evaluate): the scene drawn smaller (the DLSS mode's share),
// scaled to the game's picture in place of the game's own scaling dispatch, as DLSS and FSR 3.1 are. Spatial: no
// motion vectors, no jitter, no history, so it costs the same on every card and shows nothing a temporal upscaler can
// smear. Four compute passes on the replay's command buffer: the encode (tools/make_fsr_scene.py) maps the light
// target's linear light into 0..1 at the scene size, EASU scales it to the picture's size, RCAS sharpens it at the
// sharpness setting (none at 0), the decode turns it back into linear light in the caller's RGBA16F image, which the
// caller then blits into the game's target. Its own layout and pipelines: this runs on the replay thread, the present's
// FSR above on the present thread.
#include "fsr_scene_spv.h"
#include "fxaa_spv.h"

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline enc, easu, rcas, dec;
    VkPipeline sq;                 // the plain scaler's square pass (vk_fsr_plain), made at its first use
    int sq_tried;
    VkSampler sampler;
    VkImage img[2];                // the encoded scene (scene size), EASU's picture before RCAS (picture size)
    VmaAllocation alloc[2];
    VkImageView view[2];
    uint32_t w[2], h[2];
} S;

static VkPipeline scene_pipeline(VkCtx *c, const uint32_t *code, size_t size) {
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = S.layout};
    VkPipeline p = VK_NULL_HANDLE;
    if (vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    vkDestroyShaderModule(c->device, m, NULL);
    return p;
}

static int scene_init(VkCtx *c) {
    S.tried = 1;
    S.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    if (!S.push) {
        rt_log("vk: FSR 1 on the scene off: no VK_KHR_push_descriptor");
        return 0;
    }
    VkDescriptorSetLayoutBinding b[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &S.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_LINEAR,
                              .minFilter = VK_FILTER_LINEAR, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, &S.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &S.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &S.sampler) != VK_SUCCESS ||
        !(S.enc = scene_pipeline(c, fsr_scene_encode_spv, sizeof fsr_scene_encode_spv)) ||
        !(S.easu = scene_pipeline(c, fsr_easu_spv, sizeof fsr_easu_spv)) ||
        !(S.rcas = scene_pipeline(c, fsr_rcas_spv, sizeof fsr_rcas_spv)) ||
        !(S.dec = scene_pipeline(c, fsr_scene_decode_spv, sizeof fsr_scene_decode_spv))) {
        rt_log("vk: FSR 1 on the scene off: its pipelines could not be created");
        return 0;
    }
    return S.ok = 1;
}

static void scene_free(VkCtx *c, int i) {
    if (S.view[i]) vkDestroyImageView(c->device, S.view[i], NULL);
    if (S.img[i]) vmaDestroyImage(c->vma, S.img[i], S.alloc[i]);
    S.view[i] = VK_NULL_HANDLE, S.img[i] = VK_NULL_HANDLE, S.w[i] = S.h[i] = 0;
}

// Work image i (0 the encoded scene, 1 EASU's picture) at w x h, in GENERAL. Another size waits for the device first:
// earlier frames may still read the old one (the scene's size changes with the DLSS mode or the window, rarely).
static int scene_image(VkCtx *c, VkCommandBuffer cb, int i, uint32_t w, uint32_t h) {
    if (S.img[i] && S.w[i] == w && S.h[i] == h) return 1;
    if (S.img[i]) {
        vk_queue_lock();
        vkDeviceWaitIdle(c->device);
        vk_queue_unlock();
        scene_free(c, i);
    }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {w, h, 1}, .mipLevels = 1,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};   // (vk_fsr_plain)
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateImage(c->vma, &ci, &ai, &S.img[i], &S.alloc[i], NULL) != VK_SUCCESS) {
        S.img[i] = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = S.img[i],
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &S.view[i]) != VK_SUCCESS) {
        S.view[i] = VK_NULL_HANDLE;
        scene_free(c, i);
        return 0;
    }
    barrier(cb, S.img[i], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    S.w[i] = w, S.h[i] = h;
    return 1;
}

static void scene_pass(VkCommandBuffer cb, VkPipeline p, VkImageView in, VkImageView out, const float pc[8]) {
    VkDescriptorImageInfo ii = {S.sampler, in, VK_IMAGE_LAYOUT_GENERAL}, oi = {VK_NULL_HANDLE, out, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    rec_push(S.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, S.layout, 0, in ? 2 : 1, in ? w : w + 1);
    vkCmdPushConstants(cb, S.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, pc);
}

static void compute_after_compute(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                           .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
}

int vk_fsr_scene(VkCommandBuffer cb, VkImageView src, uint32_t w, uint32_t h, VkImageView out, uint32_t ow, uint32_t oh) {
    VkCtx *c = vk_ctx();
    if (!S.tried) scene_init(c);
    if (!S.ok || !w || !h || !ow || !oh) return 0;
    int sharp = vk_dlaa_up_sharpness();   // the upscalers' own sharpness; at auto, the Sharpness row's
    if (sharp < 0) sharp = cfg_int("REKARINA_SHARPNESS");
    if (sharp < 0) sharp = 0;
    if (sharp > 100) sharp = 100;
    if (!scene_image(c, cb, 0, w, h) || (sharp > 0 && !scene_image(c, cb, 1, ow, oh))) return 0;
    // the caller ordered the scene's draws before this and earlier frames' reads of these images (a full barrier)
    float enc[8] = {(float)w, (float)h, 0, 0, 0, 0, 0, 0};
    scene_pass(cb, S.enc, src, S.view[0], enc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    compute_after_compute(cb);
    float easu[8] = {(float)w, (float)h, (float)w, (float)h, (float)ow, (float)oh, 0, 0};
    scene_pass(cb, S.easu, S.view[0], sharp > 0 ? S.view[1] : out, easu);
    vkCmdDispatch(cb, (ow + 15) / 16, (oh + 15) / 16, 1);
    compute_after_compute(cb);
    if (sharp > 0) {   // RCAS's stops: 0 the strongest, each stop halves it (as the present's)
        float rcas[8] = {(float)ow, (float)oh, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
        scene_pass(cb, S.rcas, S.view[1], out, rcas);
        vkCmdDispatch(cb, (ow + 15) / 16, (oh + 15) / 16, 1);
        compute_after_compute(cb);
    }
    float dec[8] = {(float)ow, (float)oh, 0, 0, 0, 0, 0, 0};
    scene_pass(cb, S.dec, VK_NULL_HANDLE, out, dec);
    vkCmdDispatch(cb, (ow + 7) / 8, (oh + 7) / 8, 1);
    static int told;
    if (!told++) rt_log("vk: FSR 1 scales the scene %ux%u to %ux%u (sharpness %d)", w, h, ow, oh, sharp);
    return 1;
}

// RCAS alone on an upscaler's picture before the HUD is drawn over it (vk_dlaa.c sharpen_out): src and dst are RGBA16F
// images of w x h in GENERAL, src sampled, dst written as storage. The scene FSR's pipelines (this runs on the replay
// thread too). The caller orders the writes before and the reads after. sharp 1..100 (RCAS's stops as the present's:
// 100 the strongest, each 50 below halves it). 0: nothing recorded.
int vk_fsr_sharpen(VkCommandBuffer cb, VkImageView src, VkImageView dst, uint32_t w, uint32_t h, int sharp) {
    VkCtx *c = vk_ctx();
    if (!S.tried) scene_init(c);
    if (!S.ok || !w || !h || sharp <= 0) return 0;
    if (sharp > 100) sharp = 100;
    float rcas[8] = {(float)w, (float)h, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
    scene_pass(cb, S.rcas, src, dst, rcas);
    vkCmdDispatch(cb, (w + 15) / 16, (h + 15) / 16, 1);
    return 1;
}

// The game's scaler replaced by a plain scaling (vk_dlaa.c plain_dispatch). src: the scaler's input as the scaler
// samples it, sw x sh: the game's anti-aliasing writes the square roots of the picture's light there (RGB9E5 words read
// through an E5B9G9R9 view), close to the eye's scale, as RCAS wants it. RCAS at sharp 1..100 (0: none) there, then
// the square pass into linear light (tools/make_fsr_scene.py), then a blit into dst (dw x dh, GENERAL), bilinear where
// the sizes differ. The scene FSR's two work images take the input's size. 0: nothing recorded (no pipeline).
// A scene smaller than the picture (a handheld's or a Steam Deck's: the game's scaler enlarged 640x360 to 960x540 there,
// 3.7 ms of a Deck's 22 ms of GPU work in the forest, the frame's costliest dispatch) is enlarged by EASU instead of the
// blit's bilinear filter: EASU into a work image of the picture's size, RCAS, the square pass, a copy of the same size.
// The input's square roots are close to the eye's scale, as EASU wants them too. REKARINA_PLAIN_EASU=0: bilinear.
static int plain_easu(VkCtx *c, VkCommandBuffer cb, VkImageView src, uint32_t sw, uint32_t sh, VkImage dst, uint32_t dw,
                      uint32_t dh, int sharp) {
    if (!scene_image(c, cb, 0, dw, dh) || !scene_image(c, cb, 1, dw, dh)) return 0;
    // EASU into the image the next step does not write; RCAS (if any) into the other; the square pass ends in image 0
    int e = sharp > 0 ? 0 : 1;
    float easu[8] = {(float)sw, (float)sh, (float)sw, (float)sh, (float)dw, (float)dh, 0, 0};
    scene_pass(cb, S.easu, src, S.view[e], easu);
    vkCmdDispatch(cb, (dw + 15) / 16, (dh + 15) / 16, 1);
    compute_after_compute(cb);
    VkImageView in = S.view[e];
    if (sharp > 0) {
        float rcas[8] = {(float)dw, (float)dh, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
        scene_pass(cb, S.rcas, S.view[0], S.view[1], rcas);
        vkCmdDispatch(cb, (dw + 15) / 16, (dh + 15) / 16, 1);
        compute_after_compute(cb);
        in = S.view[1];
    }
    float sq[8] = {(float)dw, (float)dh, 0, 0, 0, 0, 0, 0};
    scene_pass(cb, S.sq, in, S.view[0], sq);
    vkCmdDispatch(cb, (dw + 7) / 8, (dh + 7) / 8, 1);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
    VkImageBlit whole = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .srcOffsets = {{0, 0, 0}, {(int32_t)dw, (int32_t)dh, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstOffsets = {{0, 0, 0}, {(int32_t)dw, (int32_t)dh, 1}}};
    vkCmdBlitImage(cb, S.img[0], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &whole, VK_FILTER_NEAREST);
    static int told;
    if (!told++) rt_log("vk: the plain scaler enlarges %ux%u to %ux%u with EASU (REKARINA_PLAIN_EASU=0: bilinear)", sw, sh, dw, dh);
    return 1;
}

int vk_fsr_plain(VkCommandBuffer cb, VkImageView src, uint32_t sw, uint32_t sh, VkImage dst, uint32_t dw, uint32_t dh,
                 int sharp) {
    VkCtx *c = vk_ctx();
    if (!S.tried) scene_init(c);
    if (S.ok && !S.sq_tried) {
        S.sq_tried = 1;
        S.sq = scene_pipeline(c, fsr_scene_square_spv, sizeof fsr_scene_square_spv);
        if (!S.sq) rt_log("vk: the plain scaler's square pass could not be created: the game's scaler stays");
    }
    if (sharp > 100) sharp = 100;
    static int easu_on = -1;
    if (easu_on < 0) easu_on = rt_knob("PLAIN_EASU", "1");
    if (S.ok && S.sq && easu_on && (dw > sw || dh > sh)) return plain_easu(c, cb, src, sw, sh, dst, dw, dh, sharp);
    if (!S.ok || !S.sq || !scene_image(c, cb, 0, sw, sh) || (sharp > 0 && !scene_image(c, cb, 1, sw, sh))) return 0;
    VkImageView in = src;
    if (sharp > 0) {
        float rcas[8] = {(float)sw, (float)sh, (float)(100 - sharp) / 50.0f, 0, 0, 0, 0, 0};
        scene_pass(cb, S.rcas, src, S.view[1], rcas);
        vkCmdDispatch(cb, (sw + 15) / 16, (sh + 15) / 16, 1);
        compute_after_compute(cb);
        in = S.view[1];
    }
    float sq[8] = {(float)sw, (float)sh, 0, 0, 0, 0, 0, 0};
    scene_pass(cb, S.sq, in, S.view[0], sq);
    vkCmdDispatch(cb, (sw + 7) / 8, (sh + 7) / 8, 1);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                           .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
    VkImageBlit whole = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .srcOffsets = {{0, 0, 0}, {(int32_t)sw, (int32_t)sh, 1}},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstOffsets = {{0, 0, 0}, {(int32_t)dw, (int32_t)dh, 1}}};
    vkCmdBlitImage(cb, S.img[0], VK_IMAGE_LAYOUT_GENERAL, dst, VK_IMAGE_LAYOUT_GENERAL, 1, &whole,
                   sw == dw && sh == dh ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    return 1;
}

// Edge smoothing (runtime/shaders/fxaa.comp) over the game's scaler's input, before the scaler or the plain scaling reads
// it: one compute pass at the input's size into an R32UI work image of RGB9E5 words, then a copy back over the input
// (the formats are both 32-bit, which vkCmdCopyImage allows). The scene FSR's layout and sampler (a linear one: the
// walk along an edge samples between texels). On the replay thread.
static struct {
    int tried;
    VkPipeline p;
    VkImage img;
    VmaAllocation alloc;
    VkImageView view;
    uint32_t w, h;
} FX;

static void fxaa_free(VkCtx *c) {
    if (FX.view) vkDestroyImageView(c->device, FX.view, NULL);
    if (FX.img) vmaDestroyImage(c->vma, FX.img, FX.alloc);
    FX.view = VK_NULL_HANDLE, FX.img = VK_NULL_HANDLE, FX.w = FX.h = 0;
}

int vk_fsr_fxaa(VkCommandBuffer cb, VkImageView src, VkImage img, uint32_t w, uint32_t h) {
    VkCtx *c = vk_ctx();
    if (!S.tried) scene_init(c);
    if (!S.ok || !src || !img || !w || !h) return 0;
    if (!FX.tried) {
        FX.tried = 1;
        FX.p = scene_pipeline(c, fxaa_spv, sizeof fxaa_spv);
        if (!FX.p) rt_log("vk: edge smoothing (FXAA) off: its pipeline could not be created");
    }
    if (!FX.p) return 0;
    if (!FX.img || FX.w != w || FX.h != h) {   // another size: earlier frames may still read the old one
        if (FX.img) {
            vk_queue_lock();
            vkDeviceWaitIdle(c->device);
            vk_queue_unlock();
            fxaa_free(c);
        }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                .format = VK_FORMAT_R32_UINT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
        if (vmaCreateImage(c->vma, &ci, &ai, &FX.img, &FX.alloc, NULL) != VK_SUCCESS) {
            FX.img = VK_NULL_HANDLE;
            return 0;
        }
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = FX.img,
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &FX.view) != VK_SUCCESS) {
            FX.view = VK_NULL_HANDLE;
            fxaa_free(c);
            return 0;
        }
        barrier(cb, FX.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        FX.w = w, FX.h = h;
    }
    // the previous frame's copy out of the work image is done before this frame's pass writes it (one queue)
    barrier(cb, FX.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    float pc[8] = {(float)w, (float)h, 0, 0, 0, 0, 0, 0};
    scene_pass(cb, FX.p, src, FX.view, pc);
    vkCmdDispatch(cb, (w + 7) / 8, (h + 7) / 8, 1);
    barrier(cb, FX.img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    // the input was read by the pass above: the copy over it waits for those reads
    barrier(cb, img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy whole = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {w, h, 1}};
    vkCmdCopyImage(cb, FX.img, VK_IMAGE_LAYOUT_GENERAL, img, VK_IMAGE_LAYOUT_GENERAL, 1, &whole);
    static int told;
    if (!told++) rt_log("vk: edge smoothing (FXAA) on the game's scaler's input, %ux%u", w, h);
    return 1;
}

void vk_fsr_release(void) {
    VkCtx *c = vk_ctx();
    if (c && FX.tried) {
        fxaa_free(c);
        if (FX.p) vkDestroyPipeline(c->device, FX.p, NULL);
        memset(&FX, 0, sizeof FX);
    }
    if (c && S.tried) {
        for (int i = 0; i < 2; i++) scene_free(c, i);
        VkPipeline ps[5] = {S.enc, S.easu, S.rcas, S.dec, S.sq};
        for (int i = 0; i < 5; i++)
            if (ps[i]) vkDestroyPipeline(c->device, ps[i], NULL);
        if (S.sampler) vkDestroySampler(c->device, S.sampler, NULL);
        if (S.layout) vkDestroyPipelineLayout(c->device, S.layout, NULL);
        if (S.dsl) vkDestroyDescriptorSetLayout(c->device, S.dsl, NULL);
        memset(&S, 0, sizeof S);
    }
    if (!c || !F.tried) return;
    free_images(c);
    for (int i = 0; i < SLOTS; i++)
        if (F.src_view[i]) vkDestroyImageView(c->device, F.src_view[i], NULL);
    if (F.easu) vkDestroyPipeline(c->device, F.easu, NULL);
    if (F.rcas) vkDestroyPipeline(c->device, F.rcas, NULL);
    if (F.sampler) vkDestroySampler(c->device, F.sampler, NULL);
    if (F.layout) vkDestroyPipelineLayout(c->device, F.layout, NULL);
    if (F.dsl) vkDestroyDescriptorSetLayout(c->device, F.dsl, NULL);
    memset(&F, 0, sizeof F);
}
