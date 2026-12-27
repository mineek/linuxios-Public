// elfpack: turns the machine code of ARM64 Linux ELF files into slices that
// can be placed in a signed Mach-O and mapped into guest processes.
//
//   elfpack [--fix-align] OUTDIR < list-of-elf-paths
//
// The text of each file is copied unchanged apart from single instructions
// that cannot run on iOS, which become a branch to an out-of-line stub:
//   svc #0             -> system call into the runtime
//   mrs/msr tpidr_el0  -> the guest thread pointer in struct cpu_state
//   ic ivau            -> tells the interpreter that code changed
//   mrs ctr_el0/id_*   -> constants (they trap in user mode on Darwin)
//   anything using x18 -> Darwin clobbers x18; it is kept in cpu_state
// No address in the image moves, so nothing else needs relocating.
#include "elf.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "a64.h"
#include "../../runtime/native/pack_format.h"

#define MAX_RUN 48
#define PACK_LIMIT (192u << 20)            // start a new pack beyond this size

struct buf { uint8_t *p; size_t n, cap; };
static void put(struct buf *b, const void *d, size_t n) {
    if (!n) return;
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2;
        b->p = realloc(b->p, b->cap);
        if (!b->p) abort();
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
}

static struct buf mods, fixes, sites, plains;
static struct { long files, sites, svc, tls, x18, constant, icache, data_skipped, failed, traps, branches, jumps; } stats;

// ---- one image -----------------------------------------------------------

struct img {
    const uint8_t *file; size_t size;
    const Elf64_Ehdr *eh; const Elf64_Phdr *ph; const Elf64_Shdr *sh;
    uint64_t text_va, text_end, text_off;  // page aligned slice
    uint32_t *text;                        // patched copy
    uint16_t *flags;                       // per word: FL_*
    struct buf stub; uint64_t stub_va;
    struct buf fix, site, plain;
    struct np_site cur;
};
enum { FL_EXEC = 1, FL_FDE = 2, FL_REACH = 4, FL_LEADER = 8, FL_UNWIND = 16, FL_ODD = 32, FL_NOFRAME = 64,
    FL_EXIT = 128 /* part of a function that is entered with, or creates, real return addresses */, FL_START = 256 };

// Unwinders: return addresses that the runtime replaced on the stack must be
// put back before one of these runs.
static const char *const unwind_names[] = {"_Unwind_RaiseException", "_Unwind_Resume", "_Unwind_Resume_or_Rethrow",
    "_Unwind_ForcedUnwind", "_Unwind_Backtrace", NULL};
// These keep or examine their own return address.
static const char *const plain_names[] = {"setjmp", "_setjmp", "__sigsetjmp", "sigsetjmp", "getcontext", "swapcontext",
    "dlopen", "dlsym", "dlvsym", "dlmopen", "vfork", NULL};
static bool listed(const char *const *l, const char *s) { for (; *l; l++) if (!strcmp(*l, s)) return true; return false; }
static int by_u32(const void *a, const void *b) { uint32_t x = *(uint32_t *) a, y = *(uint32_t *) b; return x < y ? -1 : x > y; }

static uint64_t stub_pc(struct img *m) { return m->stub_va + m->stub.n; }
static void emit(struct img *m, uint32_t w) { put(&m->stub, &w, 4); }
static bool failed;
static uint32_t enc_b(uint64_t from, uint64_t to) {
    int64_t d = (int64_t) (to - from);
    if (d < -(1 << 27) || d >= (1 << 27)) failed = true;
    return 0x14000000u | ((d >> 2) & 0x3ffffff);
}
static void emit_b(struct img *m, uint64_t to) { emit(m, enc_b(stub_pc(m), to)); }
static uint32_t enc_adrp(unsigned rd, uint64_t from, uint64_t to) {
    int64_t d = (int64_t) (to >> 12) - (int64_t) (from >> 12);
    return 0x90000000u | (uint32_t) (d & 3) << 29 | (uint32_t) ((d >> 2) & 0x7ffff) << 5 | rd;
}
static uint32_t enc_pair(bool load, unsigned a, unsigned b, unsigned n, int off) {   // stp/ldp x, no writeback
    return (load ? 0xa9400000u : 0xa9000000u) | ((off / 8) & 0x7f) << 15 | b << 10 | n << 5 | a;
}
static uint32_t enc_mem(bool load, unsigned t, unsigned n, unsigned off) {           // ldr/str x, [n, #off]
    return (load ? 0xf9400000u : 0xf9000000u) | (off / 8) << 10 | n << 5 | t;
}
static void emit_ctx(struct img *m, unsigned r) {
    emit(m, 0xd53bd060u | r);                                                        // mrs r, tpidrro_el0
    emit(m, enc_mem(true, r, r, NP_TSD_KEY * 8));
}
static void emit_adr(struct img *m, unsigned rd, uint64_t to) {
    emit(m, enc_adrp(rd, stub_pc(m), to));
    emit(m, 0x91000000u | (uint32_t) (to & 0xfff) << 10 | rd << 5 | rd);
}

// Leaves the return address of the "blr", which is where to continue; the
// runtime finds the guest pc in the branch there.
static void emit_call(struct img *m, unsigned entry, uint32_t then, uint64_t next) {
    emit(m, enc_pair(false, 16, 30, 31, -16));
    emit_ctx(m, 16);
    emit(m, enc_mem(false, 17, 16, NP_CPU_X(17)));
    emit(m, enc_mem(true, 17, 16, NP_CPU_ENTRY + 8 * entry));
    emit(m, 0xd63f0000u | 17 << 5);
    emit(m, enc_pair(true, 16, 17, 16, NP_CPU_X(16)));
    if (then) emit(m, then);
    emit_b(m, next);
}

