// ---------------------------------------------------------------- DLSS 5 (NVIDIA's neural rendering, NGX feature 18)
// Included by vk_dlaa.c at its end: it uses NGX's library (N), the parameter setters (p_seti ...), res_image, image2d and
// full_barrier of that file.
//
// NVIDIA's DLSS 5 model adds detail to faces, skin and surfaces. It runs after DLSS on DLSS's picture, before the HUD
// (vk_dlaa.c evaluate calls dlss5_run between DLSS's evaluation and the blit of its picture into the game's target). The
// model is not part of the game: the player puts NVIDIA's nvngx_dlssnr.dll beside Rekarina.exe, where nvngx_dlss.dll is,
// and NGX loads it as it loads DLSS (an NVIDIA-signed file; NVIDIA's runtime refuses any other). Its FP8 model runs on
// RTX 50 cards. Without the file nothing here runs, costs anything or shows in the menu.
//
// The interface is not in NVIDIA's public NGX SDK: feature 18 (the SDK's Reserved18 slot) with the DLSSNR.* parameters,
// as HypeZ85's Hookshot pull request 1590 found them and the Longshot recompiler (gpu/vk/vk_dlss.cpp, dlss_nr_chain) and
// the OptiScaler DLSS-NR fork drive them. NGX is asked first: DLSSNR.Available in its capability parameters says whether
// the model loads on this card and driver (dlss5_probe).
//
// Each frame: one pass (dlss5_inputs.comp) makes the model's inputs at its size, the model resolution's share of the
// picture (REKARINA_DLSS5_SCALE, 65 % by default: the model costs a lot of GPU time, about 9 ms at 3440x1440 on an RTX
// 5090 at full size by Longshot's measure): the picture encoded into 0..1 (the light target is linear and goes past 1),
// the scene's depth and its motion vectors; then the model; then a pass (dlss5_comp.comp) lays its edit back over DLSS's
// full-size picture in place, with the detail and colour strengths and the highlight guard. After DLSS the picture has no
// jitter, so the model keeps its history; it starts over when DLSS's does (a cut, another size).
//
// Settings (live): REKARINA_DLSS5 0|1; REKARINA_DLSS5_SCALE 25..100 (%); REKARINA_DLSS5_DETAIL, _COLOR (hundredths: 164
// and 126), _GUARD (hundredths, 170: at most 1.7x brighter or darker), REKARINA_DLSS5_STYLE standard|natural|cinematic;
// the model's own strengths REKARINA_DLSS5_INTENSITY, _STRUCTURE, _TONE, _SKIN (hundredths; "model" leaves the model's
// own). The defaults are Longshot's tuned ones. Style and the strengths make the feature again (a moment, once the row
// stops moving); the rest change at once. REKARINA_DLSS5_DEBUG=1|2|3 (test): the copy the model sees, its raw answer,
// the change x20.
#include "dlss5_comp_spv.h"
#include "dlss5_inputs_spv.h"

#define NGX_FEATURE_DLSS5 18
#ifdef _WIN32
#define DLSS5_FILE "nvngx_dlssnr.dll"
#else
#define DLSS5_FILE "the native NGX's DLSS 5"
#endif

typedef struct {
    int on, scale, detail, color, guard, style, debug;
    int intensity, structure, tone, skin;   // -1: the model's own
} Dlss5Cfg;

static struct {
    int probed, offered, failed, fake;
    char why[160];          // why it is not offered, or why it stopped (vk_dlss5_note)
    char state[96];         // what it does now, for the menu's line
    NgxParam *p;
    NgxHandle *feat;
    uint32_t ow, oh, mw, mh;   // the picture's and the model's size the images were made for
    uint32_t fw, fh;           // the size the feature was made for
    int made_style, made_s[4];
    VkImage img[4];            // proxy, the model's answer, depth, motion
    VmaAllocation mem[4];
    VkImageView view[4];
    VkDescriptorSetLayout in_dsl, comp_dsl;
    VkPipelineLayout in_layout, comp_layout;
    VkPipeline in_pipe, comp_pipe;
    VkSampler samp;
    int pipes;                 // 1 made, -1 could not be made
    uint64_t frames;
    unsigned cfg_seen;
    Dlss5Cfg cfg;
    uint64_t settle_ns;        // a model setting changed at this time: the feature is made again once it holds 350 ms
    int scale;                 // the model resolution in use: the row's, once it held still that long (0: none yet)
} NR;

