// DLSS Frame Generation through NGX on a swapchain of our own (vk_ngxsc.h).
//
// gfx_present.c draws and presents every frame as it always does; with this swapchain the images it acquires are three
// of ours (the frame images) and the window's real swapchain belongs to this file. At the end of a frame's command
// buffer vk_ngxsc_frame has NVIDIA's frame generation make the pictures between the last frame and this one
// (vk_dlaa.c vk_ngxfg_evaluate) into one of two sets of images. The frame's present hands it to a presenter thread,
// which shows the generated pictures and then the frame, each copied into an image of the window's swapchain, spread
// evenly over the time between two frames' hand-overs. It is the shape of AMD's frame interpolation swapchain
// (FidelityFX SDK, the one vk_fg.cpp uses on Windows): the game's frames never wait for the window's images, only the
// presenter acquires and presents them.
//
// Ordering:
// - every submission goes to the game's queue under vk_queue_lock. A frame may start (vk_ngxsc_acquire) once the
//   presenter has submitted every copy of all but the last frame handed to it, and it gets a frame image and a set of
//   generated images no copy still to be submitted reads; the copies submitted before it are ordered before its writes
//   by its first barriers, whose first scope takes in everything submitted earlier to the queue.
// - the frame's own submission waits for nothing: the frame image it gets is free once this file hands it out, and
//   gfx_present.c neither waits for a fence nor a semaphore for it (no submission signals one: a fence signalled by an
//   empty submission waits for all the work before it, and the CPU then waited for the GPU to drain, which cost a 2x
//   run a third of its drawn frames on an RTX 5070). The presenter's copy of a frame waits for that frame's
//   submission (its render-done semaphore) and for the window's acquire.
// - the presenter acquires with a zero timeout under the queue lock and sleeps between tries outside it: an acquire that
//   blocked under that lock would hold up the present that frees an image.
// - a frame handed over is always taken by a submission that waits for its semaphore, also when the window's image
//   could not be had (the semaphore must not stay signalled for the frame image's next use).
#include <stdio.h>
#include <string.h>

#include "host.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_dlaa.h"
#include "vk_dlssg.h"
#include "vk_ngxsc.h"

#define SC_FRAMES 3    // frame images gfx_present.c draws into
#define SC_GEN 3       // generated pictures per frame at most (4x, the menu's multiplier row)
#define SC_SLOTS 8     // the presenter's command buffers, one per picture shown, reused in turn
#define SC_JOBS 4      // frames handed to the presenter and not yet submitted: at most 2 (vk_ngxsc_acquire)
#define SC_REAL 8      // the window's images at most (gfx_present.c asks for at most 8)

typedef struct { VkImage img; VmaAllocation mem; VkImageView view; } ScImage;
typedef struct { uint32_t idx; VkSemaphore wait; int set, made; uint64_t t; } ScJob;

static struct {
    int on, failed;
    VkSwapchainKHR sc;            // the window's
    VkFormat fmt;
    VkExtent2D ext;
    uint32_t n_real;
    VkImage real[SC_REAL];
    VkSemaphore shown[SC_REAL];   // a copy into the window's image i done: its present waits for it
    ScImage frame[SC_FRAMES], gen[2][SC_GEN];
    int frame_set[SC_FRAMES], frame_made[SC_FRAMES];   // vk_ngxsc_frame: the generated set and how many it holds
    int frame_busy[SC_FRAMES], gen_busy[2];            // handed to the presenter, copies not all submitted
    uint32_t next;                                     // frame images handed out
    PlatMutex m;
    PlatCond cv;
    ScJob job[SC_JOBS];
    uint64_t handed, done;        // frames handed to the presenter / whose copies are all submitted (X.m)
    VkResult err;                 // the presenter's acquire or present that said the swapchain is out of date (X.m)
    int thread_up;
    VkCommandPool pool;
    VkCommandBuffer cb[SC_SLOTS];
    VkFence fence[SC_SLOTS];
    VkSemaphore acq[SC_SLOTS];
    unsigned slot;
    uint64_t last_t, interval;    // the presenter's average time between hand-overs (ns)
    volatile uint64_t presents;
    // the presenter's figures, logged every STAT_NS: frames, pictures shown and generated, the time its acquires waited,
    // and how far the time between two presents was from the even spacing (interval / pictures per frame)
    struct { uint64_t t0, frames, shown, gen, acq_ns, acq_max, off_ns, offs, last_present, step, lost; } st;
    uint64_t gw_ns, gw_max;       // the game's waits for a frame image (vk_ngxsc_acquire; X.m)
    uint64_t ev_ns, ev_max, evs;  // the CPU time of recording DLSS-G's evaluation (vk_ngxsc_frame; X.m)
} X = {.m = PLAT_MUTEX_INIT, .cv = PLAT_COND_INIT};

