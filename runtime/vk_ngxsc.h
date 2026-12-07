// DLSS Frame Generation through NGX on a swapchain of our own (vk_ngxsc.c): REKARINA_FRAMEGEN = dlss where NVIDIA
// Streamline does not run, which is the Linux build; on Windows with REKARINA_DLSSG_NGX=1 (a test of this path).
// gfx_present.c calls these where AMD's frame generation swapchain has its calls (vk_fg.h).
#pragma once
#include <stdint.h>
#include <vulkan/vulkan.h>

int vk_ngxsc_wanted(void);   // the next swapchain should be this one: NGX's frame generation runs here and has not failed
int vk_ngxsc_on(void);       // the window's swapchain is this one
// create_swapchain_, the queue lock held and the device idle: the window's swapchain from ci (made again in place for a
// new size), and the frame images gfx_present.c draws into; *sc is the window's swapchain (gfx_present.c's g_sc).
VkResult vk_ngxsc_create(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc);
uint32_t vk_ngxsc_images(VkImage *img, uint32_t max);   // the frame images (gfx_present.c's g_sc_img)
// A frame image to draw the next frame into, free to write from now on (the submissions that read it were made before:
// the frame's first barrier orders it after them); VK_TIMEOUT when none came free in time.
VkResult vk_ngxsc_acquire(uint64_t timeout, uint32_t *idx);
// At the end of the frame's command buffer, the picture with its HUD in frame image idx (layout *last after *stage and
// *write): the generated pictures for it (gen: generation wanted for this frame), and the image left in GENERAL.
void vk_ngxsc_frame(VkCommandBuffer cb, uint32_t idx, VkImageLayout *last, VkPipelineStageFlags2 *stage,
                    VkAccessFlags2 *write, VkImage hudless, VkImageView hudless_view, VkFormat hudless_fmt,
                    VkImage ui_alpha, VkImageView ui_alpha_view, int gen);
// flip_locked, the queue lock held: frame image idx, finished once `wait` is signalled, goes to the presenter.
VkResult vk_ngxsc_present(VkSemaphore wait, uint32_t idx);
void vk_ngxsc_drain(void);        // returns once the presenter has submitted everything handed to it
uint64_t vk_ngxsc_presents(void);   // pictures presented, generated ones included
void vk_ngxsc_release(void);      // gfx_window_release_vk, the device idle: the swapchain and everything of this file
