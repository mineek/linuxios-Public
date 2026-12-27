#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <mach/mach.h>
#include "debug.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/task.h"
#include "kernel/vdso.h"
#include "fs/fd.h"
#include "asbestos/asbestos.h"
#include "native/native.h"
#include "native/jit.h"
#include "native/native_mem.h"

#define HOST_PAGES (NP_PAGE / PAGE_SIZE)
#define HOST_ROUND(pages) (((pages) + HOST_PAGES - 1) & ~(pages_t) (HOST_PAGES - 1))
#define ADDR(page) ((uint64_t) (page) << PAGE_BITS)

struct vma {
    page_t start, end;
    struct data *data;
    size_t offset;
    unsigned flags;
};
struct module { const struct np_mod *mod; uint64_t base; };

struct nmem {
    struct vma *v; size_t n, cap;
    size_t last;                           // index hint
    page_t pend, pend_end;                 // reserved by find_hole, not mapped yet
    page_t brk, brk_end;                   // stays reserved while unmapped
    struct module *mods; size_t nmods, modcap;
    struct paper { page_t start, end; } *paper; size_t npaper;
};

int nmem_init(struct mem *mem) {
    mem->nm = calloc(1, sizeof *mem->nm);
    if (!mem->nm) return _ENOMEM;
    mem->page_size = NP_PAGE;
    return 0;
}

// ---- lookup ----------------------------------------------------------------

// First VMA that ends after page.
static size_t vfind(struct nmem *nm, page_t page) {
    size_t h = nm->last;
    if (h < nm->n && nm->v[h].start <= page && page < nm->v[h].end) return h;
    size_t lo = 0, hi = nm->n;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (nm->v[mid].end <= page) lo = mid + 1; else hi = mid; }
    nm->last = lo;
    return lo;
}
static struct vma *vat(struct nmem *nm, page_t page) {
    size_t i = vfind(nm, page);
    return i < nm->n && nm->v[i].start <= page ? &nm->v[i] : NULL;
}

// Callers of mem_pt only read the entry (or write through entry->data), and
// hold at most a few at a time.
struct pt_entry *nmem_pt(struct mem *mem, page_t page) {
    static __thread struct pt_entry ring[8];
    static __thread unsigned next;
    struct vma *v = vat(mem->nm, page);
    if (!v) return NULL;
    struct pt_entry *e = &ring[next++ % 8];
    e->data = v->data;
    e->offset = v->offset + ((page - v->start) << PAGE_BITS);
    e->flags = v->flags;
    return e;
}

void nmem_next_page(struct mem *mem, page_t *page) {
    page_t p = *page + 1;
    size_t i = vfind(mem->nm, p);
    if (i == mem->nm->n) *page = MEM_PAGES;
    else *page = p < mem->nm->v[i].start ? mem->nm->v[i].start : p;
}

void nmem_page_counts(struct mem *mem, unsigned long *mapped, unsigned long *shared, unsigned long *anonymous) {
    for (size_t i = 0; i < mem->nm->n; i++) {
        struct vma *v = &mem->nm->v[i];
        if (!(v->flags & P_RWX)) continue;
        *mapped += v->end - v->start;
        if (v->flags & P_SHARED) *shared += v->end - v->start;
        else if (v->flags & P_ANONYMOUS) *anonymous += v->end - v->start;
    }
}

// ---- bookkeeping -----------------------------------------------------------

static bool vinsert(struct nmem *nm, size_t at, struct vma v) {
    if (nm->n == nm->cap) {
        size_t cap = nm->cap ? nm->cap * 2 : 64;
        struct vma *n = realloc(nm->v, cap * sizeof *n);
        if (!n) return false;
        nm->v = n; nm->cap = cap;
    }
    memmove(nm->v + at + 1, nm->v + at, (nm->n - at) * sizeof *nm->v);
    nm->v[at] = v;
    nm->n++;
    return true;
}
// Make page a VMA boundary.
static bool vsplit(struct nmem *nm, page_t page) {
    struct vma *v = vat(nm, page);
    if (!v || v->start == page) return true;
    size_t i = v - nm->v;
    struct vma tail = *v;
    tail.offset += (page - v->start) << PAGE_BITS;
    tail.start = page;
    if (!vinsert(nm, i + 1, tail)) return false;
    nm->v[i].end = page;
    tail.data->refcount++;
    return true;
}
static void changed(struct mem *mem) { __atomic_add_fetch(&mem->mmu.changes, 1, __ATOMIC_RELEASE); }

static void drop_modules(struct mem *mem, uint64_t start, uint64_t end);

// Forget VMAs in a range without touching the host mapping.
static bool vdrop(struct mem *mem, page_t start, page_t end) {
    struct nmem *nm = mem->nm;
    if (!vsplit(nm, start) || !vsplit(nm, end)) return false;
    size_t a = vfind(nm, start), b = a;
    while (b < nm->n && nm->v[b].start < end) {
        if (nm->v[b].flags & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, nm->v[b].start, nm->v[b].end);
        data_release(nm->v[b].data);
        b++;
    }
    if (a != b) {
        memmove(nm->v + a, nm->v + b, (nm->n - b) * sizeof *nm->v);
        nm->n -= b - a;
        changed(mem);
    }
    nm->last = 0;
    return true;
}

