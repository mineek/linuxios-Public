// Swapchains. The window itself only gets a still pattern, once; the app
// recognizes it in the desktop's picture and shows the swapchain's images in
// its place, without copying them (runtime/gpu/layers.h).
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include "wsi.h"

#define H(x) ((uint64_t) (uintptr_t) (x))
#define TILE 64                            // and tile_color: runtime/gpu/layers.h
#define MAX_IMAGES 8
static uint32_t tile_color(unsigned id, unsigned tx, unsigned ty) {
    return (tx & 31) << 16 | (ty & 31) << 8 | (ty >> 5 & 1) << 5 | (tx >> 5 & 1) << 4 | (id & 15);
}

#include <stdio.h>
#define TRACE(...) do { if (getenv("LX_VK_TRACE")) fprintf(stderr, "wsi: " __VA_ARGS__); } while (0)
struct swapchain {
    VkDevice device;
    VkIcdSurfaceBase *surface;
    VkExtent2D extent;
    unsigned count, layer;
    bool retired;
    struct { VkImage image; VkDeviceMemory memory; VkFence fence; } image[MAX_IMAGES];
    // Wayland
    struct wl_event_queue *queue;
    struct wl_surface *wl_surface;
    struct wl_buffer *buffer;
    bool attached;
    // X11
    xcb_connection_t *x;
    xcb_window_t window;
    xcb_get_geometry_cookie_t asked;
    bool asking, resized;
};

// ---- the two window systems ----------------------------------------------------------

static xcb_connection_t *xcb_of(VkIcdSurfaceBase *s, xcb_window_t *window) {
    if (s->platform == VK_ICD_WSI_PLATFORM_XCB) {
        VkIcdSurfaceXcb *x = (void *) s;
        *window = x->window;
        return x->connection;
    }
    if (s->platform == VK_ICD_WSI_PLATFORM_XLIB) {
        static xcb_connection_t *(*get)(Display *);
        if (!get) { void *lib = dlopen("libX11-xcb.so.1", RTLD_NOW); if (lib) get = (void *) dlsym(lib, "XGetXCBConnection"); }
        VkIcdSurfaceXlib *x = (void *) s;
        *window = x->window;
        return get ? get(x->dpy) : NULL;
    }
    return NULL;
}

