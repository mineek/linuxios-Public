// A headless display for development. LX_SIZE=WxH@SCALE sets the screen,
// LX_SHOT is a BMP file rewritten on request, and LX_INPUT a FIFO with
// commands, one per line:
//   shot | tap X Y | down ID X Y | move ID X Y | up ID | key CODE | text ... |
//   size W H SCALE | quit
// Coordinates are pixels. LX_GPU is the path of the Vulkan driver.
#include <mach/mach.h>
#include <math.h>
#include <sys/mman.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "fs/lxdisplay.h"
#include "gpu/gpu.h"
#include "gpu/layers.h"
#include "native/late.h"
#include "native/sign.h"

static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
static uint32_t *screen;
static unsigned width, height, frames;
static atomic_bool wants_frame;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void present(const void *pixels, const struct lx_present *p) {
    pthread_mutex_lock(&m);
    if (width != p->width || height != p->height) {
        free(screen);
        width = p->width; height = p->height;
        screen = calloc(width * height, 4);
        for (unsigned y = 0; y < height; y++) memcpy(screen + y * width, (char *) pixels + y * p->stride, width * 4);
    } else for (unsigned i = 0; i < p->nrects; i++) {
        struct lx_rect r = p->rects[i];
        for (int y = r.y; y < r.y + r.h; y++)
            memcpy(screen + y * width + r.x, (char *) pixels + y * p->stride + r.x * 4, r.w * 4);
    }
    if (getenv("LX_CHECK")) {
        unsigned wrong = 0, x0 = -1, y0 = -1;
        for (unsigned y = 0; y < height; y++) for (unsigned x = 0; x < width; x++)
            if ((screen[y * width + x] ^ ((uint32_t *) ((char *) pixels + y * p->stride))[x]) & 0xffffff)
                if (!wrong++) x0 = x, y0 = y;
        if (wrong) fprintf(stderr, "LX damage misses %u pixels, first %u,%u; %u rects, first %d,%d %dx%d\n", wrong, x0, y0, p->nrects,
            p->rects[0].x, p->rects[0].y, p->rects[0].w, p->rects[0].h);
    }
    if (!frames++) fprintf(stderr, "LX first frame %ux%u at %.2f\n", width, height, now());
    lx_layers_locate(pixels, p->width, p->height, p->stride);
    pthread_mutex_unlock(&m);
    atomic_store(&wants_frame, true);
}

static void stage(enum lx_stage s) { fprintf(stderr, "LX stage %d at %.2f\n", s, now()); }
static void keyboard(bool on) { fprintf(stderr, "LX keyboard %d\n", on); }

static size_t audio(const void *pcm, size_t size) {
    static size_t total, sound;
    for (size_t i = 0; i < size / 2; i++) sound += ((const int16_t *) pcm)[i] != 0;
    if (total / 192000 != (total + size) / 192000) fprintf(stderr, "LX audio: %zu s, %zu samples not silent\n", (total + size) / 192000, sound);
    total += size;
    usleep(size * 1000000ull / 192000);
    return size;
}

static void *ticker(void *arg) {
    const int hz = getenv("LX_HZ") ? atoi(getenv("LX_HZ")) : 60;
    for (;;) {
        usleep(1000000 / hz);
        lx_layers_vsync();
        if (atomic_exchange(&wants_frame, false)) lx_post(&(struct lx_event) {.type = LX_EV_FRAME});
    }
    return arg;
}

// Puts the swapchains into a copy of the screen, as the app's shader does.
extern void *objc_msgSend(void), *sel_registerName(const char *);
static uint32_t *composed(void) {
    struct { uint64_t x, y, z, w, h, d; } region = {.d = 1};
    struct lx_layer_frame f[LX_LAYERS];
    unsigned n = lx_layers_get(f);
    uint32_t *out = malloc((size_t) width * height * 4);
    memcpy(out, screen, (size_t) width * height * 4);
    for (unsigned k = 0; k < n; k++) {
        uint32_t *image = calloc(f[k].width * f[k].height, 4);
        region.w = f[k].width; region.h = f[k].height;
        ((void (*)(void *, void *, void *, uint64_t, void *, uint64_t)) objc_msgSend)(f[k].texture,
            sel_registerName("getBytes:bytesPerRow:fromRegion:mipmapLevel:"), image, f[k].width * 4, &region, 0);
        uint64_t format = ((uint64_t (*)(void *, void *)) objc_msgSend)(f[k].texture, sel_registerName("pixelFormat"));
        unsigned drawn = 0;
        for (unsigned y = 0; y < height; y++) for (unsigned x = 0; x < width; x++) {
            int u = floor((x + 0.5 - f[k].x) / f[k].scale_x), v = floor((y + 0.5 - f[k].y) / f[k].scale_y);
            if (u < 0 || v < 0 || u >= (int) f[k].width || v >= (int) f[k].height) continue;
            if ((screen[y * width + x] & 0xffffff) != lx_tile_color(f[k].id, u / LX_TILE, v / LX_TILE)) continue;
            uint32_t c = image[v * f[k].width + u];
            if (format == 70 || format == 71) c = (c & 0xff00) | (c & 0xff) << 16 | (c >> 16 & 0xff);   // RGBA8Unorm
            out[y * width + x] = c;
            drawn++;
        }
        fprintf(stderr, "LX layer %u: %ux%u at %.1f,%.1f scale %.3f,%.3f, %u pixels\n", f[k].id, f[k].width, f[k].height,
            f[k].x, f[k].y, f[k].scale_x, f[k].scale_y, drawn);
        free(image);
    }
    lx_layers_put(f, n);
    return out;
}

