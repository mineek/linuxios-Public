// Native code for programs that did not come with the app.
//
// iOS runs any code that is signed with the certificate the app itself is
// signed with. Given that certificate, an ELF file that is about to be mapped
// for the first time goes through elfpack right here; the result is wrapped in
// a Mach-O file, signed, kept in a cache and used like the packs in the app.
#ifndef LATE_H
#define LATE_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct np_mod;
struct fd;

// Signs the Mach-O file at path in place, or explains why it could not.
typedef bool (*late_signer)(const char *path, char *error, size_t error_size);
// Start (or, with another signer, go on) translating; dir holds the cache.
void late_init(const char *dir, late_signer sign);
// Does the system take what the signer makes?
bool late_test(char *error, size_t error_size);
// Translate the image in fd if that is useful and was not done. This can take
// a while: call it without holding locks, before mapping the file as code.
void late_prepare(struct fd *fd);
// The dynamic loader has read the start of a library (832 bytes, which nothing
// else reads). Debian aligns segments to 64K, for which the loader reserves
// memory by itself, leaving no room for stubs; let it see 16K, the page size.
void late_fix_headers(void *start, size_t size);
// The result for the contents of an open file, or NULL.
const struct np_mod *late_find(struct fd *fd);
// For programs that generate code and know about this, which is box64 (see
// rootfs/src/box64). System call CODE_SYSCALL, x0 is one of:
#define CODE_SYSCALL 0x4c59
enum {
    CODE_AVAILABLE,                        // 1 if the others work
    CODE_PUBLISH,                          // x1, x2: this range of whole 16K pages is finished and never written again; run it natively
    CODE_IS_NATIVE,                        // x1: can native code branch to this address?
};
// Published code runs unchanged and unchecked: it must not use x18, the thread
// pointer or system calls, and only branch to addresses that are native.
int64_t late_code_call(uint64_t op, uint64_t a, uint64_t b);
// Put finished code, signed, at an address. size and at are whole pages.
bool late_sign_code(const void *code, size_t size, void *at);
// "N programs translated", or the last error
const char *late_status(void);

// native.c: use the translated image at path from now on
const struct np_mod *native_add_late(const char *path, char *error, size_t error_size);
// It is mapped where it is needed, and only there: give back its file.
void native_close_late(const struct np_mod *mod);
#endif