static void emit_branch_stub(struct img *m, unsigned n, bool check) {
    if (check) {
        emit(m, enc_pair(false, 16, 17, 31, -16));
        emit(m, 0xd34efc00u | n << 5 | 17);                            // lsr x17, xN, #14
        emit_ctx(m, 16);
        emit(m, enc_mem(true, 16, 16, NP_CPU_MAP));
        emit(m, 0x38716a10u);                                          // ldrb w16, [x16, x17]
        emit(m, 0x34000000u | 3 << 5 | 16);                            // cbz w16, +3
        emit(m, enc_pair(true, 16, 17, 31, -16));
        emit(m, 0xd61f0000u | n << 5);
        emit(m, enc_pair(true, 16, 17, 31, -16));
    }
    emit(m, enc_pair(false, 16, 30, 31, -16));
    emit(m, 0xaa0003e0u | n << 16 | 30);                               // mov x30, xN
    emit_ctx(m, 16);
    emit(m, enc_mem(false, 17, 16, NP_CPU_X(17)));
    emit(m, enc_mem(true, 17, 16, NP_CPU_BRANCH));
    emit(m, 0xd61f0000u | 17 << 5);
}
static uint64_t branch_stub(struct np_mod *mod, uint64_t stub_va, unsigned n, bool check) {
    uint32_t below = (1u << n) - 1;
    if (check) return stub_va + 4 * NP_CHECK_WORDS * __builtin_popcount(mod->check_mask & below);
    return stub_va + 4 * (NP_CHECK_WORDS * __builtin_popcount(mod->check_mask) + NP_LEAVE_WORDS * __builtin_popcount(mod->leave_mask & below));
}

static uint32_t rename18(uint32_t w, struct a64 d, unsigned t) {
    for (int i = 0; i < 4; i++)
        if ((d.regs & 1 << i) && ((w >> a64_field_shift[i]) & 31) == 18)
            w = (w & ~(31u << a64_field_shift[i])) | t << a64_field_shift[i];
    return w;
}

static uint32_t regmask(uint32_t w, struct a64 d) {
    uint32_t r = 0;
    for (int i = 0; i < 4; i++)
        if (d.regs & 1 << i) {
            unsigned n = (w >> a64_field_shift[i]) & 31;
            r |= 1u << n;
            if (d.pairs) r |= 2u << n;
        }
    return r;
}

// Does the instruction change sp? Returns the change through *delta.
static bool writes_sp(uint32_t w, struct a64 d, int *delta) {
    *delta = 0;
    if (((w >> 5) & 31) == 31 && (d.writes & F_N) && ((bits(w, 28, 25) & 5) == 4)) {
        if (bits(w, 29, 27) == 5) {
            int scale = bits(w, 26, 26) ? 2 + bits(w, 31, 30) : 2 + bits(w, 31, 31);
            *delta = (int) sext(bits(w, 21, 15), 7) * (1 << scale);
        } else if (bits(w, 29, 27) == 7)
            *delta = (int) sext(bits(w, 20, 12), 9);
        return true;
    }
    // add/sub immediate or extended and logical immediate can target sp
    if ((w & 31) == 31 && ((bits(w, 28, 23) == 0x22 && !bits(w, 29, 29)) ||
            (bits(w, 28, 23) == 0x24 && bits(w, 30, 29) != 3) ||
            (bits(w, 28, 21) == 0x59 && !bits(w, 29, 29))))
        return true;
    return false;
}

enum kind { K_NONE, K_UNWIND, K_SVC, K_TLS_R, K_TLS_W, K_CONST, K_IC, K_X18, K_BRANCH, K_CALL_X18, K_CALL_X30, K_TRAP };
static enum kind classify(uint32_t w, struct a64 d, uint64_t *value) {
    if (w == 0xd4000001) return K_SVC;
    uint32_t s = w & ~31u;
    if (s == 0xd53bd040) return K_TLS_R;
    if (s == 0xd51bd040) return K_TLS_W;
    if (s == 0xd50b7520) return K_IC;
    if (s == 0xd53b0020) { *value = 0x8444c004; return K_CONST; }      // ctr_el0: 64 byte lines
    if ((w & 0xffff0000u) == 0xd5380000u) { *value = 0; return K_CONST; } // id registers
    if (w == 0xd63f0240) return K_CALL_X18;
    if (w == 0xd63f03c0) return K_CALL_X30;
    if (w == 0xd61f0240 || w == 0xd65f0240) return K_TRAP;             // no register to spare
    if (((w & 0xff9ffc1fu) == 0xd61f0000u || (w & 0xfffffc1fu) == 0xd65f0000u) && w != 0xd65f03c0 && bits(w, 22, 21) != 3) return K_BRANCH;
    return a64_uses(w, d, 18) ? K_X18 : K_NONE;
}

// Relocate one instruction into the stub, x18 renamed to xT.
static bool emit_moved(struct img *m, uint32_t w, struct a64 d, uint64_t pc, unsigned t) {
    uint32_t n = rename18(w, d, t);
    if (!d.pcrel) { emit(m, n); return true; }
    unsigned rd = n & 31;
    if (bits(w, 28, 24) == 0x10) {                                     // adr, adrp
        int64_t imm = sext((uint64_t) bits(w, 23, 5) << 2 | bits(w, 30, 29), 21);
        if (bits(w, 31, 31)) emit(m, enc_adrp(rd, stub_pc(m), (pc & ~0xfffull) + (imm << 12)));
        else emit_adr(m, rd, pc + imm);
        return true;
    }
    if (bits(w, 29, 27) == 3 && !bits(w, 26, 26)) {                    // ldr literal
        uint64_t to = pc + sext(bits(w, 23, 5), 19) * 4;
        unsigned op = bits(w, 31, 30);
        emit_adr(m, rd, to);
        emit(m, (op == 0 ? 0xb9400000u : op == 1 ? 0xf9400000u : 0xb9800000u) | rd << 5 | rd);
        return true;
    }
    return false;
}

