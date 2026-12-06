// Colour adjustment on the present (vk_color.h): brightness, contrast, saturation and gamma of the game's picture, after
// the game and before the FSR 1 pass or the blit scale it to the window. Settings REKARINA_COLOR_BRIGHTNESS (-30..30, %
// added), REKARINA_COLOR_CONTRAST and REKARINA_COLOR_SATURATION (%, 100 = unchanged) and REKARINA_COLOR_GAMMA (exponent, 1 =
// unchanged), read when the settings change; the menu's colour profiles only write these four. At the default values
// nothing is recorded and the present is what it was. Design and preset values: STS78721's colour profiles (issue #136).
//
// One compute pass (shaders/color_grade.comp) reads the crop rectangle of the game's image and writes an RGBA16F image
// of its size, which present_image then hands to FSR or the blit in place of the game's image. The HUD is part of that
// picture and is adjusted with it; the in-game menu is drawn later, straight into the swapchain image, and is not.
// The source view of slot s is destroyed when slot s records again (present_image has waited for that slot's fence);
// the output image is shared by all slots, and each frame's first barrier orders it after the previous frame's reads.
// On an HDR10 swapchain this pass does not run: the PQ encode grades with the same values (vk_color_hdr).
// The colour vision correction (REKARINA_COLOR_VISION, vision_matrix) rides the same pass and the same PQ encode.
#include "vk.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "color_grade_spv.h"
#include "host.h"
#include "platform/platform.h"

#define SLOTS 8

static struct {
    int tried, ok;
    PFN_vkCmdPushDescriptorSetKHR push;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VkSampler sampler;
    VkImage img;                   // the adjusted picture, RGBA16F at the crop size
    VmaAllocation alloc;
    VkImageView view;
    uint32_t w, h;
    VkImageView src_view[SLOTS];   // the source view each slot's last frame read
    unsigned seen;                 // cfg_version the values below were read at
    float adj[4];                  // brightness (added), contrast, saturation, gamma
    float out[4];                  // the values the pass uses: adj, or adj with the fade from black (adjusting)
    int fade_only;                 // the pass runs for the fade alone (adj is "unchanged")
    int vision;                    // REKARINA_COLOR_VISION: 0 off, 1 protan, 2 deutan, 3 tritan
    float vision_k;                // REKARINA_COLOR_VISION_STRENGTH / 100
    float cv[12];                  // its matrix's columns, each padded to four, cv[3] 1 when on (vision_matrix)
} C = {.seen = ~0u};

static int init(VkCtx *c) {
    C.tried = 1;
    C.push = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR");
    VkDescriptorSetLayoutBinding b[2] = {
        {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
        {.binding = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}};
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = 2, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 80};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = &C.dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxLod = 0};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof color_grade_spv,
                                   .pCode = color_grade_spv};
    VkShaderModule m = VK_NULL_HANDLE;
    if (!C.push || vkCreateDescriptorSetLayout(c->device, &dci, NULL, &C.dsl) != VK_SUCCESS ||
        vkCreatePipelineLayout(c->device, &li, NULL, &C.layout) != VK_SUCCESS ||
        vkCreateSampler(c->device, &si, NULL, &C.sampler) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS) {
        rt_log("vk: colour adjustment off: its pipeline could not be created");
        return 0;
    }
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = C.layout};
    VkResult r = vk_create_compute(c->device, VK_NULL_HANDLE, &ci, &C.pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    if (r != VK_SUCCESS) {
        rt_log("vk: colour adjustment off: its pipeline could not be created");
        return 0;
    }
    return C.ok = 1;
}

static void free_image(VkCtx *c) {
    if (C.view) vkDestroyImageView(c->device, C.view, NULL);
    if (C.img) vmaDestroyImage(c->vma, C.img, C.alloc);
    C.view = VK_NULL_HANDLE, C.img = VK_NULL_HANDLE, C.w = C.h = 0;
}

static int ensure_image(VkCtx *c, uint32_t w, uint32_t h) {
    if (C.img && C.w == w && C.h == h) return 1;
    // another crop size (a resolution change): earlier presents may still read the old image
    vk_queue_lock();
    vkDeviceWaitIdle(c->device);
    vk_queue_unlock();
    free_image(c);
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateImage(c->vma, &ii, &ai, &C.img, &C.alloc, NULL) != VK_SUCCESS) {
        C.img = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = C.img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R16G16B16A16_SFLOAT,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &C.view) != VK_SUCCESS) {
        C.view = VK_NULL_HANDLE;
        free_image(c);
        return 0;
    }
    C.w = w, C.h = h;
    return 1;
}