static int dlss5_strength(const char *key) {
    const char *v = cfg_value(key);
    if (!v || !strcmp(v, "model")) return -1;
    int n = atoi(v);
    return n < 0 ? 0 : n > 200 ? 200 : n;
}

static const Dlss5Cfg *dlss5_cfg(void) {
    unsigned ver = cfg_version();
    if (ver != NR.cfg_seen) {
        NR.cfg_seen = ver;
        Dlss5Cfg c;
        c.on = cfg_bool("REKARINA_DLSS5");
        c.scale = cfg_int("REKARINA_DLSS5_SCALE");
        c.scale = c.scale < 25 ? 25 : c.scale > 100 ? 100 : c.scale;
        c.detail = cfg_int("REKARINA_DLSS5_DETAIL");
        c.color = cfg_int("REKARINA_DLSS5_COLOR");
        c.guard = cfg_int("REKARINA_DLSS5_GUARD");
        const char *s = cfg_value("REKARINA_DLSS5_STYLE");
        c.style = !strcmp(s, "standard") ? 0 : !strcmp(s, "natural") ? 1 : 2;
        c.intensity = dlss5_strength("REKARINA_DLSS5_INTENSITY");
        c.structure = dlss5_strength("REKARINA_DLSS5_STRUCTURE");
        c.tone = dlss5_strength("REKARINA_DLSS5_TONE");
        c.skin = dlss5_strength("REKARINA_DLSS5_SKIN");
        c.debug = rt_knob("DLSS5_DEBUG", "0");
        if (c.style != NR.cfg.style || c.intensity != NR.cfg.intensity || c.structure != NR.cfg.structure ||
            c.tone != NR.cfg.tone || c.skin != NR.cfg.skin || c.scale != NR.cfg.scale)
            NR.settle_ns = plat_now_ns();
        NR.cfg = c;
    }
    return &NR.cfg;
}

// After NGX came up for DLSS (dlss_init): whether the model is there and runs here. Its file beside the executable first
// (NGX would answer "not available" without it too, but the menu then says nothing: no row for a file nobody added),
// then NGX's own answer.
static void dlss5_probe(NgxParam *caps) {
    NR.probed = 1;
    // DEBUG-DLSS5FAKE: REKARINA_DLSS5_FAKE=1 offers DLSS 5 without NVIDIA's file and runs its passes with the copy the
    // model would see standing in for its answer: the picture must come out unchanged (the plumbing checked on any RTX)
    if (rt_knob("DLSS5_FAKE", "0")) {
        NR.offered = NR.fake = 1;
        rt_log("dlss5: DEBUG offered without the model (REKARINA_DLSS5_FAKE): its passes run, the model is not asked");
        return;
    }
#ifdef _WIN32
    wchar_t path[MAX_PATH + 32];
    DWORD len = GetModuleFileNameW(NULL, path, MAX_PATH);
    while (len && path[len - 1] != L'\\') len--;
    wcscpy(path + len, L"" DLSS5_FILE);
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return;   // no file: no row, no line
#else
    if (!rt_knob("DLSS5_LINUX", "0")) return;   // the native NGX must offer it; untested there
#endif
    int avail = 0, init = 0, driver = 0, asked = caps && p_geti(caps, "DLSSNR.Available", &avail);
    if (caps) p_geti(caps, "DLSSNR.FeatureInitResult", &init), p_geti(caps, "DLSSNR.NeedsUpdatedDriver", &driver);
    NR.offered = asked && avail;
    if (!NR.offered)
        snprintf(NR.why, sizeof NR.why, "%s", driver ? "NVIDIA's DLSS 5 needs a newer graphics driver"
                 : !asked ? "NVIDIA's runtime does not know DLSS 5"
                 : "NVIDIA's DLSS 5 file does not run on this card (RTX 50 series only)");
    rt_log("dlss5: " DLSS5_FILE " found; NGX: available %d, init result %08x, driver update %d: %s", avail,
           (unsigned)init, driver, NR.offered ? "offered in the menu" : NR.why);
}

