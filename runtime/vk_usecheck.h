// DEBUG-USECHECK (vk_usecheck.c, REKARINA_USE_CHECK=1): every recorded command that names an image is noted with its
// command buffer, and every submission with its queue, so that when an image is destroyed the check can tell whether
// a command that named it is still to run on the GPU: recorded into a command buffer not submitted since, or submitted
// and not yet complete. Either is the GPU reaching memory the image gave back, the device fault class of the 4 GB
// cards (a write into memory an image released 291 ms earlier, 2026-11-24). The check needs no fault: it names the
// image, the command, the code that recorded it, the code that destroyed the image and the deferral's stamp.
// Off, each hook is one load of vk_uc_on_ and a branch.
#pragma once

extern int vk_uc_on_;          // set once, before the device's first command (vk_uc_init)
void vk_uc_init(VkDevice d);   // vk_device.c, right after the device is made

enum {
    UC_COPY_SRC, UC_COPY_DST, UC_BLIT_SRC, UC_BLIT_DST, UC_RESOLVE_SRC, UC_RESOLVE_DST, UC_UPLOAD_DST, UC_READBACK_SRC,
    UC_CLEAR, UC_BARRIER, UC_COLOR_TARGET, UC_DEPTH_TARGET, UC_RESOLVE_TARGET, UC_SAMPLED, UC_STORAGE, UC_OPS
};
// A command recorded into cb names image (or, through one of its views, view); site: the code that recorded it.
void vk_uc_note(VkCommandBuffer cb, uint64_t image, int op, const void *site);
void vk_uc_note_view(VkCommandBuffer cb, uint64_t view, int op, const void *site);
// The deferral took the image (vk_memory.c defer): its stamp, for the report.
void vk_uc_deferred(uint64_t image, uint64_t tl, uint64_t seq, const void *site);
// An image the runtime gets without making it (a swapchain's, gfx_present.c): a new image under its handle. The driver
// reuses handles, and a swapchain made again once took the handle of a texture destroyed 30 s before: every present's
// barrier and blit into it was then logged as STALE (the 4 GB tour of 2.0.0-rc.24, after a 7.8 s stall at a map change).
void vk_uc_adopt(uint64_t image);
// REKARINA_USE_CHECK=2: the check's self-test (vk_exec.c, at the start of each submission the replay records into cb).
void vk_uc_selftest(VkCommandBuffer cb);

// The calls the check follows, routed here by the macros below in every file that includes vk.h (vk_usecheck.c
// itself calls the real ones).
VkResult uc_vkCreateImage(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *out);
void uc_vkDestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks *a);
VkResult uc_vmaCreateImage(VmaAllocator vma, const VkImageCreateInfo *ci, const VmaAllocationCreateInfo *aci, VkImage *out,
                           VmaAllocation *alloc, VmaAllocationInfo *info);
void uc_vmaDestroyImage(VmaAllocator vma, VkImage img, VmaAllocation alloc);
VkResult uc_vkCreateImageView(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *out);
void uc_vkDestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks *a);
VkResult uc_vkQueueSubmit(VkQueue q, uint32_t n, const VkSubmitInfo *si, VkFence f);
VkResult uc_vkQueueSubmit2(VkQueue q, uint32_t n, const VkSubmitInfo2 *si, VkFence f);
VkResult uc_vkCreateSemaphore(VkDevice d, const VkSemaphoreCreateInfo *ci, const VkAllocationCallbacks *a, VkSemaphore *out);

#ifndef VK_UC_IMPL
#define vkCreateImage uc_vkCreateImage
#define vkDestroyImage uc_vkDestroyImage
#define vmaCreateImage uc_vmaCreateImage
#define vmaDestroyImage uc_vmaDestroyImage
#define vkCreateImageView uc_vkCreateImageView
#define vkDestroyImageView uc_vkDestroyImageView
#define vkQueueSubmit uc_vkQueueSubmit
#define vkQueueSubmit2 uc_vkQueueSubmit2
#define vkCreateSemaphore uc_vkCreateSemaphore
#endif
