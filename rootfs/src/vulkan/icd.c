// libvulkan_linuxios.so: the Vulkan driver of programs in here. The work is
// done by the driver in the app (runtime/gpu/gpu.c), which sees the same
// addresses, so a call is one system call with a pointer to its arguments.
// Only extensions, swapchains and what belongs to them are handled here.
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "wsi.h"

static inline uint64_t as_bits(float f) { uint32_t w; memcpy(&w, &f, 4); return w; }
#include "vk_calls.inc"
#define EXPORT __attribute__((visibility("default")))
#define COUNT(a) (sizeof (a) / sizeof *(a))

// Called by the handwritten parts with real types.
#define H(x) ((uint64_t) (uintptr_t) (x))

static uint8_t have[VK_CALLS];
static bool opened;
static void open_once(void) { uint64_t r = lx_vulkan(GPU_OPEN, (uint64_t *) have); opened = (int64_t) r == 0; }
static bool open_driver(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_once);
    return opened;
}

// ---- extensions ----------------------------------------------------------------------

// Callbacks into the guest cannot work, and the rest is the Mac's business.
static const char *const hidden[] = {
    "VK_EXT_debug_report", "VK_EXT_debug_utils", "VK_EXT_metal_surface", "VK_EXT_headless_surface", "VK_KHR_surface",
    "VK_KHR_get_surface_capabilities2", "VK_KHR_surface_maintenance1", "VK_EXT_surface_maintenance1", "VK_KHR_surface_protected_capabilities",
    "VK_EXT_swapchain_colorspace", "VK_KHR_swapchain", "VK_KHR_swapchain_maintenance1", "VK_EXT_swapchain_maintenance1",
    "VK_KHR_swapchain_mutable_format", "VK_EXT_external_memory_metal", "VK_EXT_metal_objects", "VK_KHR_present_id", "VK_KHR_present_id2",
    "VK_KHR_present_wait", "VK_KHR_present_wait2", "VK_EXT_present_mode_fifo_latest_ready", "VK_KHR_present_mode_fifo_latest_ready",
    "VK_KHR_incremental_present", "VK_EXT_hdr_metadata", "VK_KHR_display", "VK_KHR_portability_subset", "VK_KHR_portability_enumeration",
    "VK_EXT_present_timing", "VK_EXT_device_memory_report",
};
static const VkExtensionProperties own_instance[] = {
    {"VK_KHR_surface", 25}, {"VK_KHR_get_surface_capabilities2", 1}, {"VK_KHR_wayland_surface", 6}, {"VK_KHR_xcb_surface", 6}, {"VK_KHR_xlib_surface", 6},
};
static const VkExtensionProperties own_device[] = {{"VK_KHR_swapchain", 70}, {"VK_KHR_swapchain_mutable_format", 1}};

static bool is_hidden(const char *name) {
    for (unsigned i = 0; i < COUNT(hidden); i++) if (!strcmp(name, hidden[i])) return true;
    return false;
}
static bool is_own(const char *name, const VkExtensionProperties *own, unsigned n) {
    for (unsigned i = 0; i < n; i++) if (!strcmp(name, own[i].extensionName)) return true;
    return false;
}

static VkResult list(VkPhysicalDevice device, const VkExtensionProperties *own, unsigned nown, uint32_t *count, VkExtensionProperties *out) {
    uint32_t n = 0;
    VkResult r = device ? vk_EnumerateDeviceExtensionProperties(H(device), 0, H(&n), 0) : vk_EnumerateInstanceExtensionProperties(0, H(&n), 0);
    VkExtensionProperties *all = r < 0 ? NULL : malloc((n + 1) * sizeof *all);
    if (!all) return r < 0 ? r : VK_ERROR_OUT_OF_HOST_MEMORY;
    r = device ? vk_EnumerateDeviceExtensionProperties(H(device), 0, H(&n), H(all)) : vk_EnumerateInstanceExtensionProperties(0, H(&n), H(all));
    uint32_t total = 0;
    r = VK_SUCCESS;
    for (uint32_t i = 0; i < n + nown; i++) {
        const VkExtensionProperties *e = i < n ? &all[i] : &own[i - n];
        if (i < n && is_hidden(e->extensionName)) continue;
        if (out && total == *count) { r = VK_INCOMPLETE; break; }
        if (out) out[total] = *e;
        total++;
    }
    *count = total;
    free(all);
    return r;
}
static VKAPI_ATTR VkResult VKAPI_CALL EnumerateInstanceExtensionProperties(const char *layer, uint32_t *n, VkExtensionProperties *p) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    if (!open_driver()) { *n = 0; return VK_SUCCESS; }
    return list(NULL, own_instance, COUNT(own_instance), n, p);
}
static VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceExtensionProperties(VkPhysicalDevice d, const char *layer, uint32_t *n, VkExtensionProperties *p) {
    if (layer) return VK_ERROR_LAYER_NOT_PRESENT;
    return list(d, own_device, COUNT(own_device), n, p);
}
static VKAPI_ATTR VkResult VKAPI_CALL EnumerateInstanceLayerProperties(uint32_t *n, VkLayerProperties *p) { *n = 0; return VK_SUCCESS; }
static VKAPI_ATTR VkResult VKAPI_CALL EnumerateDeviceLayerProperties(VkPhysicalDevice d, uint32_t *n, VkLayerProperties *p) { *n = 0; return VK_SUCCESS; }