int vk_ngxsc_wanted(void) { return !X.failed && vk_ngxfg_max() > 0; }
int vk_ngxsc_on(void) { return X.on; }
uint64_t vk_ngxsc_presents(void) { return __atomic_load_n(&X.presents, __ATOMIC_RELAXED); }

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                    VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = s0, .srcAccessMask = a0,
                               .dstStageMask = s1, .dstAccessMask = a1, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

// ---- images

static void image_free(ScImage *im) {
    VkCtx *c = vk_ctx();
    if (im->view) vkDestroyImageView(c->device, im->view, NULL);
    if (im->img) vmaDestroyImage(c->vma, im->img, im->mem);
    memset(im, 0, sizeof *im);
}

static int image_make(ScImage *im, VkImageUsageFlags usage) {
    VkCtx *c = vk_ctx();
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = X.fmt,
                            .extent = {X.ext.width, X.ext.height, 1}, .mipLevels = 1, .arrayLayers = 1,
                            .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, .priority = VK_PRIO_FRAME};
    if (vmaCreateImage(c->vma, &ii, &ai, &im->img, &im->mem, NULL) != VK_SUCCESS) {
        im->img = VK_NULL_HANDLE;
        return 0;
    }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = im->img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = X.fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    return vkCreateImageView(c->device, &vi, NULL, &im->view) == VK_SUCCESS || (im->view = VK_NULL_HANDLE, 0);
}

static void images_free(void) {
    for (int i = 0; i < SC_FRAMES; i++) image_free(&X.frame[i]);
    for (int s = 0; s < 2; s++)
        for (int i = 0; i < SC_GEN; i++) image_free(&X.gen[s][i]);
}

// Frame images take what gfx_present.c does with a swapchain image (the blit, the menu's drawing, captures) and NGX's
// reads; generated ones NGX's writes and the presenter's copies. The storage usage on the window's format is what
// gfx_present.c's HUD-less picture asks for too.
static int images_make(void) {
    const VkImageUsageFlags frame = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_STORAGE_BIT;
    const VkImageUsageFlags gen = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    int ok = 1;
    for (int i = 0; i < SC_FRAMES && ok; i++) ok = image_make(&X.frame[i], frame);
    for (int s = 0; s < 2 && ok; s++)
        for (int i = 0; i < SC_GEN && ok; i++) ok = image_make(&X.gen[s][i], gen);
    if (!ok) images_free();
    return ok;
}

// ---- the presenter

static VkResult real_acquire(VkSemaphore sem, uint32_t *ri) {
    VkDevice dev = vk_ctx()->device;
    uint64_t end = plat_now_ns() + 500000000ull;
    for (;;) {
        vk_queue_lock();
        VkResult r = vkAcquireNextImageKHR(dev, X.sc, 0, sem, VK_NULL_HANDLE, ri);
        vk_queue_unlock();
        if (r != VK_NOT_READY && r != VK_TIMEOUT) return r;
        if (plat_now_ns() >= end) return VK_TIMEOUT;   // a hidden window: this picture is not shown
        plat_sleep_ns(200000);
    }
}

static void note_err(VkResult r) {
    if (r != VK_ERROR_OUT_OF_DATE_KHR && r != VK_SUBOPTIMAL_KHR) return;
    plat_mutex_lock(&X.m);
    if (X.err != VK_ERROR_OUT_OF_DATE_KHR) X.err = r;
    plat_mutex_unlock(&X.m);
}