static bool within(page_t start, page_t end, page_t a, page_t b) { return start >= a && end <= b; }

// Give back the parts of the pending hole that nobody mapped.
static void release_pending(struct nmem *nm) {
    page_t p = nm->pend;
    while (p < nm->pend_end) {
        size_t i = vfind(nm, p);
        page_t next = i < nm->n ? nm->v[i].start : nm->pend_end;
        if (next > nm->pend_end) next = nm->pend_end;
        if (next > p) munmap((void *) ADDR(p), ADDR(next - p));
        if (i >= nm->n || nm->v[i].start >= nm->pend_end) break;
        p = nm->v[i].end;
    }
    nm->pend = nm->pend_end = 0;
}

static bool host_reserve(page_t start, pages_t pages) {
    vm_address_t a = ADDR(start);
    if (vm_map(mach_task_self(), &a, ADDR(pages), 0, VM_FLAGS_FIXED, MACH_PORT_NULL, 0, FALSE,
            VM_PROT_NONE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE) != KERN_SUCCESS) return false;
    return true;
}

// Unmap host memory whose VMAs are gone or about to go. A range must be given
// back exactly once: another process may be handed it right after. So the
// pending hole is settled first, while the VMAs still tell the two apart.
static void settle_pending(struct nmem *nm, page_t a, page_t b) {
    if (nm->pend_end > a && nm->pend < b) release_pending(nm);
}

// Every page of the range must belong to this guest before it is replaced:
// it is mapped, reserved, or free in the host and claimed now.
static bool own(struct nmem *nm, page_t start, page_t end) {
    page_t p = start;
    while (p < end) {
        size_t i = vfind(nm, p);
        if (i < nm->n && nm->v[i].start <= p) { p = nm->v[i].end; continue; }
        page_t next = i < nm->n && nm->v[i].start < end ? nm->v[i].start : end;
        if (!within(p, next, nm->pend, nm->pend_end) && !within(p, next, nm->brk, nm->brk_end) && !host_reserve(p, next - p)) {
            // Partly reserved is still fine if the rest can be claimed.
            bool ok = true;
            for (page_t q = p; q < next; q += HOST_PAGES)
                if (!within(q, q + HOST_PAGES, nm->pend, nm->pend_end) && !within(q, q + HOST_PAGES, nm->brk, nm->brk_end) &&
                        !host_reserve(q, HOST_PAGES)) { ok = false; break; }
            if (!ok) return false;
        }
        p = next;
    }
    return true;
}

bool nmem_is_hole(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    pages = HOST_ROUND(pages);
    if (!pages) return true;
    if (start % HOST_PAGES) return false;
    size_t i = vfind(nm, start);
    if (i < nm->n && nm->v[i].start < start + pages) return false;
    if (within(start, start + pages, nm->brk, nm->brk_end) || within(start, start + pages, nm->pend, nm->pend_end)) return true;
    if (ADDR(start + pages) >> NATIVE_VA_BITS || !host_reserve(start, pages)) return false;
    release_pending(nm);
    nm->pend = start; nm->pend_end = start + pages;
    return true;
}

// The kernel looks for room in a range of its own choice, which can be full or
// lie above that of native_map while there is room elsewhere. Search all of it,
// from where the last search ended.
static void *low_hole(uint64_t size) {
    static _Atomic vm_address_t hint = 1ull << 32;
    const vm_address_t end = 1ull << NATIVE_VA_BITS, first = hint;
    vm_address_t at = first, limit = end;
    for (;;) {
        vm_address_t next = at;
        vm_size_t len = 0;
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t object = MACH_PORT_NULL;
        if (at < limit && vm_region_64(mach_task_self(), &next, &len, VM_REGION_BASIC_INFO_64, (vm_region_info_t) &info, &count, &object) != KERN_SUCCESS)
            next = end;
        if (at + size <= end && next >= at + size && host_reserve(PAGE(at), PAGE(size))) {
            hint = at + size;
            return (void *) at;
        }
        at = (next + len + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1);
        if (at >= limit || !len) {
            if (limit != end || first == 1ull << 32) return MAP_FAILED;
            limit = first;                 // second round, up to where the first began
            at = 1ull << 32;
        }
    }
}

page_t nmem_find_hole(struct mem *mem, pages_t pages) {
    struct nmem *nm = mem->nm;
    pages = HOST_ROUND(pages ? pages : 1);
    void *p = mmap(NULL, ADDR(pages), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED || ((uint64_t) p + ADDR(pages)) >> NATIVE_VA_BITS) {
        if (p != MAP_FAILED) munmap(p, ADDR(pages));
        p = low_hole(ADDR(pages));
    }
    if (p == MAP_FAILED) return BAD_PAGE;
    release_pending(nm);
    nm->pend = PAGE((uint64_t) p); nm->pend_end = nm->pend + pages;
    return nm->pend;
}

