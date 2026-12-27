// lxfront PROGRAM ARGS...: run a part of the desktop, which must stay smooth
// while a game uses every core. What it starts itself is not affected.
#include <fcntl.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "lx_abi.h"
int main(int argc, char **argv) {
    if (argc < 2) return 2;
    int fd = open("/dev/linuxios", O_RDWR | O_CLOEXEC);
    if (fd < 0 || ioctl(fd, LX_FRONT, &(uint32_t) {1}) < 0) perror("lxfront");
    execvp(argv[1], argv + 1);
    perror(argv[1]);
    return 127;
}
