// DLAA (vk_dlaa.c): NVIDIA DLSS at the scene's own size, behind REKARINA_DLAA (rekarina.ini dlaa = 1).
#pragma once
#include "vk.h"
#include "vk_ffx.h"
#include "scene_projection.h"

// The narrowest scene the DLSS pass and the motion passes recognise by its D32F depth: Ultra Performance at a 1080p
// output renders 640 wide, smaller windows less.
#define DLAA_SCENE_MIN_W 320u

int vk_dlaa_wanted(void);   // the setting is on (the device may still lack DLSS)
int vk_dlaa_fsr3(void);
int vk_dlaa_fsr1(void);     // the upscaler behind dlaa is FSR 1, spatial (REKARINA_TAA = fsr1)
// Frame generation (vk_fg.cpp): the depth and motion vectors of the frame DLSS or FSR 3.1 last ran on, with its jitter
// and whether its history reset; 1 once per evaluation (0: none since the last call). The images stay valid until the
// next frame's scene draws over them, after this present.
int vk_dlaa_fg_inputs(VkFfxImage *depth, VkFfxImage *mv, float *jx, float *jy, int *reset);
// ... their views, and this frame's camera for DLSS Frame Generation (vk_dlssg.c): matrices for row vectors (v * M, the
// rows stored in order), as Streamline takes them; 0 without a camera that frame.
typedef struct {
    float view_to_clip[16], clip_to_view[16], clip_to_prev_clip[16], prev_clip_to_clip[16];
    float pos[3], up[3], right[3], fwd[3];
    float fov_y, aspect;
} VkDlaaCamera;
int vk_dlaa_fg_views(VkImageView *depth, VkImageView *mv);
// The picture without the HUD at the size of the game's picture, in *fmt: RGBA8 UNORM bytes like it (sRGB-encoded), or
// RGBA16F linear with HDR on; made at each evaluation while vk_dlaa_hudless_wanted (frame generation sets it); 1 once per
// evaluation.
extern int vk_dlaa_hudless_wanted;
// The game picture's size at the present, which a HUD-less copy must have (gfx_present.c hudless_record sets it).
extern uint32_t vk_dlaa_hl_want_w, vk_dlaa_hl_want_h;
int vk_dlaa_fg_hudless(uint64_t frame, VkImage *img, VkImageView *view, uint32_t *w, uint32_t *h, VkFormat *fmt);
void vk_dlaa_seal_scene(uint64_t frame, VkImage guest, VkImage source, uint32_t serial);
int vk_dlaa_fg_camera(VkDlaaCamera *c);     // ... and its temporal upscaler is AMD FSR 3.1 (REKARINA_TAA = fsr3) instead of DLSS
// vk_device.c: NGX's instance and device extensions join the lists (room for max names); vk_dlaa_init after the
// device exists brings NGX up and checks that DLSS is available.
void vk_dlaa_instance_exts(const char **ext, uint32_t *n, uint32_t max);
void vk_dlaa_device_exts(const VkExtensionProperties *have, uint32_t nhave, const char **ext, uint32_t *n, uint32_t max);
void vk_dlaa_init(void);
// 1 when dlaa is on and NGX came up with DLSS (after vk_dlaa_init): a DLSS mode's smaller scene is scaled up by DLSS.
int vk_dlaa_available(void);
int vk_dlaa_active(void);
typedef struct VkExec VkExec;
typedef struct VkExecTarget VkExecTarget;
void vk_dlaa_scene_projection(const p_scene_projection *p);
int vk_dlaa_prebloom_enabled(void);
int vk_dlaa_prebloom_active(void);
void vk_dlaa_scene_bloom(const VkExec *execution, int reconstructed);
void vk_dlaa_prebloom(VkExec *execution, uint64_t handle, unsigned role);
int vk_dlaa_dof_begin(VkExec *ex, unsigned level);
int vk_dlaa_dof_composite(VkExec *ex, const VkExecTarget *guest_color);
void vk_dlaa_dof_finish(VkExec *ex, const VkExecTarget *guest_targets, unsigned level, int drew);
VkImageView vk_dlaa_prebloom_view(const VkExec *execution, uint64_t handle, VkExtent2D *resized);   // texture lock held
int vk_dlaa_is_dof_pyramid_view(VkImageView view);
int vk_dlaa_bloom_targets(VkExec *execution, unsigned role, unsigned level, const VkExecTarget *guest_targets);
void vk_dlaa_bloom_finish(VkExec *execution, const VkExecTarget *guest_targets, int drew);
int vk_dlaa_prebloom_tonemap(VkExec *execution, VkExecTarget *target);
void vk_dlaa_prebloom_finish_tonemap(VkExec *execution, const VkExecTarget *guest_tonemap_target);
void vk_dlaa_direct_draw(const VkExecTarget *target, uint32_t source, int encode);
void vk_dlaa_dispatch_recorded(VkExec *execution);
int vk_interface_coverage_enabled(void);
int vk_interface_coverage_serial_required(const VkExec *execution);
void vk_interface_coverage_release(void);
int vk_interface_coverage_candidate(const struct VkExec *execution);
VkImageView vk_interface_coverage_begin(struct VkExec *execution);
void vk_interface_coverage_reject(const char *reason);
void vk_interface_coverage_write(VkImage image, uint64_t address);
void vk_interface_coverage_check_draw(struct VkExec *execution);
int vk_interface_coverage_source(VkImage image);
void vk_interface_coverage_copy(VkImage source, VkImage destination, uint64_t address, int full_copy);
VkImageView vk_interface_coverage_overlay(VkCommandBuffer cb, uint64_t frame, VkExtent2D extent, VkFormat format);
int vk_interface_coverage_present(VkCommandBuffer command_buffer, uint64_t frame, VkImage source, VkExtent2D source_extent,
                                  VkExtent2D presentation_extent, const int rectangle[4], const int destination[4],
                                  VkImageView overlay, const int preview[4], VkImage *image, VkImageView *view);