static void global(void *data, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version) {
    if (!strcmp(interface, wl_shm_interface.name)) *(struct wl_shm **) data = wl_registry_bind(r, name, &wl_shm_interface, 1);
}
static void global_remove(void *data, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static bool wayland_pattern(struct swapchain *s, VkIcdSurfaceWayland *w) {
    const unsigned width = s->extent.width, height = s->extent.height;
    s->queue = wl_display_create_queue(w->display);
    struct wl_display *display = wl_proxy_create_wrapper(w->display);
    s->wl_surface = wl_proxy_create_wrapper(w->surface);
    if (!s->queue || !display || !s->wl_surface) return false;
    wl_proxy_set_queue((struct wl_proxy *) display, s->queue);
    wl_proxy_set_queue((struct wl_proxy *) s->wl_surface, s->queue);
    struct wl_registry *registry = wl_display_get_registry(display);
    struct wl_shm *shm = NULL;
    wl_registry_add_listener(registry, &registry_listener, &shm);
    wl_display_roundtrip_queue(w->display, s->queue);
    wl_proxy_wrapper_destroy(display);
    const size_t size = (size_t) width * height * 4;
    int fd = memfd_create("swapchain", MFD_CLOEXEC);
    uint32_t *p = MAP_FAILED;
    if (shm && fd >= 0 && !ftruncate(fd, size)) p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (p != MAP_FAILED) {
        for (unsigned y = 0; y < height; y++)
            if (y % TILE) memcpy(p + (size_t) y * width, p + (size_t) (y - 1) * width, width * 4);
            else for (unsigned x = 0; x < width; x++) p[(size_t) y * width + x] = 0xff000000 | tile_color(s->layer, x / TILE, y / TILE);
        munmap(p, size);
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
        s->buffer = wl_shm_pool_create_buffer(pool, 0, width, height, width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
    }
    if (fd >= 0) close(fd);
    if (shm) wl_shm_destroy(shm);
    wl_registry_destroy(registry);
    return s->buffer != NULL;
}

static bool x11_pattern(struct swapchain *s) {
    const unsigned width = s->extent.width, height = s->extent.height;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(s->x, xcb_get_geometry(s->x, s->window), NULL);
    if (!g) return false;
    const uint32_t alpha = g->depth == 32 ? 0xff000000 : 0;
    xcb_pixmap_t pixmap = xcb_generate_id(s->x);
    xcb_create_pixmap(s->x, g->depth, pixmap, s->window, width, height);
    free(g);
    xcb_gcontext_t gc = xcb_generate_id(s->x);
    xcb_create_gc(s->x, gc, pixmap, XCB_GC_GRAPHICS_EXPOSURES, (uint32_t[]) {0});
    for (unsigned y = 0; y < height; y += TILE)
        for (unsigned x = 0; x < width; x += TILE) {
            uint32_t color = alpha | tile_color(s->layer, x / TILE, y / TILE);
            xcb_change_gc(s->x, gc, XCB_GC_FOREGROUND, &color);
            xcb_poly_fill_rectangle(s->x, pixmap, gc, 1, &(xcb_rectangle_t) {x, y, TILE, TILE});
        }
    // As its background the server restores it whenever the window is uncovered.
    xcb_change_window_attributes(s->x, s->window, XCB_CW_BACK_PIXMAP, &pixmap);
    xcb_clear_area(s->x, 0, s->window, 0, 0, 0, 0);
    xcb_free_gc(s->x, gc);
    xcb_free_pixmap(s->x, pixmap);
    xcb_flush(s->x);
    return true;
}

static void show(struct swapchain *s) {
    if (s->wl_surface) {
        // The program may have state of its own waiting for this commit, and
        // expects frame callbacks from it, which need some damage.
        wl_surface_attach(s->wl_surface, s->buffer, 0, 0);
        if (s->attached) wl_surface_damage(s->wl_surface, 0, 0, 1, 1);
        else wl_surface_damage(s->wl_surface, 0, 0, INT32_MAX, INT32_MAX);
        s->attached = true;
        wl_surface_commit(s->wl_surface);
        wl_display_flush(((VkIcdSurfaceWayland *) s->surface)->display);
        wl_display_dispatch_queue_pending(((VkIcdSurfaceWayland *) s->surface)->display, s->queue);
    } else {
        // Ask for the window's size and look at the answer next time.
        if (s->asking) {
            xcb_get_geometry_reply_t *g = NULL;
            xcb_generic_error_t *e = NULL;
            if (xcb_poll_for_reply(s->x, s->asked.sequence, (void **) &g, &e)) {
                s->asking = false;
                if (g && (g->width != s->extent.width || g->height != s->extent.height)) s->resized = true;
                free(g); free(e);
            }
        }
        if (!s->asking) { s->asked = xcb_get_geometry(s->x, s->window); s->asking = true; xcb_flush(s->x); }
    }
}

// ---- surfaces ----------------------------------------------------------------------------

VkResult GetPhysicalDeviceSurfaceSupportKHR(VkPhysicalDevice d, uint32_t family, VkSurfaceKHR s, VkBool32 *yes) { *yes = VK_TRUE; return VK_SUCCESS; }
VkBool32 GetPhysicalDeviceWaylandPresentationSupportKHR(VkPhysicalDevice d, uint32_t family, struct wl_display *w) { return VK_TRUE; }
VkBool32 GetPhysicalDeviceXcbPresentationSupportKHR(VkPhysicalDevice d, uint32_t family, xcb_connection_t *c, xcb_visualid_t v) { return VK_TRUE; }
VkBool32 GetPhysicalDeviceXlibPresentationSupportKHR(VkPhysicalDevice d, uint32_t family, Display *c, VisualID v) { return VK_TRUE; }

VkResult GetPhysicalDeviceSurfaceCapabilitiesKHR(VkPhysicalDevice d, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR *c) {
    *c = (VkSurfaceCapabilitiesKHR) {
        .minImageCount = 3, .maxImageCount = MAX_IMAGES, .currentExtent = {UINT32_MAX, UINT32_MAX},
        .minImageExtent = {1, 1}, .maxImageExtent = {4096, 4096}, .maxImageArrayLayers = 1,
        .supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR, .currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
        .supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR | VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR | VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        .supportedUsageFlags = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT,
    };
    xcb_window_t window;
    xcb_connection_t *x = xcb_of((VkIcdSurfaceBase *) (uintptr_t) surface, &window);
    if (!x) return VK_SUCCESS;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, window), NULL);
    if (!g) return VK_ERROR_SURFACE_LOST_KHR;
    c->currentExtent = c->minImageExtent = c->maxImageExtent = (VkExtent2D) {g->width, g->height};
    free(g);
    return VK_SUCCESS;
}
VkResult GetPhysicalDeviceSurfaceCapabilities2KHR(VkPhysicalDevice d, const VkPhysicalDeviceSurfaceInfo2KHR *s, VkSurfaceCapabilities2KHR *c) {
    return GetPhysicalDeviceSurfaceCapabilitiesKHR(d, s->surface, &c->surfaceCapabilities);
}