static VKAPI_ATTR VkResult VKAPI_CALL CreateInstance(const VkInstanceCreateInfo *info, const VkAllocationCallbacks *a, VkInstance *instance) {
    if (!open_driver()) return VK_ERROR_INITIALIZATION_FAILED;
    const char *names[info->enabledExtensionCount + 1];
    VkInstanceCreateInfo i = *info;
    i.pNext = NULL; i.enabledLayerCount = 0; i.ppEnabledExtensionNames = names; i.enabledExtensionCount = 0;
    i.flags = 0;
    for (uint32_t k = 0; k < info->enabledExtensionCount; k++) {
        const char *n = info->ppEnabledExtensionNames[k];
        if (!is_hidden(n) && !is_own(n, own_instance, COUNT(own_instance))) names[i.enabledExtensionCount++] = n;
    }
    return vk_CreateInstance(H(&i), 0, H(instance));
}

static VKAPI_ATTR VkResult VKAPI_CALL CreateDevice(VkPhysicalDevice d, const VkDeviceCreateInfo *info, const VkAllocationCallbacks *a, VkDevice *device) {
    const char *names[info->enabledExtensionCount + 1];
    VkDeviceCreateInfo i = *info;
    i.ppEnabledExtensionNames = names; i.enabledExtensionCount = 0; i.enabledLayerCount = 0;
    for (uint32_t k = 0; k < info->enabledExtensionCount; k++) {
        const char *n = info->ppEnabledExtensionNames[k];
        if (!is_own(n, own_device, COUNT(own_device))) names[i.enabledExtensionCount++] = n;
    }
    return vk_CreateDevice(H(d), H(&i), 0, H(device));
}

// ---- lookup ----------------------------------------------------------------------------

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name);
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name);
static const struct { const char *name; void *function; bool physical; } own[] = {
#define F(x) {"vk" #x, x, false}
#define P(x) {"vk" #x, x, true}
    F(GetInstanceProcAddr), F(GetDeviceProcAddr), F(EnumerateInstanceExtensionProperties), F(EnumerateInstanceLayerProperties),
    F(CreateInstance), P(EnumerateDeviceExtensionProperties), P(EnumerateDeviceLayerProperties), P(CreateDevice),
    P(GetPhysicalDeviceSurfaceSupportKHR), P(GetPhysicalDeviceSurfaceCapabilitiesKHR), P(GetPhysicalDeviceSurfaceCapabilities2KHR),
    P(GetPhysicalDeviceSurfaceFormatsKHR), P(GetPhysicalDeviceSurfaceFormats2KHR), P(GetPhysicalDeviceSurfacePresentModesKHR),
    P(GetPhysicalDeviceWaylandPresentationSupportKHR), P(GetPhysicalDeviceXcbPresentationSupportKHR), P(GetPhysicalDeviceXlibPresentationSupportKHR),
    P(GetPhysicalDevicePresentRectanglesKHR),
    F(GetDeviceGroupPresentCapabilitiesKHR), F(GetDeviceGroupSurfacePresentModesKHR),
    F(CreateSwapchainKHR), F(DestroySwapchainKHR), F(GetSwapchainImagesKHR), F(AcquireNextImageKHR), F(AcquireNextImage2KHR), F(QueuePresentKHR),
};
static void *find(const char *name, bool *physical) {
    for (unsigned i = 0; i < COUNT(own); i++) if (!strcmp(own[i].name, name)) { *physical = own[i].physical; return own[i].function; }
    size_t lo = 0, hi = COUNT(vk_table);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        int c = strcmp(vk_table[mid].name, name);
        if (!c) { *physical = vk_table[mid].physical; return open_driver() && have[vk_table[mid].index] ? vk_table[mid].function : NULL; }
        if (c < 0) lo = mid + 1; else hi = mid;
    }
    *physical = false;
    return NULL;
}
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetInstanceProcAddr(VkInstance instance, const char *name) { bool p; return (PFN_vkVoidFunction) find(name, &p); }
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL GetDeviceProcAddr(VkDevice device, const char *name) { bool p; return (PFN_vkVoidFunction) find(name, &p); }

EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) { return GetInstanceProcAddr(instance, name); }
EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *name) {
    bool physical;
    void *f = find(name, &physical);
    return physical ? (PFN_vkVoidFunction) f : NULL;
}
EXPORT VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *version) {
    if (*version > 5) *version = 5;
    return VK_SUCCESS;
}

// ---- for wsi.c -------------------------------------------------------------------------

VkResult drv_create_image(VkDevice d, const VkImageCreateInfo *i, VkImage *out) { return vk_CreateImage(H(d), H(i), 0, H(out)); }
void drv_destroy_image(VkDevice d, VkImage i) { vk_DestroyImage(H(d), H(i), 0); }
VkResult drv_allocate(VkDevice d, VkImage image, VkDeviceMemory *out) {
    VkMemoryRequirements need;
    vk_GetImageMemoryRequirements(H(d), H(image), H(&need));
    VkMemoryDedicatedAllocateInfo own = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = image};
    VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &own, .allocationSize = need.size,
        .memoryTypeIndex = __builtin_ctz(need.memoryTypeBits)};
    VkResult r = vk_AllocateMemory(H(d), H(&info), 0, H(out));
    return r < 0 ? r : vk_BindImageMemory(H(d), H(image), H(*out), 0);
}
void drv_free(VkDevice d, VkDeviceMemory m) { vk_FreeMemory(H(d), H(m), 0); }
VkResult drv_create_fence(VkDevice d, VkFence *out) {
    VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    return vk_CreateFence(H(d), H(&info), 0, H(out));
}
void drv_destroy_fence(VkDevice d, VkFence f) { vk_DestroyFence(H(d), H(f), 0); }
VkResult drv_submit(VkQueue q, const VkSubmitInfo *s, VkFence f) { return vk_QueueSubmit(H(q), 1, H(s), H(f)); }
