#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach/mach.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include "debug.h"
#include "emu/cpu.h"
#include "emu/interrupt.h"
#include "asbestos/asbestos.h"
#include "fs/fd.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "kernel/memory.h"
#include "platform/host_context_aarch64.h"
#include "gpu/gpu.h"
#include "native/native.h"
#include "native/native_mem.h"
#include "native/late.h"
#include "native/jit.h"

_Static_assert(offsetof(struct cpu_state, regs) == NP_CPU_X(0), "regs");
_Static_assert(offsetof(struct cpu_state, sp) == NP_CPU_SP, "sp");
_Static_assert(offsetof(struct cpu_state, pc) == NP_CPU_PC, "pc");
_Static_assert(offsetof(struct cpu_state, nzcv) == NP_CPU_NZCV, "nzcv");
_Static_assert(offsetof(struct cpu_state, fp) == NP_CPU_V, "fp");
_Static_assert(offsetof(struct cpu_state, fpcr) == NP_CPU_FPCR, "fpcr");
_Static_assert(offsetof(struct cpu_state, fpsr) == NP_CPU_FPSR, "fpsr");
_Static_assert(offsetof(struct cpu_state, tls_ptr) == NP_CPU_TLS, "tls");
_Static_assert(offsetof(struct cpu_state, native_entry) == NP_CPU_ENTRY, "entry");
_Static_assert(offsetof(struct cpu_state, native_host_sp) == NP_CPU_HOST_SP, "host sp");
_Static_assert(offsetof(struct cpu_state, _poked) == NP_CPU_POKED, "poked");
_Static_assert(offsetof(struct cpu_state, native_branch_entry) == NP_CPU_BRANCH, "branch");
_Static_assert(offsetof(struct cpu_state, native_pages) == NP_CPU_MAP, "map");
_Static_assert(offsetof(struct cpu_state, native_tail) == NP_CPU_TAIL, "tail");
_Static_assert(offsetof(struct cpu_state, native_go) == NP_CPU_GO, "go");
_Static_assert(NATIVE_PAGE_BITS == 14, "the branch stubs shift by 14");

#define INT_ICACHE 0x103
#define INT_BRANCH 0x105
#define INT_UNWIND 0x106
#define INT_RETURN 0x107
#define INT_JIT 0x10a                      // out of a copy of generated code (jit.c)
#define INT_GPU_DONE 0x109                 // a GPU call was made, and a signal came

int native_enter(struct cpu_state *cpu);
extern char native_enter_window[], native_enter_window_end[], native_svc[], native_icache[], native_unwind[], native_branch[], native_jit[], native_exact[], native_leave[];

uint8_t *native_map;

struct pack { int fd; off_t guest_off, index_off; size_t index_size; };
// An index with its packs: one comes with the app, and every image that was
// translated on the device (late.c) is one more. np_mod.flags has its number.
struct set {
    uint32_t nmod;
    const struct np_mod *mods;
    const struct np_site *sites;
    const struct np_fix *fixes;
    const uint32_t *plain;
    struct pack *packs;
    const void *_Atomic *views;            // of each module's text, made when first needed
};
#define MAX_SETS (1 << (32 - NP_MOD_SET_SHIFT))
static struct set app_set, *sets[MAX_SETS] = {&app_set};
static struct set *set_of(const struct np_mod *m) { return sets[m->flags >> NP_MOD_SET_SHIFT]; }
static const struct pack *pack_of(const struct np_mod *m) { return &set_of(m)->packs[m->pack]; }
static pthread_key_t cpu_key;
static bool available;
static char status[256] = "not started";

bool native_available(void) { return available; }
const char *native_status(void) { return status; }

static bool fail(const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); vsnprintf(status, sizeof status, fmt, ap); va_end(ap);
    printk("NATIVE: unavailable: %s\n", status);
    return false;
}

// ---- packs ---------------------------------------------------------------

static __thread char pack_error[256];
// Attach the code signature the way dyld does and find the guest section.
static bool open_pack(struct pack *p, const char *path) {
    #define fail(...) (snprintf(pack_error, sizeof pack_error, __VA_ARGS__), false)
    p->fd = open(path, O_RDONLY | O_CLOEXEC);
    if (p->fd < 0) return fail("%s: %s", path, strerror(errno));
    struct mach_header_64 mh;
    if (pread(p->fd, &mh, sizeof mh, 0) != sizeof mh || mh.magic != MH_MAGIC_64) return fail("%s: not a thin Mach-O", path);
    char *cmds = malloc(mh.sizeofcmds);
    if (!cmds || pread(p->fd, cmds, mh.sizeofcmds, sizeof mh) != (ssize_t) mh.sizeofcmds) { free(cmds); return fail("%s: truncated", path); }
    size_t size = 0;
    char *c = cmds;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        struct load_command *lc = (void *) c;
        if (lc->cmd == LC_CODE_SIGNATURE) {
            struct linkedit_data_command *cs = (void *) c;
            fsignatures_t sig = {.fs_file_start = 0, .fs_blob_start = (void *) (uintptr_t) cs->dataoff, .fs_blob_size = cs->datasize};
            if (fcntl(p->fd, F_ADDFILESIGS_RETURN, &sig) < 0) { free(cmds); return fail("%s: signature rejected: %s", path, strerror(errno)); }
        } else if (lc->cmd == LC_SEGMENT_64) {
            struct segment_command_64 *sg = (void *) c;
            struct section_64 *s = (void *) (sg + 1);
            for (uint32_t k = 0; k < sg->nsects; k++)
                if (!strncmp(s[k].sectname, "__guest", 16)) { p->guest_off = s[k].offset; size = s[k].size; }
                else if (!strncmp(s[k].sectname, "__index", 16)) { p->index_off = s[k].offset; p->index_size = s[k].size; }
        }
        c += lc->cmdsize;
    }
    free(cmds);
    if (!size || p->guest_off % NP_PAGE) return fail("%s: no aligned guest section", path);
    return true;
    #undef fail
}