static const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
static const VkPresentModeKHR modes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
#define LIST(array, n, out, ...) do { \
    const uint32_t all = sizeof (array) / sizeof *(array); \
    if (!(out)) { *(n) = all; return VK_SUCCESS; } \
    if (*(n) > all) *(n) = all; \
    for (uint32_t i = 0; i < *(n); i++) __VA_ARGS__; \
    return *(n) < all ? VK_INCOMPLETE : VK_SUCCESS; } while (0)
VkResult GetPhysicalDeviceSurfaceFormatsKHR(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t *n, VkSurfaceFormatKHR *out) {
    LIST(formats, n, out, out[i] = (VkSurfaceFormatKHR) {formats[i], VK_COLOR_SPACE_SRGB_NONLINEAR_KHR});
}
VkResult GetPhysicalDeviceSurfaceFormats2KHR(VkPhysicalDevice d, const VkPhysicalDeviceSurfaceInfo2KHR *s, uint32_t *n, VkSurfaceFormat2KHR *out) {
    LIST(formats, n, out, out[i].surfaceFormat = (VkSurfaceFormatKHR) {formats[i], VK_COLOR_SPACE_SRGB_NONLINEAR_KHR});
}
VkResult GetPhysicalDeviceSurfacePresentModesKHR(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t *n, VkPresentModeKHR *out) { LIST(modes, n, out, out[i] = modes[i]); }
VkResult GetPhysicalDevicePresentRectanglesKHR(VkPhysicalDevice d, VkSurfaceKHR s, uint32_t *n, VkRect2D *out) {
    VkSurfaceCapabilitiesKHR c;
    VkResult r = GetPhysicalDeviceSurfaceCapabilitiesKHR(d, s, &c);
    if (r) return r;
    if (out && *n) out[0] = (VkRect2D) {{0, 0}, c.currentExtent};
    *n = 1;
    return VK_SUCCESS;
}
VkResult GetDeviceGroupPresentCapabilitiesKHR(VkDevice d, VkDeviceGroupPresentCapabilitiesKHR *c) {
    memset(c->presentMask, 0, sizeof c->presentMask);
    c->presentMask[0] = 1;
    c->modes = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR;
    return VK_SUCCESS;
}
VkResult GetDeviceGroupSurfacePresentModesKHR(VkDevice d, VkSurfaceKHR s, VkDeviceGroupPresentModeFlagsKHR *m) { *m = VK_DEVICE_GROUP_PRESENT_MODE_LOCAL_BIT_KHR; return VK_SUCCESS; }

// ---- swapchains -----------------------------------------------------------------------------

static void retire(struct swapchain *s) {
    if (!s->retired) lx_vulkan(GPU_LAYER_DESTROY, (uint64_t[]) {s->layer});
    s->retired = true;
}
static void destroy(struct swapchain *s) {
    if (s->layer) retire(s);
    if (s->asking) xcb_discard_reply(s->x, s->asked.sequence);
    if (s->buffer) wl_buffer_destroy(s->buffer);
    if (s->wl_surface) { wl_display_flush(((VkIcdSurfaceWayland *) s->surface)->display); wl_proxy_wrapper_destroy(s->wl_surface); }
    if (s->queue) wl_event_queue_destroy(s->queue);
    for (unsigned i = 0; i < s->count; i++) {
        if (s->image[i].fence) drv_destroy_fence(s->device, s->image[i].fence);
        if (s->image[i].image) drv_destroy_image(s->device, s->image[i].image);
        if (s->image[i].memory) drv_free(s->device, s->image[i].memory);
    }
    free(s);
}

