// AMD FSR (vk_ffx.cpp): temporal upscaling through AMD's API library, loaded at run time: FSR 4.1 or 3.1 with the
// libraries of FSR SDK 2, FSR 3.1 with the single library of SDK 1.
#pragma once
#include <vulkan/vulkan.h>

typedef struct {
    VkImage image;   // level 0, layer 0, in VK_IMAGE_LAYOUT_GENERAL
    VkFormat format;
    uint32_t width, height;
    int storage;     // created with VK_IMAGE_USAGE_STORAGE_BIT (FSR writes it)
} VkFfxImage;

int vk_ffx_load(void);   // 1 when the library is there with its entry points (loaded once)
int vk_ffx_sdk2(void);   // 1 when it is the SDK 2 loader (versions to choose from, version descriptors)
const char *vk_ffx_versions(void);   // the upscaler versions this card offers, for the menu ("" when not known)
const char *vk_ffx_running(void);    // the version of the newest upscaling context ("" before the first)
int vk_ffx_fsr4_offered(int *why);   // FSR 4.1 can run here; 0 with *why 1 (card or driver), 2 (SDK 1's library)
int vk_ffx_fsr4_lite(void);          // 1 when FSR 4.1 runs on AMD's Lite model in place of AMD's choice (another maker's card)
// AMD's FSR 4 models (vk_ffx_models.c, Windows): the providers of FSR SDK 2.4.0's upscaler library answer through the
// game, so its Lite model can stand in on a card AMD names no model for.
int vk_ffx_models_hook(const char *dir);   // dir (with its separator) holds the library: checked, loaded, hooked; 1 done
int vk_ffx_models_check(void);             // after AMD's loader loaded its upscaler: 1 when it took the hooked module
int vk_ffx_models_has_lite(void);          // 1 when the Lite provider answers through the game
void vk_ffx_models_lite(int on);           // on: the Lite provider alone says yes (off: AMD's own answers)
// Records FSR into cb: color (the scene light, render size), depth (D32F), mv (R16G16F, render pixels, current to
// previous), out (the output size, RGBA16F, storage). jx, jy: the jitter the scene took, render pixels. fov_y in
// radians (0: unknown). 0 on failure (the caller falls back as it does when DLSS fails).
int vk_ffx_upscale(VkCommandBuffer cb, const VkFfxImage *color, const VkFfxImage *depth, const VkFfxImage *mv,
                   const VkFfxImage *out, float jx, float jy, int reset, float dt_ms, float fov_y);
void vk_ffx_release(void);   // before the device goes away
// The library's answer when the last vk_ffx_upscale failed at making its context (0 when it failed elsewhere or did
// not fail). FFX_API_RETURN_ERROR_RUNTIME_ERROR (3) or _MEMORY (5) is what an allocation the driver refused gives: a
// 3 GB card over its budget had every creation of a native-size context refused with 3 (2.0.6 to 2.0.9).
unsigned vk_ffx_create_refused(void);

#ifdef __cplusplus
// The API's calls themselves, for vk_fg.cpp (0 = FFX_API_RETURN_OK): the library loaded first (vk_ffx_load).
#include "third_party/ffx_api/ffx_api.h"
extern "C" {
ffxCreateContextDescHeader *vk_ffx_backend(void);   // the device's descriptors for the end of a creation chain
ffxReturnCode_t vk_ffx_create(ffxContext *ctx, ffxCreateContextDescHeader *desc);
ffxReturnCode_t vk_ffx_destroy(ffxContext *ctx);
ffxReturnCode_t vk_ffx_configure(ffxContext *ctx, const ffxConfigureDescHeader *desc);
ffxReturnCode_t vk_ffx_query(ffxContext *ctx, ffxQueryDescHeader *desc);
ffxReturnCode_t vk_ffx_dispatch(ffxContext *ctx, const ffxDispatchDescHeader *desc);
// Frame generation's library (vk_fg.cpp): on Windows the same one; on Linux libamd_fidelityfx_vk.so beside the game
// (FidelityFX SDK 1.1.4 built for Linux, SDK 1's API), apart from the Linux FSR 4 upscaler
int vk_ffx_fg_load(void);
int vk_ffx_fg_sdk2(void);
ffxCreateContextDescHeader *vk_ffx_fg_backend(void);
ffxReturnCode_t vk_ffx_fg_create(ffxContext *ctx, ffxCreateContextDescHeader *desc);
ffxReturnCode_t vk_ffx_fg_destroy(ffxContext *ctx);
ffxReturnCode_t vk_ffx_fg_configure(ffxContext *ctx, const ffxConfigureDescHeader *desc);
ffxReturnCode_t vk_ffx_fg_query(ffxContext *ctx, ffxQueryDescHeader *desc);
ffxReturnCode_t vk_ffx_fg_dispatch(ffxContext *ctx, const ffxDispatchDescHeader *desc);
// The versions the library lists on this device for a context of create_type, into list ("3.1.5, 4.0.0"); the id of
// the first whose name starts with want (a generation "3", or a full name), 0 for none or an empty want.
uint64_t vk_ffx_version_pick(uint64_t create_type, const char *want, char *list, size_t list_n);
}
#endif
