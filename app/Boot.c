#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <stdbool.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/calls.h"
#include "kernel/fs.h"
#include "kernel/init.h"
#include "kernel/task.h"
#include "fs/dev.h"
#include "fs/devices.h"
#include "fs/path.h"
#include "fs/sock.h"
#include "fs/tty.h"
#include "gpu/gpu.h"
#include "native/native.h"
#include "Boot.h"

int fakefs_bind_mount(const char *linux_path, const char *host_path, bool read_only);
int fakefs_bind_mount_set_owner(const char *linux_path, uint32_t uid, uint32_t gid);

static void (*halted)(void);
static void on_halt(int status) { (void) status; if (halted) halted(); }

static int put_file(const char *path, const char *text) {
    struct fd *fd = generic_open(path, O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0644);
    if (IS_ERR(fd)) return (int) PTR_ERR(fd);
    ssize_t n = fd->ops->write(fd, text, strlen(text));
    fd_close(fd);
    return n < 0 ? (int) n : 0;
}

// Put the app's version of our own files into a system that is older or newer.
#define STAMP "/var/lib/linuxios/update"
static bool prepare_update(const char *host_path) {
    struct stat st;
    int in = host_path ? open(host_path, O_RDONLY | O_CLOEXEC) : -1;
    if (in < 0) return false;
    char want[64] = "", have[64] = "", buffer[65536];
    uint64_t hash = 0xcbf29ce484222325;
    ssize_t n;
    if (fstat(in, &st) == 0) while ((n = read(in, buffer, sizeof buffer)) > 0) for (ssize_t i = 0; i < n; i++) hash = (hash ^ (uint8_t) buffer[i]) * 0x100000001b3;
    snprintf(want, sizeof want, "%016llx", (unsigned long long) hash);
    struct fd *fd = generic_open(STAMP, O_RDONLY_, 0);
    if (!IS_ERR(fd)) { fd->ops->read(fd, have, sizeof have - 1); fd_close(fd); }
    bool update = strcmp(want, have) != 0;
    if (update) {
        fd = generic_open("/run/linuxios/update.tar", O_WRONLY_ | O_CREAT_ | O_TRUNC_, 0600);
        if (IS_ERR(fd)) update = false;
        else {
            lseek(in, 0, SEEK_SET);
            while ((n = read(in, buffer, sizeof buffer)) > 0) if (fd->ops->write(fd, buffer, n) != n) { update = false; break; }
            fd_close(fd);
        }
        if (update) put_file("/run/linuxios/update.id", want);
    }
    close(in);
    return update;
}

static char message[256];
static const char *failed(const char *what, int err) {
    snprintf(message, sizeof message, "%s failed (%d)", what, err);
    return message;
}

const char *boot_native_status(void) { return native_status(); }

const char *boot_linux(const struct boot_config *c) {
    int err;
    // Without the packs everything still works, just interpreted.
    native_init(c->packs, c->index);
    gpu_init(c->gpu);
    if ((err = mount_root(&fakefs, c->root)) < 0) return failed("Opening the file system", err);
    if ((err = become_first_process()) < 0) return failed("Creating the first process", err);
    if ((err = prepare_guest_runtime_dirs()) < 0) return failed("Preparing the file system", err);

    static const struct { const char *path; int major, minor; } nodes[] = {
        {"/dev/null", MEM_MAJOR, DEV_NULL_MINOR}, {"/dev/zero", MEM_MAJOR, DEV_ZERO_MINOR}, {"/dev/full", MEM_MAJOR, DEV_FULL_MINOR},
        {"/dev/random", MEM_MAJOR, DEV_RANDOM_MINOR}, {"/dev/urandom", MEM_MAJOR, DEV_URANDOM_MINOR},
        {"/dev/tty", TTY_ALTERNATE_MAJOR, DEV_TTY_MINOR}, {"/dev/console", TTY_ALTERNATE_MAJOR, DEV_CONSOLE_MINOR},
        {"/dev/ptmx", TTY_ALTERNATE_MAJOR, DEV_PTMX_MINOR}, {"/dev/linuxios", DYN_DEV_MAJOR, LX_DEV_MINOR},
    };
    for (unsigned i = 0; i < sizeof nodes / sizeof *nodes; i++)
        generic_mknodat(AT_PWD, nodes[i].path, S_IFCHR | 0666, dev_make(nodes[i].major, nodes[i].minor));
    generic_setattrat(AT_PWD, "/dev/linuxios", (struct attr) {.type = attr_mode, .mode = S_IFCHR | 0666}, false);
    generic_mkdirat(AT_PWD, "/dev/pts", 0755);
    do_mount(&procfs, "proc", "/proc", "", 0);
    do_mount(&devptsfs, "devpts", "/dev/pts", "", 0);
    lx_display_init(c->host);

    generic_mkdirat(AT_PWD, "/run/linuxios", 0755);
    put_file("/run/linuxios/device", c->device);
    put_file("/run/linuxios/run", getenv("LX_RUN") ?: "");   // for tests: a script to run on the desktop
    put_file("/run/linuxios/run.root", getenv("LX_RUN_ROOT") ?: "");   // and one for process 1
    put_file("/etc/resolv.conf", c->resolv_conf);

    if (c->documents) {
        generic_mkdirat(AT_PWD, "/media/Files", 0755);
        if (fakefs_bind_mount("/media/Files", c->documents, false) >= 0) fakefs_bind_mount_set_owner("/media/Files", 1000, 1000);
    }

    sock_tmp_prefix = strdup(c->socket_prefix);
    halted = c->halted;
    halt_hook = on_halt;

    for (int i = 0; i < 3; i++) {
        struct fd *fd = generic_open("/dev/null", O_RDWR_, 0);
        if (IS_ERR(fd)) return failed("Opening /dev/null", (int) PTR_ERR(fd));
        if ((err = f_install(fd, 0)) < 0) return failed("Opening /dev/null", err);
    }
    static const char argv[] = "/usr/lib/linuxios/init\0";
    static const char envp[] = "HOME=/root\0PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin\0";
    static const char update[] = "/bin/sh\0-c\0cd /; tar xpf /run/linuxios/update.tar --unlink-first && mv /run/linuxios/update.id " STAMP
        "; rm -f /run/linuxios/update.*; exec /usr/lib/linuxios/init\0";
    if (prepare_update(c->update)) err = do_execve("/bin/sh", 3, update, envp);
    else err = do_execve("/usr/lib/linuxios/init", 1, argv, envp);
    if (err < 0) return failed("Starting Debian", err);
    if ((err = task_start(current)) < 0) return failed("Starting Debian", err);
    return NULL;
}