// The fade from black after an arrival hold (vk_arrive.c release, REKARINA_ARRIVE_FADE_MS). The game fades a new place in
// from black over its first frames; a hold runs those frames unshown at the game's own step, so with the 2 s floor of
// 2.0.9-rc.1 the whole fade went by behind the loading screen and the place came up at once from black, a hard cut
// (the owner, 2026-12-02; a 60 fps video of loading the save: the picture's mean went 16 -> 79 in one frame, against
// 16 -> 45 and a 0.3 s rise without the floor). Here the picture the player sees is faded in over the given time
// instead: the pass scales the graded picture by the fade's share, for its first frames after the hold. The share
// rises fast and settles slowly (1 - (1 - t)^2), as the game's own fade does: with no hold at all it went 16, 31, 39,
// 45, 49 ... 82 over 0.33 s. The fade starts when vk_color_fade_in is called (the game's thread, as the hold ends) and
// the render thread reads it.
static volatile uint64_t fade_t0;   // plat_now_ns at the fade's start; 0: none
static uint64_t fade_ns;
void vk_color_fade_in(unsigned ms) {
    if (!ms) return;
    fade_ns = (uint64_t)ms * 1000000ull;
    __atomic_store_n(&fade_t0, plat_now_ns() | 1, __ATOMIC_RELEASE);
}
static float fade_share(void) {   // 1: no fade under way
    uint64_t t0 = __atomic_load_n(&fade_t0, __ATOMIC_ACQUIRE), now = plat_now_ns();
    if (!t0) return 1.0f;
    if (now < t0) return 0.0f;
    if (now - t0 >= fade_ns) {
        __atomic_compare_exchange_n(&fade_t0, &t0, 0, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return 1.0f;
    }
    float t = (float)((double)(now - t0) / (double)fade_ns);
    return 1.0f - (1.0f - t) * (1.0f - t);
}

// The colour vision correction for players who see red and green alike (protan: the long-wave cones missing or weak;
// deutan: the middle-wave ones) or blue and yellow (tritan: the short-wave ones). A picture made for full colour vision
// loses for them the part their eyes do not tell apart, and a red marker on green grass, a blue gem against yellow, are
// one colour. One matrix in linear light carries that lost part into colours they do see:
// - what the viewer sees of a colour c is S c, with S the simulation of Machado, Oliveira and Fernandes (2009) at
//   severity 1, so the part lost is e = (I - S) c;
// - e is moved into the channels the viewer tells apart: for red-green into green and blue, for blue-yellow into red
//   against green (the red-green shift of Fidaner, Lin and Ozguven (2005), and its counterpart for the short-wave
//   cones);
// - its luma is taken off again, so the shift changes hue and colourfulness but not how bright a pixel is: the
//   picture's light, the HUD's contrast and what a player with full colour vision sees of the brightness stay;
// - scaled by the strength, added to c.
// So M = I + k (I - 1 y^T) R (I - S), y the Rec. 709 luma weights. The shaders bring a result outside the range back by
// pulling it toward its own grey (shaders/color_grade.comp vision). Checked offline on pairs each kind of viewer
// confuses: the difference such a viewer sees grew on most of them, Lab dE 5 -> 58 for a deutan's red against green,
// 36 -> 70 for a protan's, 29 -> 86 for a tritan's blue against green (a protan's purple against blue lost a little,
// 12 -> 9), with the luma of every colour unchanged.
static void vision_matrix(int kind, float k, float m[12]) {
    static const float sim[3][9] = {   // row-major, linear RGB
        {0.152286f, 1.052583f, -0.204868f, 0.114503f, 0.786281f, 0.099216f, -0.003882f, -0.048116f, 1.051998f},
        {0.367322f, 0.860646f, -0.227968f, 0.280085f, 0.672501f, 0.047413f, -0.011820f, 0.042940f, 0.968881f},
        {1.255528f, -0.076749f, -0.178779f, -0.078411f, 0.930809f, 0.147602f, 0.004733f, 0.691367f, 0.303900f}};
    static const float shift[2][9] = {{0, 0, 0, 0.7f, 1, 0, 0.7f, 0, 1}, {1, 0, 0.7f, 0, 1, -0.7f, 0, 0, 0}};
    static const float y[3] = {0.2126f, 0.7152f, 0.0722f};
    const float *s = sim[kind - 1], *r = shift[kind == 3];
    float e[9], d[9];
    for (int i = 0; i < 9; i++) e[i] = (i % 4 == 0 ? 1.0f : 0.0f) - s[i];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) d[i * 3 + j] = r[i * 3] * e[j] + r[i * 3 + 1] * e[3 + j] + r[i * 3 + 2] * e[6 + j];
    for (int j = 0; j < 3; j++) {
        float l = y[0] * d[j] + y[1] * d[3 + j] + y[2] * d[6 + j];
        for (int i = 0; i < 3; i++) d[i * 3 + j] -= l;
    }
    for (int col = 0; col < 3; col++) {
        for (int i = 0; i < 3; i++) m[col * 4 + i] = (i == col ? 1.0f : 0.0f) + k * d[i * 3 + col];
        m[col * 4 + 3] = col == 0 ? 1.0f : 0.0f;
    }
}