int vk_dlss5_offered(void) { return NR.offered && !NR.failed && vk_dlaa_available(); }
const char *vk_dlss5_note(void) {
    if (NR.failed || (!NR.offered && NR.why[0])) return NR.why;
    return NR.state[0] ? NR.state : NULL;
}

static void dlss5_free_images(void) {
    const VkCtx *c = vk_ctx();
    for (int i = 0; i < 4; i++) {
        if (NR.view[i]) vkDestroyImageView(c->device, NR.view[i], NULL);
        if (NR.img[i]) vmaDestroyImage(c->vma, NR.img[i], NR.mem[i]);
        NR.view[i] = VK_NULL_HANDLE, NR.img[i] = VK_NULL_HANDLE, NR.mem[i] = NULL;
    }
    NR.ow = NR.oh = NR.mw = NR.mh = 0;
}

// The feature and its images let go, once the GPU is done with the frames that used them (a stall of one frame: only
// when DLSS 5 is turned off, its size changes or a model setting changes, all a player's own step).
static void dlss5_drop(const char *why) {
    if (!NR.feat && !NR.img[0] && !NR.p) return;
    const VkCtx *c = vk_ctx();
    vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();
    if (NR.feat && N.release) N.release(NR.feat);
    if (NR.p && N.destroy_params) N.destroy_params(NR.p);
    NR.feat = NULL, NR.p = NULL, NR.fw = NR.fh = 0;
    dlss5_free_images();
    NR.state[0] = 0;
    rt_log("dlss5: let go (%s) after %llu frames", why, (unsigned long long)NR.frames);
}

static void dlss5_fail(const char *what, NgxResult r) {
    NR.failed = 1;
    snprintf(NR.why, sizeof NR.why, "DLSS 5 stopped: %s failed (%08x)", what, (unsigned)r);
    rt_log("dlss5: %s failed (%08x): DLSS 5 off for this run, DLSS's picture as it was", what, (unsigned)r);
    dlss5_drop("a failure");
}

static int dlss5_pipe(const uint32_t *code, size_t bytes, const VkDescriptorSetLayoutBinding *b, uint32_t n,
                      uint32_t push, VkDescriptorSetLayout *dsl, VkPipelineLayout *layout, VkPipeline *pipe) {
    const VkCtx *c = vk_ctx();
    VkDescriptorSetLayoutCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
                                           .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
                                           .bindingCount = n, .pBindings = b};
    VkPushConstantRange pr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code};
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(c->device, &dci, NULL, dsl) != VK_SUCCESS) return 0;
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
                                     .pSetLayouts = dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
    if (vkCreatePipelineLayout(c->device, &li, NULL, layout) != VK_SUCCESS ||
        vkCreateShaderModule(c->device, &mi, NULL, &m) != VK_SUCCESS)
        return 0;
    VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main"},
                                      .layout = *layout};
    VkResult r = vk_create_compute(c->device, VK_NULL_HANDLE, &ci, pipe);
    vkDestroyShaderModule(c->device, m, NULL);
    return r == VK_SUCCESS;
}

static int dlss5_pipes(void) {
    if (NR.pipes) return NR.pipes > 0;
    NR.pipes = -1;
    const VkCtx *c = vk_ctx();
#define CIS VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
#define SIM VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
#define CS VK_SHADER_STAGE_COMPUTE_BIT
    const VkDescriptorSetLayoutBinding bi[6] = {{0, CIS, 1, CS, NULL}, {1, CIS, 1, CS, NULL}, {2, CIS, 1, CS, NULL},
                                                {3, SIM, 1, CS, NULL}, {4, SIM, 1, CS, NULL}, {5, SIM, 1, CS, NULL}};
    const VkDescriptorSetLayoutBinding bc[3] = {{0, CIS, 1, CS, NULL}, {1, CIS, 1, CS, NULL}, {2, SIM, 1, CS, NULL}};
#undef CIS
#undef SIM
#undef CS
    VkSamplerCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST,
                              .minFilter = VK_FILTER_NEAREST, .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                              .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                              .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    if (vkCreateSampler(c->device, &si, NULL, &NR.samp) != VK_SUCCESS ||
        !dlss5_pipe(dlss5_inputs_spv, sizeof dlss5_inputs_spv, bi, 6, 6 * sizeof(int32_t), &NR.in_dsl, &NR.in_layout,
                    &NR.in_pipe) ||
        !dlss5_pipe(dlss5_comp_spv, sizeof dlss5_comp_spv, bc, 3, 8 * sizeof(int32_t), &NR.comp_dsl, &NR.comp_layout,
                    &NR.comp_pipe)) {
        rt_log("dlss5: its passes could not be set up: DLSS 5 off");
        return 0;
    }
    NR.pipes = 1;
    return 1;
}