// The menu: 1 when NVIDIA DLSS can run on this device (NGX's answer at start, else an RTX card with the model file);
// where it cannot, taa = dlss or unset runs AMD FSR.
int vk_dlaa_dlss_offered(void);
// DLSS 5 (vk_dlss5.inc): offered where NVIDIA's model file is beside the executable, NGX runs it and DLSS is the
// upscaler; the menu's line for it (why it is not offered or stopped, or what it does), NULL for none; the exit.
int vk_dlss5_offered(void);
const char *vk_dlss5_note(void);
void vk_dlss5_close(void);
void vk_dlaa_warm(void);          // boot: the first DLSS feature, before the guest starts
int vk_dlaa_sharpens(void);        // DLSS's picture is sharpened at the present on every frame (vk_fsr.c)
// The upscalers' own sharpness, 0..100 (REKARINA_UPSCALER_SHARPNESS), sharpening their 3D before the HUD; -1 (auto):
// each takes the Sharpness row where it did before (vk_dlaa.c).
int vk_dlaa_up_sharpness(void);
// vk_exec.c vk_exec_pass_begin, once the pass's targets are resolved and before its barrier: arms the frame on the
// scene's light target or, at the first quarter-width pass after it, runs DLAA on that target. Each present ends the
// frame (vk_dlaa_frame).
void vk_dlaa_pass(VkExec *ex);
void vk_dlaa_frame(void);
// vk_exec_draw.c, each draw before its fixed state is recorded: notes the scene camera block (vk_dlaa_draw), and moves
// the viewport of the scene's draws by the frame's jitter (vk_dlaa_viewport, when the viewport is recorded).
void vk_dlaa_draw(VkExec *ex);
// OoT's view-projection from rows 0-10 of its scene context block (row-major, double), and a 4x4 inverse (0: singular);
// for the shadow mask's temporal filter (vk_maskfilter.c)
void vk_dlaa_ocam_vp(const float *rows, double out[16]);
int vk_dlaa_inv4(const double m[16], double out[16]);
void vk_dlaa_pjitter(VkExec *ex, int stage);   // the scene camera block's projection jitter (REKARINA_DLAA_PJITTER)
// vk_exec.c, at the start of a submission's recording: the projection jitter in the game's own scene context blocks
// (REKARINA_DLAA_PJITTER=2), before the uniform and mirror copies are taken
void vk_dlaa_scene_jitter(VkExec *ex, const uint64_t *handles, int n);
int vk_dlaa_scene_jitter_live(void);   // 1 while vk_dlaa_scene_jitter may change the game's camera blocks
int vk_dlaa_pathlog(void);   // DEBUG-PATHLOG
// vk_exec_draw.c, a compute dispatch about to be recorded: 1 when it is the game's scaling dispatch and DLSS took its place
int vk_dlaa_dispatch(VkExec *ex, const GfxShader *cs, uint64_t caller);
void vk_dlaa_ubodump(VkExec *ex, const GfxShader *vs, const GfxShader *ms, const GfxShader *fs, int mesh);   // DEBUG-UBODUMP
void vk_dlaa_viewport(VkExec *ex, VkViewport *v);
// vk_mvsurvey.c (REKARINA_MV_SURVEY): notes the uniform blocks of each scene draw, beside vk_dlaa_draw; each present
// compares them with the previous frames' and logs a summary now and then.
void vk_mvsurvey_draw(VkExec *ex);
void vk_mvsurvey_frame(void);
void vk_mvprev_draw(VkExec *ex);   // vk_mvprev.c: notes the scene draw's object and bone blocks
// Per-object motion (vk_exec_draw.c): the moving scene draws are listed again during the replay with
// their vertex shader's last-frame variant; vk_dlaa.c mv_pass records them over the camera motion into ex->cb (and
// leaves every binding of the replay to be set again; draws whose camera block is not cam are left out).
// vk_dlaa_prev_camera: last frame's camera block and this frame's jitter, 0 when there is no history.
int vk_mvobj_execute(VkExec *ex, uint64_t cam, VkImageView mv, VkImageView depth, VkFormat depth_fmt, uint32_t w,
                     uint32_t h);