static bool use_index(struct set *set, const char *p, size_t size) {
    const struct np_header *h = (const void *) p;
    if (size < sizeof *h || h->magic != NP_MAGIC || !(set->views = calloc(h->nmod, sizeof *set->views))) return false;
    set->nmod = h->nmod;
    set->mods = (const void *) (p + h->mod_off);
    set->sites = (const void *) (p + h->site_off);
    set->fixes = (const void *) (p + h->fix_off);
    set->plain = (const void *) (p + h->plain_off);
    return true;
}

const struct np_mod *native_add_late(const char *path, char *error, size_t error_size) {
    static _Atomic unsigned nsets = 1;
    struct pack *pack = calloc(1, sizeof *pack);
    struct set *set = calloc(1, sizeof *set);
    struct np_mod *mod = malloc(sizeof *mod);
    void *index = MAP_FAILED;
    if (!pack || !set || !mod) abort();
    if (!open_pack(pack, path)) { snprintf(error, error_size, "%s", pack_error); goto bad; }
    snprintf(error, error_size, "%s: not a translated image", path);
    if (!pack->index_size || pack->index_off % NP_PAGE) goto bad;
    index = mmap(NULL, pack->index_size, PROT_READ, MAP_PRIVATE, pack->fd, pack->index_off);
    if (index == MAP_FAILED || !use_index(set, index, pack->index_size) || set->nmod != 1) goto bad;
    void *x = mmap(NULL, NP_PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, pack->fd, pack->guest_off);
    if (x == MAP_FAILED) { snprintf(error, error_size, "%s: executable mapping refused: %s", path, strerror(errno)); goto bad; }
    munmap(x, NP_PAGE);
    unsigned n = nsets;
    do if (n >= MAX_SETS) { snprintf(error, error_size, "too many translated images"); goto bad; }
    while (!atomic_compare_exchange_weak(&nsets, &n, n + 1));
    *mod = set->mods[0];
    mod->flags = (mod->flags & ((1u << NP_MOD_SET_SHIFT) - 1)) | n << NP_MOD_SET_SHIFT;
    set->mods = mod; set->packs = pack;
    sets[n] = set;
    return mod;
bad:
    if (pack->fd >= 0) close(pack->fd);
    if (index != MAP_FAILED) munmap(index, pack->index_size);
    free((void *) set->views); free(set); free(pack); free(mod);
    return NULL;
}

void native_close_late(const struct np_mod *m) {
    if (!native_text_view(m)) return;      // needed when the mapping is partly replaced
    struct pack *p = (struct pack *) pack_of(m);
    close(p->fd);
    p->fd = -1;
}

// Prove that a slice can be mapped executable and that it runs, before any
// guest depends on it. A refusal must not take the app down with it.
static sigjmp_buf probe_env;
static void probe_fault(int sig) { siglongjmp(probe_env, sig); }
static bool probe(unsigned npack) {
    const struct pack *packs = app_set.packs;
    const struct np_mod *mods = app_set.mods;
    for (uint32_t i = 0; i < npack; i++) {
        void *m = mmap(NULL, NP_PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, packs[i].fd, packs[i].guest_off);
        if (m == MAP_FAILED) return fail("executable mapping refused: %s", strerror(errno));
        munmap(m, NP_PAGE);
    }
    // Any "ret" in the first module's text will do.
    const struct np_mod *m = NULL;
    const uint32_t *w = NULL; size_t at = 0;
    for (uint32_t i = 0; i < app_set.nmod && !m; i++) {
        if (!(w = native_text_view(&mods[i]))) return fail("no address space for a pack");
        for (size_t k = 0; k < (mods[i].text_end - mods[i].text_start) / 4; k++)
            if (w[k] == 0xd65f03c0) { m = &mods[i]; at = k; break; }
    }
    if (!m) return fail("empty packs");
    off_t page = at * 4 & ~(size_t) (NP_PAGE - 1);
    char *x = mmap(NULL, NP_PAGE, PROT_READ | PROT_EXEC, MAP_PRIVATE, packs[m->pack].fd, packs[m->pack].guest_off + m->text_pack_off + page);
    if (x == MAP_FAILED) return fail("executable mapping refused: %s", strerror(errno));
    struct sigaction sa = {.sa_handler = probe_fault, .sa_flags = SA_NODEFER}, old[3];
    static const int sigs[3] = {SIGSEGV, SIGBUS, SIGILL};
    for (int i = 0; i < 3; i++) sigaction(sigs[i], &sa, &old[i]);
    int sig = sigsetjmp(probe_env, 1);
    if (!sig) ((void (*)(void)) (x + at * 4 - page))();
    for (int i = 0; i < 3; i++) sigaction(sigs[i], &old[i], NULL);
    munmap(x, NP_PAGE);
    return sig ? fail("signed code did not run (signal %d)", sig) : true;
}