static void x18_stub(struct img *m, size_t i, size_t nwords, const uint32_t *orig) {
    uint64_t pc = m->text_va + i * 4;
    uint32_t w = orig[i], used = 0;
    struct a64 d = a64_decode(w);
    size_t last = i;
    int delta = 0;
    if (!writes_sp(w, d, &delta) && !d.branch) {
        uint32_t mask = regmask(w, d);
        used = mask;
        for (size_t j = i + 1; j < nwords && j < i + MAX_RUN; j++) {
            uint32_t v = orig[j];
            struct a64 e = a64_decode(v);
            uint64_t dummy; int dd;
            enum kind k = classify(v, e, &dummy);
            if (!(m->flags[j] & FL_EXEC) || !e.known || (k != K_NONE && k != K_X18) || writes_sp(v, e, &dd)) break;
            if (e.pairs || (e.pcrel && !e.branch && bits(v, 28, 24) != 0x10 && bits(v, 26, 26))) break;
            if (e.branch && k != K_X18) break;
            mask |= regmask(v, e);
            if (__builtin_popcount(~mask & 0x0ffbffffu) < 2) break;
            if (k == K_X18) { last = j; used = mask; }
            if (e.branch) break;
        }
    } else used = regmask(w, d);
    int t = -1, a = -1;
    for (int r = 28; r >= 0; r--) {
        if (r == 18 || (used & 1u << r)) continue;
        if (t < 0) t = r; else if (a < 0) { a = r; break; }
    }
    if (a < 0 || d.pairs) { failed = true; return; }
    int save = -512 + 32;
    // Hand-written code (pixman) runs with a misaligned sp, which must not be
    // used as a base. It has an aligned frame pointer.
    int base = m->flags[i] & FL_ODD ? 29 : 31;
    if (base == 29) {
        uint32_t written = 0;
        for (size_t j = i; j <= last; j++) {
            struct a64 e = a64_decode(orig[j]);
            for (int k = 0; k < 4; k++)
                if (e.writes & 1 << k) written |= 1u << ((orig[j] >> a64_field_shift[k]) & 31);
        }
        if (delta || (written & 1u << 29) || (m->flags[i] & FL_NOFRAME)) { failed = true; return; }
        m->cur.kind = NP_KIND_X18_FP;
    }
    // Never save where the instruction itself stores below sp, and keep the
    // slot addressable from the sp it leaves behind.
    if (delta < -400) save = -128;
    if (delta > 0) save = -16;
    int dd;
    if (save - delta < -512 || save - delta > 504 || (writes_sp(w, d, &dd) && bits(w, 28, 25) % 8 != 4 && bits(w, 28, 25) % 8 != 6)) {
        failed = true; return;
    }
    m->cur.t = t; m->cur.a = a; m->cur.save = save; m->cur.delta = delta;
    emit(m, enc_pair(false, t, a, base, save));
    emit_ctx(m, a);
    emit(m, enc_mem(true, t, a, NP_CPU_X(18)));
    bool wrote = false;
    for (size_t j = i; j <= last; j++) {
        uint32_t v = orig[j];
        struct a64 e = a64_decode(v);
        uint64_t vpc = m->text_va + j * 4;
        struct np_fix fx = {(uint32_t) stub_pc(m), (uint32_t) vpc, t, a, save};
        for (int k = 0; k < 4; k++)
            if ((e.writes & 1 << k) && ((v >> a64_field_shift[k]) & 31) == 18) wrote = true;
        if (e.branch) {
            if (bits(v, 31, 25) == 0x6b) { failed = true; return; }
            bool tb = bits(v, 30, 25) == 0x1b;                         // cbz/tbz xT, taken
            uint64_t to = vpc + (tb ? sext(bits(v, 18, 5), 14) : sext(bits(v, 23, 5), 19)) * 4;
            if (wrote) emit(m, enc_mem(false, t, a, NP_CPU_X(18)));
            uint32_t n = rename18(v, e, t) & ~(tb ? 0x3fffu << 5 : 0x7ffffu << 5);
            emit(m, n | 3 << 5);
            emit(m, enc_pair(true, t, a, base, save));
            emit_b(m, vpc + 4);
            emit(m, enc_pair(true, t, a, base, save));
            emit_b(m, to);
            return;
        }
        put(&m->fix, &fx, sizeof fx);
        if (!emit_moved(m, v, e, vpc, t)) { failed = true; return; }
    }
    if (wrote) emit(m, enc_mem(false, t, a, NP_CPU_X(18)));
    emit(m, enc_pair(true, t, a, base, save - delta));
    emit_b(m, m->text_va + (last + 1) * 4);
    (void) pc;
}

// ---- code/data classification --------------------------------------------

static uint64_t uleb(const uint8_t **p) {
    uint64_t v = 0; int s = 0;
    for (;;) { uint8_t b = *(*p)++; v |= (uint64_t) (b & 0x7f) << s; s += 7; if (!(b & 0x80)) return v; }
}

