// The bottom screen drawn by the renderer itself (Android, [Dual Screen]): a swapchain of its own on the bottom screen's
// window, the bottom picture blitted into it in the game's own submission and presented after the game's. In a quest
// that picture is the HUD image (bottom_hud.c, with the panels' background laid on it there); out of one the panel
// thread's (the background, the title's prompt: second_display.c), uploaded when it changes. Before this the panel
// thread copied each quest picture out of the GPU and into the window (2 ms a picture and 5 MB of copies on the Thor).
// MHGU_BOTTOM_GPU_PRESENT=0 (env.txt), or the swapchain can't be made: the panel thread puts the picture on the window
// as before. (A window takes one kind of producer: once the panel thread has drawn on it, the swapchain can't be made,
// so while this is wanted the panel thread never draws on it.)
#include <math.h>
#include "../../config.h"
#if defined(MHGU_DUAL_SCREEN) && defined(__ANDROID__)
#include <android/native_window.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan_android.h>

#include "../../rt.h"
#include "vk.h"
#include "vk_driver.h"
#include "bottom_hud.h"
#include "second_display.h"

#define BP_LOG(...) LOG("[bottom-present] " __VA_ARGS__)
#define BP_MAX 8

static _Atomic bool failed;  // (the swapchain couldn't be made: the panel thread's way from now on)
static _Atomic bool active;  // (a swapchain is on the bottom screen's window)
static int env = -1;

bool bottom_present_wanted(void) {
    if (env < 0) {
        const char *e = getenv("MHGU_BOTTOM_GPU_PRESENT"), *r = getenv("MHGU_BOTTOM_PREROTATE");
        env = !(e && atoi(e) == 0) && !(r && atoi(r) != 0);  // (a pre-rotated picture: the panel thread turns it)
        if (!env) BP_LOG("off: the panel thread puts the picture on the bottom screen\n");
    }
    return env && !atomic_load(&failed);
}
bool bottom_present_active(void) { return atomic_load(&active); }

// ---- the panel thread's picture (out of a quest), the newest only
static pthread_mutex_t pic_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *pic, pic_w, pic_h;
static uint64_t pic_seq;

void bottom_present_picture(const uint32_t *px, uint32_t w, uint32_t h) {
    pthread_mutex_lock(&pic_lock);
    if (!pic || pic_w != w || pic_h != h) {
        free(pic);
        pic = malloc((size_t)w * h * 4), pic_w = w, pic_h = h;
    }
    if (pic) memcpy(pic, px, (size_t)w * h * 4), pic_seq++;
    pthread_mutex_unlock(&pic_lock);
}

static const uint32_t *scroll_pic;  // (the loading picture, whole: its owner keeps it)
static uint32_t scroll_w, scroll_h;
static uint64_t scroll_seq;
void bottom_present_scroll_picture(const uint32_t *px, uint32_t w, uint32_t h) {
    pthread_mutex_lock(&pic_lock);
    if (px != scroll_pic || w != scroll_w || h != scroll_h) scroll_pic = px, scroll_w = w, scroll_h = h, scroll_seq++;
    pthread_mutex_unlock(&pic_lock);
}

// ---- the renderer's side (its thread, under vk_lock: device.c frame_end)
static ANativeWindow *bwin;  // (held)
static VkSurfaceKHR bsurf;
static VkSwapchainKHR bsc;
static VkImage bimg[BP_MAX];
static uint32_t bn;
static VkExtent2D bext;
static VkSemaphore bacq[BP_MAX], bdone[BP_MAX];
static uint64_t bacq_seq[BP_MAX];
static int bslot;
static uint32_t pending = UINT32_MAX;  // (the image recorded this frame, presented by bottom_present_present)
static bool redo;                      // (out of date: made again at the next frame)
static TexBackend cpu_img;             // (the panel thread's picture on the GPU)
static TexBackend scroll_img;          // (the loading picture, whole; scroll_up: which one it holds)
static uint64_t scroll_up;
static int32_t scroll_shown = -1;      // (where the scrolled picture was cut, presented)
static uint64_t cpu_seq, shown_seq;    // (uploaded; presented, 0 the HUD's)
static bool shown_any;

static VkSemaphore semaphore(void) {
    VkSemaphoreCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s = VK_NULL_HANDLE;
    vkCreateSemaphore(g_vk.dev, &ci, NULL, &s);
    return s;
}

