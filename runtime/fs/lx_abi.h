// Interface of /dev/linuxios, shared by the runtime and the guest programs in
// rootfs/src. The app is the display server's hardware: it shows frames, and
// it is the source of touches, keys and text.
#ifndef LX_ABI_H
#define LX_ABI_H
#include <stdint.h>

#define LX_DEV_MINOR 64                    // of DYN_DEV_MAJOR

enum lx_event_type {
    LX_EV_CONFIGURE = 1,                   // a width, b height, c scale * 120, d refresh in mHz
    LX_EV_FRAME,                           // the display is ready for the next frame
    LX_EV_TOUCH_DOWN, LX_EV_TOUCH_MOVE, LX_EV_TOUCH_UP, LX_EV_TOUCH_CANCEL, // id; a x, b y in 1/64 pixel
    LX_EV_TOUCH_FRAME,                     // end of a group of touch events
    LX_EV_POINTER,                         // a x, b y in 1/64 pixel
    LX_EV_BUTTON,                          // a linux button code, b pressed
    LX_EV_SCROLL,                          // a dx, b dy in 1/64 logical pixel, c nonzero at the end of a gesture
    LX_EV_KEY,                             // a linux key code, b pressed
    LX_EV_TEXT,                            // utf-8 in text[], NUL padded
    LX_EV_BACKSPACE, LX_EV_ENTER,          // from the on-screen keyboard
};
struct lx_event {
    uint32_t type;
    int32_t id;
    uint64_t time_ns;                      // CLOCK_MONOTONIC
    union { struct { int32_t a, b, c, d; }; char text[16]; };
};

struct lx_rect { int32_t x, y, w, h; };
#define LX_MAX_RECTS 16
struct lx_present {
    uint64_t pixels;                       // BGRX8888, first row on top
    uint32_t width, height, stride, nrects;
    struct lx_rect rects[LX_MAX_RECTS];    // changed since the previous frame
};
struct lx_cursor {
    uint64_t pixels;                       // premultiplied BGRA8888; 0 hides the cursor
    uint32_t width, height, stride;
    int32_t hot_x, hot_y;
};
struct lx_info { uint32_t width, height, scale120, refresh_mhz, touch; };
enum lx_role { LX_ROLE_DISPLAY = 1, LX_ROLE_INPUT_METHOD = 2, LX_ROLE_AUDIO = 3 };
enum lx_stage { LX_STAGE_BOOT = 1, LX_STAGE_SETUP, LX_STAGE_DESKTOP, LX_STAGE_FAILED };

#define LX_IOC(dir, nr, size) ((uint32_t) (dir) << 30 | (uint32_t) (size) << 16 | 'L' << 8 | (nr))
#define LX_SET_ROLE  LX_IOC(1, 1, 4)
#define LX_GET_INFO  LX_IOC(2, 2, sizeof(struct lx_info))
#define LX_PRESENT   LX_IOC(1, 3, sizeof(struct lx_present))
#define LX_CURSOR    LX_IOC(1, 4, sizeof(struct lx_cursor))
#define LX_KEYBOARD  LX_IOC(1, 5, 4)       // input method: a text field has focus (1) or not (0)
#define LX_STAGE     LX_IOC(1, 6, 4)
#define LX_SCALE     LX_IOC(1, 7, 4)       // the desktop's scale changed in its settings (* 120)
#define LX_FRONT     LX_IOC(1, 8, 4)       // this process is part of the desktop and goes before others
// Audio role: write() takes interleaved s16le stereo at 48 kHz.
#endif
