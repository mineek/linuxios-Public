// The Wayland server KWin runs nested in. It has one output, the screen of
// the device, and one client. Frames, touches and keys pass through
// /dev/linuxios to the app.
//
// usage: lxdisplay SOCKET-NAME
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include <xkbcommon/xkbcommon.h>
#include "lx_abi.h"
#include "presentation-time-server-protocol.h"
#include "xdg-shell-server-protocol.h"

static struct wl_display *display;
static int dev;
static struct lx_info info;
static uint32_t serial;

struct surface {
    struct wl_resource *resource, *pending_buffer;
    bool attached;
    struct lx_rect rects[LX_MAX_RECTS];
    unsigned nrects;
    struct wl_list frames, feedbacks;      // pending requests
    struct wl_listener buffer_gone;
};
static struct surface *root;               // the xdg_toplevel's surface
static struct wl_resource *toplevel, *xdg_surface, *pointer, *keyboard, *touch, *cursor_surface;
static int cursor_hot_x, cursor_hot_y;
static bool presenting;                    // waiting for the display
static struct wl_list shown_frames, shown_feedbacks;
static uint64_t frame_seq;
static int full_damage = 10;               // frames to copy whole, while sizes settle
static bool pointer_inside, keyboard_inside;

static uint32_t ms(uint64_t ns) { return ns / 1000000; }

static void destroy_resource(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static void unlink_resource(struct wl_resource *r) { wl_list_remove(wl_resource_get_link(r)); }

// ---- surfaces ---------------------------------------------------------------

static void buffer_gone(struct wl_listener *l, void *data) {
    struct surface *s = wl_container_of(l, s, buffer_gone);
    s->pending_buffer = NULL;
    wl_list_init(&l->link);
}
static void surface_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buffer, int32_t x, int32_t y) {
    struct surface *s = wl_resource_get_user_data(r);
    wl_list_remove(&s->buffer_gone.link);
    wl_list_init(&s->buffer_gone.link);
    s->pending_buffer = buffer;
    s->attached = true;
    if (buffer) wl_resource_add_destroy_listener(buffer, &s->buffer_gone);
}
static void add_damage(struct surface *s, struct lx_rect r) {
    if (s->nrects == LX_MAX_RECTS) {       // too many: one box around everything
        struct lx_rect u = s->rects[0];
        for (unsigned i = 1; i < s->nrects; i++) {
            struct lx_rect q = s->rects[i];
            int x1 = u.x + u.w > q.x + q.w ? u.x + u.w : q.x + q.w, y1 = u.y + u.h > q.y + q.h ? u.y + u.h : q.y + q.h;
            if (q.x < u.x) u.x = q.x;
            if (q.y < u.y) u.y = q.y;
            u.w = x1 - u.x; u.h = y1 - u.y;
        }
        s->rects[0] = u;
        s->nrects = 1;
    }
    s->rects[s->nrects++] = r;
}
static void surface_damage_buffer(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    add_damage(wl_resource_get_user_data(r), (struct lx_rect) {x, y, w, h});
}
static void surface_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
    // KWin reports logical coordinates of its output. Rounding may go either
    // way at fractional scales: cover one pixel more.
    double k = info.scale120 / 120.0;
    if (full_damage || w > 1 << 16 || h > 1 << 16) { x = y = 0; w = h = 1 << 16; k = 1; }
    int x0 = floor(x * k) - 1, y0 = floor(y * k) - 1, x1 = ceil((x + w) * k) + 1, y1 = ceil((y + h) * k) + 1;
    add_damage(wl_resource_get_user_data(r), (struct lx_rect) {x0, y0, x1 - x0, y1 - y0});
}
static void surface_frame(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_resource *cb = wl_resource_create(c, &wl_callback_interface, 1, id);
    wl_resource_set_implementation(cb, NULL, NULL, unlink_resource);
    wl_list_insert(s->frames.prev, wl_resource_get_link(cb));
}
static void ignore_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *region) {}
static void ignore_int(struct wl_client *c, struct wl_resource *r, int32_t v) {}