static void shot(void) {
    const char *path = getenv("LX_SHOT");
    pthread_mutex_lock(&m);
    if (path && screen) {
        uint8_t h[54] = {'B', 'M'};
        *(uint32_t *) (h + 2) = 54 + width * height * 4;
        *(uint32_t *) (h + 10) = 54; *(uint32_t *) (h + 14) = 40;
        *(int32_t *) (h + 18) = width; *(int32_t *) (h + 22) = -(int32_t) height;
        *(uint16_t *) (h + 26) = 1; *(uint16_t *) (h + 28) = 32;
        char tmp[1024];
        snprintf(tmp, sizeof tmp, "%s.new", path);
        FILE *f = fopen(tmp, "w");
        if (f) { fwrite(h, 1, 54, f); uint32_t *all = composed(); fwrite(all, 4, width * height, f); free(all); fclose(f); rename(tmp, path); }
    }
    fprintf(stderr, "LX shot, %u frames, at %.2f\n", frames, now());
    pthread_mutex_unlock(&m);
}

static void touch(int type, int id, double x, double y) {
    lx_post(&(struct lx_event) {.type = type, .id = id, .a = x * 64, .b = y * 64});
    lx_post(&(struct lx_event) {.type = LX_EV_TOUCH_FRAME});
}

static void *control(void *path) {
    for (;;) {
        FILE *f = fopen(path, "r");
        if (!f) return NULL;
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\n")] = 0;
            double a, b, c;
            int id;
            if (!strcmp(line, "shot")) shot();
            else if (!strcmp(line, "quit")) _exit(0);
            else if (sscanf(line, "tap %lf %lf", &a, &b) == 2) {
                touch(LX_EV_TOUCH_DOWN, 0, a, b); usleep(60000); touch(LX_EV_TOUCH_UP, 0, a, b);
            } else if (sscanf(line, "down %d %lf %lf", &id, &a, &b) == 3) touch(LX_EV_TOUCH_DOWN, id, a, b);
            else if (sscanf(line, "move %d %lf %lf", &id, &a, &b) == 3) touch(LX_EV_TOUCH_MOVE, id, a, b);
            else if (sscanf(line, "up %d", &id) == 1) touch(LX_EV_TOUCH_UP, id, 0, 0);
            else if (sscanf(line, "key %d", &id) == 1) {
                lx_post(&(struct lx_event) {.type = LX_EV_KEY, .a = id, .b = 1});
                lx_post(&(struct lx_event) {.type = LX_EV_KEY, .a = id, .b = 0});
            } else if (!strcmp(line, "enter")) lx_post(&(struct lx_event) {.type = LX_EV_ENTER});
            else if (!strncmp(line, "text ", 5)) lx_post_text(line + 5);
            else if (sscanf(line, "size %lf %lf %lf", &a, &b, &c) == 3) lx_configure(a, b, c * 120, 60000, true);
        }
        fclose(f);
    }
}

// LX_VA=GB models the address space of an iOS app. That is the 2 GB below the
// system's shared region and some more above it: 5.4 GB, or 1.4 on devices with
// 3 GB of memory. On macOS the next usable range begins at 448 GB.
static void limit_addresses(double size) {
    vm_address_t at = (448ul << 30) + ((vm_address_t) (size * (1 << 30)) & ~0x3ffful), end = 1ul << 39;
    while (at < end) {
        vm_address_t next = at;
        vm_size_t len = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t n = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object;
        if (vm_region_64(mach_task_self(), &next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &n, &object) || next > end) next = end;
        if (next > at) vm_map(mach_task_self(), &at, next - at, 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE, VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_NONE);
        at = next + len;
        if (!len) break;
    }
}

void lx_cli_init(void) {
    gpu_init(getenv("LX_GPU"));             // libvulkan_kosmickrisp.dylib
    if (getenv("LX_LATE")) late_init(getenv("LX_LATE"), sign_macho);   // directory for translated programs
    if (getenv("LX_VA")) limit_addresses(atof(getenv("LX_VA")));
    static const struct lx_host host = {.present = present, .stage = stage, .keyboard = keyboard, .audio = audio};
    lx_display_init(&host);
    unsigned w = 1280, h = 800; double scale = 1;
    if (getenv("LX_SIZE")) sscanf(getenv("LX_SIZE"), "%ux%u@%lf", &w, &h, &scale);
    lx_configure(w, h, scale * 120, 60000, true);
    pthread_t t;
    pthread_create(&t, NULL, ticker, NULL);
    if (getenv("LX_INPUT")) pthread_create(&t, NULL, control, getenv("LX_INPUT"));
}
