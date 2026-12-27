#include <compression.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "Archive.h"

struct job {
    const uint8_t *map;
    const struct archive_header *h;
    const struct archive_block *blocks;
    int dir;
    atomic_uint next;
    atomic_ullong done;
    atomic_int error;
};

static bool put_all(int fd, const uint8_t *p, size_t n, off_t off) {
    while (n) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w < 0) { if (errno == EINTR) continue; return false; }
        p += w; n -= w; off += w;
    }
    return true;
}

static bool unpack_block(struct job *j, const struct archive_block *b, uint8_t *raw, void *scratch) {
    if (compression_decode_buffer(raw, b->raw, j->map + b->off, b->size, scratch, COMPRESSION_LZFSE) != b->raw) { errno = EILSEQ; return false; }
    char path[4096];
    for (size_t at = 0; at + sizeof(struct archive_record) <= b->raw; ) {
        struct archive_record r;
        memcpy(&r, raw + at, sizeof r);
        at += sizeof r;
        if (r.path_len >= sizeof path || at + r.path_len + r.size > b->raw) { errno = EILSEQ; return false; }
        memcpy(path, raw + at, r.path_len); path[r.path_len] = 0;
        at += r.path_len;
        // A large file is spread over blocks. When two threads create it at the
        // same time, APFS sometimes fails one of them with ENOENT.
        int fd = -1;
        for (int tries = 0; tries < 50 && (fd = openat(j->dir, path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644)) < 0 && errno == ENOENT; tries++) usleep(200);
        if (fd < 0) return false;
        bool ok = put_all(fd, raw + at, r.size, r.file_off);
        int e = errno;
        close(fd);
        if (!ok) { errno = e; return false; }
        at += r.size;
    }
    return true;
}

static void *worker(void *arg) {
    struct job *j = arg;
    uint32_t largest = 0;
    for (uint32_t i = 0; i < j->h->nblock; i++) if (j->blocks[i].raw > largest) largest = j->blocks[i].raw;
    uint8_t *raw = malloc(largest);
    void *scratch = malloc(compression_decode_scratch_buffer_size(COMPRESSION_LZFSE));
    for (uint32_t i; raw && scratch && !atomic_load(&j->error) && (i = atomic_fetch_add(&j->next, 1)) < j->h->nblock; ) {
        if (!unpack_block(j, &j->blocks[i], raw, scratch)) { atomic_store(&j->error, errno ? errno : EIO); break; }
        madvise((void *) ((uintptr_t) (j->map + j->blocks[i].off) & ~16383ul), j->blocks[i].size, MADV_DONTNEED);
        atomic_fetch_add(&j->done, j->blocks[i].raw);
    }
    if (!raw || !scratch) atomic_store(&j->error, ENOMEM);
    free(raw); free(scratch);
    return NULL;
}

bool archive_unpack(const char *archive, const char *dir, void (*progress)(double), char *error, unsigned error_size) {
#define FAIL(what) do { snprintf(error, error_size, "%s: %s", what, strerror(errno)); goto out; } while (0)
    bool ok = false;
    uint8_t *map = MAP_FAILED, *tables = NULL;
    struct stat st = {0};
    struct job j = {.dir = -1};
    int fd = open(archive, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, &st) < 0) FAIL("Opening the system image");
    map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) FAIL("Reading the system image");
    const struct archive_header *h = (void *) map;
    if (st.st_size < (off_t) sizeof *h || h->magic != ARCHIVE_MAGIC) { errno = EILSEQ; FAIL("Reading the system image"); }
    if (mkdir(dir, 0755) < 0 || (j.dir = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) FAIL("Creating the system folder");
    tables = malloc(h->tables_raw);
    if (!tables || compression_decode_buffer(tables, h->tables_raw, map + h->tables_off, h->tables_size, NULL, COMPRESSION_LZFSE) != h->tables_raw) {
        errno = EILSEQ; FAIL("Reading the system image");
    }
    const char *p = (const char *) tables;
    for (uint32_t i = 0; i < h->ndir; i++, p += strlen(p) + 1)
        if (mkdirat(j.dir, p, 0755) < 0) FAIL("Creating folders");
    j.map = map; j.h = h; j.blocks = (const void *) (map + h->blocks_off);
    int cores = 2; size_t len = sizeof cores;
    sysctlbyname("hw.activecpu", &cores, &len, NULL, 0);
    if (cores > 6) cores = 6;
    pthread_t t[6];
    int started = 0;
    while (started < cores && !pthread_create(&t[started], NULL, worker, &j)) started++;
    if (!started) { errno = EAGAIN; FAIL("Unpacking"); }
    while (atomic_load(&j.done) < h->total_raw && !atomic_load(&j.error)) {
        if (progress) progress((double) atomic_load(&j.done) / h->total_raw);
        usleep(50000);
    }
    for (int i = 0; i < started; i++) pthread_join(t[i], NULL);
    if (atomic_load(&j.error)) { errno = atomic_load(&j.error); FAIL("Unpacking"); }
    for (uint32_t i = 0; i < h->nlink; i++) {
        const char *to = p + strlen(p) + 1;
        if (linkat(j.dir, p, j.dir, to, 0) < 0) FAIL("Creating links");
        p = to + strlen(to) + 1;
    }
    if (progress) progress(1);
    ok = true;
out:
    if (j.dir >= 0) close(j.dir);
    if (map != MAP_FAILED) munmap(map, st.st_size);
    if (fd >= 0) close(fd);
    free(tables);
    return ok;
}
