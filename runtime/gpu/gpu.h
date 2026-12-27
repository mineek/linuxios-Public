// The guest's Vulkan driver, host side.
//
// libvulkan_linuxios.so in the guest (rootfs/src/vulkan) makes one system call
// per Vulkan command, and the host's own driver (Mesa's KosmicKrisp, Vulkan
// on Metal) carries it out. Precompiled guest processes are identity mapped,
// so handles, structures and mapped memory are used by both sides as they are.
#ifndef GPU_H
#define GPU_H
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
struct mem;

#define GPU_SYSCALL 0x4c58                 // x0 command or one of these, x1 its arguments
enum {
    GPU_OPEN = 0x10000,                    // a byte per command, set if it exists
    // Swapchains (gpu/layers.h). Results are VkResults, or a layer's id.
    GPU_LAYER_CREATE,                      // device, width, height, count, mode, images
    GPU_LAYER_ACQUIRE,                     // id, timeout, semaphore, fence, index
    GPU_LAYER_PRESENT,                     // id, index, fence
    GPU_LAYER_DESTROY,                     // id
};

void gpu_init(const char *driver);         // path of libvulkan_kosmickrisp.dylib, loaded when first used
uint64_t gpu_call(uint64_t command, uint64_t args);
void gpu_process_gone(struct mem *mem);    // frees what the process left; before its memory goes
void gpu_pause(bool pause);                // around the time in the background, where iOS forbids using the GPU
bool gpu_paused(void);
bool gpu_handle_signal(int sig, void *context);
#endif