static void drop(void) {
    if (!bwin) return;
    vk_wait_seq(vk_pending_seq() - 1);
    vkDeviceWaitIdle(g_vk.dev);  // (the presents too)
    for (int i = 0; i < BP_MAX; i++) {
        if (bacq[i]) vkDestroySemaphore(g_vk.dev, bacq[i], NULL);
        if (bdone[i]) vkDestroySemaphore(g_vk.dev, bdone[i], NULL);
        bacq[i] = bdone[i] = VK_NULL_HANDLE, bacq_seq[i] = 0;
    }
    if (bsc) vkDestroySwapchainKHR(g_vk.dev, bsc, NULL);
    if (bsurf) {
        if (vk_driver_custom()) vk_driver_destroy_surface(g_vk.inst, bsurf);
        else vkDestroySurfaceKHR(g_vk.inst, bsurf, NULL);
    }
    bsc = VK_NULL_HANDLE, bsurf = VK_NULL_HANDLE, bn = 0;
    atomic_store(&active, false);
    second_display_bottom_window_using(NULL);
    ANativeWindow_release(bwin);
    bwin = NULL;
    pending = UINT32_MAX, shown_any = false;
}

static void give_up(const char *why, int r) {
    BP_LOG("%s (%d): the panel thread puts the picture on the bottom screen\n", why, r);
    if (bsc) vkDestroySwapchainKHR(g_vk.dev, bsc, NULL);
    if (bsurf) {
        if (vk_driver_custom()) vk_driver_destroy_surface(g_vk.inst, bsurf);
        else vkDestroySurfaceKHR(g_vk.inst, bsurf, NULL);
    }
    bsc = VK_NULL_HANDLE, bsurf = VK_NULL_HANDLE, bn = 0;
    if (bwin) ANativeWindow_release(bwin), bwin = NULL;
    second_display_bottom_window_using(NULL);
    atomic_store(&failed, true);
}

// The swapchain on w (held: kept, or let go on failure).
static void make(ANativeWindow *w) {
    bwin = w;
    second_display_bottom_window_using(w);
    VkResult r;
    if (vk_driver_custom()) {
        if (!vk_driver_create_surface(g_vk.inst, w, &bsurf)) { give_up("no surface (driver)", 0); return; }
    } else {
        PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
        PFN_vkCreateAndroidSurfaceKHR create = gipa ? (PFN_vkCreateAndroidSurfaceKHR)gipa(g_vk.inst, "vkCreateAndroidSurfaceKHR") : NULL;
        VkAndroidSurfaceCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR, .window = w};
        r = create ? create(g_vk.inst, &ci, NULL, &bsurf) : VK_ERROR_EXTENSION_NOT_PRESENT;
        if (r != VK_SUCCESS) { give_up("no surface", r); return; }
    }
    VkBool32 ok = VK_FALSE;
    vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, g_vk.qfam, bsurf, &ok);
    VkSurfaceCapabilitiesKHR caps;
    if (!ok || vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, bsurf, &caps) != VK_SUCCESS) { give_up("the queue can't present there", 0); return; }
    if (!(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT)) { give_up("its images take no copies", 0); return; }
    bext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                  : (VkExtent2D){(uint32_t)ANativeWindow_getWidth(w), (uint32_t)ANativeWindow_getHeight(w)};
    VkSurfaceTransformFlagBitsKHR xf = caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                           ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    // (upright, as the panel thread's: the system turns it to the screen, the image the window's shape)
    int ww = ANativeWindow_getWidth(w), wh = ANativeWindow_getHeight(w);
    if (xf == VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR && ww > 0 && wh > 0 && (ww > wh) != (bext.width > bext.height))
        bext = (VkExtent2D){bext.height, bext.width};
    uint32_t nf = 0;
    VkSurfaceFormatKHR fmts[64];
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, bsurf, &nf, NULL);
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, bsurf, &nf, fmts);
    if (!nf) { give_up("no formats", 0); return; }
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if ((fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM || fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    uint32_t nm = 0;
    VkPresentModeKHR modes[16], mode = VK_PRESENT_MODE_FIFO_KHR;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, bsurf, &nm, NULL);
    if (nm > 16) nm = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, bsurf, &nm, modes);
    for (uint32_t i = 0; i < nm; i++)  // (the newest picture, never waiting for the bottom screen's refresh)
        if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
    uint32_t count = caps.minImageCount + 1 < 3 ? 3 : caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > BP_MAX) count = BP_MAX;
    VkCompositeAlphaFlagBitsKHR ca = caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                                                                                    : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    VkSwapchainCreateInfoKHR ci = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = bsurf, .minImageCount = count,
                                   .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = bext,
                                   .imageArrayLayers = 1, .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                   .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = xf, .compositeAlpha = ca,
                                   .presentMode = mode, .clipped = VK_TRUE};
    r = vkCreateSwapchainKHR(g_vk.dev, &ci, NULL, &bsc);
    if (r != VK_SUCCESS) { bsc = VK_NULL_HANDLE; give_up("no swapchain", r); return; }
    bn = BP_MAX;
    vkGetSwapchainImagesKHR(g_vk.dev, bsc, &bn, bimg);
    for (uint32_t i = 0; i < BP_MAX; i++) bacq[i] = semaphore(), bdone[i] = semaphore();
    atomic_store(&active, true);
    BP_LOG("on: %ux%u, %u images, format %d, %s\n", bext.width, bext.height, bn, sf.format,
           mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo");
}