page_t nmem_find_hole_for_file(struct mem *mem, struct fd *fd, pages_t pages) {
    const struct np_mod *m = native_find(fd);
    if (m && PAGE(m->stub_end) > pages) pages = PAGE(m->stub_end);
    return nmem_find_hole(mem, pages);
}

void nmem_reserve_brk(struct mem *mem, page_t start, pages_t pages) {
    if (!within(start, start + pages, mem->nm->pend, mem->nm->pend_end)) return;
    mem->nm->brk = start; mem->nm->brk_end = start + pages;
    mem->nm->pend = mem->nm->pend_end = 0;
}

// ---- mapping ---------------------------------------------------------------

static int host_prot(unsigned flags) {
    int prot = PROT_NONE;
    if (flags & P_RWX) prot |= PROT_READ;
    if ((flags & P_WRITE) && !(flags & P_NO_SHARED_WRITE)) prot |= PROT_WRITE;
    return prot;
}

static struct data *new_data(page_t start, pages_t pages, size_t offset) {
    struct data *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->identity = true;
    d->data = (void *) (ADDR(start) - offset);
    d->size = ADDR(pages) + offset;
    d->mapping_offset = offset;
    d->host_fd = -1;
    d->refcount = 1;
    return d;
}

static int add(struct mem *mem, page_t start, pages_t pages, size_t offset, unsigned flags) {
    struct nmem *nm = mem->nm;
    struct data *d = new_data(start, pages, offset);
    if (!d) return _ENOMEM;
    struct vma v = {start, start + pages, d, offset, flags};
    if (!vinsert(nm, vfind(nm, start), v)) { free(d); return _ENOMEM; }
    nm->last = 0;
    changed(mem);
    return 0;
}

// ---- libraries that are only data -----------------------------------------------

// A library with nothing but one read-only segment (libicudata: 30 MB, in use
// by every Qt program) can have the same address in all processes, so one host
// mapping serves them all.
struct common {
    struct common *next;
    dev_t dev; ino_t ino; struct timespec changed;
    page_t start; pages_t pages;
    unsigned refs;
};
static struct common *commons;
static pthread_mutex_t commons_lock = PTHREAD_MUTEX_INITIALIZER;

void nmem_common_put(struct common *c) {
    pthread_mutex_lock(&commons_lock);
    if (--c->refs == 0) {
        struct common **p = &commons;
        while (*p != c) p = &(*p)->next;
        *p = c->next;
        munmap((void *) ADDR(c->start), ADDR(c->pages));
        free(c);
    }
    pthread_mutex_unlock(&commons_lock);
}

static bool only_data(int fd) {
    struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
             uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } eh;
    struct { uint32_t type, flags; uint64_t off, vaddr, paddr, filesz, memsz, align; } ph[16];
    if (pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF\2", 5) || eh.phentsize != sizeof ph[0] ||
            eh.phnum > 16 || pread(fd, ph, eh.phnum * sizeof ph[0], eh.phoff) != (ssize_t) (eh.phnum * sizeof ph[0])) return false;
    int loads = 0;
    for (int i = 0; i < eh.phnum; i++)
        if (ph[i].type == 1) { if (ph[i].flags != 4 || ph[i].off || loads++) return false; }
    return loads == 1;
}

// BAD_PAGE if the file is not of this kind.
page_t nmem_map_common(struct mem *mem, struct fd *fd, pages_t pages, unsigned flags) {
    struct stat st;
    pages = HOST_ROUND(pages);
    if (pages < PAGE(1 << 20) || fstat(fd->real_fd, &st) < 0 || !S_ISREG(st.st_mode) || (uint64_t) st.st_size + NP_PAGE <= ADDR(pages) ||
            !only_data(fd->real_fd)) return BAD_PAGE;
    pthread_mutex_lock(&commons_lock);
    struct common *c;
    for (c = commons; c; c = c->next)
        if (c->dev == st.st_dev && c->ino == st.st_ino && c->pages == pages &&
                !memcmp(&c->changed, &st.st_mtimespec, sizeof c->changed)) break;
    if (!c && (c = calloc(1, sizeof *c))) {
        void *p = mmap(NULL, ADDR(pages), PROT_READ, MAP_PRIVATE, fd->real_fd, 0);
        if (p == MAP_FAILED || ((uint64_t) p + ADDR(pages)) >> NATIVE_VA_BITS) {
            if (p != MAP_FAILED) munmap(p, ADDR(pages));
            p = low_hole(ADDR(pages));
            if (p != MAP_FAILED && mmap(p, ADDR(pages), PROT_READ, MAP_PRIVATE | MAP_FIXED, fd->real_fd, 0) == MAP_FAILED) {
                munmap(p, ADDR(pages));
                p = MAP_FAILED;
            }
        }
        if (p == MAP_FAILED) { free(c); c = NULL; }
        else {
            *c = (struct common) {.next = commons, .dev = st.st_dev, .ino = st.st_ino, .changed = st.st_mtimespec,
                .start = PAGE((uint64_t) p), .pages = pages};
            commons = c;
        }
    }
    if (c) c->refs++;
    pthread_mutex_unlock(&commons_lock);
    if (!c) return BAD_PAGE;
    size_t i = vfind(mem->nm, c->start);
    if ((i < mem->nm->n && mem->nm->v[i].start < c->start + pages) || add(mem, c->start, pages, 0, flags) < 0) {
        nmem_common_put(c);                // this process has it already
        return BAD_PAGE;
    }
    vat(mem->nm, c->start)->data->common = c;
    return c->start;
}