VkResult CreateSwapchainKHR(VkDevice device, const VkSwapchainCreateInfoKHR *info, const VkAllocationCallbacks *a, VkSwapchainKHR *out) {
    struct swapchain *s = calloc(1, sizeof *s);
    if (!s) return VK_ERROR_OUT_OF_HOST_MEMORY;
    s->device = device;
    s->surface = (VkIcdSurfaceBase *) (uintptr_t) info->surface;
    s->extent = info->imageExtent;
    s->count = info->minImageCount < 3 ? 3 : info->minImageCount > MAX_IMAGES ? MAX_IMAGES : info->minImageCount;
    if (info->oldSwapchain) retire((struct swapchain *) (uintptr_t) info->oldSwapchain);
    VkImageCreateInfo image = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
        .extent = {info->imageExtent.width, info->imageExtent.height, 1}, .mipLevels = 1, .arrayLayers = info->imageArrayLayers,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = info->imageUsage | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = info->imageSharingMode, .queueFamilyIndexCount = info->queueFamilyIndexCount, .pQueueFamilyIndices = info->pQueueFamilyIndices,
    };
    VkImageFormatListCreateInfo list;
    if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR) {
        image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
        for (const VkBaseInStructure *n = info->pNext; n; n = n->pNext)
            if (n->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) { list = *(const VkImageFormatListCreateInfo *) n; list.pNext = NULL; image.pNext = &list; }
    }
    uint64_t images[MAX_IMAGES];
    VkResult r = VK_SUCCESS;
    for (unsigned i = 0; i < s->count && r >= 0; i++) {
        r = drv_create_image(device, &image, &s->image[i].image);
        if (r >= 0) r = drv_allocate(device, s->image[i].image, &s->image[i].memory);
        if (r >= 0) r = drv_create_fence(device, &s->image[i].fence);
        images[i] = H(s->image[i].image);
    }
    if (r >= 0) {
        // Frames that nobody sees only cost battery and heat, and Debian's Zink
        // forgets to ask for vsync, so everything keeps to the display's pace.
        const bool latest = getenv("LX_NO_VSYNC") && (info->presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR || info->presentMode == VK_PRESENT_MODE_MAILBOX_KHR);
        int id = (int) lx_vulkan(GPU_LAYER_CREATE, (uint64_t[]) {H(device), s->extent.width, s->extent.height, s->count, latest, H(images)});
        if (id > 0) s->layer = id;
        else r = VK_ERROR_INITIALIZATION_FAILED;
    }
    if (r >= 0) {
        bool ok = false;
        if (s->surface->platform == VK_ICD_WSI_PLATFORM_WAYLAND) ok = wayland_pattern(s, (void *) s->surface);
        else if ((s->x = xcb_of(s->surface, &s->window))) ok = x11_pattern(s);
        if (!ok) r = VK_ERROR_SURFACE_LOST_KHR;
    }
    TRACE("swapchain %ux%u format %d usage %#x mode %d images %u: %d, layer %u\n", s->extent.width, s->extent.height, info->imageFormat, info->imageUsage, info->presentMode, s->count, r, s->layer);
    if (r < 0) { destroy(s); return r; }
    *out = (VkSwapchainKHR) H(s);
    return VK_SUCCESS;
}
void DestroySwapchainKHR(VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks *a) { if (s) destroy((struct swapchain *) (uintptr_t) s); }

VkResult GetSwapchainImagesKHR(VkDevice d, VkSwapchainKHR swapchain, uint32_t *n, VkImage *out) {
    struct swapchain *s = (void *) (uintptr_t) swapchain;
    if (!out) { *n = s->count; return VK_SUCCESS; }
    if (*n > s->count) *n = s->count;
    for (uint32_t i = 0; i < *n; i++) out[i] = s->image[i].image;
    return *n < s->count ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult AcquireNextImageKHR(VkDevice d, VkSwapchainKHR swapchain, uint64_t timeout, VkSemaphore semaphore, VkFence fence, uint32_t *index) {
    struct swapchain *s = (void *) (uintptr_t) swapchain;
    if (s->retired || s->resized) return VK_ERROR_OUT_OF_DATE_KHR;
    VkResult r = (VkResult) lx_vulkan(GPU_LAYER_ACQUIRE, (uint64_t[]) {s->layer, timeout, H(semaphore), H(fence), H(index)});
    TRACE("acquire layer %u timeout %llu: %d image %u\n", s->layer, (unsigned long long) timeout, r, *index);
    return r;
}
VkResult AcquireNextImage2KHR(VkDevice d, const VkAcquireNextImageInfoKHR *i, uint32_t *index) {
    return AcquireNextImageKHR(d, i->swapchain, i->timeout, i->semaphore, i->fence, index);
}

VkResult QueuePresentKHR(VkQueue queue, const VkPresentInfoKHR *p) {
    VkResult all = VK_SUCCESS;
    for (uint32_t k = 0; k < p->swapchainCount; k++) {
        struct swapchain *s = (void *) (uintptr_t) p->pSwapchains[k];
        const uint32_t i = p->pImageIndices[k];
        // The fence tells the app when the image is finished.
        VkPipelineStageFlags stages[p->waitSemaphoreCount + 1];
        for (uint32_t w = 0; w < p->waitSemaphoreCount; w++) stages[w] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = k ? 0 : p->waitSemaphoreCount,
            .pWaitSemaphores = p->pWaitSemaphores, .pWaitDstStageMask = stages};
        VkResult r = s->retired ? VK_ERROR_OUT_OF_DATE_KHR : drv_submit(queue, &submit, s->image[i].fence);
        if (r >= 0) r = (VkResult) lx_vulkan(GPU_LAYER_PRESENT, (uint64_t[]) {s->layer, i, H(s->image[i].fence)});
        if (r >= 0) { show(s); if (s->resized) r = VK_ERROR_OUT_OF_DATE_KHR; }
        TRACE("present layer %u image %u: %d\n", s->layer, i, r);
        if (p->pResults) p->pResults[k] = r;
        if (r < 0 && all >= 0) all = r;
    }
    return all;
}