static bool image(TexBackend *t, uint32_t w, uint32_t h) {
    if (t->image && (t->width != w || t->height != h)) vk_defer_image(t->image, t->mem), memset(t, 0, sizeof *t);
    if (t->image) return true;
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                            .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {w, h, 1}, .mipLevels = 1,
                            .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    if (vmaCreateImage(g_vk.vma, &ci, &ai, &t->image, &t->mem, NULL) != VK_SUCCESS) { memset(t, 0, sizeof *t); return false; }
    t->width = w, t->height = h;
    vk_image_init_layout(vk_upload_cmd(), t->image, VK_IMAGE_ASPECT_COLOR_BIT);
    return true;
}

// The loading picture onto the GPU, once (cb, outside a render pass). False: none, or not the window's height.
static bool upload_scroll(VkCommandBuffer cb) {
    pthread_mutex_lock(&pic_lock);
    bool ok = scroll_pic && scroll_h == bext.height && scroll_w >= bext.width;
    if (ok && scroll_up != scroll_seq) {
        ok = image(&scroll_img, scroll_w, scroll_h);
        if (ok) {
            VkSpan s = vk_transient_copy(scroll_pic, (uint64_t)scroll_w * scroll_h * 4, 16);
            VkBufferImageCopy rg = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {scroll_w, scroll_h, 1}};
            vk_full_barrier(cb);
            vkCmdCopyBufferToImage(cb, s.buf, scroll_img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
            vk_full_barrier(cb);
            scroll_up = scroll_seq;
        }
    }
    pthread_mutex_unlock(&pic_lock);
    return ok && scroll_img.image;
}