// Memory that somebody else maps and unmaps.
static bool elsewhere(const struct data *d) { return d->common || d->foreign; }

// Memory of the GPU driver: only listed here.
int nmem_map_foreign(struct mem *mem, page_t start, pages_t pages) {
    if (ADDR(start + pages) >> NATIVE_VA_BITS) return _ENOMEM;
    size_t i = vfind(mem->nm, start);
    if (i < mem->nm->n && mem->nm->v[i].start < start + pages) return _EEXIST;
    int err = add(mem, start, pages, 0, P_READ | P_WRITE | P_SHARED);
    if (err < 0) return err;
    struct data *d = vat(mem->nm, start)->data;
    d->foreign = true;
    d->name = "/dev/dri/renderD128";
    return 0;
}

static int prepare(struct mem *mem, page_t start, pages_t pages) {
    for (size_t i = vfind(mem->nm, start); i < mem->nm->n && mem->nm->v[i].start < start + pages; i++)
        if (elsewhere(mem->nm->v[i].data)) return _ENOMEM;   // others use it too
    if (start % HOST_PAGES) {
        printk("NATIVE: unaligned mapping at %#llx\n", (unsigned long long) ADDR(start));
        return _EINVAL;
    }
    if (ADDR(start + pages) >> NATIVE_VA_BITS || !own(mem->nm, start, start + pages)) return _ENOMEM;
    drop_modules(mem, ADDR(start), ADDR(start + pages));
    return vdrop(mem, start, start + pages) ? 0 : _ENOMEM;
}