bool native_init(const char *dir, const char *index) {
    if (available) return true;
    struct rlimit rl;
    if (!getrlimit(RLIMIT_NOFILE, &rl) && rl.rlim_cur < 10240) {
        rl.rlim_cur = rl.rlim_max < 10240 ? rl.rlim_max : 10240;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    char path[1024];
    if (index) snprintf(path, sizeof path, "%s", index);
    else snprintf(path, sizeof path, "%s/native.idx", dir);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) < 0) return fail("%s: %s", path, strerror(errno));
    const char *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return fail("%s: %s", path, strerror(errno));
    const struct np_header *idx = (const void *) p;
    if (!use_index(&app_set, p, st.st_size)) return fail("bad index");
    app_set.packs = calloc(idx->npack, sizeof *app_set.packs);
    for (uint32_t i = 0; i < idx->npack; i++) {
        snprintf(path, sizeof path, "%s/pack%u.dylib", dir, i);
        if (!open_pack(&app_set.packs[i], path)) return fail("%s", pack_error);
    }
    if (!probe(idx->npack)) return false;
    // Stubs address the slot by number, so claim exactly that key.
    pthread_key_t taken[1024]; unsigned n = 0; bool got = false;
    while (n < 1024 && !got && !pthread_key_create(&taken[n], NULL)) {
        if (taken[n] == NP_TSD_KEY) { cpu_key = NP_TSD_KEY; got = true; }
        else n++;
    }
    const unsigned count = n, first = n ? taken[0] : 0, last = n ? taken[n - 1] : 0;
    while (n) pthread_key_delete(taken[--n]);
    if (!got) return fail("thread slot %d is not free; %u are, %u to %u", NP_TSD_KEY, count, first, last);
    pthread_setspecific(cpu_key, &available);
    uintptr_t tsd; __asm__("mrs %0, tpidrro_el0" : "=r"(tsd));
    if (((void **) (tsd & ~7ull))[NP_TSD_KEY] != &available) return fail("unexpected thread data layout");
    pthread_setspecific(cpu_key, NULL);
    native_map = mmap(NULL, 1ull << (NATIVE_VA_BITS - NATIVE_PAGE_BITS), PROT_READ | PROT_WRITE,
        MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (native_map == MAP_FAILED) { native_map = NULL; return fail("no address space for the page map"); }
    native_install_signals();
    available = true;
    snprintf(status, sizeof status, "%u precompiled images in %u packs", idx->nmod, idx->npack);
    printk("NATIVE: %s\n", status);
    return true;
}

bool native_map_code(const char *path, void *at, size_t size, char *error, size_t error_size) {
    struct pack p;
    if (!open_pack(&p, path)) { snprintf(error, error_size, "%s", pack_error); if (p.fd >= 0) close(p.fd); return false; }
    void *r = mmap(at, size, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, p.fd, p.guest_off);
    if (r == MAP_FAILED) snprintf(error, error_size, "%s: %s", path, strerror(errno));
    close(p.fd);
    return r != MAP_FAILED;
}

const void *native_text_view(const struct np_mod *m) {
    const struct set *set = set_of(m);
    const void *_Atomic *slot = &set->views[m - set->mods];
    const void *view = *slot;
    if (view) return view;
    size_t len = m->text_end - m->text_start;
    void *p = mmap(NULL, len, PROT_READ, MAP_PRIVATE, pack_of(m)->fd, pack_of(m)->guest_off + m->text_pack_off);
    if (p == MAP_FAILED) return NULL;
    if (atomic_compare_exchange_strong(slot, &view, p)) return p;
    munmap(p, len);
    return view;
}

static const struct np_mod *find_in_app(struct fd *fd) {
    const struct np_mod *mods = app_set.mods;
    if (!available || !fd->ops->pread) return NULL;
    struct { uint8_t ident[16]; uint16_t type, machine; uint32_t version; uint64_t entry, phoff, shoff;
             uint32_t flags; uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx; } eh;
    struct { uint32_t type, flags; uint64_t off, vaddr, paddr, filesz, memsz, align; } ph[24];
    if (fd->ops->pread(fd, &eh, sizeof eh, 0) != sizeof eh || memcmp(eh.ident, "\177ELF\2", 5) ||
            eh.phentsize != sizeof ph[0] || !eh.phnum || eh.phnum > 24) return NULL;
    ssize_t n = eh.phnum * sizeof ph[0];
    if (fd->ops->pread(fd, ph, n, eh.phoff) != n) return NULL;
    for (int i = 0; i < eh.phnum; i++) {
        if (ph[i].type != 4 /* PT_NOTE */) continue;
        char note[512];
        ssize_t got = fd->ops->pread(fd, note, ph[i].filesz < sizeof note ? ph[i].filesz : sizeof note, ph[i].off);
        for (ssize_t p = 0; p + 12 <= got; ) {
            uint32_t h[3]; memcpy(h, note + p, 12);
            ssize_t desc = p + 12 + ((h[0] + 3) & ~3u);
            if (h[2] == 3 && h[0] == 4 && h[1] <= 20 && desc + (ssize_t) h[1] <= got) {
                uint8_t id[20] = {0}; memcpy(id, note + desc, h[1]);
                size_t lo = 0, hi = app_set.nmod;
                while (lo < hi) {
                    size_t mid = (lo + hi) / 2;
                    int c = memcmp(mods[mid].build_id, id, 20);
                    if (!c) {
                        struct stat st;
                        // stripping keeps the build id but not the size
                        return fstat(fd->real_fd, &st) == 0 && (uint64_t) st.st_size == mods[mid].file_size ? &mods[mid] : NULL;
                    }
                    if (c < 0) lo = mid + 1; else hi = mid;
                }
                return NULL;
            }
            p = desc + ((h[1] + 3) & ~3u);
        }
    }
    return NULL;
}

const struct np_mod *native_find(struct fd *fd) {
    const struct np_mod *m = find_in_app(fd);
    return m ? m : late_find(fd);
}

static int map_slice(const struct np_mod *m, uint64_t addr, uint64_t len, uint64_t off, uint8_t kind) {
    if (!len) return 0;
    void *r = mmap((void *) addr, len, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, pack_of(m)->fd, pack_of(m)->guest_off + off);
    if (r == MAP_FAILED) return -1;
    memset(&native_map[addr >> NATIVE_PAGE_BITS], kind, len >> NATIVE_PAGE_BITS);
    return 0;
}

int native_map_text(const struct np_mod *m, uint64_t base) {
    if (map_slice(m, base + m->stub_start, m->stub_end - m->stub_start, m->stub_pack_off, NATIVE_STUB) < 0) return -1;
    return map_slice(m, base + m->text_start, m->text_end - m->text_start, m->text_pack_off, NATIVE_TEXT);
}

