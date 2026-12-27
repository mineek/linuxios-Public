// lxstage N: tell the app how far start-up is (enum lx_stage).
#include <fcntl.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include "lx_abi.h"
int main(int argc, char **argv) {
    int fd = open("/dev/linuxios", O_RDWR | O_CLOEXEC);
    return argc != 2 || fd < 0 || ioctl(fd, LX_STAGE, &(uint32_t) {atoi(argv[1])}) < 0;
}