int vk_dlaa_prev_camera(VkDescriptorBufferInfo *out, float jitter[2]);
// REKARINA_SKIN_MOTION (docs/skin-motion.md; adapted from arnaudcouturier/rekarina 269486e/c3e6f9c, GPL-3.0, after
// ShortFuse's NX2navi, MIT): skinned OoT draws get their own motion over the camera's. Off by default; then none of
// these is reached from a frame's path. vk_fg_pose_prepare (vk_exec_draw.c) resolves the frame's skinned draws against
// last frame's; vk_mvobj_execute_tok records the paired ones (only those, for that projection token) through
// vk_mvobj_execute; vk_dlaa_pose_depth: last frame's view distances and its jitter and clip.w terms (model_motion.frag).
#include "motion_vectors.h"
#include "scene_projection.h"
int vk_dlaa_fg_only(void);
int vk_dlaa_pose_depth(uint64_t frame, uint32_t w, uint32_t h, VkDescriptorImageInfo *out, float history[4]);
const SceneProjection *vk_dlaa_previous_projection(uint64_t frame);
int vk_fg_pose_prepare(VkExec *ex, uint64_t cam, VkImage depth, uint32_t w, uint32_t h, uint64_t token);
int vk_mvobj_execute_tok(VkExec *ex, uint64_t cam, VkImageView mv, VkImageView depth, VkFormat depth_fmt, uint32_t w,
                         uint32_t h, uint64_t token);
// vk_mvcheck.c (REKARINA_MV_CHECK, test): mv_pass hands it the motion image after the camera pass and, after the object
// pass, the motion image again and the scene light target it ran on; it measures how well the vectors fit the picture.
void vk_mvcheck_camera(VkCommandBuffer cb, VkImage mv, uint32_t w, uint32_t h, float jx, float jy);
void vk_mvcheck_final(VkCommandBuffer cb, uint64_t fence, VkImage mv, VkImage cimg, VkFormat cfmt, uint32_t level,
                      uint32_t layer, uint32_t w, uint32_t h, float jx, float jy);
const char *vk_mvobj_frame_masks(void);   // vk_exec_draw.c: the last motion list, per position and changed banks
void vk_mvcheck_output(VkCommandBuffer cb, VkImage out, uint32_t ow, uint32_t oh);   // after DLSS on a check frame
// vk_exec_draw.c, once a draw's fragment shader is known: 1 skips the draw (the game's FXAA while REKARINA_FXAA is 0, its
// scaling draw when DLSS wrote the scaled picture).
int vk_dlaa_skip_draw(VkExec *ex, const GfxShader *fs);

// DLSS Frame Generation through NGX itself (vk_dlaa.c vk_ngxfg_*, vk_ngxsc.c's swapchain): REKARINA_FRAMEGEN =
// dlss where NVIDIA Streamline does not run, which is the Linux build (Streamline is Windows only), and on Windows with
// REKARINA_DLSSG_NGX=1 (a test of this path on a Windows RTX card). NVIDIA's frame generation library goes beside the
// game: libnvidia-ngx-dlssg.so.<version> on Linux, nvngx_dlssg.dll on Windows.
typedef struct { VkImage img; VkImageView view; VkFormat fmt; uint32_t w, h; } VkNgxImage;
int vk_ngxfg_wanted(void);   // this run generates frames through NGX if it can: asked at start, DLSS upscaling on
int vk_ngxfg_max(void);      // generated frames per rendered one NGX allows here (1 = 2x, 3 = 4x), 0 when it cannot run
void vk_ngxfg_reset(void);   // the next generation starts without history (a resize, the menu, a pause screen)
// vk_ngxsc.c, at the end of the present's command buffer once the frame's picture, HUD included, is in `frame`
// (GENERAL): count generated pictures between the last call's frame and this one into out[0..count-1], in the order they
// are shown. Returns the number made (0: none).
int vk_ngxfg_evaluate(VkCommandBuffer cb, const VkNgxImage *frame, const VkNgxImage *hudless,
                      const VkNgxImage *ui_alpha, const VkNgxImage *out, int count);
void vk_ngxfg_release(void);   // vk_ngxsc.c vk_ngxsc_release, the device idle: the feature and its parameters go
