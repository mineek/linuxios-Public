// Host side of /dev/linuxios (fs/lx_abi.h).
#ifndef FS_LXDISPLAY_H
#define FS_LXDISPLAY_H
#include <stdbool.h>
#include <stddef.h>
#include "fs/lx_abi.h"

struct lx_host {
    // The pixels are only valid during the call.
    void (*present)(const void *pixels, const struct lx_present *frame);
    void (*cursor)(const void *pixels, const struct lx_cursor *cursor);
    void (*keyboard)(bool wanted);
    void (*stage)(enum lx_stage stage);
    void (*scale)(unsigned scale120);      // chosen in the desktop's settings
    // Blocks while the output buffer is full. Returns bytes taken.
    size_t (*audio)(const void *pcm, size_t size);
};
void lx_display_init(const struct lx_host *host);   // registers the device
void lx_configure(unsigned width, unsigned height, unsigned scale120, unsigned refresh_mhz, bool touch);
void lx_post(const struct lx_event *event);
void lx_post_text(const char *utf8);
#endif
