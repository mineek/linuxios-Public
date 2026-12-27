// Starts Debian inside this process.
#ifndef BOOT_H
#define BOOT_H
#include "fs/lxdisplay.h"

struct boot_config {
    const char *root;                      // directory with data/ and meta.db
    const char *packs;                     // directory with pack*.dylib
    const char *index;                     // native.idx
    const char *gpu;                       // libvulkan_kosmickrisp.dylib, or NULL
    const char *update;                    // update.tar, or NULL
    const char *socket_prefix;             // short host path for unix sockets
    const char *device;                    // contents of /run/linuxios/device
    const char *resolv_conf;
    const struct lx_host *host;
    const char *documents;                 // shown in Linux as /media/Files
    void (*halted)(void);                  // Linux was shut down
};
// Returns NULL or a description of what failed.
const char *boot_linux(const struct boot_config *config);
const char *boot_native_status(void);
#endif