// One picture to the window: a copy of img into an image of its swapchain, then its present. wait, when not null, is the
// frame's render-done semaphore, which the copy waits for (or, without a window image, a submission of its own).
static void show(VkImage img, VkSemaphore wait) {
    VkCtx *c = vk_ctx();
    unsigned s = X.slot++ % SC_SLOTS;
    vkWaitForFences(c->device, 1, &X.fence[s], VK_TRUE, 1000000000ull);
    vkResetFences(c->device, 1, &X.fence[s]);
    uint32_t ri = 0;
    uint64_t a0 = plat_now_ns();
    VkResult r = real_acquire(X.acq[s], &ri);
    uint64_t aw = plat_now_ns() - a0;
    X.st.acq_ns += aw;
    if (aw > X.st.acq_max) X.st.acq_max = aw;
    vk_device_fault_report(r);
    note_err(r);
    VkSemaphoreSubmitInfo waits[2] = {
        {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = X.acq[s], .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT},
        {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = wait, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT}};
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {   // no window image: only the frame's semaphore is taken
        VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = wait ? 1u : 0u,
                            .pWaitSemaphoreInfos = &waits[1]};
        vk_queue_lock();
        vkQueueSubmit2(c->gfx_queue, 1, &si, X.fence[s]);
        vk_queue_unlock();
        X.st.lost++;
        return;
    }
    VkCommandBuffer cb = X.cb[s];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    barrier(cb, X.real[ri], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy cp = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                      .extent = {X.ext.width, X.ext.height, 1}};
    vkCmdCopyImage(cb, img, VK_IMAGE_LAYOUT_GENERAL, X.real[ri], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    barrier(cb, X.real[ri], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
    vkEndCommandBuffer(cb);
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = X.shown[ri],
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = wait ? 2u : 1u,
                        .pWaitSemaphoreInfos = waits, .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi,
                        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sig};
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &X.shown[ri],
                           .swapchainCount = 1, .pSwapchains = &X.sc, .pImageIndices = &ri};
    vk_queue_lock();
    r = vkQueueSubmit2(c->gfx_queue, 1, &si, X.fence[s]);
    if (r == VK_SUCCESS) r = vkQueuePresentKHR(c->gfx_queue, &pi);
    vk_queue_unlock();
    vk_device_fault_report(r);
    note_err(r);
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        __atomic_add_fetch(&X.presents, 1, __ATOMIC_RELAXED);
        uint64_t t = plat_now_ns();
        if (X.st.last_present && X.st.step && t - X.st.last_present < 100000000ull) {
            uint64_t gap = t - X.st.last_present;
            X.st.off_ns += gap > X.st.step ? gap - X.st.step : X.st.step - gap;
            X.st.offs++;
        }
        X.st.last_present = t;
        X.st.shown++;
    }
}

#define STAT_NS 10000000000ull
static void stats(void) {
    uint64_t t = plat_now_ns();
    if (!X.st.t0) X.st.t0 = t;
    if (t - X.st.t0 < STAT_NS) return;
    double secs = (double)(t - X.st.t0) / 1e9;
    rt_log("ngxsc: %.1f s: %llu frames, %llu pictures shown (%llu generated, %llu without a window image); spacing %.2f ms, "
           "off it by %.2f ms on average; acquires waited %.2f ms a picture, at most %.2f ms; the game waited for a frame "
           "image %.2f ms a frame, at most %.2f ms; recording DLSS-G took %.3f ms a frame, at most %.2f ms", secs,
           (unsigned long long)X.st.frames, (unsigned long long)X.st.shown, (unsigned long long)X.st.gen,
           (unsigned long long)X.st.lost, (double)X.st.step / 1e6,
           X.st.offs ? (double)X.st.off_ns / (double)X.st.offs / 1e6 : 0.0,
           X.st.shown ? (double)X.st.acq_ns / (double)X.st.shown / 1e6 : 0.0, (double)X.st.acq_max / 1e6,
           X.st.frames ? (double)X.gw_ns / (double)X.st.frames / 1e6 : 0.0, (double)X.gw_max / 1e6,
           X.evs ? (double)X.ev_ns / (double)X.evs / 1e6 : 0.0, (double)X.ev_max / 1e6);
    plat_mutex_lock(&X.m);
    X.gw_ns = X.gw_max = X.ev_ns = X.ev_max = X.evs = 0;
    plat_mutex_unlock(&X.m);
    uint64_t last = X.st.last_present;
    memset(&X.st, 0, sizeof X.st);
    X.st.t0 = t, X.st.last_present = last;
}