static int dlss5_images(VkCommandBuffer cb, uint32_t ow, uint32_t oh, uint32_t mw, uint32_t mh) {
    if (NR.img[0] && NR.ow == ow && NR.oh == oh && NR.mw == mw && NR.mh == mh) return 1;
    if (NR.img[0]) dlss5_drop("another size");
    VkImageUsageFlags u = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    static const VkFormat f[4] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_SFLOAT,
                                  VK_FORMAT_R16G16_SFLOAT};
    for (int i = 0; i < 4; i++)
        if (!image2d(mw, mh, f[i], u, &NR.img[i], &NR.mem[i], &NR.view[i])) {
            dlss5_free_images();
            return 0;
        }
    for (int i = 0; i < 4; i++) to_general(cb, NR.img[i]);
    NR.ow = ow, NR.oh = oh, NR.mw = mw, NR.mh = mh;
    return 1;
}

static void dlss5_strengths(NgxParam *p, const Dlss5Cfg *c) {
    if (c->intensity >= 0) p_setf(p, "DLSSNR.Intensity", c->intensity / 100.0f);
    if (c->structure >= 0) p_setf(p, "DLSSNR.LocalStructureStrength", c->structure / 100.0f);
    if (c->tone >= 0) p_setf(p, "DLSSNR.LocalToneStrength", c->tone / 100.0f);
    if (c->skin >= 0) p_setf(p, "DLSSNR.SkinStructureStrength", c->skin / 100.0f);
}

static int dlss5_make(VkCommandBuffer cb, const Dlss5Cfg *c) {
    NgxParam *p = NULL;
    NgxResult r = N.caps(&p);   // a new block, NGX's capabilities filled in, as Longshot gives the model
    if (!NGX_OK(r) || !p) return dlss5_fail("its parameters", r), 0;
    p_setu(p, "DLSSNR.Enabled", 1);
    p_setu(p, "DLSSNR.Width", NR.mw);
    p_setu(p, "DLSSNR.Height", NR.mh);
    p_setu(p, "CreationNodeMask", 1);
    p_setu(p, "VisibilityNodeMask", 1);
    p_setu(p, "DLSSNR.Hint.Render.Preset", 0);
    p_setu(p, "DLSSNR.Style", (unsigned)c->style);
    p_setu(p, "DLSSNR.UseAutoMask", 1);    // the model finds skin by itself
    p_setu(p, "DLSSNR.UICorrection", 1);
    dlss5_strengths(p, c);
    uint64_t t0 = plat_now_ns();
    // in a command buffer of its own, as DLSS's creation (feature_make): a refused creation's commands never reach the
    // GPU; a made one's are queued ahead of the frame's part being recorded
    VkCommandBuffer own = create_cb();
    if (!own) full_barrier(cb), rec_drain();   // the frame's: NGX records into it itself, after every call queued so far
    memset(&ngx_mem, 0, sizeof ngx_mem);
    ngx_phase = 1;
    NgxHandle *f = NULL;
    r = N.create(own ? own : cb, NGX_FEATURE_DLSS5, p, &f);
    ngx_phase = 0;
    int bad = !NGX_OK(r) || !f || ngx_mem.refused || ngx_mem.zero;
    if (!bad && own && !create_submit(own)) bad = 1, own = VK_NULL_HANDLE, r = (NgxResult)0xBAD00001u;
    if (bad) {
        if (own) create_drop(own);
        if (f) N.release(f);
        N.destroy_params(p);
        return dlss5_fail(ngx_mem.refused || ngx_mem.zero ? "its creation (the driver refused memory)" : "its creation", r), 0;
    }
    if (!own) vk_exec_draw_new_cb();
    full_barrier(cb);   // the frame's model work after the creation's commands
    NR.feat = f, NR.p = p, NR.fw = NR.mw, NR.fh = NR.mh;
    NR.made_style = c->style;
    NR.made_s[0] = c->intensity, NR.made_s[1] = c->structure, NR.made_s[2] = c->tone, NR.made_s[3] = c->skin;
    static const char *const styles[] = {"standard", "natural", "cinematic"};
    rt_log("dlss5: the model made at %ux%u for a %ux%u picture (style %s; strengths %d %d %d %d, -1 the model's own; "
           "%.1f ms CPU, %.1f MiB)", NR.mw, NR.mh, NR.ow, NR.oh, styles[c->style], c->intensity, c->structure, c->tone,
           c->skin, (plat_now_ns() - t0) / 1e6, ngx_mem.bytes / 1048576.0);
    return 1;
}