int nmem_map(struct mem *mem, page_t start, pages_t pages, void *memory, size_t offset, unsigned flags) {
    if (memory == MAP_FAILED) return errno_map();
    pages_t want = pages;
    pages = HOST_ROUND(pages);
    if (offset % NP_PAGE && memory != vdso_data) return _EINVAL;
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if (memory == vdso_data) {
        void *p = mmap((void *) ADDR(start), ADDR(pages), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
        if (p == MAP_FAILED) return _ENOMEM;
        memcpy(p, memory, ADDR(want));
    } else {
        vm_address_t to = ADDR(start);
        vm_prot_t cur, max;
        kern_return_t kr = vm_remap(mach_task_self(), &to, ADDR(pages), 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
            mach_task_self(), (uintptr_t) memory + offset, FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) { printk("NATIVE: remap failed: %d\n", kr); return _ENOMEM; }
        munmap(memory, ADDR(pages) + offset);
    }
    mprotect((void *) ADDR(start), ADDR(pages), host_prot(flags));
    return add(mem, start, pages, offset, flags);
}

int nmem_map_nothing(struct mem *mem, page_t start, pages_t pages, unsigned flags) {
    if (!pages) return 0;
    pages = HOST_ROUND(pages);
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if (mmap((void *) ADDR(start), ADDR(pages), host_prot(flags), MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        return errno_map();
    // Neighbouring anonymous memory is one VMA, as on Linux; allocators that
    // grow in small steps would otherwise leave thousands of them.
    struct nmem *nm = mem->nm;
    flags |= P_ANONYMOUS;
    size_t i = vfind(nm, start);
    if (i > 0 && !(flags & (P_SHARED | P_GROWSDOWN)) && nm->v[i - 1].end == start && nm->v[i - 1].flags == flags &&
            !nm->v[i - 1].data->name && !nm->v[i - 1].data->fd) {
        nm->v[i - 1].end += pages;
        changed(mem);
        return 0;
    }
    return add(mem, start, pages, 0, flags);
}

int nmem_unmap(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = pages > MEM_PAGES - start ? MEM_PAGES : start + pages;
    size_t i = vfind(nm, start);
    if (i == nm->n || nm->v[i].start >= end) return 0;
    if (start < nm->v[i].start) start = nm->v[i].start;
    drop_modules(mem, ADDR(start), ADDR(end));
    jit_unmapped(mem, ADDR(start), ADDR(end) - ADDR(start));
    // Collect the mapped runs first: the bookkeeping goes before the memory,
    // or another thread's new mapping could land in a range still listed here.
    for (;;) {
        i = vfind(nm, start);
        if (i == nm->n || nm->v[i].start >= end) break;
        page_t a = nm->v[i].start > start ? nm->v[i].start : start, b = nm->v[i].end;
        if (elsewhere(nm->v[i].data)) {    // goes away with its last user
            if (b > end) b = end;
            if (!vdrop(mem, a, b)) return _ENOMEM;
            start = b;
            continue;
        }
        while (b < end && i + 1 < nm->n && nm->v[i + 1].start == b && !elsewhere(nm->v[i + 1].data)) b = nm->v[++i].end;
        if (b > end) b = end;
        // The heap's range stays reserved until nmem_destroy; never unmap it as part of a run.
        if (a < nm->brk && b > nm->brk) b = nm->brk;
        else if (a < nm->brk_end && b > nm->brk_end) b = nm->brk_end;
        settle_pending(nm, a, b);
        if (!vdrop(mem, a, b)) return _ENOMEM;
        if (a >= nm->brk && b <= nm->brk_end)
            mmap((void *) ADDR(a), ADDR(b - a), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
        else munmap((void *) ADDR(a), ADDR(b - a));
        start = b;
    }
    return 0;
}

void nmem_destroy(struct mem *mem) {
    struct nmem *nm = mem->nm;
    release_pending(nm);
    nmem_unmap(mem, 0, MEM_PAGES);
    if (nm->brk_end) munmap((void *) ADDR(nm->brk), ADDR(nm->brk_end - nm->brk));
    free(nm->mods); free(nm->v); free(nm->paper); free(nm);
    mem->nm = NULL;
}

// ---- reservations larger than the address space --------------------------------

// Sandboxes (Firefox puts each library it compiled through WebAssembly in one)
// reserve many gigabytes to do without bounds checks, and use a few megabytes
// at the start. All guest processes share the address space of one app, which
// is 64 GB or less on iOS, so only the start is claimed. The rest exists on
// paper: other mappings may lie there. It is claimed, if it is free, when the
// guest makes it accessible.
#define PAPER_HEAD PAGE(256ull << 20)
static const char paper_name[] = "[reserved]";

static int paper_claim(struct mem *mem, page_t start, pages_t pages) {
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    if (mmap((void *) ADDR(start), ADDR(pages), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
        return errno_map();
    if ((err = add(mem, start, pages, 0, P_ANONYMOUS)) < 0) return err;
    vat(mem->nm, start)->data->name = paper_name;
    return 0;
}

page_t nmem_reserve_paper(struct mem *mem, pages_t pages) {
    struct nmem *nm = mem->nm;
    release_pending(nm);
    struct paper *list = realloc(nm->paper, (nm->npaper + 1) * sizeof *list);
    if (!list) return BAD_PAGE;
    nm->paper = list;
    // Whoever needs alignment asks for more and gives back the ends. Hand out
    // an aligned start, so that the part in use is the part claimed here.
    const page_t align = pages >= PAGE(1ull << 34) ? PAGE(1ull << 33) : pages >= PAGE(1ull << 32) ? PAGE(1ull << 32) : PAPER_HEAD;
    for (page_t at = PAGE(1ull << NATIVE_VA_BITS) - align; at; at -= align) {
        size_t i = vfind(nm, at);
        if ((i < nm->n && nm->v[i].start < at + PAPER_HEAD) || !host_reserve(at, PAPER_HEAD)) continue;
        nm->pend = at; nm->pend_end = at + PAPER_HEAD;
        if (paper_claim(mem, at, PAPER_HEAD) < 0) { release_pending(nm); return BAD_PAGE; }
        nm->pend = nm->pend_end = 0;
        nm->paper[nm->npaper++] = (struct paper) {at, at + pages};
        return at;
    }
    return BAD_PAGE;
}

// Unmap all or one end of a reservation. False if the range is not that.
bool nmem_unmap_paper(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = start + pages;
    // Reservations can overlap each other. Their ends are given back right after
    // they are made, so the newest one that fits is meant.
    struct paper *p = NULL;
    for (size_t i = nm->npaper; i-- && !p; ) {
        struct paper *c = &nm->paper[i];
        if ((c->start == start && c->end >= end) || (c->start < start && c->end == end)) p = c;
    }
    if (!p) return false;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; ) {
        bool other = nm->v[i].data->name != paper_name;
        for (struct paper *c = nm->paper; c < nm->paper + nm->npaper && !other; c++)
            other = c != p && c->start <= nm->v[i].start && nm->v[i].start < c->end && c->start > p->start;
        if (other) { i++; continue; }
        page_t a = nm->v[i].start > start ? nm->v[i].start : start, b = nm->v[i].end < end ? nm->v[i].end : end;
        if (nmem_unmap(mem, a, b - a) < 0) break;
        i = vfind(nm, b);
    }
    if (p->start == start) p->start = end; else p->end = start;
    if (p->start >= p->end) {
        size_t i = p - nm->paper;
        memmove(p, p + 1, (--nm->npaper - i) * sizeof *p);
    }
    return true;
}

static bool on_paper(struct nmem *nm, page_t page) {
    for (size_t i = 0; i < nm->npaper; i++)
        if (nm->paper[i].start <= page && page < nm->paper[i].end) return true;
    return false;
}

int nmem_set_flags(struct mem *mem, page_t start, pages_t pages, int flags) {
    struct nmem *nm = mem->nm;
    if (start % HOST_PAGES) return _EINVAL;
    page_t end = start + HOST_ROUND(pages);
    for (page_t p = start; p < end; ) {
        struct vma *v = vat(nm, p);
        if (!v && on_paper(nm, p)) {
            size_t i = vfind(nm, p);
            page_t next = i < nm->n && nm->v[i].start < end ? nm->v[i].start : end;
            if ((flags & P_RWX) && paper_claim(mem, p, next - p) < 0) return _ENOMEM;
            p = next;
            continue;
        }
        if (!v) return _ENOMEM;
        if ((flags & P_WRITE) && ((v->flags & P_NO_SHARED_WRITE) || v->data->common)) return _EACCES;
        p = v->end;
    }
    if (flags & P_WRITE) drop_modules(mem, ADDR(start), ADDR(end));   // text relocations or a debugger
    if (!vsplit(nm, start) || !vsplit(nm, end)) return _ENOMEM;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; i++) {
        struct vma *v = &nm->v[i];
        unsigned next = (flags & P_RWX) | (v->flags & ~P_RWX);
        if (next == v->flags) continue;
        if ((next ^ v->flags) & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, v->start, v->end);
        if (host_prot(next) != host_prot(v->flags) && !v->data->common) {
            // native text keeps its executable mapping
            page_t p = v->start;
            while (p < v->end) {
                page_t q = p;
                bool text = native_page_kind(ADDR(p)) != 0;
                while (q < v->end && (native_page_kind(ADDR(q)) != 0) == text) q += HOST_PAGES;
                if (!text && mprotect((void *) ADDR(p), ADDR(q - p), host_prot(next)) < 0) return errno_map();
                p = q;
            }
        }
        v->flags = next;
    }
    // merge plain anonymous neighbours again
    for (size_t i = vfind(nm, start ? start - 1 : 0); i + 1 < nm->n && nm->v[i].start <= end; ) {
        struct vma *a = &nm->v[i], *b = a + 1;
        if (a->end == b->start && a->flags == b->flags && a->data == b->data && b->offset == a->offset + ADDR(a->end - a->start)) {
            a->end = b->end;
            data_release(b->data);
            memmove(b, b + 1, (nm->n - i - 2) * sizeof *b);
            nm->n--;
        } else i++;
    }
    nm->last = 0;
    changed(mem);
    return 0;
}

int nmem_discard(struct mem *mem, page_t start, pages_t pages) {
    struct nmem *nm = mem->nm;
    page_t end = start + (pages & ~(pages_t) (HOST_PAGES - 1));
    if (start % HOST_PAGES) return _EINVAL;
    for (size_t i = vfind(nm, start); i < nm->n && nm->v[i].start < end; i++) {
        struct vma *v = &nm->v[i];
        if (!(v->flags & P_ANONYMOUS) || (v->flags & P_SHARED) || v->data->fd) continue;
        page_t a = v->start > start ? v->start : start, b = v->end < end ? v->end : end;
        if (v->flags & P_EXEC) asbestos_invalidate_range(mem->mmu.asbestos, a, b);
        if (mmap((void *) ADDR(a), ADDR(b - a), host_prot(v->flags), MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
            return errno_map();
    }
    return 0;
}

void *nmem_ptr(struct mem *mem, addr_t addr, int type) {
    struct vma *v = vat(mem->nm, PAGE(addr));
    if (!v) return NULL;
    if (type == MEM_EXEC) { if (!(v->flags & P_EXEC)) return NULL; }
    else if (type == MEM_READ) { if (!(v->flags & P_RWX)) return NULL; }
    else if (type == MEM_WRITE) {
        if (!(v->flags & P_WRITE)) return NULL;
        if (v->flags & P_EXEC) asbestos_invalidate_page(mem->mmu.asbestos, PAGE(addr));
    } else {                               // ptrace may write anywhere private
        if (v->flags & P_SHARED || !(v->flags & P_RWX) || elsewhere(v->data)) return NULL;
        drop_modules(mem, addr & ~(uint64_t) (NP_PAGE - 1), (addr & ~(uint64_t) (NP_PAGE - 1)) + NP_PAGE);
        if (mprotect((void *) (addr & ~(uint64_t) (NP_PAGE - 1)), NP_PAGE, PROT_READ | PROT_WRITE) < 0) return NULL;
        asbestos_invalidate_page(mem->mmu.asbestos, PAGE(addr));
    }
    return (void *) (uintptr_t) addr;
}

// ---- files and modules -------------------------------------------------------

// Native text goes away when anything replaces part of it; what remains of
// the image is then ordinary interpreted code again.
static void drop_modules(struct mem *mem, uint64_t start, uint64_t end) {
    struct nmem *nm = mem->nm;
    for (size_t i = 0; i < nm->nmods; ) {
        const struct np_mod *m = nm->mods[i].mod;
        uint64_t base = nm->mods[i].base;
        if (start >= base + m->text_end || end <= base + m->text_start) { i++; continue; }
        nm->mods[i] = nm->mods[--nm->nmods];
        size_t len = m->text_end - m->text_start;
        bool partial = start > base + m->text_start || end < base + m->text_end;
        uint32_t *t = partial ? mmap((void *) (base + m->text_start), len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) : NULL;
        memset(&native_map[(base + m->text_start) >> NATIVE_PAGE_BITS], 0, len >> NATIVE_PAGE_BITS);
        if (partial) {
            const void *view = native_text_view(m);
            if (!view) die("no address space to restore a module");
            memcpy(t, view, len);
            for (size_t k = 0; k < len / 4; k++) t[k] = native_original_insn(m, m->text_start + (uint32_t) k * 4, t[k]);
        }
        if (partial) mprotect(t, len, PROT_READ);
        if (m->stub_end != m->stub_start) {
            memset(&native_map[(base + m->stub_start) >> NATIVE_PAGE_BITS], 0, (m->stub_end - m->stub_start) >> NATIVE_PAGE_BITS);
            // Stubs inside the caller's range stay claimed; the caller replaces or unmaps them.
            if (start >= base + m->stub_end || end <= base + m->stub_start) {
                settle_pending(nm, PAGE(base + m->stub_start), PAGE(base + m->stub_end));
                vdrop(mem, PAGE(base + m->stub_start), PAGE(base + m->stub_end));
                munmap((void *) (base + m->stub_start), m->stub_end - m->stub_start);
            }
        }
    }
}

static bool module_room(struct nmem *nm) {
    if (nm->nmods < nm->modcap) return true;
    // Signal handlers of other threads read this array without a lock, so
    // an outgrown one is never freed (at most as much again as the last).
    size_t cap = nm->modcap ? nm->modcap * 2 : 128;
    struct module *n = malloc(cap * sizeof *n);
    if (!n) return false;
    if (nm->nmods) memcpy(n, nm->mods, nm->nmods * sizeof *n);
    __atomic_store_n(&nm->mods, n, __ATOMIC_RELEASE); nm->modcap = cap;
    return true;
}

static void add_module(struct mem *mem, struct fd *fd, page_t start, pages_t pages, off_t offset) {
    struct nmem *nm = mem->nm;
    const struct np_mod *m = native_find(fd);
    if (!m) return;
    uint64_t base = ADDR(start) - offset + m->text_off - m->text_start;
    if (base + m->text_start < ADDR(start) || base + m->text_end > ADDR(start + pages)) return;
    if (!module_room(nm)) return;
    page_t s = PAGE(base + m->stub_start), e = PAGE(base + m->stub_end);
    if (s != e) {
        size_t i = vfind(nm, s);
        if ((i < nm->n && nm->v[i].start < e) || !own(nm, s, e)) {
            printk("NATIVE: no room for stubs at %#llx\n", (unsigned long long) ADDR(s));
            return;
        }
        if (add(mem, s, e - s, 0, P_READ | P_EXEC) < 0) return;
        vat(nm, s)->data->name = "[native]";
    }
    if (native_map_text(m, base) < 0) {
        printk("NATIVE: mapping text failed: %s\n", strerror(errno));
        die("lost a guest mapping");
    }
    nm->mods[nm->nmods++] = (struct module) {m, base};
}

static bool plain_memory(struct mem *mem, uint64_t addr, uint64_t size) {
    for (page_t p = PAGE(addr); p < PAGE(addr + size); ) {
        struct vma *v = vat(mem->nm, p);
        if (!v || !(v->flags & P_READ) || !(v->flags & P_ANONYMOUS) || (v->flags & P_SHARED) || v->data->common || elsewhere(v->data)) return false;
        p = v->end;
    }
    return true;
}

bool nmem_can_publish(struct mem *mem, uint64_t addr, uint64_t size) {
    read_wrlock(&mem->lock);
    bool ok = plain_memory(mem, addr, size);
    read_wrunlock(&mem->lock);
    return ok;
}

int nmem_publish(struct mem *mem, const struct np_mod *mod, uint64_t addr, uint64_t size) {
    struct nmem *nm = mem->nm;
    if (!plain_memory(mem, addr, size)) return _EFAULT;   // changed while it was signed
    int err = nmem_set_flags(mem, PAGE(addr), PAGE(size), P_READ | P_EXEC);
    if (err < 0) return err;
    drop_modules(mem, addr, addr + size);  // published in smaller parts before
    if (!module_room(nm)) return _ENOMEM;
    if (native_map_text(mod, addr) < 0) { // nothing changed then, and the caller can do without
        err = errno_map();
        nmem_set_flags(mem, PAGE(addr), PAGE(size), P_RWX);
        return err;
    }
    nm->mods[nm->nmods++] = (struct module) {mod, addr};
    return 0;
}

int nmem_map_file(struct mem *mem, struct fd *fd, page_t start, pages_t pages, off_t offset, unsigned flags) {
    pages = HOST_ROUND(pages);
    if (offset % NP_PAGE) return _EINVAL;
    int err = prepare(mem, start, pages);
    if (err < 0) return err;
    bool shared = flags & P_SHARED;
    if (mmap((void *) ADDR(start), ADDR(pages), host_prot(flags), (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED, fd->real_fd, offset) == MAP_FAILED) {
        err = errno_map();
        // The old contents are gone; leave an inaccessible mapping, still owned.
        mmap((void *) ADDR(start), ADDR(pages), PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
        add(mem, start, pages, 0, P_ANONYMOUS);
        return err;
    }
    if ((err = add(mem, start, pages, 0, flags)) < 0) return err;
    if ((flags & P_EXEC) && !(flags & P_WRITE) && !shared) add_module(mem, fd, start, pages, offset);
    return 0;
}

bool nmem_module_at(struct mem *mem, uint64_t addr, const struct np_mod **mod, uint64_t *base) {
    struct nmem *nm = mem->nm;
    if (!nm) return false;
    for (size_t i = 0; i < nm->nmods; i++) {
        const struct np_mod *m = nm->mods[i].mod;
        uint64_t b = nm->mods[i].base;
        if ((addr >= b + m->text_start && addr < b + m->text_end) || (addr >= b + m->stub_start && addr < b + m->stub_end)) {
            *mod = m; *base = b;
            return true;
        }
    }
    return false;
}

uint32_t nmem_fix_insn(struct mem *mem, addr_t addr, uint32_t insn) {
    if ((insn >> 26 & 31) != 5 && insn != NP_TRAP_INSN) return insn;
    if (mem->nm) {
        const struct np_mod *m; uint64_t base;
        if (native_page_kind(addr) == NATIVE_TEXT && nmem_module_at(mem, addr, &m, &base))
            return native_original_insn(m, (uint32_t) (addr - base), insn);
        return insn;
    }
    struct pt_entry *e = mem_pt(mem, PAGE(addr));
    if (!e || !e->data->native_mod) return insn;
    return native_original_insn(e->data->native_mod, e->data->native_mod->text_start + (uint32_t) (e->offset + PGOFFSET(addr)), insn);
}

// ---- fork ------------------------------------------------------------------

static int child_map(struct mem *dst, struct vma *v, page_t a, page_t b, const struct np_mod *mod, size_t text_offset) {
    struct data *d;
    size_t offset = v->offset + ADDR(a - v->start);
    void *host;
    if (mod) {
        const char *view = native_text_view(mod);
        if (!view) return _ENOMEM;
        host = (char *) view + text_offset;
        d = new_data(a, b - a, 0);
        if (!d) return _ENOMEM;
        d->data = (char *) view;
        d->native_mod = mod;
        offset = text_offset;
        d->identity = true;                // nothing to unmap
    } else {
        bool shared = v->flags & P_SHARED;
        vm_address_t to = 0;
        vm_prot_t cur, max;
        if (vm_remap(mach_task_self(), &to, ADDR(b - a), 0, VM_FLAGS_ANYWHERE, mach_task_self(), ADDR(a), !shared, &cur, &max, VM_INHERIT_NONE) != KERN_SUCCESS)
            return _ENOMEM;
        host = (void *) to;
        // Guest protections are enforced by the page table from here on.
        if (!shared) mprotect(host, ADDR(b - a), PROT_READ | PROT_WRITE);
        else if (v->flags & P_RWX) mprotect(host, ADDR(b - a), host_prot(v->flags));
        d = new_data(a, b - a, 0);
        if (!d) { munmap(host, ADDR(b - a)); return _ENOMEM; }
        d->data = (char *) host - offset;
        d->host_base = host;
        d->host_size = ADDR(b - a);
        if (shared && !v->data->fd) { d->share = v->data->share ? v->data->share : v->data; d->share->refcount++; }
    }
    d->mapping_offset = v->data->mapping_offset;
    d->file_offset = v->data->file_offset;
    d->name = v->data->name;
    if (v->data->fd) d->fd = fd_retain(v->data->fd);
    if (v->data->memfd_maywrite) {
        lock(&d->fd->memfd->lock); d->fd->memfd->maywrite_maps++; unlock(&d->fd->memfd->lock);
        d->memfd_maywrite = true;
    }
    d->refcount = 0;
    pt_fill(dst, a, b - a, d, offset, v->flags);
    return 0;
}

int nmem_fork(struct mem *src, struct mem *dst) {
    struct nmem *nm = src->nm;
    for (size_t i = 0; i < nm->n; i++) {
        struct vma *v = &nm->v[i];
        if (v->data->name && !strcmp(v->data->name, "[native]")) continue;
        if (!(v->flags & P_RWX) && (v->flags & P_ANONYMOUS)) {
            pt_map_lazy(dst, v->start, v->end - v->start, v->flags);
            continue;
        }
        page_t p = v->start;
        while (p < v->end) {
            const struct np_mod *m = NULL; uint64_t base = 0;
            page_t q = p;
            if (native_page_kind(ADDR(p)) == NATIVE_TEXT && nmem_module_at(src, ADDR(p), &m, &base)) {
                q = PAGE(base + m->text_end);
                if (q > v->end) q = v->end;
                int err = child_map(dst, v, p, q, m, ADDR(p) - (base + m->text_start));
                if (err < 0) return err;
            } else {
                while (q < v->end && native_page_kind(ADDR(q)) != NATIVE_TEXT) q += HOST_PAGES;
                int err = child_map(dst, v, p, q, NULL, 0);
                if (err < 0) return err;
            }
            p = q;
        }
    }
    changed(dst);
    return 0;
}