// Shows a frame's generated pictures and then the frame. The first goes out at once; the others are spaced over the
// average time between hand-overs, so the pictures reach the window at an even rate.
static void run_job(const ScJob *j) {
    uint64_t now = plat_now_ns();
    if (X.last_t && j->t > X.last_t && j->t - X.last_t < 100000000ull) {
        uint64_t d = j->t - X.last_t;
        X.interval = X.interval ? (X.interval * 7 + d) / 8 : d;
    } else {
        X.interval = 0;   // the first frame, or after a stop (a load, the window hidden): no spacing until measured
    }
    X.last_t = j->t;
    int n = j->made + 1;
    uint64_t step = X.interval / (uint64_t)n;
    X.st.step = step, X.st.frames++, X.st.gen += (uint64_t)j->made;
    for (int k = 0; k < n; k++) {
        if (k && step) {
            uint64_t at = now + step * (uint64_t)k, t = plat_now_ns();
            if (at > t) plat_sleep_ns(at - t);
        }
        show(k < j->made ? X.gen[j->set][k].img : X.frame[j->idx].img, k ? VK_NULL_HANDLE : j->wait);
    }
    stats();
}

static void presenter(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);   // its sleeps set when the pictures reach the window
    for (;;) {
        plat_mutex_lock(&X.m);
        while (X.done == X.handed) plat_cond_wait(&X.cv, &X.m);
        ScJob j = X.job[X.done % SC_JOBS];
        plat_mutex_unlock(&X.m);
        run_job(&j);
        plat_mutex_lock(&X.m);
        X.frame_busy[j.idx] = 0;
        if (j.made) X.gen_busy[j.set] = 0;
        X.done++;
        plat_cond_broadcast(&X.cv);
        plat_mutex_unlock(&X.m);
    }
}

void vk_ngxsc_drain(void) {
    if (!X.thread_up) return;
    plat_mutex_lock(&X.m);
    while (X.done != X.handed) plat_cond_wait(&X.cv, &X.m);
    plat_mutex_unlock(&X.m);
}

// ---- gfx_present.c's calls

static void objects_free(void) {
    VkCtx *c = vk_ctx();
    for (int i = 0; i < SC_SLOTS; i++) {
        if (X.fence[i]) vkDestroyFence(c->device, X.fence[i], NULL);
        if (X.acq[i]) vkDestroySemaphore(c->device, X.acq[i], NULL);
        X.fence[i] = VK_NULL_HANDLE, X.acq[i] = VK_NULL_HANDLE;
    }
    if (X.pool) vkDestroyCommandPool(c->device, X.pool, NULL);
    X.pool = VK_NULL_HANDLE;
}

static int objects_make(void) {
    if (X.pool) return 1;
    VkCtx *c = vk_ctx();
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->gfx_family};
    if (vkCreateCommandPool(c->device, &pi, NULL, &X.pool) != VK_SUCCESS) return X.pool = VK_NULL_HANDLE, 0;
    VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = X.pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = SC_SLOTS};
    VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    int ok = vkAllocateCommandBuffers(c->device, &ai, X.cb) == VK_SUCCESS;
    for (int i = 0; i < SC_SLOTS && ok; i++)
        ok = vkCreateFence(c->device, &fi, NULL, &X.fence[i]) == VK_SUCCESS &&
             vkCreateSemaphore(c->device, &si, NULL, &X.acq[i]) == VK_SUCCESS;
    if (!ok) objects_free();
    return ok;
}

static void real_free(void) {
    VkCtx *c = vk_ctx();
    for (uint32_t i = 0; i < SC_REAL; i++) {
        if (X.shown[i]) vkDestroySemaphore(c->device, X.shown[i], NULL);
        X.shown[i] = VK_NULL_HANDLE;
    }
    X.n_real = 0;
}

static VkResult fail(const char *what, VkResult r) {
    rt_log("ngxsc: %s (%d): DLSS Frame Generation off for this run, the window gets a plain swapchain", what, (int)r);
    X.failed = 1;
    vk_ngxsc_release();
    vk_dlssg_ngx_frame(-1);
    return r < 0 ? r : VK_ERROR_INITIALIZATION_FAILED;
}

