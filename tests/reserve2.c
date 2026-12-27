// A 2 GB reservation in an address space that may not have that much left.
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
int main(void) {
    int n = 0; char *p[8];
    for (; n < 8 && (p[n] = mmap(0, 2044ul << 20, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0)) != MAP_FAILED; n++)
        if (mprotect(p[n], 8 << 20, PROT_READ | PROT_WRITE)) { perror("mprotect"); return 1; } else memset(p[n], n + 1, 8 << 20);
    for (int i = 0; i < n; i++) if (p[i][12345] != i + 1) { puts("FAIL contents"); return 1; }
    for (int i = 0; i < n; i++) if (munmap(p[i], 2044ul << 20)) { puts("FAIL munmap"); return 1; }
    printf("%d of 8 reservations\n", n);
    return n != 8;
}