// Which register does the branch stub around a vaddr use, and where in it is that?
static bool branch_stub_at(const struct np_mod *m, uint32_t vaddr, unsigned *reg, unsigned *word) {
    uint32_t at = (vaddr - m->stub_start) / 4, checks = NP_CHECK_WORDS * __builtin_popcount(m->check_mask), nth;
    uint32_t mask = m->check_mask;
    if (vaddr < m->stub_start) return false;
    if (at < checks) { nth = at / NP_CHECK_WORDS; *word = at % NP_CHECK_WORDS; }
    else {
        at -= checks; mask = m->leave_mask;
        nth = at / NP_LEAVE_WORDS; *word = at % NP_LEAVE_WORDS + NP_LEAVE_PART;
        if (nth >= (unsigned) __builtin_popcount(mask)) return false;
    }
    while (nth--) mask &= mask - 1;
    *reg = __builtin_ctz(mask);
    return true;
}

uint32_t native_original_insn(const struct np_mod *m, uint32_t vaddr, uint32_t insn) {
    if ((insn >> 26 & 31) != 5 && insn != NP_TRAP_INSN) return insn;
    if ((insn >> 26 & 31) == 5) {
        unsigned r, word;
        uint32_t to = vaddr + (uint32_t) ((int32_t) (insn << 6) >> 4);
        if (to >= m->stub_start && to < m->stub_end && branch_stub_at(m, to, &r, &word))
            return (insn >> 31 ? 0xd63f0000u : 0xd61f0000u) | r << 5;
        if (insn >> 31 && (to < m->stub_start || to >= m->stub_end)) return insn;
    }
    const struct np_site *s = set_of(m)->sites + m->site;
    size_t lo = 0, hi = m->nsite;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (s[mid].site == vaddr) return s[mid].orig;
        if (s[mid].site < vaddr) lo = mid + 1; else hi = mid;
    }
    return insn;
}

// ---- running -------------------------------------------------------------

static __thread bool thread_ready;
static void free_altstack(void *p) {
    stack_t off = {.ss_flags = SS_DISABLE, .ss_size = MINSIGSTKSZ};
    sigaltstack(&off, NULL);
    free(p);
}
static pthread_key_t altstack_key;
static pthread_once_t altstack_once = PTHREAD_ONCE_INIT;
static void altstack_key_init(void) { pthread_key_create(&altstack_key, free_altstack); }

void native_thread_init(void) {
    if (!available || thread_ready) return;
    pthread_once(&altstack_once, altstack_key_init);
    stack_t ss = {.ss_size = 64 << 10};
    ss.ss_sp = malloc(ss.ss_size);
    sigaltstack(&ss, NULL);
    pthread_setspecific(altstack_key, ss.ss_sp);
    thread_ready = true;
}

// Calls from interpreted into native code that have not returned, innermost
// last. The callee sees native_return as its return address.
struct call { uint64_t sp, ra, x17; bool keep_x17; };
struct native_calls { size_t n, cap; struct call *v; };
static __thread struct native_calls calls;
static pthread_key_t calls_key;
static void calls_key_init(void) { pthread_key_create(&calls_key, free); }


static __thread struct { uint64_t pc; bool plain; } plain_cache[1024];
static bool wants_real_return(struct mem *mem, uint64_t pc) {
    unsigned h = (pc >> 2) % 1024;
    if (plain_cache[h].pc == pc) return plain_cache[h].plain;
    const struct np_mod *m; uint64_t base;
    bool plain = true;
    if (nmem_module_at(mem, pc, &m, &base)) {
        plain = false;
        for (uint32_t i = 0; i < m->nplain; i++) plain |= set_of(m)->plain[m->plain + i] == pc - base;
    }
    plain_cache[h].pc = pc; plain_cache[h].plain = plain;
    return plain;
}

static bool push_call(struct call c) {
    if (calls.n == calls.cap) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, calls_key_init);
        size_t cap = calls.cap ? calls.cap * 2 : 256;
        struct call *v = realloc(calls.v, cap * sizeof *v);
        if (!v) return false;
        calls.v = v; calls.cap = cap;
        pthread_setspecific(calls_key, v);
    }
    calls.v[calls.n++] = c;
    return true;
}

void native_called(struct cpu_state *cpu) {
    uint64_t ra = cpu->regs[30];
    if (ra == 0 || ra == (uintptr_t) native_return || native_page_kind(ra)) return;
    if (wants_real_return(container_of(cpu->mmu, struct mem, mmu), cpu->pc)) return;
    // Frames below this one were abandoned (longjmp, exceptions). A large
    // distance means another stack, whose calls are still pending.
    while (calls.n && calls.v[calls.n - 1].sp <= cpu->sp && cpu->sp - calls.v[calls.n - 1].sp < 1 << 20) calls.n--;
    struct call c = {.sp = cpu->sp, .ra = ra, .x17 = cpu->regs[17]};
    // TLS descriptor functions preserve all registers, but entering takes x17.
    const struct np_mod *m; uint64_t base;
    c.keep_x17 = cpu->regs[17] != cpu->pc && nmem_module_at(container_of(cpu->mmu, struct mem, mmu), cpu->pc, &m, &base) && (m->flags & NP_MOD_LDSO);
    if (push_call(c)) cpu->regs[30] = (uintptr_t) native_return;
}

void native_arrived(struct cpu_state *cpu) {
    cpu->native_branched = native_page_kind(cpu->pc) != 0;
    if (cpu->native_branched) native_called(cpu);
}

void native_returned(struct cpu_state *cpu) {
    for (size_t i = calls.n; i-- > 0; )
        if (calls.v[i].sp == cpu->sp) {
            cpu->pc = cpu->regs[30] = calls.v[i].ra;
            if (calls.v[i].keep_x17) cpu->regs[17] = calls.v[i].x17;
            memmove(&calls.v[i], &calls.v[i + 1], (calls.n - i - 1) * sizeof *calls.v);
            calls.n--;
            return;
        }
    printk("NATIVE: pid %d returned to interpreted code from an unknown call, sp=%#llx\n", current->pid, (unsigned long long) cpu->sp);
    cpu->pc = 0;                           // a guest crash, not a host one
}