// Mark words covered by an FDE as code. All gcc/clang output has them.
static void mark_fdes(struct img *m, const Elf64_Shdr *s) {
    const uint8_t *base = m->file + s->sh_offset, *p = base, *end = base + s->sh_size;
    while (p + 4 <= end) {
        uint32_t len; memcpy(&len, p, 4);
        if (!len) { p += 4; continue; }
        if (len == 0xffffffff || p + 4 + len > end) return;
        const uint8_t *next = p + 4 + len, *id = p + 4;
        uint32_t cie; memcpy(&cie, id, 4);
        if (cie && cie <= (size_t) (id - base)) {
            const uint8_t *c = id - cie + 8;                           // CIE version
            uint8_t enc = 0;
            const char *aug = (const char *) c + 1;
            const uint8_t *q = c + 1 + strlen(aug) + 1;
            uleb(&q); uleb(&q); q++;                                   // code/data align, ra (v1)
            if (*aug == 'z') {
                uleb(&q);
                for (const char *x = aug + 1; *x; x++) {
                    if (*x == 'R') enc = *q++;
                    else if (*x == 'L') q++;
                    else if (*x == 'P') { uint8_t pe = *q++; q += (pe & 7) == 3 ? 4 : (pe & 7) == 2 ? 2 : 8; }
                }
            }
            const uint8_t *f = id + 4;
            int64_t start, n;
            uint64_t fva = s->sh_addr + (f - base);
            if ((enc & 0xf) == 0xb || (enc & 0xf) == 3) {
                int32_t a, b; memcpy(&a, f, 4); memcpy(&b, f + 4, 4); start = a; n = (uint32_t) b;
            } else { int64_t b; memcpy(&start, f, 8); memcpy(&b, f + 8, 8); n = b; }
            if ((enc & 0x70) == 0x10) start += fva;
            if ((uint64_t) start >= m->text_va && (uint64_t) start < m->text_end) m->flags[(start - m->text_va) / 4] |= FL_START;
            if (start < 0 || n < 0 || (uint64_t) start >= m->text_end || (uint64_t) n > m->text_end - start) n = 0;
            for (int64_t v = start; v < start + n; v += 4)
                if ((uint64_t) v >= m->text_va) m->flags[(v - m->text_va) / 4] |= FL_FDE;
        }
        p = next;
    }
}

static void mark_reachable(struct img *m, const uint32_t *w, size_t n) {
    // direct branch targets of code that is known to be code, to a fixpoint
    size_t *work = malloc(n * sizeof *work), top = 0;
    for (size_t i = 0; i < n; i++)
        if ((m->flags[i] & FL_EXEC) && (m->flags[i] & (FL_FDE | FL_LEADER)) && !(m->flags[i] & FL_REACH)) {
            m->flags[i] |= FL_REACH; work[top++] = i;
            while (top) {
                size_t j = work[--top];
                for (;;) {
                    struct a64 d = a64_decode(w[j]);
                    int64_t to = -1; bool stop = false;
                    if (d.branch) {
                        if (bits(w[j], 30, 26) == 5) { to = j + sext(bits(w[j], 25, 0), 26); stop = !bits(w[j], 31, 31); }
                        else if (bits(w[j], 30, 25) == 0x1a || bits(w[j], 31, 25) == 0x2a) to = j + sext(bits(w[j], 23, 5), 19);
                        else if (bits(w[j], 30, 25) == 0x1b) to = j + sext(bits(w[j], 18, 5), 14);
                        else if (bits(w[j], 31, 25) == 0x6b) stop = bits(w[j], 24, 21) != 1;
                        else if (bits(w[j], 31, 21) == 0x6a1) stop = true;   // brk
                    }
                    if (to >= 0 && (size_t) to < n && (m->flags[to] & FL_EXEC) && !(m->flags[to] & FL_REACH)) {
                        m->flags[to] |= FL_REACH; work[top++] = to;
                    }
                    if (stop || !d.known || ++j >= n || !(m->flags[j] & FL_EXEC) || (m->flags[j] & FL_REACH)) break;
                    m->flags[j] |= FL_REACH;
                }
            }
        }
    free(work);
}

// Everything a function reaches without a call.
static void mark_exits(struct img *m, const uint32_t *w, size_t n, size_t from) {
    size_t *work = malloc((n + 1) * sizeof *work), top = 0;
    work[top++] = from;
    while (top)
        for (size_t j = work[--top], first = j; j < n && (m->flags[j] & FL_EXEC) && !(m->flags[j] & FL_EXIT); j++) {
            if (j != first && (m->flags[j] & (FL_START | FL_LEADER))) break;   // the last call does not return
            m->flags[j] |= FL_EXIT;
            int64_t to = -1; bool stop = false;
            if (bits(w[j], 31, 26) == 5) { to = j + sext(bits(w[j], 25, 0), 26); stop = true; }
            else if (bits(w[j], 30, 25) == 0x1a || bits(w[j], 31, 25) == 0x2a) to = j + sext(bits(w[j], 23, 5), 19);
            else if (bits(w[j], 30, 25) == 0x1b) to = j + sext(bits(w[j], 18, 5), 14);
            else if (bits(w[j], 31, 25) == 0x6b) stop = bits(w[j], 24, 21) != 1;
            else if (bits(w[j], 31, 21) == 0x6a1) stop = true;
            else if (bits(w[j], 31, 31) == 0 && bits(w[j], 28, 24) == 0x10 && !bits(w[j], 30, 29))
                to = j + sext(bits(w[j], 23, 5), 19);                  // adr: swapcontext comes back there
            if (to >= 0 && (size_t) to < n && !(m->flags[to] & FL_EXIT) && top < n) work[top++] = to;
            if (stop) break;
        }
    free(work);
}

// "br xN" of a switch statement: xN = table base + scaled or loaded offset.
static bool local_jump(const uint32_t *w, size_t i) {
    unsigned n = bits(w[i], 9, 5);
    if ((w[i] & 0xfffffc1fu) != 0xd61f0000u) return false;
    for (size_t k = 1; k <= 4 && k <= i; k++) {
        uint32_t v = w[i - k];
        struct a64 d = a64_decode(v);
        if (d.branch || !d.known) return false;
        bool ext = (v & 0xbfe00000u) == 0x8b200000u, shifted = (v & 0xbf200000u) == 0x8b000000u;
        if ((v & 31) != n || !(d.writes & F_D)) continue;
        if (ext) return bits(v, 15, 15);                               // sxtb/h/w
        if (!shifted) return false;
        if (bits(v, 15, 10)) return true;
        for (size_t q = 1; q <= 4 && k + q <= i; q++) {
            uint32_t u = w[i - k - q];
            if ((u & 0xffc00000u) == 0xb8800000u && ((u & 31) == bits(v, 20, 16) || (u & 31) == bits(v, 9, 5))) return true;   // ldrsw
        }
        return false;
    }
    return false;
}