static const char *const vision_names[] = {"off", "protan", "deutan", "tritan"};

// The four values from the settings, re-read when they change, into C.out with the fade. 1 when the pass has work:
// any value differs from "unchanged", the colour vision correction is on, or a fade is under way.
// The fade multiplies the graded picture by f. The pass computes pow(sat((c + b - 0.5) * k + 0.5), g), with sat linear
// in its argument, so f times it is the same pass with that argument scaled by m = f^(1/g): contrast k*m and
// brightness b + 0.5/k - 0.5/(k*m).
static int adjusting(void) {
    unsigned v = cfg_version();
    if (v != C.seen) {
        C.seen = v;
        C.adj[0] = (float)cfg_double("REKARINA_COLOR_BRIGHTNESS") / 100.0f;
        C.adj[1] = (float)cfg_double("REKARINA_COLOR_CONTRAST") / 100.0f;
        C.adj[2] = (float)cfg_double("REKARINA_COLOR_SATURATION") / 100.0f;
        C.adj[3] = (float)cfg_double("REKARINA_COLOR_GAMMA");
        const char *v = cfg_value("REKARINA_COLOR_VISION");
        C.vision = 0;
        for (int i = 1; i < 4; i++)
            if (v && !strcmp(v, vision_names[i])) C.vision = i;
        C.vision_k = (float)cfg_double("REKARINA_COLOR_VISION_STRENGTH") / 100.0f;
        if (C.vision_k <= 0.0f) C.vision = 0;
        memset(C.cv, 0, sizeof C.cv);
        if (C.vision) vision_matrix(C.vision, C.vision_k, C.cv);
    }
    int base = C.adj[0] != 0.0f || C.adj[1] != 1.0f || C.adj[2] != 1.0f || C.adj[3] != 1.0f || C.vision;
    memcpy(C.out, C.adj, sizeof C.out);
    float f = fade_share();
    C.fade_only = 0;
    if (f >= 1.0f) return base;
    float k = C.adj[1] != 0.0f ? C.adj[1] : 1.0f, g = C.adj[3] > 0.0f ? C.adj[3] : 1.0f;
    float m = powf(f, 1.0f / g);
    if (m < 1e-3f) m = 1e-3f;
    C.out[0] = C.adj[0] + 0.5f / k - 0.5f / (k * m);
    C.out[1] = k * m;
    C.fade_only = !base;
    return 1;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                    VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = ss, .srcAccessMask = sa,
                               .dstStageMask = ds, .dstAccessMask = da, .oldLayout = from,
                               .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                          .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

// Why the adjustment is not drawn, said once per reason (a player's "the colour profile does nothing" shows its cause in
// the log): 1 the pass could not be set up, 2 its image of the crop's size could not be made, 3 the source's view,
// 4 the HDR10 encode that grades it on an HDR10 swapchain could not run (vk_hdr.c vk_hdr_encode).
static void not_drawn(int why, const int *crop) {
    static int said[5];
    if (why < 1 || why > 4 || said[why]++) return;
    static const char *const text[] = {"", "its compute pass could not be set up", "its %dx%d image could not be made",
                                       "the game picture's view could not be made",
                                       "the HDR10 encode could not run (the picture goes out unconverted)"};
    char line[160];
    snprintf(line, sizeof line, text[why], crop ? crop[2] : 0, crop ? crop[3] : 0);
    rt_log("vk: the colour profile is not applied: %s", line);
}

// "Applied", said again for each picture size and each output kind (SDR here, HDR10 in vk_hdr_encode).
static void applied(const int crop[4], int hdr) {
    static uint32_t said_w[2], said_h[2];
    if (said_w[hdr] == (uint32_t)crop[2] && said_h[hdr] == (uint32_t)crop[3]) return;
    said_w[hdr] = (uint32_t)crop[2], said_h[hdr] = (uint32_t)crop[3];
    rt_log("vk: the colour profile is applied to the %dx%d picture%s (brightness %+.0f %%, contrast %.0f %%, "
           "saturation %.0f %%, gamma %.2f, colour vision %s %.0f %%)", crop[2], crop[3], hdr ? " in HDR10" : "",
           C.adj[0] * 100, C.adj[1] * 100, C.adj[2] * 100, C.adj[3], vision_names[C.vision], C.vision_k * 100);
}

void vk_color_not_drawn_hdr(void) {
    if (adjusting()) not_drawn(4, NULL);
}

// On an HDR10 swapchain the PQ encode grades the picture with the same four values (shaders/hdr_encode.comp, in the
// sRGB code values of the picture relative to its white, highlights above it included): 1 and the values in adj when
// the profile changes anything; cv the colour vision matrix (all zero when off).
int vk_color_hdr(float adj[4], float cv[12], const int crop[4]) {
    if (!adjusting()) return 0;
    memcpy(adj, C.out, sizeof C.out);
    memcpy(cv, C.cv, sizeof C.cv);
    if (!C.fade_only) applied(crop, 1);
    return 1;
}

VkImage vk_color_record(VkCommandBuffer cb, unsigned slot, VkImage src, VkFormat fmt, const int crop[4]) {
    if (!adjusting()) return VK_NULL_HANDLE;
    VkCtx *c = vk_ctx();
    if (!C.tried) init(c);
    if (!C.ok) return not_drawn(1, crop), VK_NULL_HANDLE;
    if (!ensure_image(c, (uint32_t)crop[2], (uint32_t)crop[3])) return not_drawn(2, crop), VK_NULL_HANDLE;
    if (!C.fade_only) applied(crop, 0);
    slot %= SLOTS;
    if (C.src_view[slot]) vkDestroyImageView(c->device, C.src_view[slot], NULL);
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = src,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if (vkCreateImageView(c->device, &vi, NULL, &C.src_view[slot]) != VK_SUCCESS) {
        C.src_view[slot] = VK_NULL_HANDLE;
        not_drawn(3, crop);
        return VK_NULL_HANDLE;
    }
    const VkPipelineStageFlags2 CS = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, ALL = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    // the game's writes to src are visible; last frame's reads of the output are done (UNDEFINED: its old content goes)
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, ALL, VK_ACCESS_2_MEMORY_WRITE_BIT, CS, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    barrier(cb, C.img, VK_IMAGE_LAYOUT_UNDEFINED, ALL, 0, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    VkDescriptorImageInfo ii = {C.sampler, C.src_view[slot], VK_IMAGE_LAYOUT_GENERAL},
                          oi = {VK_NULL_HANDLE, C.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet w[2] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &ii},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &oi}};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, C.pipe);
    rec_push(C.push, cb, VK_PIPELINE_BIND_POINT_COMPUTE, C.layout, 0, 2, w);
    struct { int32_t offset[2], size[2]; float adj[4], cv[12]; } pc = {{crop[0], crop[1]}, {crop[2], crop[3]},
                                                                       {C.out[0], C.out[1], C.out[2], C.out[3]}};
    memcpy(pc.cv, C.cv, sizeof pc.cv);
    vkCmdPushConstants(cb, C.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, ((uint32_t)crop[2] + 7) / 8, ((uint32_t)crop[3] + 7) / 8, 1);
    // later submissions that write src wait for this read; FSR and the blit read the output
    barrier(cb, src, VK_IMAGE_LAYOUT_GENERAL, CS, 0, ALL, 0);
    barrier(cb, C.img, VK_IMAGE_LAYOUT_GENERAL, CS, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, ALL,
            VK_ACCESS_2_MEMORY_READ_BIT);
    return C.img;
}

void vk_color_release(void) {
    VkCtx *c = vk_ctx();
    for (int i = 0; i < SLOTS; i++)
        if (C.src_view[i]) vkDestroyImageView(c->device, C.src_view[i], NULL), C.src_view[i] = VK_NULL_HANDLE;
    free_image(c);
    if (C.pipe) vkDestroyPipeline(c->device, C.pipe, NULL);
    if (C.sampler) vkDestroySampler(c->device, C.sampler, NULL);
    if (C.layout) vkDestroyPipelineLayout(c->device, C.layout, NULL);
    if (C.dsl) vkDestroyDescriptorSetLayout(c->device, C.dsl, NULL);
    C.pipe = VK_NULL_HANDLE, C.sampler = VK_NULL_HANDLE, C.layout = VK_NULL_HANDLE, C.dsl = VK_NULL_HANDLE;
    C.tried = C.ok = 0;
}