// Where restore_return_addresses put real ones. Native code must not return
// to those, so they are replaced again when the unwinder is done.
static __thread struct { uint64_t at; struct call c; } *restored;
static __thread size_t nrestored, restored_cap;
static __thread uint64_t unwinder_sp;
static pthread_key_t restored_key;
static void restored_key_init(void) { pthread_key_create(&restored_key, free); }
static void remember_restored(uint64_t at, struct call c) {
    if (nrestored == restored_cap) {
        static pthread_once_t once = PTHREAD_ONCE_INIT;
        pthread_once(&once, restored_key_init);
        void *p = realloc(restored, (restored_cap * 2 + 64) * sizeof *restored);
        if (!p) return;
        restored = p; restored_cap = restored_cap * 2 + 64;
        pthread_setspecific(restored_key, p);
    }
    restored[nrestored].at = at; restored[nrestored++].c = c;
}
static void substitute_again(struct cpu_state *cpu) {
    while (nrestored) {                    // outermost first
        uint64_t at = restored[--nrestored].at;
        struct call c = restored[nrestored].c;
        if (at < cpu->sp || *(uint64_t *) at != c.ra) continue;
        if (!calls.n || calls.v[calls.n - 1].sp != c.sp) if (!push_call(c)) continue;
        *(uint64_t *) at = (uintptr_t) native_return;
    }
}

// An unwinder is about to walk the stack: put the real return addresses back.
// The callee of the call made at sp S keeps its return address below S. The
// memory is reached through mem_ptr as fork children are not identity mapped.
static void restore_return_addresses(struct cpu_state *cpu) {
    const uint64_t fake = (uintptr_t) native_return;
    struct mem *mem = container_of(cpu->mmu, struct mem, mmu);
    uint64_t p = cpu->sp & ~7ull;
    for (size_t i = calls.n; i-- > 0; ) {
        struct call c = calls.v[i];
        if (c.sp < cpu->sp || c.sp - cpu->sp > 8 << 20) continue;     // abandoned, or another stack
        if (cpu->regs[30] == fake && c.sp == cpu->sp) cpu->regs[30] = c.ra;
        while (p < c.sp) {
            uint64_t end = (p | (PAGE_SIZE - 1)) + 1;
            if (end > c.sp) end = c.sp;
            uint64_t *host = mem->nm ? (void *) p : mem_ptr(mem, p, MEM_READ);
            for (uint64_t at = p; host && at < end; at += 8, host++)
                if (*host == fake) {
                    if (!mem->nm) {        // copy on write may move the page
                        uint64_t *w = mem_ptr(mem, at, MEM_WRITE);
                        if (w) *w = c.ra;
                        host = mem_ptr(mem, at, MEM_READ);
                        if (!host) break;
                    } else { *host = c.ra; remember_restored(at, c); }
                }
            p = end;
        }
        memmove(&calls.v[i], &calls.v[i + 1], (calls.n - i - 1) * sizeof *calls.v);
        calls.n--;
    }
}

struct native_calls *native_calls_copy(void) {
    if (!calls.n) return NULL;
    struct native_calls *c = malloc(sizeof *c + calls.n * sizeof *c->v);
    if (!c) return NULL;
    c->n = calls.n;
    c->v = (void *) (c + 1);
    memcpy(c->v, calls.v, calls.n * sizeof *c->v);
    return c;
}

void native_calls_adopt(struct native_calls *from, struct cpu_state *cpu) {
    if (!from) return;
    for (size_t i = 0; i < from->n; i++) push_call(from->v[i]);
    free(from);
    // Unwinder hooks do not fire in interpreted fork children, so take the
    // substituted addresses out now.
    struct mem *mem = container_of(cpu->mmu, struct mem, mmu);
    if (!mem->nm) {
        read_wrlock(&mem->lock);
        restore_return_addresses(cpu);
        read_wrunlock(&mem->lock);
    }
}

void native_calls_reset(void) {
    calls.n = nrestored = 0;
    current->cpu.native_tail_pc = 0;
    memset(plain_cache, 0, sizeof plain_cache);
}

static uint64_t after_stub(struct cpu_state *cpu) {
    const uint32_t *next = (void *) (cpu->native_tail + 4);   // the original instruction, or a branch back
    return (uint64_t) next + (*next >> 26 == 5 ? (int64_t) ((uint64_t) (*next & 0x3ffffff) << 38) >> 36 : 0);
}