VkResult vk_ngxsc_create(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
    VkCtx *c = vk_ctx();
    if (ci->imageColorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)   // HDR10: NGX is given SDR pictures only here
        return fail("HDR output is on, and frame generation through NGX runs on SDR pictures", VK_ERROR_FORMAT_NOT_SUPPORTED);
    VkSwapchainCreateInfoKHR mine = *ci;
    mine.imageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    mine.oldSwapchain = X.sc;
    VkSwapchainKHR old = X.sc, made = VK_NULL_HANDLE;
    VkResult r = vkCreateSwapchainKHR(c->device, &mine, NULL, &made);
    if (old) vkDestroySwapchainKHR(c->device, old, NULL);
    X.sc = VK_NULL_HANDLE;
    real_free();
    if (r != VK_SUCCESS) return fail("the window's swapchain was refused", r);
    X.sc = made;
    uint32_t n = 0;
    vkGetSwapchainImagesKHR(c->device, X.sc, &n, NULL);
    X.n_real = n < SC_REAL ? n : SC_REAL;
    vkGetSwapchainImagesKHR(c->device, X.sc, &X.n_real, X.real);
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < X.n_real; i++)
        if (vkCreateSemaphore(c->device, &si, NULL, &X.shown[i]) != VK_SUCCESS) return fail("no semaphore", VK_ERROR_OUT_OF_HOST_MEMORY);
    if (!X.frame[0].img || X.fmt != ci->imageFormat || X.ext.width != ci->imageExtent.width ||
        X.ext.height != ci->imageExtent.height) {
        images_free();
        X.fmt = ci->imageFormat, X.ext = ci->imageExtent;
        if (!images_make()) return fail("the frame images could not be made", VK_ERROR_OUT_OF_DEVICE_MEMORY);
        vk_ngxfg_reset();
    }
    if (!objects_make()) return fail("the presenter's command buffers could not be made", VK_ERROR_OUT_OF_HOST_MEMORY);
    if (!X.thread_up) {
        if (!plat_thread_spawn(presenter, NULL, "ngx presenter", 0)) return fail("the presenter thread did not start", VK_ERROR_INITIALIZATION_FAILED);
        X.thread_up = 1;
    }
    vk_dlaa_hudless_wanted = 1;   // the upscaling pass keeps the picture before the HUD (gfx_present.c hudless_record)
    plat_mutex_lock(&X.m);
    X.err = VK_SUCCESS;
    memset(X.frame_busy, 0, sizeof X.frame_busy), memset(X.gen_busy, 0, sizeof X.gen_busy);
    plat_mutex_unlock(&X.m);
    X.last_t = 0;
    if (!X.on) rt_log("ngxsc: DLSS Frame Generation through NGX: the window's swapchain is ours, %ux%u, %u images", X.ext.width,
                      X.ext.height, X.n_real);
    X.on = 1;
    *sc = X.sc;
    return VK_SUCCESS;
}

uint32_t vk_ngxsc_images(VkImage *img, uint32_t max) {
    uint32_t n = SC_FRAMES < max ? SC_FRAMES : max;
    for (uint32_t i = 0; i < n; i++) img[i] = X.frame[i].img;
    return n;
}

VkResult vk_ngxsc_acquire(uint64_t timeout, uint32_t *idx) {
    uint64_t t0 = plat_now_ns(), end = t0 + timeout;
    plat_mutex_lock(&X.m);
    for (;;) {
        if (X.err == VK_ERROR_OUT_OF_DATE_KHR) {
            plat_mutex_unlock(&X.m);
            return VK_ERROR_OUT_OF_DATE_KHR;
        }
        int free_img = -1;
        for (uint32_t k = 0; k < SC_FRAMES && free_img < 0; k++)
            if (!X.frame_busy[(X.next + k) % SC_FRAMES]) free_img = (int)((X.next + k) % SC_FRAMES);
        if (X.handed - X.done <= 1 && free_img >= 0) {
            *idx = (uint32_t)free_img;
            X.next = (uint32_t)free_img + 1;
            break;
        }
        uint64_t t = plat_now_ns();
        if (t >= end || !plat_cond_wait_ns(&X.cv, &X.m, end - t)) {
            if (plat_now_ns() < end) continue;
            plat_mutex_unlock(&X.m);
            return VK_TIMEOUT;
        }
    }
    VkResult r = X.err == VK_SUBOPTIMAL_KHR ? VK_SUBOPTIMAL_KHR : VK_SUCCESS;
    uint64_t w = plat_now_ns() - t0;
    X.gw_ns += w;
    if (w > X.gw_max) X.gw_max = w;
    plat_mutex_unlock(&X.m);
    return r;
}

