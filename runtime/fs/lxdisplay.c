#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "kernel/calls.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/dyndev.h"
#include "fs/poll.h"
#include "fs/lxdisplay.h"
#include "native/native_mem.h"
#include "native/pack_format.h"

#define QUEUE 1024
struct client {
    enum lx_role role;
    unsigned head, count;                  // under `lock_`
    struct lx_event events[QUEUE];
};
static lock_t lock_ = LOCK_INITIALIZER;
static struct fd *roles[4];                // current holder of each role
static struct lx_info info = {.width = 1280, .height = 800, .scale120 = 120, .refresh_mhz = 60000, .touch = 1};
static bool text_focus;                    // the input method has a text field
static const struct lx_host *host;

static bool is_move(uint32_t type) { return type == LX_EV_TOUCH_MOVE || type == LX_EV_POINTER; }

// Called with lock_ held.
static bool enqueue(struct client *c, const struct lx_event *e) {
    // A slow reader only needs the latest position of a finger.
    for (unsigned i = c->count; i-- > 0 && is_move(e->type); ) {
        struct lx_event *old = &c->events[(c->head + i) % QUEUE];
        if (old->type == LX_EV_TOUCH_FRAME) continue;
        if (!is_move(old->type)) break;
        if (old->type == e->type && old->id == e->id) { *old = *e; return true; }
    }
    if (e->type == LX_EV_FRAME || e->type == LX_EV_CONFIGURE)
        for (unsigned i = 0; i < c->count; i++) {
            struct lx_event *old = &c->events[(c->head + i) % QUEUE];
            if (old->type == e->type) { *old = *e; return true; }
        }
    if (e->type == LX_EV_TOUCH_FRAME && c->count && c->events[(c->head + c->count - 1) % QUEUE].type == LX_EV_TOUCH_FRAME) return true;
    if (c->count == QUEUE) return false;
    c->events[(c->head + c->count++) % QUEUE] = *e;
    return true;
}

static uint64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t) t.tv_sec * 1000000000 + t.tv_nsec;
}

void lx_post(const struct lx_event *event) {
    struct lx_event e = *event;
    if (!e.time_ns) e.time_ns = now_ns();
    enum lx_role role = LX_ROLE_DISPLAY;
    lock(&lock_);
    if ((e.type == LX_EV_TEXT || e.type == LX_EV_BACKSPACE || e.type == LX_EV_ENTER) && text_focus && roles[LX_ROLE_INPUT_METHOD])
        role = LX_ROLE_INPUT_METHOD;
    struct fd *fd = roles[role];
    if (fd) {
        // The last reference may be going away right now; lx_close waits for lock_.
        unsigned refs = atomic_load(&fd->refcount);
        while (refs && !atomic_compare_exchange_weak(&fd->refcount, &refs, refs + 1)) {}
        if (refs) enqueue(fd->data, &e);
        else fd = NULL;
    }
    unlock(&lock_);
    if (fd) {
        poll_wakeup(fd, POLL_READ);
        fd_close(fd);
    }
}

void lx_post_text(const char *s) {
    while (*s) {
        struct lx_event e = {.type = LX_EV_TEXT};
        size_t n = strlen(s);
        if (n > sizeof e.text) {           // split between characters
            n = sizeof e.text;
            while (n && ((unsigned char) s[n] & 0xc0) == 0x80) n--;
            if (!n) return;
        }
        memcpy(e.text, s, n);
        lx_post(&e);
        s += n;
    }
}

void lx_configure(unsigned width, unsigned height, unsigned scale120, unsigned refresh_mhz, bool touch) {
    lock(&lock_);
    info = (struct lx_info) {width, height, scale120, refresh_mhz, touch};
    unlock(&lock_);
    lx_post(&(struct lx_event) {.type = LX_EV_CONFIGURE, .a = width, .b = height, .c = scale120, .d = refresh_mhz});
}

// Guest pixels. Precompiled clients share the host's addresses, so this is
// normally the client's own buffer; otherwise it is a copy to be freed.
static const void *guest_pixels(uint64_t addr, uint64_t size, void **copy) {
    struct mem *mem = current->mem;
    *copy = NULL;
    if (mem->nm) {
        read_wrlock(&mem->lock);
        bool ok = true;
        for (uint64_t at = addr & ~(uint64_t) (NP_PAGE - 1); ok && at < addr + size; at += NP_PAGE)
            ok = nmem_ptr(mem, at, MEM_READ) != NULL;
        read_wrunlock(&mem->lock);
        return ok ? (const void *) addr : NULL;
    }
    *copy = malloc(size);
    if (*copy && user_read(addr, *copy, size)) { free(*copy); *copy = NULL; }
    return *copy;
}

static ssize_t lx_ioctl_size(int cmd) {
    return ((uint32_t) cmd >> 8 & 0xff) == 'L' ? (ssize_t) ((uint32_t) cmd >> 16 & 0x3fff) : -1;
}

