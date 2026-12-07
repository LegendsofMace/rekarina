// DLSS Frame Generation through NVIDIA Streamline (vk_dlssg.c, totk_dlssg.dll).
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

int vk_dlssg_wanted(void);   // REKARINA_FRAMEGEN = dlss with DLSS or FSR 3.1 upscaling on (read once)
int vk_dlssg_early(void);    // before the instance exists: loads the DLL and Streamline; 1 when its proxies are there
// vk_device.c: the instance and device through Streamline's proxies when vk_dlssg_early succeeded, else the loader's
VkResult vk_dlssg_create_instance(const VkInstanceCreateInfo *ci, VkInstance *out);
VkResult vk_dlssg_enumerate(VkInstance inst, uint32_t *n, VkPhysicalDevice *pd);   // through the interposer too
PFN_vkVoidFunction vk_dlssg_instance_proc(VkInstance inst, const char *name);   // the interposer's, or NULL
VkResult vk_dlssg_create_device(VkInstance inst, VkPhysicalDevice pd, const VkDeviceCreateInfo *ci, VkDevice *out);
void vk_dlssg_device_ready(VkDevice dev);   // after the device: checks DLSS-G and takes the swapchain hooks
int vk_dlssg_active(void);
int vk_dlssg_interface_coverage_available(void);
// DLSS Frame Generation through NGX itself instead of Streamline (vk_dlaa.c vk_ngxfg_*, vk_ngxsc.c): always on
// Linux, where Streamline does not run; REKARINA_DLSSG_NGX=1 on Windows (test)
int vk_dlssg_ngx_path(void);
// vk_ngxsc.c vk_ngxsc_frame each frame through the NGX path: on = generation wanted for it (not in a menu); returns the
// multiplier the player asked for within what the card allows (2 to 4). on < 0: the path stopped (nothing generated).
int vk_dlssg_ngx_frame(int on);
int vk_dlssg_running(void);   // DLSS Frame Generation runs, through Streamline or through NGX
int vk_dlssg_loaded(void);   // Streamline loaded: this run's Vulkan goes through its interposer
int vk_dlssg_generating(void);   // the last frame went out with DLSS generating (not paused: menu, pause screens)
int vk_dlssg_divisor(void);      // game frames per screen frame while it generates: the multiplier (2 for auto)
int vk_dlssg_mult_caps(void);   // the menu's multiplier row: the most the card shows per drawn frame (0: off)
// Why DLSS Frame Generation is not running although REKARINA_FRAMEGEN was dlss at start (for the menu's row), else NULL
const char *vk_dlssg_off_why(void);
// 1 when DLSS Frame Generation can run here (an RTX 40 or 50 card, its libraries beside the game), else 0 with *why
int vk_dlssg_offered(const char **why);
// gfx_present.c's swapchain calls while active
VkResult vk_dlssg_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc);
void vk_dlssg_destroy_swapchain(VkDevice d, VkSwapchainKHR sc);
VkResult vk_dlssg_get_images(VkDevice d, VkSwapchainKHR sc, uint32_t *n, VkImage *img);
VkResult vk_dlssg_acquire(VkDevice d, VkSwapchainKHR sc, uint64_t timeout, VkSemaphore sem, uint32_t *idx);
VkResult vk_dlssg_present(VkQueue q, const VkPresentInfoKHR *pi);
int vk_dlssg_frame(VkCommandBuffer cb, VkExtent2D ext, VkImage hudless, VkImageView hudless_view, VkFormat hudless_fmt,
                   VkImage interface_coverage, VkImageView interface_coverage_view);   // each present, before its command buffer is submitted
// Frames are numbered by the game's presents (frame n ends with the n-th). Reflex's frame timing while active:
void vk_dlssg_frame_start(void);    // the game starts a frame (nvn_api_obj.c nvnWindowAcquireTexture): Reflex's sleep
void vk_dlssg_game_present(void);   // the game presents it (vk_backend.c vk_be_present): counts it
// its submissions went out (vk_backend.c: vk_be_present, or replay_main with asynchronous replay): the render-submit-end
// marker; frame is gfx_counters.frames of its present, the same count
void vk_dlssg_submitted(uint64_t frame);
void vk_dlssg_present_frame(uint64_t frame);   // the present thread's next blit and present are of this frame
uint64_t vk_dlssg_shown(void);   // the frames the display got, generated ones included (present thread); 0 when off
void vk_dlssg_release(void);
