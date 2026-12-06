// AMD FSR 3.1's temporal upscaler as this runtime's own compute passes (vk_fsr3own.c): no AMD library, so it runs on
// Linux and the Deck as well as on Windows.
#pragma once
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

// 1 when the passes can run on this device; their pipelines are made at the first call (after the device exists: 0
// before it, not kept). The log says why not.
int vk_fsr3own_ready(void);
// Records FSR 3.1 into cb, as vk_ffx_upscale does with AMD's library: color (the scene light, HDR, w x h), depth (a
// depth-aspect view, not inverted, far plane at infinity), mv (RG16F, render pixels, current to previous, without the
// jitter), out (RGBA16F, ow x oh, a storage view); every image in GENERAL. jx, jy: the jitter the scene took, render
// pixels; phases: the length of the jitter sequence; fov_y in radians (0: unknown); sharpness 0..100 (0: no RCAS pass).
// 0 on failure (the caller falls back as it does when DLSS fails).
int vk_fsr3own_upscale(VkCommandBuffer cb, VkImageView color, VkImageView depth, VkImageView mv, VkImageView out,
                       uint32_t w, uint32_t h, uint32_t ow, uint32_t oh, float jx, float jy, uint32_t phases, int reset,
                       float dt_ms, float fov_y, int sharpness);
uint64_t vk_fsr3own_bytes(void);   // the video memory its own images hold now
void vk_fsr3own_release(void);     // before the device goes away

#ifdef __cplusplus
}
#endif