static bool looks_like_data(const uint32_t *w, size_t n, size_t i) {
    size_t a = i > 8 ? i - 8 : 0, b = i + 8 < n ? i + 8 : n;
    int bad = 0;
    for (; a < b; a++) if (bits(w[a], 28, 25) < 2 && w[a]) bad++;
    return bad > 0;
}

// ---- files -----------------------------------------------------------------

static struct buf pack; static uint32_t pack_no; static const char *outdir;
static void flush_pack(void) {
    if (!pack.n) return;
    char path[4096]; snprintf(path, sizeof path, "%s/pack%u.bin", outdir, pack_no++);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(pack.p, 1, pack.n, f) != pack.n || fclose(f)) { perror(path); exit(1); }
    pack.n = 0;
}
static uint64_t add_slice(const void *p, size_t n) {
    static const uint8_t zero[NP_PAGE];
    uint64_t off = pack.n;
    put(&pack, p, n);
    if (pack.n % NP_PAGE) put(&pack, zero, NP_PAGE - pack.n % NP_PAGE);
    return off;
}

// The runtime also does this to files that were downloaded, so nothing in the
// headers can be taken for granted.
static bool headers_ok(const uint8_t *file, uint64_t size) {
    const Elf64_Ehdr *eh = (const void *) file;
    #define INSIDE(off, n) ((off) <= size && (n) <= size - (off))
    if (eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phoff % 8 || !INSIDE(eh->e_phoff, (uint64_t) eh->e_phnum * sizeof(Elf64_Phdr))) return false;
    const Elf64_Phdr *ph = (const void *) (file + eh->e_phoff);
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD && ph[i].p_type != PT_NOTE) continue;
        if (!INSIDE(ph[i].p_offset, ph[i].p_filesz) || ph[i].p_vaddr > 1u << 31 || ph[i].p_memsz > 1u << 31) return false;
    }
    if (!eh->e_shnum) return true;
    if (eh->e_shentsize != sizeof(Elf64_Shdr) || eh->e_shoff % 8 || !INSIDE(eh->e_shoff, (uint64_t) eh->e_shnum * sizeof(Elf64_Shdr))) return false;
    const Elf64_Shdr *sh = (const void *) (file + eh->e_shoff);
    for (int i = 0; i < eh->e_shnum; i++) {
        const Elf64_Shdr *s = &sh[i];
        if (s->sh_type != SHT_NOBITS && !INSIDE(s->sh_offset, s->sh_size)) return false;
        if ((s->sh_flags & SHF_EXECINSTR) && (s->sh_addr % 4 || s->sh_addr > 1u << 31 || s->sh_size > 1u << 31)) return false;
        if (s->sh_type == SHT_DYNSYM && (s->sh_link >= eh->e_shnum || s->sh_offset % 8)) return false;
    }
    #undef INSIDE
    return eh->e_shstrndx < eh->e_shnum;
}