static int lx_ioctl(struct fd *fd, int cmd, void *arg) {
    struct client *c = fd->data;
    switch ((uint32_t) cmd) {
        case LX_SET_ROLE: {
            uint32_t role = *(uint32_t *) arg;
            if (role < LX_ROLE_DISPLAY || role > LX_ROLE_AUDIO) return _EINVAL;
            lock(&lock_);
            c->role = role;
            roles[role] = fd;
            unlock(&lock_);
            return 0;
        }
        case LX_GET_INFO:
            lock(&lock_); *(struct lx_info *) arg = info; unlock(&lock_);
            return 0;
        case LX_PRESENT: {
            struct lx_present *p = arg;
            if (!p->width || !p->height || p->width > 16384 || p->height > 16384 || p->stride < p->width * 4 || p->stride > 1 << 18 ||
                    p->nrects > LX_MAX_RECTS) return _EINVAL;
            for (unsigned i = 0; i < p->nrects; i++) {
                struct lx_rect *r = &p->rects[i];
                int64_t x1 = (int64_t) r->x + r->w, y1 = (int64_t) r->y + r->h;
                if (x1 > p->width) x1 = p->width;
                if (y1 > p->height) y1 = p->height;
                if (r->x < 0) r->x = 0;
                if (r->y < 0) r->y = 0;
                r->w = x1 > r->x ? x1 - r->x : 0;
                r->h = y1 > r->y ? y1 - r->y : 0;
            }
            void *copy;
            const void *pixels = guest_pixels(p->pixels, (uint64_t) p->stride * (p->height - 1) + p->width * 4, &copy);
            if (!pixels) return _EFAULT;
            if (host && host->present) host->present(pixels, p);
            free(copy);
            return 0;
        }
        case LX_CURSOR: {
            struct lx_cursor *k = arg;
            if (!k->pixels) { if (host && host->cursor) host->cursor(NULL, k); return 0; }
            if (!k->width || !k->height || k->width > 512 || k->height > 512 || k->stride < k->width * 4 || k->stride > 4096) return _EINVAL;
            void *copy;
            const void *pixels = guest_pixels(k->pixels, (uint64_t) k->stride * (k->height - 1) + k->width * 4, &copy);
            if (!pixels) return _EFAULT;
            if (host && host->cursor) host->cursor(pixels, k);
            free(copy);
            return 0;
        }
        case LX_KEYBOARD:
            lock(&lock_); text_focus = *(uint32_t *) arg != 0; unlock(&lock_);
            if (host && host->keyboard) host->keyboard(*(uint32_t *) arg != 0);
            return 0;
        case LX_FRONT: task_front(); return 0;
        case LX_SCALE: {
            uint32_t scale = *(uint32_t *) arg;
            if (scale < 60 || scale > 600) return _EINVAL;
            lock(&lock_);
            struct lx_info now = info;
            unlock(&lock_);
            if (now.scale120 == scale) return 0;
            lx_configure(now.width, now.height, scale, now.refresh_mhz, now.touch);
            if (host && host->scale) host->scale(scale);
            return 0;
        }
        case LX_STAGE:
            if (host && host->stage) host->stage(*(uint32_t *) arg);
            return 0;
    }
    return _ENOTTY;
}

static ssize_t lx_read(struct fd *fd, void *buf, size_t size) {
    struct client *c = fd->data;
    size_t done = 0;
    lock(&lock_);
    for (; c->count && done + sizeof(struct lx_event) <= size; done += sizeof(struct lx_event)) {
        memcpy((char *) buf + done, &c->events[c->head], sizeof(struct lx_event));
        c->head = (c->head + 1) % QUEUE;
        c->count--;
    }
    unlock(&lock_);
    return done ? (ssize_t) done : _EAGAIN;
}

static ssize_t lx_write(struct fd *fd, const void *buf, size_t size) {
    struct client *c = fd->data;
    if (c->role != LX_ROLE_AUDIO) return _EINVAL;
    return host && host->audio ? (ssize_t) host->audio(buf, size) : (ssize_t) size;
}

static int lx_poll(struct fd *fd) {
    struct client *c = fd->data;
    lock(&lock_);
    int ready = c->count ? POLL_READ : 0;
    unlock(&lock_);
    return ready | POLL_WRITE;
}

static int lx_close(struct fd *fd) {
    struct client *c = fd->data;
    lock(&lock_);
    bool had_text = roles[LX_ROLE_INPUT_METHOD] == fd && text_focus;
    for (unsigned i = 0; i < 4; i++) if (roles[i] == fd) roles[i] = NULL;
    if (had_text) text_focus = false;
    unlock(&lock_);
    if (had_text && host && host->keyboard) host->keyboard(false);
    free(c);
    return 0;
}

static int lx_open(int major, int minor, struct fd *fd) {
    (void) major; (void) minor;
    fd->data = calloc(1, sizeof(struct client));
    return fd->data ? 0 : _ENOMEM;
}

static struct dev_ops lx_dev = {
    .open = lx_open,
    .fd = {.ioctl_size = lx_ioctl_size, .ioctl = lx_ioctl, .read = lx_read, .write = lx_write, .poll = lx_poll, .close = lx_close},
};

void lx_display_init(const struct lx_host *h) {
    host = h;
    dyn_dev_register(&lx_dev, DEV_CHAR, DYN_DEV_MAJOR, LX_DEV_MINOR);
}
