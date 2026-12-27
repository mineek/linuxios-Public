#include <TargetConditionals.h>
#include <CommonCrypto/CommonDigest.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "fs/fd.h"
#include "native/jit.h"
#include "native/late.h"
#include "native/native.h"
#include "native/native_mem.h"
#include "kernel/calls.h"
#include "kernel/task.h"

#define ELFPACK_LIBRARY
#include "../../tools/elfpack/elfpack.c"

#define VERSION 1                          // change it when elfpack's output changes
#define KEEP_DAYS 60                       // for what is no longer used

static char dir[1024], status[256] = "off";
static _Atomic(late_signer) signer;
static _Atomic unsigned added;

const char *late_status(void) { return status; }

// ---- what is known about files -------------------------------------------------

struct known {
    struct known *next;
    dev_t dev; ino_t ino; off_t size; struct timespec mtime;
    const struct np_mod *mod;              // NULL: stays interpreted
};
static struct known *_Atomic table[4096];

static struct known *_Atomic *bucket(const struct stat *st) { return &table[(st->st_ino * 0x9e3779b97f4a7c15ull) >> 52]; }
static struct known *look_up(const struct stat *st) {
    for (struct known *k = *bucket(st); k; k = k->next)
        if (k->ino == st->st_ino && k->dev == st->st_dev && k->size == st->st_size &&
            k->mtime.tv_sec == st->st_mtimespec.tv_sec && k->mtime.tv_nsec == st->st_mtimespec.tv_nsec) return k;
    return NULL;
}
static void remember(const struct stat *st, const struct np_mod *mod) {
    struct known *k = malloc(sizeof *k);
    if (!k) return;
    *k = (struct known) {*bucket(st), st->st_dev, st->st_ino, st->st_size, st->st_mtimespec, mod};
    atomic_store(bucket(st), k);           // writers hold the lock; entries are never freed
}

static bool stat_file(struct fd *fd, struct stat *st) {
    return fd->ops->pread && fd->real_fd >= 0 && !fstat(fd->real_fd, st) && S_ISREG(st->st_mode);
}

const struct np_mod *late_find(struct fd *fd) {
    struct stat st;
    if (!signer || !stat_file(fd, &st)) return NULL;
    struct known *k = look_up(&st);
    return k ? k->mod : NULL;
}

void late_fix_headers(void *start, size_t size) {
    Elf64_Ehdr *eh = start;
    if (size < sizeof *eh || memcmp(eh->e_ident, ELFMAG, 4) || eh->e_ident[4] != ELFCLASS64 || eh->e_machine != EM_AARCH64 ||
        eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phoff > size) return;
    for (size_t at = eh->e_phoff, i = 0; i < eh->e_phnum && at + sizeof(Elf64_Phdr) <= size; i++, at += sizeof(Elf64_Phdr)) {
        Elf64_Phdr ph;
        memcpy(&ph, (char *) start + at, sizeof ph);
        if (ph.p_type != PT_LOAD || ph.p_align <= NP_PAGE) continue;
        ph.p_align = NP_PAGE;
        memcpy((char *) start + at, &ph, sizeof ph);
    }
}

// ---- the Mach-O file -----------------------------------------------------------

#define ALIGN(n) (((n) + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1))

static bool write_all(int fd, const void *p, size_t n) {
    for (const char *c = p; n; ) {
        ssize_t w = write(fd, c, n < 1 << 30 ? n : 1 << 30);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        c += w; n -= w;
    }
    return true;
}

