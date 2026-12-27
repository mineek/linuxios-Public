// Swapchains. The images of a guest's swapchain go straight to the screen:
// what the guest gives its window system is a still picture, a pattern that no
// real program draws. The app looks for that pattern in the desktop's frame,
// which tells where the window is, and puts the swapchain's image there,
// pixel for pixel wherever the pattern is really visible. So menus and other
// windows can cover it, and a new image costs the desktop nothing.
#ifndef GPU_LAYERS_H
#define GPU_LAYERS_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The pattern: squares of LX_TILE pixels, each telling the swapchain and its
// place. As dark as possible, since it shows for a moment before the first image.
#define LX_TILE 64
#define LX_LAYERS 16                       // ids 1 to 15
static inline uint32_t lx_tile_color(unsigned id, unsigned tx, unsigned ty) {   // XRGB
    return (tx & 31) << 16 | (ty & 31) << 8 | (ty >> 5 & 1) << 5 | (tx >> 5 & 1) << 4 | (id & 15);
}

struct lx_layer_frame {
    unsigned id, image;
    void *texture;                         // id<MTLTexture>, not retained
    unsigned width, height;                // of the swapchain, as the pattern counts
    double x, y, scale_x, scale_y;         // where its corner is in the desktop's frame, and frame pixels per own pixel
};
// Every refresh of the display: the next image's turn. True if anything visible changed.
bool lx_layers_vsync(void);
// Look for the patterns in a new desktop frame (BGRX).
void lx_layers_locate(const void *pixels, unsigned width, unsigned height, unsigned stride);
bool lx_layers_any(void);
// The visible images. They stay untouched until they are put back.
unsigned lx_layers_get(struct lx_layer_frame frames[LX_LAYERS]);
void lx_layers_put(const struct lx_layer_frame *frames, unsigned count);

// ---- for gpu.c
struct mem;
enum { LAYER_FIFO, LAYER_LATEST };
struct layer_driver {
    void *(*texture)(uint64_t image);
    int (*signal)(uint64_t device, uint64_t semaphore, uint64_t fence);
    int (*wait)(uint64_t device, uint32_t count, const uint64_t *fences, uint32_t all, uint64_t timeout);
    int (*reset)(uint64_t device, uint32_t count, const uint64_t *fences);
};
void layers_init(const struct layer_driver *driver);
int layer_create(struct mem *owner, uint64_t device, unsigned width, unsigned height, unsigned count, int mode, const uint64_t *images);
int layer_acquire(struct mem *owner, unsigned id, uint64_t timeout, uint64_t semaphore, uint64_t fence, uint32_t *index, bool (*ending)(void));
int layer_present(struct mem *owner, unsigned id, unsigned image, uint64_t fence);
void layer_destroy(struct mem *owner, unsigned id);
void layers_process_gone(struct mem *owner);
#endif
