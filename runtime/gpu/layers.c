#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "debug.h"
#include "gpu/gpu.h"
#include "gpu/layers.h"

#define IMAGES 8
#define LOST -4                            // VK_ERROR_DEVICE_LOST
enum state { FREE, ACQUIRED, QUEUED /* the GPU may still draw it */, READY, SHOWN };

struct layer {
    bool used, closing, failed;
    struct mem *owner;
    uint64_t device;
    unsigned width, height, count;
    int mode;
    struct { enum state state; void *texture; uint64_t fence; unsigned readers; } image[IMAGES];
    unsigned order[IMAGES], norder;        // presented and not shown yet, oldest first
    int current;                           // image on the screen, or -1
    bool visible;
    double x, y, sx, sy;
    pthread_t waiter;
};
static struct layer layers[LX_LAYERS];
static unsigned count;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static struct layer_driver driver;

void layers_init(const struct layer_driver *d) { driver = *d; }

static struct layer *get(struct mem *owner, unsigned id) {
    return id && id < LX_LAYERS && layers[id].used && !layers[id].closing && layers[id].owner == owner ? &layers[id] : NULL;
}

// Images are presented before the GPU has finished them.
static void *waiter(void *arg) {
    struct layer *l = arg;
#ifdef __APPLE__
    pthread_setname_np("swapchain");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    pthread_mutex_lock(&lock);
    for (;;) {
        unsigned i, at;
        for (at = 0; at < l->norder && l->image[l->order[at]].state != QUEUED; at++) {}
        if (at == l->norder) {
            if (l->closing) break;
            pthread_cond_wait(&changed, &lock);
            continue;
        }
        i = l->order[at];
        uint64_t fence = l->image[i].fence;
        pthread_mutex_unlock(&lock);
        int r;
        for (int tries = 0; (r = driver.wait(l->device, 1, &fence, 1, 1000000000)) == 2 && tries < 10; tries += !gpu_paused()) {}
        if (r == 0) driver.reset(l->device, 1, &fence);
        pthread_mutex_lock(&lock);
        l->image[i].state = READY;
        if (r) l->failed = true;
        while (l->mode == LAYER_LATEST && l->order[0] != i) {   // overtaken
            l->image[l->order[0]].state = FREE;
            memmove(l->order, l->order + 1, --l->norder * sizeof *l->order);
        }
        pthread_cond_broadcast(&changed);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

int layer_create(struct mem *owner, uint64_t device, unsigned width, unsigned height, unsigned n, int mode, const uint64_t *images) {
    if (n > IMAGES || !driver.texture) return -1;
    pthread_mutex_lock(&lock);
    unsigned id = 1;
    while (id < LX_LAYERS && layers[id].used) id++;
    if (id == LX_LAYERS) { pthread_mutex_unlock(&lock); return -1; }
    struct layer *l = &layers[id];
    *l = (struct layer) {.used = true, .owner = owner, .device = device, .width = width, .height = height, .count = n, .mode = mode, .current = -1};
    for (unsigned i = 0; i < n; i++) l->image[i].texture = driver.texture(images[i]);
    if (pthread_create(&l->waiter, NULL, waiter, l)) { l->used = false; id = -1; }
    else count++;
    pthread_mutex_unlock(&lock);
    return (int) id;
}

static void release_if_done(struct layer *l, unsigned i) {
    if ((int) i != l->current && l->image[i].state == SHOWN && !l->image[i].readers) {
        l->image[i].state = FREE;
        pthread_cond_broadcast(&changed);
    }
}

int layer_acquire(struct mem *owner, unsigned id, uint64_t timeout, uint64_t semaphore, uint64_t fence, uint32_t *index, bool (*ending)(void)) {
    struct timespec now, end;
    clock_gettime(CLOCK_REALTIME, &now);
    uint64_t until = timeout > 1000000000000000000ull ? UINT64_MAX : now.tv_sec * 1000000000ull + now.tv_nsec + timeout;
    pthread_mutex_lock(&lock);
    struct layer *l;
    int r = LOST;
    while ((l = get(owner, id)) && !l->failed) {
        for (unsigned i = 0; i < l->count; i++)
            if (l->image[i].state == FREE) {
                l->image[i].state = ACQUIRED;
                pthread_mutex_unlock(&lock);
                *index = i;
                return driver.signal(l->device, semaphore, fence);
            }
        if (!timeout) { r = 1; break; }    // VK_NOT_READY
        if (ending()) break;
        clock_gettime(CLOCK_REALTIME, &now);
        uint64_t t = now.tv_sec * 1000000000ull + now.tv_nsec;
        if (t >= until) { r = 2; break; }  // VK_TIMEOUT
        t = until - t < 50000000 ? until : t + 50000000;
        end.tv_sec = t / 1000000000; end.tv_nsec = t % 1000000000;
        pthread_cond_timedwait(&changed, &lock, &end);
    }
    pthread_mutex_unlock(&lock);
    return r;
}

int layer_present(struct mem *owner, unsigned id, unsigned i, uint64_t fence) {
    pthread_mutex_lock(&lock);
    struct layer *l = get(owner, id);
    int r = LOST;
    if (l && !l->failed && i < l->count && l->image[i].state == ACQUIRED) {
        l->image[i].state = QUEUED;
        l->image[i].fence = fence;
        l->order[l->norder++] = i;
        pthread_cond_broadcast(&changed);
        r = 0;
    }
    pthread_mutex_unlock(&lock);
    return r;
}

static void close_layer(struct layer *l) {     // under lock
    l->closing = true;
    l->visible = false;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
    pthread_join(l->waiter, NULL);
    pthread_mutex_lock(&lock);
    for (;;) {
        unsigned readers = 0;
        for (unsigned i = 0; i < l->count; i++) readers += l->image[i].readers;
        if (!readers) break;
        pthread_cond_wait(&changed, &lock);
    }
    l->used = false;
    count--;
}
void layer_destroy(struct mem *owner, unsigned id) {
    pthread_mutex_lock(&lock);
    struct layer *l = get(owner, id);
    if (l) close_layer(l);
    pthread_mutex_unlock(&lock);
}
void layers_process_gone(struct mem *owner) {
    pthread_mutex_lock(&lock);
    for (unsigned id = 1; id < LX_LAYERS; id++) if (get(owner, id)) close_layer(&layers[id]);
    pthread_mutex_unlock(&lock);
}

// ---- the display's side ----------------------------------------------------------

bool lx_layers_any(void) { return __atomic_load_n(&count, __ATOMIC_RELAXED) != 0; }

bool lx_layers_vsync(void) {
    if (!lx_layers_any()) return false;
    bool news = false;
    pthread_mutex_lock(&lock);
    for (unsigned id = 1; id < LX_LAYERS; id++) {
        struct layer *l = &layers[id];
        if (!l->used || l->closing) continue;
        unsigned ready = 0;
        while (ready < l->norder && l->image[l->order[ready]].state == READY) ready++;
        if (!ready) continue;
        unsigned take = l->mode == LAYER_FIFO ? 1 : ready;
        int old = l->current;
        for (unsigned k = 0; k < take; k++) {
            unsigned i = l->order[k];
            l->image[i].state = SHOWN;
            l->current = i;
            if (k + 1 < take) { l->current = -1; release_if_done(l, i); }
        }
        l->norder -= take;
        memmove(l->order, l->order + take, l->norder * sizeof *l->order);
        if (old >= 0) release_if_done(l, old);
        news |= l->visible;
    }
    pthread_mutex_unlock(&lock);
    return news;
}

unsigned lx_layers_get(struct lx_layer_frame *f) {
    unsigned n = 0;
    if (!lx_layers_any()) return 0;
    pthread_mutex_lock(&lock);
    for (unsigned id = 1; id < LX_LAYERS; id++) {
        struct layer *l = &layers[id];
        if (!l->used || l->closing || !l->visible || l->current < 0 || !l->image[l->current].texture) continue;
        l->image[l->current].readers++;
        f[n++] = (struct lx_layer_frame) {id, l->current, l->image[l->current].texture, l->width, l->height, l->x, l->y, l->sx, l->sy};
    }
    pthread_mutex_unlock(&lock);
    return n;
}
void lx_layers_put(const struct lx_layer_frame *f, unsigned n) {
    if (!n) return;
    pthread_mutex_lock(&lock);
    for (unsigned k = 0; k < n; k++) {
        struct layer *l = &layers[f[k].id];
        l->image[f[k].image].readers--;
        release_if_done(l, f[k].image);
    }
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&lock);
}

// ---- finding a window --------------------------------------------------------------

struct view { const char *p; unsigned w, h, stride; };
static uint32_t at(const struct view *v, int x, int y) { return ((const uint32_t *) (v->p + (size_t) y * v->stride))[x] & 0xffffff; }
struct hit { int x, y, tx, ty; };

// The place of an edge between two squares, going from a hit in steps of dx, dy.
static bool edge(const struct view *v, unsigned id, struct hit h, int dx, int dy, double *place) {
    const uint32_t here = lx_tile_color(id, h.tx, h.ty);
    if ((dx < 0 && !h.tx) || (dy < 0 && !h.ty)) return false;
    const uint32_t next = lx_tile_color(id, h.tx + dx, h.ty + dy);
    int x = h.x, y = h.y, last = 0;
    for (int i = 1; i < LX_TILE * 4; i++) {
        x += dx; y += dy;
        if (x < 0 || y < 0 || x >= (int) v->w || y >= (int) v->h) return false;
        uint32_t c = at(v, x, y);
        if (c == here) { if (last != i - 1) return false; last = i; }
        else if (c == next) {              // scaling can blend a few pixels between the two
            double mid = (last + i) / 2.0 + 0.5;
            *place = dx ? (dx > 0 ? h.x + mid : h.x + 1 - mid) : (dy > 0 ? h.y + mid : h.y + 1 - mid);
            return true;
        } else if (i - last > 4) return false;
    }
    return false;
}

static bool solve(const struct view *v, unsigned id, struct hit lo, struct hit hi, bool across, unsigned size, bool known, double *origin, double *scale) {
    const int dx = across, dy = !across;
    double a, b;
    int i = (across ? lo.tx : lo.ty) + 1, j = across ? hi.tx : hi.ty;
    bool have_a = edge(v, id, lo, dx, dy, &a), have_b = edge(v, id, hi, -dx, -dy, &b);
    if (have_a && have_b && j > i) *scale = (b - a) / ((j - i) * LX_TILE);
    else if (!have_a && !have_b) {         // one square is all there is to see
        // Where it was before may still fit.
        const double u = ((across ? lo.x : lo.y) + 0.5 - *origin) / *scale / LX_TILE, w = ((across ? hi.x : hi.y) + 0.5 - *origin) / *scale / LX_TILE;
        if (known && floor(u) == i - 1 && floor(w) == j) return true;
        int p = across ? lo.x : lo.y, q = p, max = across ? v->w : v->h;
        uint32_t c = at(v, lo.x, lo.y);
        while (p > 0 && at(v, across ? p - 1 : lo.x, across ? lo.y : p - 1) == c) p--;
        while (q + 1 < max && at(v, across ? q + 1 : lo.x, across ? lo.y : q + 1) == c) q++;
        *scale = size <= LX_TILE ? (double) (q + 1 - p) / size : *scale > 0 ? *scale : 1;
        *origin = p - (i - 1) * LX_TILE * *scale;
        return true;
    } else if (*scale <= 0) *scale = 1;
    if (*scale > 0.98 && *scale < 1.02 && size < 2000) *scale = 1;
    if (*scale < 0.2 || *scale > 5) return false;
    *origin = have_a ? a - i * LX_TILE * *scale : b - j * LX_TILE * *scale;
    return true;
}

static bool locate(const struct view *v, unsigned id, struct layer *l) {
    enum { STEP = 24 };
    struct hit left = {0}, right = {0}, top = {0}, bottom = {0};
    bool any = false;
    for (unsigned y = STEP / 2; y < v->h; y += STEP)
        for (unsigned x = STEP / 2; x < v->w; x += STEP) {
            uint32_t c = at(v, x, y);
            if ((c & 15) != id || c & 0xe0e0c0) continue;
            struct hit h = {x, y, (c >> 16 & 31) | (c >> 4 & 1) << 5, (c >> 8 & 31) | (c >> 5 & 1) << 5};
            if (h.tx * LX_TILE >= (int) l->width || h.ty * LX_TILE >= (int) l->height) continue;
            if (!any) left = right = top = bottom = h;
            any = true;
            if (h.tx < left.tx) left = h;
            if (h.tx > right.tx) right = h;
            if (h.ty < top.ty) top = h;
            if (h.ty > bottom.ty) bottom = h;
        }
    if (!any) return false;
    // Edges tell the place; with too few of them in sight the last one helps.
    const bool known = l->sx > 0;
    double x = l->x, y = l->y, sx = l->sx, sy = l->sy;
    if (!solve(v, id, left, right, true, l->width, known, &x, &sx)) return false;
    if (!known) sy = sx;
    if (!solve(v, id, top, bottom, false, l->height, known, &y, &sy)) return false;
    l->x = x; l->y = y; l->sx = sx; l->sy = sy;
    return true;
}

void lx_layers_locate(const void *pixels, unsigned width, unsigned height, unsigned stride) {
    if (!lx_layers_any()) return;
    struct view v = {pixels, width, height, stride};
    pthread_mutex_lock(&lock);
    for (unsigned id = 1; id < LX_LAYERS; id++)
        if (layers[id].used && !layers[id].closing) layers[id].visible = locate(&v, id, &layers[id]);
    pthread_mutex_unlock(&lock);
}