// file is followed by readable zeros, so strings and numbers in it do end.
// id: use this instead of the build id.
static const char *do_image(const char *path, uint8_t *file, size_t size, bool fix_align, const uint8_t *id) {
    struct img m = {.file = file, .size = size, .eh = (void *) file};
    const char *why = NULL;
    if (size < sizeof(Elf64_Ehdr) || memcmp(file, ELFMAG, 4) || file[4] != ELFCLASS64 || m.eh->e_machine != EM_AARCH64) return NULL;
    if (m.eh->e_type != ET_DYN) return "not position independent";
    if (!headers_ok(file, size)) return "damaged";
    Elf64_Phdr *ph = (void *) (file + m.eh->e_phoff);
    m.ph = ph; m.sh = (void *) (file + m.eh->e_shoff);
    struct np_mod mod = {.file_size = size};
    uint64_t image_end = 0; const Elf64_Phdr *x = NULL;
    for (int i = 0; i < m.eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD) {
            if (ph[i].p_vaddr + ph[i].p_memsz > image_end) image_end = ph[i].p_vaddr + ph[i].p_memsz;
            if ((ph[i].p_vaddr - ph[i].p_offset) % NP_PAGE) { why = "segment not congruent to 16K"; goto out; }
            if (ph[i].p_flags & PF_X) { if (x) { why = "two executable segments"; goto out; } x = &ph[i]; }
        }
        if (ph[i].p_type == PT_NOTE) {
            const uint8_t *p = file + ph[i].p_offset, *e = p + ph[i].p_filesz;
            while (p + sizeof(Elf64_Nhdr) <= e) {
                const Elf64_Nhdr *n = (void *) p;
                const uint8_t *name = p + sizeof *n, *desc = name + ((n->n_namesz + 3) & ~3u);
                if (n->n_type == NT_GNU_BUILD_ID && n->n_namesz == 4 && !memcmp(name, "GNU", 4) && n->n_descsz <= 20 && desc + n->n_descsz <= e) {
                    memset(mod.build_id, 0, sizeof mod.build_id);
                    memcpy(mod.build_id, desc, n->n_descsz); mod.id_len = n->n_descsz;
                }
                p = desc + ((n->n_descsz + 3) & ~3u);
            }
        }
    }
    if (!x) goto out;
    for (int i = 0; i < m.eh->e_phnum; i++)
        if (ph[i].p_type == PT_LOAD && &ph[i] != x && ph[i].p_memsz && ph[i].p_vaddr / NP_PAGE <= (x->p_vaddr + x->p_memsz - 1) / NP_PAGE &&
            x->p_vaddr / NP_PAGE <= (ph[i].p_vaddr + ph[i].p_memsz - 1) / NP_PAGE) { why = "segments share a 16K page"; goto out; }
    if (id) memcpy(mod.build_id, id, mod.id_len = 20);
    if (!mod.id_len) { why = "no build id"; goto out; }
    if (m.eh->e_shoff + (uint64_t) m.eh->e_shnum * sizeof(Elf64_Shdr) > m.size || !m.eh->e_shnum) { why = "no sections"; goto out; }
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < m.eh->e_shnum; i++) {
        const Elf64_Shdr *s = &m.sh[i];
        if (!(s->sh_flags & SHF_EXECINSTR) || s->sh_type != SHT_PROGBITS || !s->sh_size) continue;
        if (s->sh_addr < lo) lo = s->sh_addr;
        if (s->sh_addr + s->sh_size > hi) hi = s->sh_addr + s->sh_size;
    }
    if (!hi) goto out;
    m.text_va = lo & ~(uint64_t) (NP_PAGE - 1);
    m.text_end = (hi + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1);
    m.text_off = m.text_va - x->p_vaddr + x->p_offset;
    if (m.text_va < (x->p_vaddr & ~(uint64_t) (NP_PAGE - 1))) { why = "text outside segment"; goto out; }
    if (hi > x->p_vaddr + x->p_filesz || m.text_off >= m.size) { why = "text outside segment"; goto out; }
    image_end = (image_end + NP_PAGE - 1) & ~(uint64_t) (NP_PAGE - 1);
    m.stub_va = image_end;
    size_t bytes = m.text_end - m.text_va, n = bytes / 4;
    uint32_t *orig = calloc(1, bytes);
    memcpy(orig, file + m.text_off, m.text_off + bytes <= m.size ? bytes : m.size - m.text_off);
    m.text = malloc(bytes); memcpy(m.text, orig, bytes);
    m.flags = calloc(n, sizeof *m.flags);
    for (int i = 0; i < m.eh->e_shnum; i++) {
        const Elf64_Shdr *s = &m.sh[i];
        if ((s->sh_flags & SHF_EXECINSTR) && s->sh_type == SHT_PROGBITS && s->sh_size)
            for (uint64_t v = s->sh_addr; v + 4 <= s->sh_addr + s->sh_size; v += 4) m.flags[(v - m.text_va) / 4] |= FL_EXEC;
        if (s->sh_type == SHT_DYNSYM) {
            const Elf64_Sym *y = (void *) (file + s->sh_offset);
            const char *str = (char *) file + m.sh[s->sh_link].sh_offset;
            for (size_t k = 0; k < s->sh_size / sizeof *y; k++)
                if ((y[k].st_info & 15) == STT_FUNC && y[k].st_value >= m.text_va && y[k].st_value < m.text_end)
{
                    m.flags[(y[k].st_value - m.text_va) / 4] |= FL_LEADER;
                    if (y[k].st_name >= m.sh[s->sh_link].sh_size) continue;
                    const char *name = str + y[k].st_name;
                    uint32_t v = y[k].st_value;
                    if (listed(unwind_names, name)) m.flags[(v - m.text_va) / 4] |= FL_UNWIND;
                    if (listed(plain_names, name) || listed(unwind_names, name)) put(&m.plain, &v, 4);
                }
        }
    }
    const char *names = (char *) file + m.sh[m.eh->e_shstrndx].sh_offset;
    size_t plt_lo = 0, plt_hi = 0;
    for (int i = 0; i < m.eh->e_shnum; i++)
        if (!strcmp(names + m.sh[i].sh_name, ".plt")) { plt_lo = (m.sh[i].sh_addr - m.text_va) / 4; plt_hi = plt_lo + m.sh[i].sh_size / 4; }
    for (int i = 0; i < m.eh->e_shnum; i++)
        if (!strcmp(names + m.sh[i].sh_name, ".eh_frame") && m.sh[i].sh_type != SHT_NOBITS) mark_fdes(&m, &m.sh[i]);
    if (m.eh->e_entry >= m.text_va && m.eh->e_entry < m.text_end) m.flags[(m.eh->e_entry - m.text_va) / 4] |= FL_LEADER;
    mark_reachable(&m, orig, n);

    const char *leaf = strrchr(path, '/');
    bool ldso = !strncmp(leaf ? leaf + 1 : path, "ld-linux", 8);
    if (ldso) mod.flags |= NP_MOD_LDSO;
    for (size_t i = 0; i < m.plain.n / 4; i++) mark_exits(&m, orig, n, (((uint32_t *) m.plain.p)[i] - m.text_va) / 4);
    if (ldso)                              // the lazy binder reloads the caller's return address
        for (size_t i = 0; i < n; i++)
            if ((m.flags[i] & FL_EXEC) && (orig[i] & 0xfffffc1fu) == 0xd61f0000u && !local_jump(orig, i) && !(i >= plt_lo && i < plt_hi)) m.flags[i] |= FL_EXIT;

    // Functions that misalign sp, in link order. "mov sp, x29" starts an exit
    // path; after its "ret" another part of the same function may follow.
    enum { EVEN, ODD, LEAVING } odd = EVEN;
    bool frame = false;
    for (size_t i = 0; i < n; i++) {
        uint32_t w = orig[i];
        if (w == 0xd503233f || (w & 0xffc07fff) == 0xa9807bfd) odd = EVEN, frame = false;     // paciasp; stp x29, x30, [sp, #-n]!
        else if ((w & 0xffc003ff) == 0x910003fd) frame = true;                                // add x29, sp, #n
        else if ((w & 0xffc003ff) == 0xd10003ff && bits(w, 13, 10)) odd = ODD;                // sub sp, sp, #unaligned
        else if ((w & 0xffc003ff) == 0x910003ff && bits(w, 13, 10)) odd = EVEN;
        else if (w == 0x910003bf && odd == ODD) odd = LEAVING;                                // mov sp, x29
        else if (w == 0xd65f03c0 && odd == LEAVING) odd = ODD;
        else if (odd == ODD) m.flags[i] |= frame ? FL_ODD : FL_ODD | FL_NOFRAME;
    }
    failed = false;
    for (size_t i = 0; i < n; i++) {
        uint64_t value;
        if (!(m.flags[i] & FL_EXEC)) continue;
        if (orig[i] == 0xd63f0240 || orig[i] == 0xd63f03c0) mod.check_mask |= 1u << 16;
        bool ret = orig[i] == 0xd65f03c0 && (m.flags[i] & FL_EXIT);
        if (!ret && (classify(orig[i], a64_decode(orig[i]), &value) != K_BRANCH || local_jump(orig, i))) continue;
        bool leaves = (m.flags[i] & FL_EXIT) && bits(orig[i], 24, 21) != 1;
        *(leaves ? &mod.leave_mask : &mod.check_mask) |= 1u << bits(orig[i], 9, 5);
    }
    for (unsigned r = 0; r < 31; r++) if (mod.check_mask & 1u << r) emit_branch_stub(&m, r, true);
    for (unsigned r = 0; r < 31; r++) if (mod.leave_mask & 1u << r) emit_branch_stub(&m, r, false);
    for (size_t i = 0; i < n && !failed; i++) {
        if (!(m.flags[i] & FL_EXEC)) continue;
        uint32_t w = orig[i];
        struct a64 d = a64_decode(w);
        uint64_t value = 0, pc = m.text_va + i * 4;
        enum kind k = classify(w, d, &value);
        if (w == 0xd65f03c0 && (m.flags[i] & FL_EXIT)) k = K_BRANCH;
        if (k == K_BRANCH) {
            if (local_jump(orig, i)) { stats.jumps++; continue; }
            if (!(m.flags[i] & FL_ODD)) {
                bool link = bits(w, 24, 21) == 1;
                stats.branches++;
                m.text[i] = enc_b(pc, branch_stub(&mod, m.stub_va, bits(w, 9, 5), link || !(m.flags[i] & FL_EXIT))) | (uint32_t) link << 31;
                continue;
            }
            k = K_TRAP;                    // nothing can be saved below a misaligned sp
        }
        if ((m.flags[i] & FL_UNWIND) && k == K_NONE && !d.pcrel) k = K_UNWIND;
        if (k == K_NONE) continue;
        if (!(m.flags[i] & (FL_FDE | FL_REACH)) && (k == K_X18 || k == K_CONST) && looks_like_data(orig, n, i)) { stats.data_skipped++; continue; }
        uint64_t at = stub_pc(&m);
        unsigned r = w & 31;
        stats.sites++;
        static const uint8_t kinds[] = {[K_UNWIND] = NP_KIND_CALL, [K_SVC] = NP_KIND_CALL, [K_IC] = NP_KIND_CALL, [K_TLS_R] = NP_KIND_TLS_R,
            [K_TLS_W] = NP_KIND_TLS_W, [K_CONST] = NP_KIND_CONST, [K_X18] = NP_KIND_X18,
            [K_CALL_X18] = NP_KIND_CALL_X18, [K_CALL_X30] = NP_KIND_CALL_X30, [K_TRAP] = NP_KIND_TRAP};
        size_t stub_was = m.stub.n, fix_was = m.fix.n;
        m.cur = (struct np_site) {.site = pc, .stub = at, .orig = w, .kind = kinds[k]};
        switch (k) {
            case K_UNWIND:                 // report, then the original instruction
                emit_call(&m, NP_ENTRY_UNWIND, w, pc + 4); break;
            case K_SVC: stats.svc++; emit_call(&m, NP_ENTRY_SVC, 0, pc + 4); break;
            case K_IC: stats.icache++; emit_call(&m, NP_ENTRY_ICACHE, 0, pc + 4); break;
            case K_TLS_R:
                stats.tls++;
                if (r == 18 || r == 31) { failed = true; break; }
                emit_ctx(&m, r); emit(&m, enc_mem(true, r, r, NP_CPU_TLS)); emit_b(&m, pc + 4); break;
            case K_TLS_W: {
                unsigned t = r == 0 ? 1 : 0;
                emit(&m, enc_pair(false, t, 30, 31, -16)); emit_ctx(&m, t);
                emit(&m, enc_mem(false, r, t, NP_CPU_TLS)); emit(&m, enc_pair(true, t, 30, 31, -16)); emit_b(&m, pc + 4); break;
            }
            case K_CONST:
                stats.constant++;
                if (r == 18) { failed = true; break; }
                emit(&m, 0xd2800000u | (uint32_t) (value & 0xffff) << 5 | r);
                emit(&m, 0xf2a00000u | (uint32_t) (value >> 16 & 0xffff) << 5 | r);
                emit_b(&m, pc + 4); break;
            case K_CALL_X18: case K_CALL_X30:  // x16 is free at a call
                if (m.flags[i] & FL_ODD) { failed = true; break; }
                if (k == K_CALL_X18) { emit_ctx(&m, 16); emit(&m, enc_mem(true, 16, 16, NP_CPU_X(18))); }
                else { emit(&m, 0xaa1e03f0u); emit_adr(&m, 30, pc + 4); }
                emit_b(&m, branch_stub(&mod, m.stub_va, 16, true)); break;
            case K_X18: stats.x18++; x18_stub(&m, i, n, orig); break;
            default: failed = true; break;
        }
        static long lo = -1, hi, nth;          // debugging: ELFPACK_TRAP=FIRST,LAST traps these x18 sites
        if (lo < 0) { lo = 0; if (getenv("ELFPACK_TRAP")) sscanf(getenv("ELFPACK_TRAP"), "%ld,%ld", &lo, &hi); }
        if (k == K_X18 && nth >= lo && nth < hi) failed = true;
        if (k == K_X18) nth++;
        if (failed) {
            failed = false;
            stats.traps++;
            if (getenv("ELFPACK_TRAPS")) fprintf(stderr, "trap %s %#llx %08x\n", path, (unsigned long long) pc, w);
            m.stub.n = stub_was; m.fix.n = fix_was;
            m.cur.kind = NP_KIND_TRAP;
            put(&m.site, &m.cur, sizeof m.cur);
            m.text[i] = NP_TRAP_INSN;
            continue;
        }
        put(&m.site, &m.cur, sizeof m.cur);
        m.text[i] = enc_b(pc, at) | (k == K_CALL_X18 ? 1u << 31 : 0);
    }
    if (failed) why = "a stub could not be generated";
    else {
        if (pack.n && pack.n + bytes + m.stub.n > PACK_LIMIT) flush_pack();
        mod.text_start = m.text_va; mod.text_end = m.text_end; mod.text_off = m.text_off;
        mod.image_end = image_end; mod.stub_start = image_end;
        mod.stub_end = image_end + ((m.stub.n + NP_PAGE - 1) & ~(size_t) (NP_PAGE - 1));
        mod.pack = pack_no;
        mod.fix = fixes.n / sizeof(struct np_fix); mod.nfix = m.fix.n / sizeof(struct np_fix);
        mod.text_pack_off = add_slice(m.text, bytes);
        mod.stub_pack_off = m.stub.n ? add_slice(m.stub.p, m.stub.n) : 0;
        mod.site = sites.n / sizeof(struct np_site); mod.nsite = m.site.n / sizeof(struct np_site);
        qsort(m.plain.p, m.plain.n / 4, 4, by_u32);
        mod.plain = plains.n / 4; mod.nplain = m.plain.n / 4;
        put(&plains, m.plain.p, m.plain.n);
        put(&fixes, m.fix.p, m.fix.n);
        put(&sites, m.site.p, m.site.n);
        put(&mods, &mod, sizeof mod);
        stats.files++;
        if (fix_align)
            for (int i = 0; i < m.eh->e_phnum; i++)
                if (ph[i].p_type == PT_LOAD && ph[i].p_align > NP_PAGE) ph[i].p_align = NP_PAGE;
    }
    free(orig); free(m.text); free(m.flags); free(m.stub.p); free(m.fix.p); free(m.site.p); free(m.plain.p);