int native_run(struct cpu_state *cpu) {
    native_thread_init();
    pthread_setspecific(cpu_key, cpu);
    cpu->native_entry[NP_ENTRY_SVC] = native_svc;
    cpu->native_entry[NP_ENTRY_ICACHE] = native_icache;
    cpu->native_entry[NP_ENTRY_UNWIND] = native_unwind;
    if (cpu->poked_ptr == NULL) cpu->poked_ptr = &cpu->_poked;
    cpu->native_branch_entry = native_branch;
    cpu->jit_leave = native_jit;
    cpu->jit_table = jit_table(current->mem);
    cpu->jit_enter = cpu->jit_left = false;
    cpu->native_pages = native_map;
    // A branch needs a register for its target. After a system call the stub
    // that made it has the rest of the way; calls and returns leave x17 free;
    // anything else takes a signal, which can load all registers.
    cpu->native_go[0] = cpu->regs[16]; cpu->native_go[1] = 0;
    if (cpu->native_tail_pc == cpu->pc && cpu->pc) {
        cpu->native_go[0] = (uintptr_t) cpu; cpu->native_go[1] = cpu->native_tail;
    } else if (cpu->native_branched || cpu->regs[17] == cpu->pc) cpu->native_go[1] = cpu->pc;
    if (!native_page_kind(cpu->pc)) {
        cpu->native_go[1] = jit_entry(current->mem, cpu->pc);
        if (!cpu->native_go[1]) return INT_NATIVE;   // just gone
        cpu->jit_enter = true;
    }
    cpu->native_branched = false;
    cpu->native_tail_pc = 0;
    int interrupt;
    for (;;) {
        atomic_store_explicit(&cpu->in_native, true, memory_order_seq_cst);
        interrupt = native_enter(cpu);
        atomic_store_explicit(&cpu->in_native, false, memory_order_seq_cst);
        // A game makes hundreds of thousands of these in a second. They need
        // nothing of what surrounds other system calls, except that a signal
        // may have come in the meantime.
        if (interrupt != INT_SYSCALL || cpu->regs[8] != GPU_SYSCALL || __atomic_load_n(&cpu->_poked, __ATOMIC_SEQ_CST)) break;
        cpu->regs[0] = gpu_call(cpu->regs[0], cpu->regs[1]);
        cpu->pc = after_stub(cpu);
        cpu->native_go[0] = (uintptr_t) cpu; cpu->native_go[1] = cpu->native_tail;
        if (__atomic_load_n(&cpu->_poked, __ATOMIC_SEQ_CST)) { interrupt = INT_GPU_DONE; break; }
    }
    arm64_set_nzcv(cpu, cpu->nzcv);
    __atomic_store_n(&cpu->_poked, false, __ATOMIC_SEQ_CST);
    if (interrupt == INT_SYSCALL || interrupt == INT_ICACHE || interrupt == INT_UNWIND || interrupt == INT_GPU_DONE) {
        cpu->pc = after_stub(cpu);
        cpu->native_tail_pc = cpu->pc;
        if (interrupt == INT_GPU_DONE) return INT_TIMER;
    }
    if (cpu->jit_left && native_page_kind(cpu->pc) == NATIVE_TEXT) {
        // On the way from generated code to a function
        cpu->jit_left = false;
        native_called(cpu);
    }
    if (interrupt == INT_JIT) {
        if (cpu->pc == (uintptr_t) native_return) native_returned(cpu);
        else if ((cpu->native_branched = native_page_kind(cpu->pc) != 0)) native_called(cpu);
        return INT_NATIVE;
    }
    if (interrupt == INT_BRANCH) {
        cpu->native_branched = native_page_kind(cpu->pc) != 0;
        if (nrestored && cpu->sp >= unwinder_sp) substitute_again(cpu);
        else if (cpu->native_branched) native_called(cpu);
        return INT_NATIVE;
    }
    if (interrupt == INT_RETURN) { native_returned(cpu); return INT_NATIVE; }
    if (interrupt == INT_UNWIND) {
        if (!nrestored || cpu->sp > unwinder_sp) unwinder_sp = cpu->sp;
        restore_return_addresses(cpu);
        return INT_NATIVE;
    }
    if (interrupt == INT_ICACHE) {
        // "ic ivau, xN": the interpreter's translations of that line are stale
        const struct np_mod *mod; uint64_t base;
        uint64_t pc = cpu->pc - 4;
        if (nmem_module_at(current->mem, pc, &mod, &base)) {
            uint32_t insn = native_original_insn(mod, (uint32_t) (pc - base), *(uint32_t *) pc);
            unsigned r = insn & 31;
            if (r != 31) {
                asbestos_invalidate_page(cpu->mmu->asbestos, PAGE(cpu->regs[r]));
                jit_changed(current->mem, cpu->regs[r] & ~63ull, 64);
            }
        }
        return INT_NATIVE;
    }
    if (interrupt == INT_GPF) {
        extern volatile bool g_trace_faults;
        if (g_trace_faults)
            printk("NATIVE_FAULT pid=%d pc=%#llx addr=%#llx write=%d lr=%#llx\n", current->pid, (unsigned long long) cpu->pc,
                (unsigned long long) cpu->segfault_addr, cpu->segfault_was_write, (unsigned long long) cpu->regs[30]);
        // handle_interrupt retries faults on valid mappings. If that does not
        // help, the page lies past the end of its file.
        static __thread uint64_t last_pc, last_addr; static __thread int repeats;
        // Generated code goes on in the interpreter, and Java faults on purpose.
        if (cpu->jit_left || cpu->jit_enter) repeats = 0;
        else if (cpu->pc == last_pc && cpu->segfault_addr == last_addr) repeats++;
        else { last_pc = cpu->pc; last_addr = cpu->segfault_addr; repeats = 0; }
        if (repeats > 8) { repeats = 0; interrupt = INT_BUS; }
    }
    cpu->trapno = interrupt;
    return interrupt;
}

void native_poke(struct task *task) {
    if (atomic_load_explicit(&task->cpu.in_native, memory_order_seq_cst))
        pthread_kill(task->thread, SIGUSR1);
}

// ---- leaving through a signal ----------------------------------------------

#ifdef __APPLE__
#define CTX_SS(uc) ((uc)->uc_mcontext->__ss)
#define CTX_NS(uc) ((uc)->uc_mcontext->__ns)
#endif

static void capture(struct cpu_state *cpu, ucontext_t *uc) {
    for (int i = 0; i < 29; i++) if (i != 18) cpu->regs[i] = CTX_SS(uc).__x[i];
    cpu->regs[29] = CTX_SS(uc).__fp;
    cpu->regs[30] = CTX_SS(uc).__lr;
    cpu->sp = CTX_SS(uc).__sp;
    cpu->pc = CTX_SS(uc).__pc;
    cpu->nzcv = CTX_SS(uc).__cpsr & 0xf0000000;
    memcpy(cpu->fp, CTX_NS(uc).__v, sizeof cpu->fp);
    cpu->fpcr = CTX_NS(uc).__fpcr;
    cpu->fpsr = CTX_NS(uc).__fpsr;
}

