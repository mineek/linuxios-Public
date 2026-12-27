// Input method that types what the on-screen keyboard of the device sends.
// KWin starts it, and activates it when a text field gets focus; that is what
// makes the keyboard slide in.
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include "input-method-unstable-v1-client-protocol.h"
#include "lx_abi.h"
#include "xdg-output-unstable-v1-client-protocol.h"

static int dev;
static struct zwp_input_method_v1 *method;
static struct zwp_input_method_context_v1 *context;
static uint32_t serial;

static void surrounding(void *d, struct zwp_input_method_context_v1 *c, const char *t, uint32_t cursor, uint32_t anchor) {}
static void reset(void *d, struct zwp_input_method_context_v1 *c) {}
static void content_type(void *d, struct zwp_input_method_context_v1 *c, uint32_t hint, uint32_t purpose) {}
static void invoke(void *d, struct zwp_input_method_context_v1 *c, uint32_t button, uint32_t index) {}
static void commit_state(void *d, struct zwp_input_method_context_v1 *c, uint32_t s) { serial = s; }
static void language(void *d, struct zwp_input_method_context_v1 *c, const char *l) {}
static const struct zwp_input_method_context_v1_listener context_listener = {surrounding, reset, content_type, invoke, commit_state, language};

static void activate(void *d, struct zwp_input_method_v1 *m, struct zwp_input_method_context_v1 *c) {
    if (context) zwp_input_method_context_v1_destroy(context);
    context = c;
    serial = 0;
    zwp_input_method_context_v1_add_listener(c, &context_listener, NULL);
    ioctl(dev, LX_KEYBOARD, &(uint32_t) {1});
}
static void deactivate(void *d, struct zwp_input_method_v1 *m, struct zwp_input_method_context_v1 *c) {
    if (context) zwp_input_method_context_v1_destroy(context);
    context = NULL;
    ioctl(dev, LX_KEYBOARD, &(uint32_t) {0});
}
static const struct zwp_input_method_v1_listener method_listener = {activate, deactivate};

// The scale can be changed in System Settings; the display server outside KWin
// has no other way to learn about it.
static struct zxdg_output_manager_v1 *outputs;
static struct wl_output *output;
static int pixel_width, logical_width;
static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph, int32_t s, const char *a, const char *b, int32_t t) {}
static void out_mode(void *d, struct wl_output *o, uint32_t flags, int32_t w, int32_t h, int32_t r) { if (flags & WL_OUTPUT_MODE_CURRENT) pixel_width = w; }
static void out_done(void *d, struct wl_output *o) {
    if (!pixel_width || !logical_width) return;
    // Logical sizes are rounded; settings offers multiples of 5%.
    unsigned step = (pixel_width * 20.0 / logical_width) + 0.5;
    ioctl(dev, LX_SCALE, &(uint32_t) {step * 6});
}
static void out_scale(void *d, struct wl_output *o, int32_t f) {}
static const struct wl_output_listener output_listener = {out_geometry, out_mode, out_done, out_scale};
static void xout_position(void *d, struct zxdg_output_v1 *o, int32_t x, int32_t y) {}
static void xout_size(void *d, struct zxdg_output_v1 *o, int32_t w, int32_t h) { logical_width = w; }
static void xout_done(void *d, struct zxdg_output_v1 *o) { out_done(d, output); }
static void xout_text(void *d, struct zxdg_output_v1 *o, const char *s) {}
static const struct zxdg_output_v1_listener xoutput_listener = {xout_position, xout_size, xout_done, xout_text, xout_text};

static void global(void *d, struct wl_registry *r, uint32_t name, const char *interface, uint32_t version) {
    if (!strcmp(interface, zwp_input_method_v1_interface.name)) {
        method = wl_registry_bind(r, name, &zwp_input_method_v1_interface, 1);
        zwp_input_method_v1_add_listener(method, &method_listener, NULL);
    } else if (!strcmp(interface, wl_output_interface.name) && !output) {
        output = wl_registry_bind(r, name, &wl_output_interface, 2);
        wl_output_add_listener(output, &output_listener, NULL);
    } else if (!strcmp(interface, zxdg_output_manager_v1_interface.name))
        outputs = wl_registry_bind(r, name, &zxdg_output_manager_v1_interface, 2);
}
static void global_remove(void *d, struct wl_registry *r, uint32_t name) {}
static const struct wl_registry_listener registry_listener = {global, global_remove};

static void keysym(const struct lx_event *e, uint32_t sym) {
    for (int down = 1; down >= 0; down--)
        zwp_input_method_context_v1_keysym(context, serial, e->time_ns / 1000000, sym, down, 0);
}

int main(void) {
    dev = open("/dev/linuxios", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (dev < 0) return 1;
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return 1;
    wl_registry_add_listener(wl_display_get_registry(display), &registry_listener, NULL);
    wl_display_roundtrip(display);
    if (!method) { fputs("lxinput: not started by the compositor\n", stderr); return 1; }
    ioctl(dev, LX_SET_ROLE, &(uint32_t) {LX_ROLE_INPUT_METHOD});
    if (outputs && output)
        zxdg_output_v1_add_listener(zxdg_output_manager_v1_get_xdg_output(outputs, output), &xoutput_listener, NULL);
    struct pollfd p[2] = {{wl_display_get_fd(display), POLLIN}, {dev, POLLIN}};
    for (;;) {
        while (wl_display_prepare_read(display) != 0) wl_display_dispatch_pending(display);
        wl_display_flush(display);
        if (poll(p, 2, -1) < 0 && errno != EINTR) return 1;
        if (p[0].revents) { if (wl_display_read_events(display) < 0) return 0; }
        else wl_display_cancel_read(display);
        if (wl_display_dispatch_pending(display) < 0) return 0;
        struct lx_event ev[32];
        ssize_t n = read(dev, ev, sizeof ev);
        for (struct lx_event *e = ev; n > 0 && e < ev + n / sizeof *ev; e++) {
            if (!context) continue;
            if (e->type == LX_EV_TEXT) {
                char text[sizeof e->text + 1] = {0};
                memcpy(text, e->text, sizeof e->text);
                zwp_input_method_context_v1_commit_string(context, serial, text);
            } else if (e->type == LX_EV_BACKSPACE) keysym(e, XKB_KEY_BackSpace);
            else if (e->type == LX_EV_ENTER) keysym(e, XKB_KEY_Return);
        }
    }
}