static void update_cursor(struct surface *s, struct wl_shm_buffer *shm) {
    wl_shm_buffer_begin_access(shm);
    struct lx_cursor k = {(uintptr_t) wl_shm_buffer_get_data(shm), wl_shm_buffer_get_width(shm), wl_shm_buffer_get_height(shm),
        wl_shm_buffer_get_stride(shm), cursor_hot_x, cursor_hot_y};
    ioctl(dev, LX_CURSOR, &k);
    wl_shm_buffer_end_access(shm);
}
static void surface_commit(struct wl_client *c, struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    struct wl_shm_buffer *shm = s->pending_buffer ? wl_shm_buffer_get(s->pending_buffer) : NULL;
    if (s->attached && shm) {
        if (s == root) {
            struct lx_present p = {(uintptr_t) wl_shm_buffer_get_data(shm), wl_shm_buffer_get_width(shm), wl_shm_buffer_get_height(shm),
                wl_shm_buffer_get_stride(shm), s->nrects};
            memcpy(p.rects, s->rects, sizeof p.rects);
            wl_shm_buffer_begin_access(shm);
            if (ioctl(dev, LX_PRESENT, &p) < 0) perror("lxdisplay: present");
            wl_shm_buffer_end_access(shm);
            presenting = true;
            if (full_damage) full_damage--;
        } else if (s->resource == cursor_surface) update_cursor(s, shm);
        wl_buffer_send_release(s->pending_buffer);   // the app has taken a copy
    }
    if (s->attached) {
        wl_list_remove(&s->buffer_gone.link);
        wl_list_init(&s->buffer_gone.link);
        s->pending_buffer = NULL;
        s->attached = false;
        s->nrects = 0;
    }
    if (s == root) {
        wl_list_insert_list(shown_frames.prev, &s->frames);
        wl_list_insert_list(shown_feedbacks.prev, &s->feedbacks);
    } else {
        struct wl_resource *cb, *next;
        struct timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        wl_resource_for_each_safe(cb, next, &s->frames) {
            wl_callback_send_done(cb, t.tv_sec * 1000 + t.tv_nsec / 1000000);
            wl_resource_destroy(cb);
        }
    }
    wl_list_init(&s->frames);
    wl_list_init(&s->feedbacks);
}
static void surface_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {}
static const struct wl_surface_interface surface_impl = {
    .destroy = destroy_resource, .attach = surface_attach, .damage = surface_damage, .frame = surface_frame,
    .set_opaque_region = ignore_region, .set_input_region = ignore_region, .commit = surface_commit,
    .set_buffer_transform = ignore_int, .set_buffer_scale = ignore_int, .damage_buffer = surface_damage_buffer,
    .offset = surface_offset,
};
static void surface_destroyed(struct wl_resource *r) {
    struct surface *s = wl_resource_get_user_data(r);
    if (s == root) root = NULL;
    if (r == cursor_surface) cursor_surface = NULL;
    struct wl_resource *q, *next;
    wl_resource_for_each_safe(q, next, &s->frames) wl_resource_destroy(q);
    wl_resource_for_each_safe(q, next, &s->feedbacks) wl_resource_destroy(q);
    wl_list_remove(&s->buffer_gone.link);
    free(s);
}

