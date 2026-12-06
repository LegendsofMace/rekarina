// NVIDIA Reflex without Streamline (vk_reflex.c, VK_NV_low_latency2): the low-latency mode of REKARINA_REFLEX on an
// NVIDIA card when DLSS Frame Generation does not run (Streamline's Reflex then, vk_dlssg.c), on Windows and Linux; and
// AMD Anti-Lag 2 (VK_AMD_anti_lag, REKARINA_ANTILAG) on an AMD card the same way.
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

// vk_device.c, before the device: adds VK_NV_low_latency2 and VK_KHR_present_id, or VK_AMD_anti_lag, where the driver
// has them and the mode is wanted; 1 when it added NVIDIA's (the caller chains the present id feature), 2 AMD's (the
// anti-lag feature), else 0
int vk_reflex_device_exts(const VkExtensionProperties *ep, uint32_t ne, const char **ext, uint32_t *n_ext, uint32_t cap);
void vk_reflex_device(VkDevice dev, int feature);   // after the device, with that feature's bit: its functions
int vk_reflex_on(void);                                // the device has it: the swapchain asks for the latency mode
int vk_reflex_offered(void);    // the driver has VK_NV_low_latency2 (an NVIDIA card): the menu's Reflex row shows
int vk_antilag_offered(void);   // the driver has VK_AMD_anti_lag (an AMD card): the menu's Anti-Lag 2 row shows
// gfx_present.c: the swapchain the mode is set on (NULL before one is destroyed); with the queue lock held
void vk_reflex_swapchain(VkSwapchainKHR sc);
// gfx_present.c flip_locked, the plain present: the present id or index of frame (0: none), whether the present
// carries it as its VkPresentIdKHR (NVIDIA's), and the markers or stages around the present
uint64_t vk_reflex_present_id(uint64_t frame);
int vk_reflex_present_ids(void);
void vk_reflex_present_marker(uint64_t id, int end);
// Frames are numbered as vk_dlssg.h's: by the game's presents, frame n ending with the n-th.
void vk_reflex_frame_start(void);    // the game starts a frame (nvn_api_obj.c through the backend): the sleep
void vk_reflex_game_present(void);   // vk_backend.c vk_be_present
void vk_reflex_submitted(uint64_t frame);   // the frame's submissions went out: the render-submit-end marker
// vk_sync.c: the present id a queue submission belongs to (0: none); vk_reflex_tag sets this thread's own (0 clears)
uint64_t vk_reflex_submit_id(void);
void vk_reflex_tag(uint64_t frame);