// cpu->pc is inside a stub: rebuild the state at an instruction boundary of
// the original code.
static bool unwind_stub(struct cpu_state *cpu, struct mem *mem, uint64_t parked_x16, uint64_t parked_x17) {
    const struct np_mod *m; uint64_t base;
    if (!nmem_module_at(mem, cpu->pc, &m, &base)) return false;
    uint32_t pc = (uint32_t) (cpu->pc - base);
    unsigned reg, word;
    if (branch_stub_at(m, pc, &reg, &word)) {
        // The branch as such is done, only the jump to its target remains.
        const uint64_t *save = (void *) (cpu->sp - 16);
        if (word && word < 10 && word != 8) { cpu->regs[16] = save[0]; cpu->regs[17] = save[1]; }
        if (word > NP_LEAVE_PART) { cpu->regs[16] = save[0]; cpu->regs[30] = save[1]; }
        if (word > NP_LEAVE_PART + 5) cpu->regs[17] = parked_x17;
        cpu->pc = cpu->regs[reg];
        return true;
    }
    const struct np_site *s = set_of(m)->sites + m->site;
    size_t lo = 0, hi = m->nsite;
    while (lo < hi) { size_t mid = (lo + hi) / 2; if (s[mid].stub <= pc) lo = mid + 1; else hi = mid; }
    if (!lo) return false;
    s += lo - 1;
    uint32_t at = (pc - s->stub) / 4;
    uint32_t insn = *(uint32_t *) cpu->pc;
    switch (s->kind) {
        case NP_KIND_CALL:
            if (at >= 6) {                 // the way back
                if (at == 6) { cpu->regs[16] = parked_x16; cpu->regs[17] = parked_x17; insn = *(uint32_t *) (cpu->pc += 4); }
                if (insn >> 26 == 5) cpu->pc += (int64_t) ((uint64_t) (insn & 0x3ffffff) << 38) >> 36;
                return true;
            }
            if (at) { uint64_t *save = (void *) (cpu->sp - 16); cpu->regs[16] = save[0]; cpu->regs[30] = save[1]; }
            if (at == 5) cpu->regs[17] = parked_x17;
            break;
        case NP_KIND_CALL_X18:             // the branch went in as "bl"
            cpu->pc = cpu->regs[18];
            return true;
        case NP_KIND_CALL_X30:
            if (!at) break;
            cpu->pc = cpu->regs[16]; cpu->regs[30] = base + s->site + 4;
            return true;
        case NP_KIND_TLS_R: case NP_KIND_CONST:
            break;                         // only the destination was touched
        case NP_KIND_TLS_W: {
            unsigned r = s->orig & 31, t = r == 0 ? 1 : 0;
            if (at && insn >> 26 != 5) cpu->regs[t] = *(uint64_t *) (cpu->sp - 16);
            break;
        }
        case NP_KIND_X18: case NP_KIND_X18_FP: {
            unsigned base_reg = s->kind == NP_KIND_X18_FP ? 29 : 31;
            uint64_t frame = base_reg == 31 ? cpu->sp : cpu->regs[29];
            uint64_t *save = (void *) (frame + s->save);
            if (at == 0) break;
            if (at < 4) { cpu->regs[s->t] = save[0]; cpu->regs[s->a] = save[1]; break; }
            // The epilogue is recognizable by the registers it uses: nothing
            // moved into the stub touches the original xT/xA, except as x18.
            uint64_t *slot = (void *) (frame + s->save - s->delta);
            uint32_t ldp = 0xa9400000u | base_reg << 5 | (uint32_t) s->a << 10 | s->t, str = 0xf9000000u | (uint32_t) s->a << 5 | s->t;
            uint32_t *p = (void *) cpu->pc;
            for (int steps = 0; steps < 4; steps++) {
                uint32_t w = *p;
                if ((w & 0xffc003ffu) == str) { cpu->regs[18] = cpu->regs[s->t]; p++; continue; }
                if ((w & 0xffc07fffu) == ldp) { cpu->regs[s->t] = slot[0]; cpu->regs[s->a] = slot[1]; p++; continue; }
                if (w >> 26 == 5) { cpu->pc = (uint64_t) p + ((int64_t) ((uint64_t) (w & 0x3ffffff) << 38) >> 36); return true; }
                if ((w >> 26 & 0x1f) == 0x0d && (w & 31) == s->t) {   // cbz/tbz xT, then ldp and b
                    cpu->regs[18] = cpu->regs[s->t];
                    cpu->regs[s->t] = slot[0]; cpu->regs[s->a] = slot[1];
                    cpu->pc = (uint64_t) (p + 2) + ((int64_t) ((uint64_t) (p[2] & 0x3ffffff) << 38) >> 36) - 4;
                    return true;
                }
                break;
            }
            const struct np_fix *f = set_of(m)->fixes + m->fix;
            lo = 0; hi = m->nfix;
            while (lo < hi) { size_t mid = (lo + hi) / 2; if (f[mid].stub <= pc) lo = mid + 1; else hi = mid; }
            if (lo && f[lo - 1].stub >= s->stub) {   // a moved instruction that has not completed
                cpu->regs[18] = cpu->regs[s->t];
                cpu->regs[s->t] = save[0]; cpu->regs[s->a] = save[1];
                cpu->pc = base + f[lo - 1].site;
                return true;
            }
            return false;
        }
    }
    cpu->pc = base + s->site;
    return true;
}

static void leave(struct cpu_state *cpu, ucontext_t *uc, int interrupt) {
    CTX_SS(uc).__x[0] = interrupt;
    CTX_SS(uc).__x[16] = (uintptr_t) cpu;
    CTX_SS(uc).__pc = (uintptr_t) native_leave;
    CTX_SS(uc).__cpsr &= 0x0fffffff;
}