// Called by vk_dlaa.c evaluate after DLSS wrote its picture (out: RGBA16F, ow x oh, linear light) from a scene of w x h
// with the depth view zv and motion vectors mv (render pixels). Rewrites out in place; 0 when it did nothing.
static int dlss5_run(VkCommandBuffer cb, VkImage out, VkImageView out_view, uint32_t ow, uint32_t oh, VkImageView zv,
                     VkImageView mv_view, uint32_t w, uint32_t h, int reset) {
    if (!NR.offered || NR.failed) return 0;
    const Dlss5Cfg *c = dlss5_cfg();
    if (!c->on) {
        if (NR.feat || NR.img[0]) dlss5_drop("turned off");
        return 0;
    }
    if (!dlss5_pipes()) return NR.failed = 1, snprintf(NR.why, sizeof NR.why, "DLSS 5 stopped: its passes"), 0;
    // the model resolution: the row's arrows stepping 100 to 65 make the model once, at the size they stop at
    if (!NR.scale || (c->scale != NR.scale && plat_now_ns() - NR.settle_ns > 350000000ull)) NR.scale = c->scale;
    uint32_t sc = (uint32_t)NR.scale;
    uint32_t mw = sc >= 100 ? ow : ((ow * sc / 100u + 7u) & ~7u), mh = sc >= 100 ? oh : ((oh * sc / 100u + 7u) & ~7u);
    mw = mw < 64 ? 64 : mw > ow ? ow : mw, mh = mh < 64 ? 64 : mh > oh ? oh : mh;
    if (!dlss5_images(cb, ow, oh, mw, mh)) return dlss5_fail("its images", 0), 0;
    // a model setting moved: made again once it held still for 350 ms (a slider's steps make it once)
    int remade = NR.feat && (NR.made_style != c->style || NR.made_s[0] != c->intensity || NR.made_s[1] != c->structure ||
                             NR.made_s[2] != c->tone || NR.made_s[3] != c->skin) &&
                 plat_now_ns() - NR.settle_ns > 350000000ull;
    if (remade) dlss5_drop("a model setting changed");
    if (!NR.img[0] && !dlss5_images(cb, ow, oh, mw, mh)) return dlss5_fail("its images", 0), 0;
    int fresh = 0;
    if (!NR.feat && !NR.fake) {
        if (!dlss5_make(cb, c)) return 0;
        fresh = 1;
    }
    // the inputs at the model's size
    VkDescriptorImageInfo ii[6] = {{NR.samp, out_view, VK_IMAGE_LAYOUT_GENERAL}, {NR.samp, zv, VK_IMAGE_LAYOUT_GENERAL},
                                   {NR.samp, mv_view, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, NR.view[0], VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, NR.view[2], VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, NR.view[3], VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wi[6];
    for (int i = 0; i < 6; i++)
        wi[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = (uint32_t)i,
                                       .descriptorCount = 1,
                                       .descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = &ii[i]};
    int32_t ip[6] = {(int32_t)mw, (int32_t)mh, (int32_t)ow, (int32_t)oh, (int32_t)w, (int32_t)h};
    full_barrier(cb);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, NR.in_pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, NR.in_layout, 0, 6, wi);
    vkCmdPushConstants(cb, NR.in_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof ip, ip);
    vkCmdDispatch(cb, (mw + 7) / 8, (mh + 7) / 8, 1);
    full_barrier(cb);
    // the model
    int raw = c->debug == 1 || NR.fake;   // the copy alone: the model is not asked
    NgxParam *p = NR.p;
    if (!p) goto composite;   // DLSS5_FAKE: no model
    NgxResourceVK rc = res_image(NR.view[0], NR.img[0], VK_FORMAT_R16G16B16A16_SFLOAT, mw, mh, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK rz = res_image(NR.view[2], NR.img[2], VK_FORMAT_R32_SFLOAT, mw, mh, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK rm = res_image(NR.view[3], NR.img[3], VK_FORMAT_R16G16_SFLOAT, mw, mh, VK_IMAGE_ASPECT_COLOR_BIT, 0);
    NgxResourceVK ro = res_image(NR.view[1], NR.img[1], VK_FORMAT_R16G16B16A16_SFLOAT, mw, mh, VK_IMAGE_ASPECT_COLOR_BIT, 1);
    p_setp(p, "DLSSNR.Color", &rc);
    p_setp(p, "DLSSNR.Depth", &rz);
    p_setp(p, "DLSSNR.MVec", &rm);
    p_setp(p, "DLSSNR.Output", &ro);
    p_setu(p, "DLSSNR.DepthInverted", 0);
    p_setu(p, "DLSSNR.Reset", reset || fresh ? 1 : 0);
    static const char *const sub[4] = {"Color", "Output", "Depth", "MVec"};
    for (int i = 0; i < 4; i++) {
        char k[64];
        snprintf(k, sizeof k, "DLSSNR.%sSubrectBaseX", sub[i]), p_setu(p, k, 0);
        snprintf(k, sizeof k, "DLSSNR.%sSubrectBaseY", sub[i]), p_setu(p, k, 0);
        snprintf(k, sizeof k, "DLSSNR.%sSubrectWidth", sub[i]), p_setu(p, k, mw);
        snprintf(k, sizeof k, "DLSSNR.%sSubrectHeight", sub[i]), p_setu(p, k, mh);
    }
    p_setf(p, "DLSSNR.MVecScaleX", 1.0f);
    p_setf(p, "DLSSNR.MVecScaleY", 1.0f);
    if (!raw) {
        rec_drain();
        memset(&ngx_mem, 0, sizeof ngx_mem);
        ngx_phase = 2;
        NgxResult r = N.evaluate(cb, NR.feat, p, NULL);
        ngx_phase = 0;
        if (!NGX_OK(r)) return dlss5_fail("its evaluation", r), 0;
        vk_exec_draw_new_cb();   // NGX bound pipelines and descriptor sets of its own
        full_barrier(cb);
    }
    // its edit laid over DLSS's picture
composite:;
    VkDescriptorImageInfo ci[3] = {{NR.samp, NR.view[0], VK_IMAGE_LAYOUT_GENERAL},
                                   {NR.samp, NR.view[raw ? 0 : 1], VK_IMAGE_LAYOUT_GENERAL},
                                   {VK_NULL_HANDLE, out_view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet wc[3];
    for (int i = 0; i < 3; i++)
        wc[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = (uint32_t)i,
                                       .descriptorCount = 1,
                                       .descriptorType = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                                                               : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                       .pImageInfo = &ci[i]};
    struct { int32_t size[2], model[2]; float detail, color, guard; int32_t debug; } cp = {
        {(int32_t)ow, (int32_t)oh}, {(int32_t)mw, (int32_t)mh}, c->detail / 100.0f, c->color / 100.0f,
        c->guard / 100.0f, c->debug};
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, NR.comp_pipe);
    rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_COMPUTE, NR.comp_layout, 0, 3, wc);
    vkCmdPushConstants(cb, NR.comp_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof cp, &cp);
    vkCmdDispatch(cb, (ow + 7) / 8, (oh + 7) / 8, 1);
    full_barrier(cb);
    (void)out;
    if (++NR.frames == 1 || NR.frames % 3600 == 0)
        rt_log("dlss5: %llu frames, the model at %ux%u for the %ux%u picture", (unsigned long long)NR.frames, mw, mh, ow, oh);
    snprintf(NR.state, sizeof NR.state, "Running: the model at %ux%u", mw, mh);
    return 1;
}

// The exit (vk_backend.c vk_backend_shutdown, after the last present): the model let go while the device still exists.
// Longshot found NVIDIA's model left made at the exit faulting the GPU about one exit in ten.
void vk_dlss5_close(void) {
    if (NR.feat || NR.img[0]) dlss5_drop("the exit");
}
