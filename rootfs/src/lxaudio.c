// lxaudio FIFO: passes sound from PipeWire's pipe tunnel to the app.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "lx_abi.h"

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    unlink(argv[1]);
    if (mkfifo(argv[1], 0666) < 0 || chmod(argv[1], 0666) < 0) { perror(argv[1]); return 1; }
    int in = open(argv[1], O_RDWR | O_CLOEXEC), out = open("/dev/linuxios", O_RDWR | O_CLOEXEC);
    uint32_t role = LX_ROLE_AUDIO;
    if (in < 0 || out < 0 || ioctl(out, LX_SET_ROLE, &role) < 0) { perror("lxaudio"); return 1; }
    char buf[4096];
    size_t have = 0;
    for (;;) {
        ssize_t n = read(in, buf + have, sizeof buf - have);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 1;
        have += n;
        size_t whole = have & ~(size_t) 3;
        if (whole && write(out, buf, whole) < 0) return 1;
        memmove(buf, buf + whole, have - whole);
        have -= whole;
    }
}