out:
    return why;
}

#ifndef ELFPACK_LIBRARY
static int do_file(const char *path, bool fix_align) {
    int fd = open(path, fix_align ? O_RDWR : O_RDONLY);
    if (fd < 0) { perror(path); return -1; }
    struct stat st; fstat(fd, &st);
    if (!st.st_size) { close(fd); return 0; }
    uint8_t *file = mmap(NULL, st.st_size, PROT_READ | PROT_WRITE, fix_align ? MAP_SHARED : MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) { perror(path); return -1; }
    const char *why = do_image(path, file, st.st_size, fix_align, NULL);
    munmap(file, st.st_size);
    if (why) { stats.failed++; fprintf(stderr, "skip %s: %s\n", path, why); }
    return 0;
}

static int by_id(const void *a, const void *b) { return memcmp(a, b, 20); }

int main(int argc, char **argv) {
    bool fix = false;
    if (argc > 1 && !strcmp(argv[1], "--fix-align")) { fix = true; argv++; argc--; }
    if (argc != 2) { fprintf(stderr, "usage: elfpack [--fix-align] OUTDIR < paths\n"); return 2; }
    outdir = argv[1];
    char line[4096];
    while (fgets(line, sizeof line, stdin)) { line[strcspn(line, "\n")] = 0; if (*line) do_file(line, fix); }
    flush_pack();
    size_t n = mods.n / sizeof(struct np_mod), w = 0;
    struct np_mod *mv = (void *) mods.p;
    qsort(mv, n, sizeof *mv, by_id);
    for (size_t i = 0; i < n; i++) if (!w || by_id(&mv[w - 1], &mv[i])) mv[w++] = mv[i];
    struct np_header h = {.magic = NP_MAGIC, .nmod = w, .nfix = fixes.n / sizeof(struct np_fix), .nsite = sites.n / sizeof(struct np_site), .npack = pack_no};
    h.mod_off = sizeof h; h.fix_off = h.mod_off + w * sizeof *mv; h.site_off = h.fix_off + fixes.n; h.plain_off = h.site_off + sites.n;
    char path[4096]; snprintf(path, sizeof path, "%s/native.idx", outdir);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return 1; }
    fwrite(&h, sizeof h, 1, f); fwrite(mv, sizeof *mv, w, f); fwrite(fixes.p, 1, fixes.n, f); fwrite(sites.p, 1, sites.n, f); fwrite(plains.p, 1, plains.n, f);
    if (fclose(f)) { perror(path); return 1; }
    fprintf(stderr, "%ld images in %u packs; %ld patched: %ld x18, %ld svc, %ld tls, %ld const, %ld icache, %ld traps; %ld branches checked, %ld switches not; %ld data words left alone; %ld skipped\n",
        stats.files, pack_no, stats.sites, stats.x18, stats.svc, stats.tls, stats.constant, stats.icache, stats.traps, stats.branches, stats.jumps, stats.data_skipped, stats.failed);
    return 0;
}
#endif