void vk_ngxsc_frame(VkCommandBuffer cb, uint32_t idx, VkImageLayout *last, VkPipelineStageFlags2 *stage,
                    VkAccessFlags2 *write, VkImage hudless, VkImageView hudless_view, VkFormat hudless_fmt,
                    VkImage ui_alpha, VkImageView ui_alpha_view, int gen) {
    if (idx >= SC_FRAMES) return;
    ScImage *f = &X.frame[idx];
    barrier(cb, f->img, *last, VK_IMAGE_LAYOUT_GENERAL, *stage, *write, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    *last = VK_IMAGE_LAYOUT_GENERAL, *stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, *write = VK_ACCESS_2_MEMORY_WRITE_BIT;
    int mult = vk_dlssg_ngx_frame(gen), made = 0, set = 0;
    plat_mutex_lock(&X.m);
    set = X.gen_busy[0] ? 1 : 0;   // at most one frame is with the presenter (vk_ngxsc_acquire): the other set is free
    int set_free = !X.gen_busy[set];
    plat_mutex_unlock(&X.m);
    if (gen && mult > 1 && set_free) {
        int want = mult - 1 < SC_GEN ? mult - 1 : SC_GEN;
        VkNgxImage fr = {f->img, f->view, X.fmt, X.ext.width, X.ext.height};
        VkNgxImage hl = {hudless, hudless_view, hudless_fmt, X.ext.width, X.ext.height};
        VkNgxImage uia = {ui_alpha, ui_alpha_view, VK_FORMAT_R16_SFLOAT, X.ext.width, X.ext.height};
        VkNgxImage out[SC_GEN];
        for (int i = 0; i < SC_GEN; i++) {
            ScImage *g = &X.gen[set][i];
            out[i] = (VkNgxImage){g->img, g->view, X.fmt, X.ext.width, X.ext.height};
            barrier(cb, g->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        }
        int hl_ok = hudless && hudless_view && hudless_fmt == X.fmt;
        int uia_ok = hl_ok && ui_alpha && ui_alpha_view;
        uint64_t t0 = plat_now_ns();
        made = vk_ngxfg_evaluate(cb, &fr, hl_ok ? &hl : NULL, uia_ok ? &uia : NULL, out, want);
        uint64_t w = plat_now_ns() - t0;
        plat_mutex_lock(&X.m);
        X.ev_ns += w, X.evs++;
        if (w > X.ev_max) X.ev_max = w;
        plat_mutex_unlock(&X.m);
    } else {
        vk_ngxfg_reset();   // the menu, a pause screen: the next generation has no previous frame to start from
    }
    X.frame_set[idx] = set, X.frame_made[idx] = made;
}

VkResult vk_ngxsc_present(VkSemaphore wait, uint32_t idx) {
    if (idx >= SC_FRAMES) return VK_ERROR_UNKNOWN;
    plat_mutex_lock(&X.m);
    ScJob *j = &X.job[X.handed % SC_JOBS];
    *j = (ScJob){idx, wait, X.frame_set[idx], X.frame_made[idx], plat_now_ns()};
    X.frame_busy[idx] = 1;
    if (j->made) X.gen_busy[j->set] = 1;
    X.handed++;
    X.frame_made[idx] = 0;   // a frame drawn into this image again without vk_ngxsc_frame shows no generated pictures
    VkResult r = X.err;
    plat_cond_broadcast(&X.cv);
    plat_mutex_unlock(&X.m);
    return r;
}

void vk_ngxsc_release(void) {
    VkCtx *c = vk_ctx();
    vk_ngxsc_drain();
    if (c && c->device) {
        vk_queue_lock(), vkDeviceWaitIdle(c->device), vk_queue_unlock();
        images_free();
        objects_free();
        real_free();
        if (X.sc) vkDestroySwapchainKHR(c->device, X.sc, NULL);
    }
    X.sc = VK_NULL_HANDLE;
    X.on = 0;
    X.fmt = VK_FORMAT_UNDEFINED, X.ext = (VkExtent2D){0, 0};
    vk_ngxfg_release();
    vk_dlssg_ngx_frame(-1);
}
