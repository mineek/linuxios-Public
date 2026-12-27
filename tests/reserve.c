// Reservations larger than the address space (native_mem.c, "on paper").
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <stdint.h>
static int bad;
#define CHECK(x) do { int ok = !!(x); printf("%s %s\n", ok ? "ok  " : "FAIL", #x); bad += !ok; } while (0)
#define G (1ull << 30)
int main(void) {
    char *box[3];
    for (int i = 0; i < 3; i++) {
        char *p = mmap(0, 16 * G, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(p != MAP_FAILED);
        char *base = (char *) (((uintptr_t) p + 8 * G - 1) & ~(8 * G - 1));
        if (base != p) munmap(p, base - p);
        CHECK(munmap(base + 8 * G, p + 16 * G - (base + 8 * G)) == 0);
        CHECK(mprotect(base, 32 << 20, PROT_READ | PROT_WRITE) == 0);
        memset(base, i + 1, 32 << 20);
        box[i] = base;
    }
    char *other = mmap(0, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(other, 9, 1 << 20);
    CHECK(box[0] != box[1] && box[1] != box[2]);
    CHECK(munmap(box[1], 8 * G) == 0);
    CHECK(box[0][12345] == 1 && box[2][12345] == 3 && other[999] == 9);
    CHECK(mprotect(box[1], 16384, PROT_READ) != 0);
    CHECK(munmap(box[0], 8 * G) == 0 && munmap(box[2], 8 * G) == 0);
    CHECK(other[4096] == 9);
    printf("%d failed\n", bad);
    return bad;
}