// The panel thread's newest picture onto the GPU (cb, outside a render pass). False: none yet.
static bool upload(VkCommandBuffer cb) {
    pthread_mutex_lock(&pic_lock);
    bool have = pic != NULL;
    if (have && pic_seq != cpu_seq) {
        if (cpu_img.image && (cpu_img.width != pic_w || cpu_img.height != pic_h)) {
            vk_defer_image(cpu_img.image, cpu_img.mem);
            memset(&cpu_img, 0, sizeof cpu_img);
        }
        if (!cpu_img.image) {
            VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                    .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {pic_w, pic_h, 1}, .mipLevels = 1,
                                    .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                    .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            if (vmaCreateImage(g_vk.vma, &ci, &ai, &cpu_img.image, &cpu_img.mem, NULL) != VK_SUCCESS) {
                memset(&cpu_img, 0, sizeof cpu_img);
                pthread_mutex_unlock(&pic_lock);
                return false;
            }
            cpu_img.width = pic_w, cpu_img.height = pic_h;
            vk_image_init_layout(vk_upload_cmd(), cpu_img.image, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        VkSpan s = vk_transient_copy(pic, (uint64_t)pic_w * pic_h * 4, 16);
        VkBufferImageCopy rg = {.bufferOffset = s.off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {pic_w, pic_h, 1}};
        vk_full_barrier(cb);
        vkCmdCopyBufferToImage(cb, s.buf, cpu_img.image, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
        vk_full_barrier(cb);
        cpu_seq = pic_seq;
    }
    pthread_mutex_unlock(&pic_lock);
    return have && cpu_img.image;
}

void bottom_present_record(VkCommandBuffer cb) {
    pending = UINT32_MAX;
    if (!bottom_present_wanted() || !g_bottom_hud_on) { drop(); return; }
    ANativeWindow *w = second_display_bottom_window();
    if (redo && w == bwin) drop();
    redo = false;
    if (w != bwin) {
        drop();
        if (w) make(w);  // (keeps the hold)
    } else if (w) {
        ANativeWindow_release(w);  // (bwin holds it already)
    }
    if (!bsc) return;
    {  // (the panel thread sleeps until something its picture depends on changes)
        static uint32_t key_was = UINT32_MAX;
        uint32_t k = bottom_hud_state_key();
        if (k != key_was) key_was = k, second_display_kick();
    }
    // What to show: the HUD image while the game draws the panels, else the panel thread's picture.
    VkImage src;
    uint32_t sw, sh;
    bool fresh;
    uint64_t key;
    if (bottom_hud_gpu_picture(&src, &sw, &sh, &fresh)) {
        if (!fresh && shown_any && shown_seq == 0) return;  // (no HUD pass this frame: the screen keeps the last)
        key = 0;
    } else if (bottom_hud_scene() == SCENE_LOADING && upload_scroll(cb)) {
        // (the loading picture, cut where the top's backdrop has scrolled to: its tiles' move on the top's 720 lines,
        // at this picture's height)
        float at = bottom_hud_loading_scroll() * (float)scroll_img.height / 720.0f;
        int32_t o = (int32_t)fmodf(at, (float)scroll_img.width);
        if (o < 0) o += (int32_t)scroll_img.width;
        if (shown_any && shown_seq == UINT64_MAX && o == scroll_shown) return;
        if (g_config.bottom_half_rate && (g_present_count & 1) && shown_seq == UINT64_MAX) return;
        src = scroll_img.image, sw = (uint32_t)o, sh = scroll_img.height, key = UINT64_MAX;
    } else {
        if (!upload(cb)) return;
        if (shown_any && shown_seq == cpu_seq) return;  // (the same picture: nothing to present)
        src = cpu_img.image, sw = cpu_img.width, sh = cpu_img.height, key = cpu_seq;
    }
    if (g_config.bottom_half_rate && (g_present_count & 1) && key == 0) return;  // ([Dual Screen] BottomFrameRate 30)
    int slot = (bslot + 1) % BP_MAX;
    if (bacq_seq[slot] > vk_completed_seq()) vk_wait_seq(bacq_seq[slot]);  // (its semaphore free again: frames ago)
    uint32_t img;
    VkResult r = vkAcquireNextImageKHR(g_vk.dev, bsc, UINT64_MAX, bacq[slot], VK_NULL_HANDLE, &img);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) { redo = true; return; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return;
    bslot = slot;
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = 0,
                              .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                              .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                              .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = bimg[img],
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vk_full_barrier(cb);  // (the HUD image complete)
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    if (key == UINT64_MAX) {  // (the scrolled picture, 1:1: from o to its end, then on from its start; blits, which
                              // convert to the swapchain's format)
        int32_t o = (int32_t)sw, W = (int32_t)scroll_img.width, bw = (int32_t)bext.width, h = (int32_t)sh;
        int32_t n1 = W - o < bw ? W - o : bw;
        VkImageBlit bl[2] = {{.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{o, 0, 0}, {o + n1, h, 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {n1, h, 1}}},
                             {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {bw - n1, h, 1}},
                              .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{n1, 0, 0}, {bw, h, 1}}}};
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, bimg[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n1 < bw ? 2 : 1, bl,
                       VK_FILTER_NEAREST);
        scroll_shown = o;
    } else {
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)sw, (int32_t)sh, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                          .dstOffsets = {{0, 0, 0}, {(int32_t)bext.width, (int32_t)bext.height, 1}}};
        bool same = sw == bext.width && sh == bext.height;
        vkCmdBlitImage(cb, src, VK_IMAGE_LAYOUT_GENERAL, bimg[img], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl,
                       same ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, b.dstAccessMask = 0;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    vk_submit_also(bacq[slot], bdone[img]);
    bacq_seq[slot] = vk_pending_seq();
    pending = img, shown_seq = key, shown_any = true;
}

void bottom_present_present(void) {
    if (pending == UINT32_MAX || !bsc) return;
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &bdone[pending],
                           .swapchainCount = 1, .pSwapchains = &bsc, .pImageIndices = &pending};
    VkResult r = vkQueuePresentKHR(g_vk.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_ERROR_SURFACE_LOST_KHR) redo = true;
    pending = UINT32_MAX;
    {  // (the cost: every 10 s, how many pictures went to the bottom screen)
        static int n;
        static uint64_t since;
        uint64_t now = SDL_GetTicks();
        n++;
        if (!since) since = now;
        if (now - since >= 10000) BP_LOG("%d pictures in %.1f s\n", n, (now - since) / 1000.0), n = 0, since = now;
    }
}
#endif