static void compositor_create_surface(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    struct surface *s = calloc(1, sizeof *s);
    s->resource = wl_resource_create(c, &wl_surface_interface, wl_resource_get_version(r), id);
    s->buffer_gone.notify = buffer_gone;
    wl_list_init(&s->buffer_gone.link);
    wl_list_init(&s->frames);
    wl_list_init(&s->feedbacks);
    wl_resource_set_implementation(s->resource, &surface_impl, s, surface_destroyed);
}
static void region_op(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {}
static const struct wl_region_interface region_impl = {.destroy = destroy_resource, .add = region_op, .subtract = region_op};
static void compositor_create_region(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    wl_resource_set_implementation(wl_resource_create(c, &wl_region_interface, 1, id), &region_impl, NULL, NULL);
}
static const struct wl_compositor_interface compositor_impl = {compositor_create_surface, compositor_create_region};
static void bind_compositor(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    wl_resource_set_implementation(wl_resource_create(c, &wl_compositor_interface, version, id), &compositor_impl, NULL, NULL);
}

// ---- the window -------------------------------------------------------------

static void configure(void) {
    if (!toplevel || !xdg_surface) return;
    struct wl_array states;
    wl_array_init(&states);
    *(uint32_t *) wl_array_add(&states, 4) = XDG_TOPLEVEL_STATE_FULLSCREEN;
    *(uint32_t *) wl_array_add(&states, 4) = XDG_TOPLEVEL_STATE_ACTIVATED;
    // KWin multiplies this by its scale to get pixels.
    xdg_toplevel_send_configure(toplevel, (info.width * 120 + info.scale120 / 2) / info.scale120,
        (info.height * 120 + info.scale120 / 2) / info.scale120, &states);
    wl_array_release(&states);
    xdg_surface_send_configure(xdg_surface, ++serial);
}
static void set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p) {}
static void set_string(struct wl_client *c, struct wl_resource *r, const char *s) {}
static void show_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t ser, int32_t x, int32_t y) {}
static void start_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t ser) {}
static void start_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *seat, uint32_t ser, uint32_t edges) {}
static void set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {}
static void no_args(struct wl_client *c, struct wl_resource *r) {}
static void set_fullscreen(struct wl_client *c, struct wl_resource *r, struct wl_resource *output) {}
static const struct xdg_toplevel_interface toplevel_impl = {
    destroy_resource, set_parent, set_string, set_string, show_menu, start_move, start_resize, set_size, set_size,
    no_args, no_args, set_fullscreen, no_args, no_args,
};
static void toplevel_destroyed(struct wl_resource *r) { if (toplevel == r) toplevel = NULL; }
static void get_toplevel(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    toplevel = wl_resource_create(c, &xdg_toplevel_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(toplevel, &toplevel_impl, NULL, toplevel_destroyed);
    root = wl_resource_get_user_data(r);
    configure();
}
static void get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *parent, struct wl_resource *p) {
    wl_client_post_implementation_error(c, "no popups");
}
static void set_geometry(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {}
static void ack_configure(struct wl_client *c, struct wl_resource *r, uint32_t s) {}
static const struct xdg_surface_interface xdg_surface_impl = {destroy_resource, get_toplevel, get_popup, set_geometry, ack_configure};
static void xdg_surface_destroyed(struct wl_resource *r) { if (xdg_surface == r) xdg_surface = NULL; }
static void create_positioner(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    wl_client_post_implementation_error(c, "no popups");
}
static void get_xdg_surface(struct wl_client *c, struct wl_resource *r, uint32_t id, struct wl_resource *surface) {
    xdg_surface = wl_resource_create(c, &xdg_surface_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(xdg_surface, &xdg_surface_impl, wl_resource_get_user_data(surface), xdg_surface_destroyed);
}
static const struct xdg_wm_base_interface wm_base_impl = {destroy_resource, create_positioner, get_xdg_surface, ack_configure};
static void bind_wm_base(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    wl_resource_set_implementation(wl_resource_create(c, &xdg_wm_base_interface, version, id), &wm_base_impl, NULL, NULL);
}

static void output_release(struct wl_client *c, struct wl_resource *r) { wl_resource_destroy(r); }
static const struct wl_output_interface output_impl = {output_release};
static void bind_output(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(c, &wl_output_interface, version, id);
    wl_resource_set_implementation(r, &output_impl, NULL, NULL);
    wl_output_send_geometry(r, 0, 0, 0, 0, WL_OUTPUT_SUBPIXEL_NONE, "linuxios", "Built-in display", WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, info.width, info.height, info.refresh_mhz);
    if (version >= 2) wl_output_send_done(r);
}

// ---- presentation ------------------------------------------------------------

static void feedback(struct wl_client *c, struct wl_resource *r, struct wl_resource *surface, uint32_t id) {
    struct surface *s = wl_resource_get_user_data(surface);
    struct wl_resource *f = wl_resource_create(c, &wp_presentation_feedback_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(f, NULL, NULL, unlink_resource);
    wl_list_insert(s->feedbacks.prev, wl_resource_get_link(f));
}
static const struct wp_presentation_interface presentation_impl = {destroy_resource, feedback};
static void bind_presentation(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(c, &wp_presentation_interface, version, id);
    wl_resource_set_implementation(r, &presentation_impl, NULL, NULL);
    wp_presentation_send_clock_id(r, CLOCK_MONOTONIC);
}
static void frame_shown(uint64_t ns) {
    presenting = false;
    frame_seq++;
    uint64_t sec = ns / 1000000000;
    struct wl_resource *r, *next;
    wl_resource_for_each_safe(r, next, &shown_feedbacks) {
        wp_presentation_feedback_send_presented(r, sec >> 32, sec, ns % 1000000000, 1000000000000ull / info.refresh_mhz,
            frame_seq >> 32, frame_seq, WP_PRESENTATION_FEEDBACK_KIND_VSYNC);
        wl_resource_destroy(r);
    }
    wl_resource_for_each_safe(r, next, &shown_frames) {
        wl_callback_send_done(r, ms(ns));
        wl_resource_destroy(r);
    }
}

// ---- input -------------------------------------------------------------------

static void set_cursor(struct wl_client *c, struct wl_resource *r, uint32_t ser, struct wl_resource *surface, int32_t x, int32_t y) {
    cursor_surface = surface;
    double k = info.scale120 / 120.0;
    cursor_hot_x = x * k; cursor_hot_y = y * k;
    if (!surface) ioctl(dev, LX_CURSOR, &(struct lx_cursor) {0});
}
static const struct wl_pointer_interface pointer_impl = {set_cursor, destroy_resource};
static const struct wl_keyboard_interface keyboard_impl = {destroy_resource};
static const struct wl_touch_interface touch_impl = {destroy_resource};
static void input_destroyed(struct wl_resource *r) {
    if (r == pointer) pointer = NULL, pointer_inside = false;
    if (r == keyboard) keyboard = NULL, keyboard_inside = false;
    if (r == touch) touch = NULL;
}
static void get_pointer(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    pointer = wl_resource_create(c, &wl_pointer_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(pointer, &pointer_impl, NULL, input_destroyed);
}
static void get_touch(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    touch = wl_resource_create(c, &wl_touch_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(touch, &touch_impl, NULL, input_destroyed);
}
static struct xkb_keymap *keymap;
static void get_keyboard(struct wl_client *c, struct wl_resource *r, uint32_t id) {
    keyboard = wl_resource_create(c, &wl_keyboard_interface, wl_resource_get_version(r), id);
    wl_resource_set_implementation(keyboard, &keyboard_impl, NULL, input_destroyed);
    char *text = xkb_keymap_get_as_string(keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    size_t size = strlen(text) + 1;
    int fd = memfd_create("keymap", MFD_CLOEXEC);
    if (fd >= 0 && write(fd, text, size) == (ssize_t) size)
        wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, size);
    if (fd >= 0) close(fd);
    free(text);
    if (wl_resource_get_version(keyboard) >= 4) wl_keyboard_send_repeat_info(keyboard, 25, 500);
}
static const struct wl_seat_interface seat_impl = {get_pointer, get_keyboard, get_touch, destroy_resource};
static void bind_seat(struct wl_client *c, void *data, uint32_t version, uint32_t id) {
    struct wl_resource *r = wl_resource_create(c, &wl_seat_interface, version, id);
    wl_resource_set_implementation(r, &seat_impl, NULL, NULL);
    if (version >= 2) wl_seat_send_name(r, "seat0");
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD | (info.touch ? WL_SEAT_CAPABILITY_TOUCH : 0));
}

// Positions arrive in pixels. KWin maps the surface to its output in logical
// units, so divide by the scale.
static wl_fixed_t coord(int32_t v64) { return wl_fixed_from_double(v64 / 64.0 * 120 / info.scale120); }
static void pointer_frame(void) { if (wl_resource_get_version(pointer) >= 5) wl_pointer_send_frame(pointer); }

static void key(uint64_t t, uint32_t code, bool down) {
    if (!keyboard || !root) return;
    if (!keyboard_inside) {
        struct wl_array none;
        wl_array_init(&none);
        wl_keyboard_send_enter(keyboard, ++serial, root->resource, &none);
        wl_keyboard_send_modifiers(keyboard, ++serial, 0, 0, 0, 0);
        keyboard_inside = true;
    }
    wl_keyboard_send_key(keyboard, ++serial, ms(t), code, down);
}

// Text typed on the on-screen keyboard while no input method is active (X11
// programs, terminals that opt out): type it on the US keyboard.
static void type_text(uint64_t t, const char *s, size_t n) {
    for (size_t i = 0; i < n && s[i]; i++) {
        xkb_keysym_t want = s[i] == '\n' ? XKB_KEY_Return : s[i] == '\t' ? XKB_KEY_Tab : (unsigned char) s[i] < 0x7f ? xkb_utf32_to_keysym(s[i]) : 0;
        if (!want) continue;
        for (xkb_keycode_t k = xkb_keymap_min_keycode(keymap); k <= xkb_keymap_max_keycode(keymap); k++)
            for (int level = 0; level < 2 && level < (int) xkb_keymap_num_levels_for_key(keymap, k, 0); level++) {
                const xkb_keysym_t *syms;
                if (xkb_keymap_key_get_syms_by_level(keymap, k, 0, level, &syms) != 1 || syms[0] != want) continue;
                if (level) key(t, KEY_LEFTSHIFT, true);
                key(t, k - 8, true);
                key(t, k - 8, false);
                if (level) key(t, KEY_LEFTSHIFT, false);
                goto next;
            }
        next:;
    }
}

static int on_events(int fd, uint32_t mask, void *data) {
    struct lx_event ev[64];
    ssize_t n;
    while ((n = read(fd, ev, sizeof ev)) > 0)
        for (struct lx_event *e = ev; e < ev + n / sizeof *ev; e++) {
            switch (e->type) {
                case LX_EV_CONFIGURE:
                    info.width = e->a; info.height = e->b; info.scale120 = e->c; full_damage = 10; info.refresh_mhz = e->d;
                    configure();
                    break;
                case LX_EV_FRAME: frame_shown(e->time_ns); break;
                case LX_EV_TOUCH_DOWN:
                    if (touch && root) wl_touch_send_down(touch, ++serial, ms(e->time_ns), root->resource, e->id, coord(e->a), coord(e->b));
                    break;
                case LX_EV_TOUCH_MOVE: if (touch) wl_touch_send_motion(touch, ms(e->time_ns), e->id, coord(e->a), coord(e->b)); break;
                case LX_EV_TOUCH_UP: if (touch) wl_touch_send_up(touch, ++serial, ms(e->time_ns), e->id); break;
                case LX_EV_TOUCH_CANCEL: if (touch) wl_touch_send_cancel(touch); break;
                case LX_EV_TOUCH_FRAME: if (touch) wl_touch_send_frame(touch); break;
                case LX_EV_POINTER:
                    if (!pointer || !root) break;
                    if (!pointer_inside) {
                        wl_pointer_send_enter(pointer, ++serial, root->resource, coord(e->a), coord(e->b));
                        pointer_inside = true;
                    } else wl_pointer_send_motion(pointer, ms(e->time_ns), coord(e->a), coord(e->b));
                    pointer_frame();
                    break;
                case LX_EV_BUTTON:
                    if (!pointer || !pointer_inside) break;
                    wl_pointer_send_button(pointer, ++serial, ms(e->time_ns), e->a, e->b);
                    pointer_frame();
                    break;
                case LX_EV_SCROLL:
                    if (!pointer || !pointer_inside) break;
                    if (wl_resource_get_version(pointer) >= 5) wl_pointer_send_axis_source(pointer, WL_POINTER_AXIS_SOURCE_FINGER);
                    if (e->a) wl_pointer_send_axis(pointer, ms(e->time_ns), WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(e->a / 64.0));
                    if (e->b) wl_pointer_send_axis(pointer, ms(e->time_ns), WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(e->b / 64.0));
                    if (e->c && wl_resource_get_version(pointer) >= 5) {
                        wl_pointer_send_axis_stop(pointer, ms(e->time_ns), WL_POINTER_AXIS_VERTICAL_SCROLL);
                        wl_pointer_send_axis_stop(pointer, ms(e->time_ns), WL_POINTER_AXIS_HORIZONTAL_SCROLL);
                    }
                    pointer_frame();
                    break;
                case LX_EV_KEY: key(e->time_ns, e->a, e->b); break;
                case LX_EV_BACKSPACE: key(e->time_ns, KEY_BACKSPACE, true); key(e->time_ns, KEY_BACKSPACE, false); break;
                case LX_EV_ENTER: key(e->time_ns, KEY_ENTER, true); key(e->time_ns, KEY_ENTER, false); break;
                case LX_EV_TEXT: type_text(e->time_ns, e->text, sizeof e->text); break;
            }
        }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    dev = open("/dev/linuxios", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (dev < 0) { perror("/dev/linuxios"); return 1; }
    ioctl(dev, LX_SET_ROLE, &(uint32_t) {LX_ROLE_DISPLAY});
    ioctl(dev, LX_GET_INFO, &info);
    signal(SIGPIPE, SIG_IGN);
    struct xkb_context *xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    keymap = xkb_keymap_new_from_names(xkb, &(struct xkb_rule_names) {.layout = "us"}, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) return 1;
    wl_list_init(&shown_frames);
    wl_list_init(&shown_feedbacks);
    display = wl_display_create();
    if (wl_display_add_socket(display, argv[1]) < 0) { perror("lxdisplay: socket"); return 1; }
    wl_display_init_shm(display);
    wl_global_create(display, &wl_compositor_interface, 4, NULL, bind_compositor);
    wl_global_create(display, &wl_output_interface, 2, NULL, bind_output);
    wl_global_create(display, &wl_seat_interface, 5, NULL, bind_seat);
    wl_global_create(display, &xdg_wm_base_interface, 1, NULL, bind_wm_base);
    wl_global_create(display, &wp_presentation_interface, 1, NULL, bind_presentation);
    wl_event_loop_add_fd(wl_display_get_event_loop(display), dev, WL_EVENT_READABLE, on_events, NULL);
    puts("ready");
    fflush(stdout);
    wl_display_run(display);
    return 0;
}