// A dylib with the pack and its index as sections; dyld never sees it.
static bool write_macho(const char *path, const struct buf *code, const struct buf *index, const uint8_t uuid[16]) {
    struct {
        struct mach_header_64 h;
        struct segment_command_64 text; struct section_64 guest, index;
        struct segment_command_64 link;
        struct dylib_command id; char name[16];
        struct symtab_command sym;
        struct dysymtab_command dysym;
        struct uuid_command uuid;
        struct build_version_command build;
    } m = {0};
    static const char zero[NP_PAGE];
    const uint64_t index_off = NP_PAGE + ALIGN(code->n), end = index_off + ALIGN(index->n);
    if (end > 0xf0000000u) { errno = EFBIG; return false; }
    m.h = (struct mach_header_64) {MH_MAGIC_64, CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64_ALL, MH_DYLIB, 7,
        sizeof m - sizeof m.h, MH_NOUNDEFS | MH_DYLDLINK | MH_TWOLEVEL | MH_NO_REEXPORTED_DYLIBS, 0};
    m.text = (struct segment_command_64) {LC_SEGMENT_64, sizeof m.text + 2 * sizeof m.guest, SEG_TEXT, 0, end, 0, end,
        VM_PROT_READ | VM_PROT_EXECUTE, VM_PROT_READ | VM_PROT_EXECUTE, 2, 0};
    m.guest = (struct section_64) {"__guest", SEG_TEXT, NP_PAGE, code->n, NP_PAGE, 14, 0, 0, S_ATTR_PURE_INSTRUCTIONS};
    m.index = (struct section_64) {"__index", SEG_TEXT, index_off, index->n, index_off, 14};
    m.link = (struct segment_command_64) {LC_SEGMENT_64, sizeof m.link, SEG_LINKEDIT, end, NP_PAGE, end, 16, VM_PROT_READ, VM_PROT_READ};
    m.id = (struct dylib_command) {LC_ID_DYLIB, sizeof m.id + sizeof m.name, {{sizeof m.id}, 1, 1 << 16, 1 << 16}};
    strcpy(m.name, "guest.dylib");
    m.sym = (struct symtab_command) {LC_SYMTAB, sizeof m.sym, end, 0, end, 16};
    m.dysym = (struct dysymtab_command) {LC_DYSYMTAB, sizeof m.dysym};
    m.uuid = (struct uuid_command) {LC_UUID, sizeof m.uuid};
    memcpy(m.uuid.uuid, uuid, 16);
#if TARGET_OS_SIMULATOR
    const uint32_t platform = PLATFORM_IOSSIMULATOR;
#elif TARGET_OS_IPHONE
    const uint32_t platform = PLATFORM_IOS;
#else
    const uint32_t platform = PLATFORM_MACOS;
#endif
    m.build = (struct build_version_command) {LC_BUILD_VERSION, sizeof m.build, platform, 16 << 16, 16 << 16, 0};
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    bool ok = write_all(fd, &m, sizeof m) && write_all(fd, zero, NP_PAGE - sizeof m) &&
        write_all(fd, code->p, code->n) && write_all(fd, zero, ALIGN(code->n) - code->n) &&
        write_all(fd, index->p, index->n) && write_all(fd, zero, ALIGN(index->n) - index->n) && write_all(fd, zero, 16);
    int err = errno;
    close(fd);
    errno = err;
    return ok;
}

// ---- translating ---------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static bool make(const char *path, const char *name, uint8_t *file, size_t size, const uint8_t id[20], char *error, size_t error_size) {
    mods.n = fixes.n = sites.n = plains.n = pack.n = 0; pack_no = 0;
    const char *why = do_image(name, file, size, false, id);
    if (!why && !mods.n) why = "no code";
    if (why) { snprintf(error, error_size, "%s", why); return false; }
    struct np_header h = {.magic = NP_MAGIC, .nmod = 1, .nfix = fixes.n / sizeof(struct np_fix), .nsite = sites.n / sizeof(struct np_site), .npack = 1};
    h.mod_off = sizeof h; h.fix_off = h.mod_off + mods.n; h.site_off = h.fix_off + fixes.n; h.plain_off = h.site_off + sites.n;
    struct buf index = {0};
    put(&index, &h, sizeof h); put(&index, mods.p, mods.n); put(&index, fixes.p, fixes.n); put(&index, sites.p, sites.n); put(&index, plains.p, plains.n);
    char tmp[1200]; snprintf(tmp, sizeof tmp, "%s.new", path);
    bool ok = write_macho(tmp, &pack, &index, id);
    if (!ok) snprintf(error, error_size, "%s: %s", tmp, strerror(errno));
    free(index.p);
    struct buf *all[] = {&mods, &fixes, &sites, &plains, &pack};
    for (int i = 0; i < 5; i++) { free(all[i]->p); *all[i] = (struct buf) {0}; }
    if (ok) ok = signer(tmp, error, error_size);
    if (ok && rename(tmp, path) < 0) { snprintf(error, error_size, "%s: %s", path, strerror(errno)); ok = false; }
    if (!ok) unlink(tmp);
    return ok;
}