bool native_handle_signal(int sig, siginfo_t *info, void *context) {
    if (gpu_handle_signal(sig, context)) return true;
    if (!available) return false;
    struct cpu_state *cpu = pthread_getspecific(cpu_key);
    if (cpu == NULL || !atomic_load_explicit(&cpu->in_native, memory_order_relaxed)) return false;
    ucontext_t *uc = context;
    uintptr_t pc = CTX_SS(uc).__pc;
    struct mem *mem = container_of(cpu->mmu, struct mem, mmu);
    unsigned kind = native_page_kind(pc);

    if (sig == SIGUSR1) {
        if (pc >= (uintptr_t) native_enter_window && pc < (uintptr_t) native_enter_window_end) {
            leave(cpu, uc, INT_TIMER);     // *cpu still holds the whole state
            return true;
        }
        if (!kind) return true;            // already on the way out
        struct cpu_state saved = *cpu;
        capture(cpu, uc);
        if (kind == NATIVE_JIT) cpu->jit_left = jit_recover(mem, cpu);
        if (kind == NATIVE_STUB && !unwind_stub(cpu, mem, saved.regs[16], saved.regs[17])) {
            // Not a resumable point; the pending signal is seen at the next
            // system call. No stub generated today gets here.
            memcpy(cpu->regs, saved.regs, sizeof cpu->regs);
            cpu->sp = saved.sp; cpu->pc = saved.pc;
            return true;
        }
        leave(cpu, uc, INT_TIMER);
        return true;
    }

    uint64_t addr = (uintptr_t) info->si_addr;
    if (!kind) {
        if (sig == SIGTRAP && pc == (uintptr_t) native_exact) {
            for (int i = 0; i < 29; i++) CTX_SS(uc).__x[i] = cpu->regs[i];
            CTX_SS(uc).__fp = cpu->regs[29];
            CTX_SS(uc).__lr = cpu->regs[30];
            CTX_SS(uc).__sp = cpu->sp;
            CTX_SS(uc).__pc = cpu->pc;
            CTX_SS(uc).__cpsr = (CTX_SS(uc).__cpsr & 0x0fffffff) | (cpu->nzcv & 0xf0000000);
            memcpy(CTX_NS(uc).__v, cpu->fp, sizeof cpu->fp);
            CTX_NS(uc).__fpcr = cpu->fpcr;
            CTX_NS(uc).__fpsr = cpu->fpsr;
            return true;
        }
        if (pc >= (uintptr_t) native_enter_window && pc < (uintptr_t) native_enter_window_end && cpu->jit_enter) {
            cpu->segfault_addr = addr;     // the guest's stack is not usable
            cpu->segfault_was_write = true;
            cpu->segfault_was_exec = false;
            leave(cpu, uc, INT_GPF);
            return true;
        }
        if (pc >= (uintptr_t) native_enter && pc < (uintptr_t) native_leave + 0x100) return false;   // host bug
        // Native code branched to a page that is not. Stubs prevent that, as
        // iOS kills the app here. Other systems let us go on.
        static int strict = -1;
        if (strict < 0) strict = getenv("LX_STRICT") != NULL;
        capture(cpu, uc);
        if (strict) {
            printk("NATIVE_ESCAPE pid=%d pc=%#llx lr=%#llx sp=%#llx x16=%#llx x17=%#llx\n", current->pid, (unsigned long long) pc,
                (unsigned long long) cpu->regs[30], (unsigned long long) cpu->sp, (unsigned long long) cpu->regs[16], (unsigned long long) cpu->regs[17]);
            abort();
        }
        leave(cpu, uc, INT_NATIVE);
        return true;
    }
    if (sig == SIGTRAP && kind == NATIVE_TEXT && *(uint32_t *) pc == NP_TRAP_INSN) {
        const struct np_mod *m; uint64_t base;
        uint32_t insn = nmem_module_at(mem, pc, &m, &base) ? native_original_insn(m, (uint32_t) (pc - base), NP_TRAP_INSN) : 0;
        if ((insn & 0xff9ffc1fu) == 0xd61f0000u) {   // br, blr or ret through any register
            unsigned r = insn >> 5 & 31;
            uint64_t to = r == 18 ? cpu->regs[18] : r == 30 ? CTX_SS(uc).__lr : r == 29 ? CTX_SS(uc).__fp : CTX_SS(uc).__x[r];
            if (insn >> 21 & 1) CTX_SS(uc).__lr = pc + 4;
            CTX_SS(uc).__pc = to;
            if (native_page_kind(to)) return true;
            capture(cpu, uc);
            leave(cpu, uc, INT_BRANCH);
            return true;
        }
        capture(cpu, uc);
        leave(cpu, uc, INT_STEP);
        return true;
    }
    bool write = host_ctx_aarch64_fault_was_write(uc, info);
    uint64_t x16 = cpu->regs[16], x17 = cpu->regs[17];
    capture(cpu, uc);
    if (kind == NATIVE_JIT) cpu->jit_left = jit_recover(mem, cpu);
    if (kind == NATIVE_STUB) {
        const struct np_mod *m; uint64_t base; unsigned r, word;
        bool branch = nmem_module_at(mem, pc, &m, &base) && branch_stub_at(m, (uint32_t) (pc - base), &r, &word) && word == 5;
        unwind_stub(cpu, mem, x16, x17);
        if (branch) { leave(cpu, uc, INT_BRANCH); return true; }   // a wild pointer, beyond the map
    }
    cpu->segfault_addr = addr;
    cpu->segfault_was_write = write;
    cpu->segfault_was_exec = false;
    leave(cpu, uc, sig == SIGILL ? INT_UNDEFINED : sig == SIGTRAP ? INT_BREAKPOINT : INT_GPF);
    return true;
}

static struct sigaction previous[32];
static void on_signal(int sig, siginfo_t *info, void *context) {
    if (native_handle_signal(sig, info, context)) return;
    struct sigaction *p = &previous[sig];
    if (p->sa_flags & SA_SIGINFO) p->sa_sigaction(sig, info, context);
    else if (p->sa_handler != SIG_DFL && p->sa_handler != SIG_IGN) p->sa_handler(sig);
    else if (p->sa_handler == SIG_DFL && sig != SIGUSR1) { signal(sig, SIG_DFL); if (info->si_code <= 0) raise(sig); }
}

void native_install_signals(void) {
    static const int sigs[] = {SIGUSR1, SIGSEGV, SIGBUS, SIGILL, SIGTRAP};
    for (unsigned i = 0; i < sizeof sigs / sizeof *sigs; i++) {
        struct sigaction sa = {.sa_sigaction = on_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK}, old;
        sigemptyset(&sa.sa_mask);
        if (sigs[i] != SIGUSR1) sa.sa_flags |= SA_NODEFER;
        // A poke must not get lost in a handler that is about to go on natively.
        sigaddset(&sa.sa_mask, SIGUSR1);
        sigaction(sigs[i], &sa, &old);
        if (old.sa_sigaction != on_signal) previous[sigs[i]] = old;
    }
}