void late_prepare(struct fd *fd) {
    struct stat st;
    Elf64_Ehdr eh;
    if (!signer || !native_available() || !stat_file(fd, &st) || look_up(&st)) return;
    if (pread(fd->real_fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.e_ident, ELFMAG, 4) || eh.e_ident[4] != ELFCLASS64 ||
        eh.e_machine != EM_AARCH64 || eh.e_type != ET_DYN) return;
    if (native_find(fd)) {
        pthread_mutex_lock(&lock);
        if (!look_up(&st)) remember(&st, NULL);   // the app has it: do not ask again
        pthread_mutex_unlock(&lock);
        return;
    }
    // Something being built, such as the tests of a configure script, is
    // likely to run once and change again.
    const time_t age = time(NULL) - st.st_mtimespec.tv_sec;
    if (age >= 0 && age < 60) return;

    pthread_mutex_lock(&lock);
    if (look_up(&st)) { pthread_mutex_unlock(&lock); return; }
    struct timespec from, to;
    clock_gettime(CLOCK_MONOTONIC, &from);
    const struct np_mod *mod = NULL;
    char error[512] = "", name[1024] = "?";
    fcntl(fd->real_fd, F_GETPATH_NOFIRMLINK, name);
    const char *leaf = strrchr(name, '/'); leaf = leaf ? leaf + 1 : name;
    bool made = false;
    // A copy, since the file can change or shrink meanwhile; zeros follow it.
    uint8_t *file = calloc(1, st.st_size + 4096);
    off_t got = 0;
    while (file && got < st.st_size) {
        ssize_t n = pread(fd->real_fd, file + got, st.st_size - got < 1 << 30 ? st.st_size - got : 1 << 30, got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += n;
    }
    if (file && got == st.st_size) {
        uint8_t hash[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256_CTX c; CC_SHA256_Init(&c);
        for (off_t at = 0; at < got; at += 1 << 30) CC_SHA256_Update(&c, file + at, (CC_LONG) (got - at < 1 << 30 ? got - at : 1 << 30));
        CC_SHA256_Final(hash, &c);
        char path[1100]; int n = snprintf(path, sizeof path, "%s/%d-", dir, VERSION);
        for (int i = 0; i < 20; i++) n += snprintf(path + n, sizeof path - n, "%02x", hash[i]);
        if (!access(path, F_OK)) {
            utimes(path, NULL);            // in use
            if (!(mod = native_add_late(path, error, sizeof error))) unlink(path);   // from another certificate, perhaps
        }
        if (!mod && (made = make(path, leaf, file, got, hash, error, sizeof error)))
            mod = native_add_late(path, error, sizeof error);
    } else snprintf(error, sizeof error, "could not read it");
    free(file);
    remember(&st, mod);
    pthread_mutex_unlock(&lock);
    clock_gettime(CLOCK_MONOTONIC, &to);
    if (mod) snprintf(status, sizeof status, "%u more images", ++added);
    if (made || !mod) printk("LATE: %s: %s (%ld KB, %ld ms)\n", leaf, mod ? "translated" : error, (long) (st.st_size >> 10),
        (long) (to.tv_sec - from.tv_sec) * 1000 + (to.tv_nsec - from.tv_nsec) / 1000000);
}

// An index for text without stubs.
static void put_plain_index(struct buf *index, uint32_t size) {
    struct np_mod mod = {.text_end = size, .stub_start = size, .stub_end = size, .image_end = size};
    struct np_header h = {.magic = NP_MAGIC, .nmod = 1, .npack = 1, .mod_off = sizeof h};
    h.fix_off = h.site_off = h.plain_off = sizeof h + sizeof mod;
    put(index, &h, sizeof h); put(index, &mod, sizeof mod);
}

bool late_sign_code(const void *p, size_t size, void *at) {
    static _Atomic unsigned serial;
    char path[1100], error[512] = "";
    const unsigned n = ++serial;
    snprintf(path, sizeof path, "%s/.codej%u", dir, n);
    const struct buf code = {.p = (uint8_t *) p, .n = size};
    struct buf index = {0};
    put_plain_index(&index, (uint32_t) size);
    uint8_t uuid[16] = {1}; memcpy(uuid + 4, &n, sizeof n);
    bool ok = write_macho(path, &code, &index, uuid);
    if (!ok) snprintf(error, sizeof error, "%s: %s", path, strerror(errno));
    ok = ok && signer(path, error, sizeof error) && native_map_code(path, at, size, error, sizeof error);
    free(index.p);
    unlink(path);
    if (!ok) printk("LATE: generated code: %s\n", error);
    return ok;
}

static int64_t publish(uint64_t addr, uint64_t size) {
    static _Atomic unsigned serial;
    struct mem *mem = current->mem;
    if (!mem->nm || addr % NP_PAGE || size % NP_PAGE || !size || size > 64 << 20) return _EINVAL;
    if (!nmem_can_publish(mem, addr, size)) return _EFAULT;
    char path[1100], error[512] = "";
    const unsigned n = ++serial;
    snprintf(path, sizeof path, "%s/.code%u", dir, n);
    const struct buf code = {.p = (uint8_t *) addr, .n = size};
    struct buf index = {0};
    put_plain_index(&index, (uint32_t) size);
    uint8_t uuid[16] = {0}; memcpy(uuid, &n, sizeof n);
    const struct np_mod *mod = NULL;
    if (!write_macho(path, &code, &index, uuid)) snprintf(error, sizeof error, "%s: %s", path, strerror(errno));
    else if (signer(path, error, sizeof error)) mod = native_add_late(path, error, sizeof error);
    free(index.p);
    int err = _EPERM;
    if (mod) {
        write_wrlock(&mem->lock);
        err = nmem_publish(mem, mod, addr, size);
        write_wrunlock(&mem->lock);
        native_close_late(mod);
    }
    unlink(path);                          // not earlier: macOS may refuse to run a deleted file
    if (err < 0) printk("LATE: publishing %#llx+%#llx: %s (%d)\n", (unsigned long long) addr, (unsigned long long) size, error, err);
    return err;
}

int64_t late_code_call(uint64_t op, uint64_t a, uint64_t b) {
    switch (op) {
        case CODE_AVAILABLE: jit_off(current->mem); return signer && native_available() && current->mem->nm;
        case CODE_PUBLISH: return signer && native_available() ? publish(a, b) : _EPERM;
        case CODE_IS_NATIVE: return native_page_kind(a) == NATIVE_TEXT;
    }
    return _EINVAL;
}

bool late_test(char *error, size_t error_size) {
    struct buf code = {0}, index = {0};
    const uint32_t ret = 0xd65f03c0;
    for (unsigned i = 0; i < NP_PAGE / 4; i++) put(&code, &ret, 4);
    put_plain_index(&index, NP_PAGE);
    static const uint8_t uuid[16];
    char path[1100]; snprintf(path, sizeof path, "%s/.test", dir);
    unlink(path);
    bool ok = write_macho(path, &code, &index, uuid);
    if (!ok) snprintf(error, error_size, "%s: %s", path, strerror(errno));
    ok = ok && signer(path, error, error_size) && native_add_late(path, error, error_size);
    unlink(path);
    free(code.p); free(index.p);
    return ok;
}

void late_init(const char *d, late_signer sign) {
    snprintf(dir, sizeof dir, "%s", d);
    mkdir(dir, 0755);
    DIR *all = opendir(dir);
    if (!all) { snprintf(status, sizeof status, "%s: %s", d, strerror(errno)); return; }
    const time_t now = time(NULL);
    for (struct dirent *e; (e = readdir(all)); ) {
        struct stat st;
        if (!strncmp(e->d_name, ".code", 5)) unlinkat(dirfd(all), e->d_name, 0);
        if (e->d_name[0] == '.' || fstatat(dirfd(all), e->d_name, &st, 0)) continue;
        if (now - st.st_mtimespec.tv_sec > KEEP_DAYS * 86400 || atoi(e->d_name) != VERSION || strstr(e->d_name, ".new")) unlinkat(dirfd(all), e->d_name, 0);
    }
    closedir(all);
    snprintf(status, sizeof status, "ready");
    signer = sign;
    if (sign) jit_init();
}
