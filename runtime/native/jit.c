#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "debug.h"
#include "emu/cpu.h"
#include "kernel/memory.h"
#include "kernel/task.h"
#include "native/jit.h"
#include "native/late.h"
#include "native/native.h"
#include "native/native_mem.h"
#include "../../tools/elfpack/a64.h"

_Static_assert(offsetof(struct cpu_state, jit_table) == NP_CPU_JIT_TABLE, "jit table");
_Static_assert(offsetof(struct cpu_state, jit_alt) == NP_CPU_JIT_ALT, "jit alt");
_Static_assert(offsetof(struct cpu_state, jit_leave) == NP_CPU_JIT_LEAVE, "jit leave");

#define HOT 24                             // visits by the interpreter's dispatcher
#define MAX_INSNS 3000                     // per region: tbz reaches 8191 words
#define MAX_BATCH (512u << 10)
#define NEAR (32 << 10)
#define TABLE_MASK ((1u << JIT_TABLE_BITS) - 1)

// One piece of guest code and its copy. Kept until the process ends, as a
// thread can stop in an old copy at any time.
struct region {
    uint32_t n, words;
    uint32_t seed;                         // the instruction it was asked for
    unsigned alt;                          // unused by this code, so it holds x18 in the copy; or 0
    uint64_t base;                         // lowest guest address
    uint32_t *pc;                          // offsets from base / 4, ascending
    uint32_t *insn;                        // what was translated
    uint16_t *at;                          // the first host word of each
    uint32_t *site;                        // data slot of a branch that can be redirected, or ~0
    const uint32_t *host;
    _Atomic bool dead;
    struct region *next;                   // to be published
    uint32_t slot, nslot;                  // the first of its slots, and how many
    struct dest *slots;                    // of the batch
    uint32_t gone;                         // the slot whose host is set once this is out of date, or ~0
    uint16_t *entry; uint32_t nentry;      // n (index), and word of its entry stub, in pairs
};
struct batch {
    uint64_t start, end;                   // code only
    struct dest *slots;
    unsigned nregion;
    struct region **region;                // by host address
};
// Where a direct branch out of a region goes: loaded by the code.
struct dest { _Atomic uint64_t host, guest; };
struct link { struct link *next; struct dest *d; uint64_t guest; struct region *from; uint64_t lookup; };
struct entry { struct entry *next; uint64_t guest, host; struct region *r; };
struct cover { struct cover *next; uint64_t page; struct region *r; };

#define BUCKETS 16384
struct njit {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t worker;
    bool working, stop;
    _Atomic bool off;
    struct mem *mem;
    struct jit_slot *table;
    struct entry *entries[BUCKETS];
    struct link *links[BUCKETS];
    struct cover *covers[BUCKETS];
    _Atomic uint16_t covered[4096];        // regions on pages with this hash
    uint8_t heat[65536], kills[65536];
    uint32_t refused[65536];               // code that is not to be entered: its address / 4
    uint64_t queue[4096]; unsigned nqueue;
    struct batch *_Atomic batch[8192]; _Atomic unsigned nbatch;
    unsigned regions, killed, redirected; uint64_t bytes, insns;
};
static bool enabled;
static unsigned bucket(uint64_t pc) { return (unsigned) ((pc >> 2) * 0x9e3779b97f4a7c15ull >> 50); }
static unsigned page_bucket(uint64_t page) { return (unsigned) (page * 0x9e3779b97f4a7c15ull >> 52); }

void jit_init(void) { enabled = !getenv("LX_NOJIT"); }

static struct njit *get(struct mem *mem) {
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    if (j || !enabled || !mem->nm) return j;
    if (!(j = calloc(1, sizeof *j))) return NULL;
    j->table = mmap(NULL, sizeof *j->table << JIT_TABLE_BITS, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (j->table == MAP_FAILED) { free(j); return NULL; }
    pthread_mutex_init(&j->lock, NULL); pthread_cond_init(&j->wake, NULL);
    j->mem = mem;
    struct njit *none = NULL;
    if (atomic_compare_exchange_strong(&mem->njit, &none, j)) return j;
    munmap(j->table, sizeof *j->table << JIT_TABLE_BITS); free(j);
    return none;
}

struct jit_slot *jit_table(struct mem *mem) {
    static struct jit_slot nothing[1 << JIT_TABLE_BITS];
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    return j ? j->table : nothing;
}

// ---- finding copies --------------------------------------------------------

static void table_put(struct njit *j, uint64_t guest, uint64_t host) {
    struct jit_slot *s = &j->table[guest >> 2 & TABLE_MASK];
    __atomic_store_n(&s->guest, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s->host, host, __ATOMIC_SEQ_CST);
    __atomic_store_n(&s->guest, guest, __ATOMIC_SEQ_CST);
}
static void table_drop(struct njit *j, uint64_t guest) {
    struct jit_slot *s = &j->table[guest >> 2 & TABLE_MASK];
    if (s->guest == guest) __atomic_store_n(&s->guest, 0, __ATOMIC_SEQ_CST);
}
static struct entry *find(struct njit *j, uint64_t pc) {
    for (struct entry *e = j->entries[bucket(pc)]; e; e = e->next) if (e->guest == pc) return e;
    return NULL;
}

uint64_t jit_entry(struct mem *mem, uint64_t pc) {
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    if (!j || !j->nbatch) return 0;
    struct jit_slot *s = &j->table[pc >> 2 & TABLE_MASK];
    if (__atomic_load_n(&s->guest, __ATOMIC_ACQUIRE) == pc) {
        uint64_t host = __atomic_load_n(&s->host, __ATOMIC_ACQUIRE);
        if (__atomic_load_n(&s->guest, __ATOMIC_ACQUIRE) == pc) return host;
    }
    pthread_mutex_lock(&j->lock);
    struct entry *e = find(j, pc);
    uint64_t host = e ? e->host : 0;
    if (host) table_put(j, pc, host);
    pthread_mutex_unlock(&j->lock);
    return host;
}

bool jit_counts(struct mem *mem) {
    struct njit *j = get(mem);
    return j && !atomic_load_explicit(&j->off, memory_order_relaxed);
}

static void *work(void *);
bool jit_wants(struct mem *mem, uint64_t pc) {
    struct njit *j = get(mem);
    if (!j || atomic_load_explicit(&j->off, memory_order_relaxed)) return false;
    if (__atomic_load_n(&j->table[pc >> 2 & TABLE_MASK].guest, __ATOMIC_RELAXED) == pc) return true;
    uint8_t *heat = &j->heat[pc >> 2 & 65535];
    if (++*heat < HOT) return false;
    *heat = 0;
    if (jit_entry(mem, pc)) return true;
    uint8_t *kills = &j->kills[pc >> 2 & 65535];
    if (j->refused[pc >> 2 & 65535] == (uint32_t) (pc >> 2) || (*kills && (++*kills & 7))) return false;    // it keeps changing: less eager
    pthread_mutex_lock(&j->lock);
    for (unsigned i = 0; i < j->nqueue; i++) if (j->queue[i] == pc) goto out;
    if (j->nqueue < sizeof j->queue / sizeof *j->queue) j->queue[j->nqueue++] = pc;
    if (!j->working && !j->stop) j->working = !pthread_create(&j->worker, NULL, work, j);
    pthread_cond_signal(&j->wake);
out:
    pthread_mutex_unlock(&j->lock);
    return false;
}

void jit_off(struct mem *mem) { struct njit *j = get(mem); if (j) j->off = true; }

// ---- what can be copied -----------------------------------------------------

enum how {
    COPY, STOP /* left to the interpreter */, JUMP /* b */, CALL /* bl */, COND, IND /* br, ret */, IND_CALL,
    ADR, LIT /* ldr of an integer register */, LIT_V, NOP, X18, TLS, CONST,
};
// Register 31 as a destination is sp for a few instructions, and nothing for most.
static bool rd_is_sp(uint32_t w) {
    if (bits(w, 28, 23) == 0x24) return bits(w, 30, 29) != 3;                                // logical, immediate
    return !bits(w, 29, 29) && (bits(w, 28, 24) == 0x11 || bits(w, 28, 21) == 0x59);         // add, sub
}
static enum how classify(uint32_t w) {
    struct a64 d = a64_decode(w);
    if (w >> 26 == 0x05) return JUMP;
    if (w >> 26 == 0x25) return CALL;
    if ((w & 0xfffffc1fu) == 0xd61f0000u || (w & 0xfffffc1fu) == 0xd65f0000u) return (w >> 5 & 31) == 18 ? STOP : IND;
    if ((w & 0xfffffc1fu) == 0xd63f0000u) return (w >> 5 & 31) == 18 ? STOP : IND_CALL;
    if (bits(w, 31, 22) == 0x354) {        // system
        const uint32_t s = w & ~31u;
        if ((w & 0xfffff000u) == 0xd5032000u) return COPY;                                     // hints
        if ((w & 0xfffff000u) == 0xd5033000u) return COPY;                                     // barriers
        if ((w & 31) == 18) return STOP;
        if (s == 0xd53bd040u) return (w & 31) == 31 ? NOP : TLS;
        if (s == 0xd53b0020u) return CONST;
        if ((s & ~0x200000u) == 0xd51b4200u || (s & ~0x200000u) == 0xd51b4400u || (s & ~0x200000u) == 0xd51b4420u) return COPY;   // nzcv, fpcr, fpsr
        if (s == 0xd50b7420u || s == 0xd50b7b20u || s == 0xd50b7a20u || s == 0xd50b7e20u) return COPY;   // dc zva, cvau, cvac, civac
        return STOP;
    }
    if (!d.known) return STOP;
    const bool x18 = a64_uses(w, d, 18);
    if (d.branch) return bits(w, 31, 24) == 0xd4 || bits(w, 31, 25) == 0x6b || x18 ? STOP : COND;
    if (d.pcrel) {
        if (x18) return STOP;
        if (bits(w, 28, 24) == 0x10) return ADR;
        return bits(w, 26, 26) ? LIT_V : bits(w, 31, 30) == 3 ? NOP : LIT;
    }
    if (!x18) return COPY;
    if (d.pairs) return STOP;
    // sp must stay where it is for the registers that are put away below it
    for (int i = 0; i < 4; i++) if ((d.writes & 1 << i) && (w >> a64_field_shift[i] & 31) == 31 && (a64_field_shift[i] || rd_is_sp(w))) return STOP;
    return X18;
}
// What is copied for w: with r->alt for x18.
static uint32_t renamed(const struct region *r, uint32_t w) {
    const struct a64 d = a64_decode(w);
    if (!r->alt || d.pairs) return w;
    if ((w & 0xfffff000u) == 0xd5032000u || (w & 0xfffff000u) == 0xd5033000u) return w;      // no registers there
    if ((w & 0xff9ffc1fu) == 0xd61f0000u || bits(w, 31, 22) == 0x354) {                      // br, blr, ret; system
        const unsigned at = bits(w, 31, 22) == 0x354 ? 0 : 5;
        return (w >> at & 31) == 18 ? (w & ~(31u << at)) | r->alt << at : w;
    }
    if (d.known) for (int i = 0; i < 4; i++)
        if ((d.regs & 1 << i) && (w >> a64_field_shift[i] & 31) == 18) w = (w & ~(31u << a64_field_shift[i])) | r->alt << a64_field_shift[i];
    return w;
}
static bool names(uint32_t w, unsigned reg) {
    if ((w & 0xff9ffc1fu) == 0xd61f0000u) return (w >> 5 & 31) == reg;
    if ((w & 0xfffff000u) == 0xd5032000u || (w & 0xfffff000u) == 0xd5033000u) return false;
    if (bits(w, 31, 22) == 0x354) return (w & 31) == reg;
    const struct a64 d = a64_decode(w);
    return d.known && a64_uses(w, d, reg);
}
static void choose_alt(struct region *r) {
    uint32_t used = 0, uses = 0, leaves = 0;
    for (uint32_t i = 0; i < r->n; i++) {
        const uint32_t w = r->insn[i];
        if (names(w, 18)) uses++;
        if (w >> 26 == 0x25 || (w & 0xff9ffc1fu) == 0xd61f0000u) leaves++;
        for (unsigned x = 0; x < 31; x++) if (names(w, x)) used |= 1u << x;
    }
    if (uses < 2 || uses * 2 < leaves) return;
    for (unsigned x = 28; x > 0; x--) if (!(used >> x & 1) && (x < 14 || x > 18)) { r->alt = x; return; }
}
static uint64_t target(uint32_t w, uint64_t pc) {
    if ((w >> 26 & 31) == 5) return pc + sext(bits(w, 25, 0), 26) * 4;
    if (bits(w, 30, 25) == 0x1b) return pc + sext(bits(w, 18, 5), 14) * 4;
    return pc + sext(bits(w, 23, 5), 19) * 4;
}

// ---- emitting ---------------------------------------------------------------

struct out { uint32_t *w; uint32_t n, cap; };
static void emit(struct out *o, uint32_t w) {
    if (o->n == o->cap && !(o->w = realloc(o->w, (o->cap = o->cap * 2 + 1024) * 4))) abort();
    o->w[o->n++] = w;
}
#define STP(a, b, off) (0xa9000000u | ((off) / 8 & 127) << 15 | (b) << 10 | 31 << 5 | (a))   // [sp, #off]
#define LDP(a, b, off) (0xa9400000u | ((off) / 8 & 127) << 15 | (b) << 10 | 31 << 5 | (a))
#define LDR(t, n, off) (0xf9400000u | (off) / 8 << 10 | (n) << 5 | (t))
#define STR(t, n, off) (0xf9000000u | (off) / 8 << 10 | (n) << 5 | (t))
#define MOV(d, m) (0xaa0003e0u | (m) << 16 | (d))
#define MRS(t) (0xd53bd060u | (t))                                                       // tpidrro_el0
#define BR(n) (0xd61f0000u | (n) << 5)
static uint32_t branch(uint32_t op, int64_t words) { return op | ((uint32_t) words & 0x3ffffffu); }

static void emit_cpu(struct out *o) { emit(o, MRS(17)); emit(o, LDR(17, 17, NP_TSD_KEY * 8)); }
// On the way out: x14 to x17 are put away, and x18 and alt are where they belong.
enum { ALT_WORDS = 4 };
static void emit_save(struct out *o, unsigned alt) {
    emit(o, STP(16, 17, -16)); emit(o, STP(14, 15, -32));
    if (alt) { emit_cpu(o); emit(o, STR(alt, 17, NP_CPU_X(18))); emit(o, LDR(alt, 17, NP_CPU_JIT_ALT)); }
}
static void emit_alt(struct out *o, unsigned alt) {                    // the way in; x17 is free
    if (alt) { emit_cpu(o); emit(o, STR(alt, 17, NP_CPU_JIT_ALT)); emit(o, LDR(alt, 17, NP_CPU_X(18))); }
}
static void emit_imm(struct out *o, unsigned r, uint64_t v) {          // always 3 words
    emit(o, 0xd2800000u | (uint32_t) (v & 0xffff) << 5 | r);
    emit(o, 0xf2a00000u | (uint32_t) (v >> 16 & 0xffff) << 5 | r);
    emit(o, 0xf2c00000u | (uint32_t) (v >> 32 & 0xffff) << 5 | r);
}

// Shared by a batch, at its start. x16 is the guest address to go to, x14 to
// x17 are below sp. Continues in the copy, if there is one, in native code, if
// it can return from there, or in the runtime.
enum { LOOKUP = 0, LOOKUP_CALL = 32, COMMON_WORDS = 64 };
static uint32_t native_ret_word;           // in LOOKUP_CALL: everything is restored but x16
static void emit_common(struct out *o) {
    // jump: x30 is as the guest has it
    emit(o, MRS(17)); emit(o, LDR(17, 17, NP_TSD_KEY * 8)); emit(o, LDR(14, 17, NP_CPU_JIT_TABLE));
    emit(o, 0xd3400000u | 2 << 16 | (1 + JIT_TABLE_BITS) << 10 | 16 << 5 | 17);          // ubfx x17, x16, #2, #bits
    emit(o, 0x8b000000u | 17 << 16 | 4 << 10 | 14 << 5 | 14);                            // add x14, x14, x17, lsl #4
    emit(o, 0xa9400000u | 17 << 10 | 14 << 5 | 14);                                      // ldp x14, x17, [x14]
    emit(o, 0xcb000000u | 16 << 16 | 14 << 5 | 14);                                      // sub x14, x14, x16
    emit(o, 0xb5000000u | 2 << 5 | 14); emit(o, BR(17));                                 // cbnz x14, +2
    emit(o, MRS(17)); emit(o, LDR(17, 17, NP_TSD_KEY * 8));
    emit(o, 0xaa000000u | 30 << 16 | 16 << 5 | 14);                                      // orr x14, x16, x30
    emit(o, 0xd3400000u | 39 << 16 | 63 << 10 | 14 << 5 | 14);                           // lsr x14, x14, #39
    emit(o, 0xb5000000u | 13 << 5 | 14);
    emit(o, LDR(14, 17, NP_CPU_MAP));
    emit(o, 0xd3400000u | 14 << 16 | 63 << 10 | 16 << 5 | 15);                           // lsr x15, x16, #14
    emit(o, 0x38606800u | 15 << 16 | 14 << 5 | 15);                                      // ldrb w15, [x14, x15]
    emit(o, 0x51000400u | 15 << 5 | 15); emit(o, 0x35000000u | 8 << 5 | 15);             // its own text only
    emit(o, 0xd3400000u | 14 << 16 | 63 << 10 | 30 << 5 | 15);
    emit(o, 0x38606800u | 15 << 16 | 14 << 5 | 15);
    emit(o, 0x34000000u | 5 << 5 | 15);                                                  // cbz w15: it could not return
    emit(o, LDP(14, 15, -32)); emit(o, BR(16)); emit(o, 0xd503201fu); emit(o, 0xd503201fu);
    emit(o, LDR(14, 17, NP_CPU_JIT_LEAVE)); emit(o, BR(14));
    while (o->n < LOOKUP_CALL) emit(o, 0xd4200000u);
    // call: x15 is the guest's return address, x30 ours
    emit(o, MRS(17)); emit(o, LDR(17, 17, NP_TSD_KEY * 8)); emit(o, LDR(14, 17, NP_CPU_JIT_TABLE));
    emit(o, 0xd3400000u | 2 << 16 | (1 + JIT_TABLE_BITS) << 10 | 16 << 5 | 17);
    emit(o, 0x8b000000u | 17 << 16 | 4 << 10 | 14 << 5 | 14);
    emit(o, 0xa9400000u | 17 << 10 | 14 << 5 | 14);
    emit(o, 0xcb000000u | 16 << 16 | 14 << 5 | 14);
    emit(o, 0xb5000000u | 3 << 5 | 14);
    emit(o, MOV(30, 15)); emit(o, BR(17));                                               // words 8 and 9
    emit(o, MRS(17)); emit(o, LDR(17, 17, NP_TSD_KEY * 8));
    emit(o, 0xd3400000u | 39 << 16 | 63 << 10 | 16 << 5 | 14);
    emit(o, 0xb5000000u | 8 << 5 | 14);
    emit(o, LDR(14, 17, NP_CPU_MAP));
    emit(o, 0x8b400000u | 16 << 16 | 14 << 10 | 14 << 5 | 14);                           // add x14, x14, x16, lsr #14
    emit(o, 0x39400000u | 14 << 5 | 14);                                                 // ldrb w14, [x14]
    emit(o, 0x51000400u | 14 << 5 | 14); emit(o, 0x35000000u | 3 << 5 | 14);
    emit(o, LDP(14, 15, -32)); native_ret_word = o->n; emit(o, BR(16));
    emit(o, MOV(30, 15));                                                                // word 21
    emit(o, LDR(14, 17, NP_CPU_JIT_LEAVE)); emit(o, BR(14));
    while (o->n < COMMON_WORDS) emit(o, 0xd4200000u);
}
enum { CALL_LEAVES = LOOKUP_CALL + 21 };

struct fix { uint32_t word, to; };         // to: index of a guest instruction
struct vec { uint32_t *v, n, cap; };
static void push(struct vec *v, uint32_t x) {
    if (v->n == v->cap && !(v->v = realloc(v->v, (v->cap = v->cap * 2 + 64) * 4))) abort();
    v->v[v->n++] = x;
}

// A jump through data slot number slot, of the batch's data at data_word.
static void emit_exit(struct out *o, uint32_t slot, struct vec *slot_fixes, unsigned alt) {
    emit_save(o, alt);
    push(slot_fixes, o->n); push(slot_fixes, slot);
    emit(o, 0); emit(o, 0);                                                              // adrp, add x16
    emit(o, 0xa9400000u | 16 << 10 | 16 << 5 | 17);                                      // ldp x17, x16, [x16]
    emit(o, BR(17));
}
static uint32_t exit_words(const struct region *r) { return 6 + (r->alt ? ALT_WORDS : 0); }

static int by_value(const void *a, const void *b) { uint32_t x = *(const uint32_t *) a, y = *(const uint32_t *) b; return (x > y) - (x < y); }
static int index_of(const struct region *r, uint64_t pc) {
    if (pc < r->base || (pc - r->base) >> 34) return -1;
    uint32_t want = (uint32_t) ((pc - r->base) >> 2), lo = 0, hi = r->n;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (r->pc[mid] < want) lo = mid + 1; else hi = mid; }
    return lo < r->n && r->pc[lo] == want ? (int) lo : -1;
}

// Follow the code from pc. Holds mem->lock for reading and j->lock.
// Between a load-exclusive and its store? The interpreter and native code do
// not see each other's monitor, so nothing may switch there.
static bool in_exclusive(uint64_t pc) {
    for (unsigned i = 0; i < 16; i++, pc += 4) {
        if (i && !(pc & (NP_PAGE - 1))) return false;
        const uint32_t w = *(volatile uint32_t *) pc;
        if ((w & 0x3f800000u) == 0x08000000u && !(bits(w, 21, 21) && !bits(w, 31, 31))) return !bits(w, 22, 22);
        if (w >> 26 == 5 || (w & 0xfe000000u) == 0xd6000000u) return false;
    }
    return false;
}

static struct region *discover(struct njit *j, uint64_t seed) {
    enum { SPAN = 1 << 16 };               // instructions around the seed
    static __thread uint64_t seen[2 * SPAN / 64];
    memset(seen, 0, sizeof seen);
    const uint64_t low = seed > SPAN * 4 ? seed - SPAN * 4 : 0;
    struct vec todo = {0}, found = {0};
    uint64_t good_page = 0;
    #define ADD(p) do { uint64_t p_ = (p); if (p_ >= low && p_ < low + 2ull * SPAN * 4) push(&todo, (uint32_t) ((p_ - low) / 4)); } while (0)
    ADD(seed);
    while (todo.n && found.n < MAX_INSNS) {
        uint32_t i = todo.v[--todo.n];
        for (; i < 2 * SPAN && (found.n < MAX_INSNS || ((low + i * 4ull) % NP_PAGE && in_exclusive(low + i * 4ull))); i++) {
            if (seen[i / 64] >> (i % 64) & 1) break;
            const uint64_t pc = low + i * 4ull;
            if (pc != seed && find(j, pc)) break;      // there is a copy already
            if (pc >> 14 != good_page) {
                struct pt_entry *pt = nmem_pt(j->mem, PAGE(pc));
                if (!pt || !(pt->flags & P_READ) || !(pt->flags & P_EXEC) || native_page_kind(pc) || !nmem_ptr(j->mem, pc, MEM_READ)) break;
                good_page = pc >> 14;
            }
            seen[i / 64] |= 1ull << (i % 64);
            push(&found, i);
            const uint32_t w = *(volatile uint32_t *) pc;
            const enum how k = classify(w);
            if (k == COND) ADD(target(w, pc));
            else if (k == JUMP) { int64_t d = (int64_t) (target(w, pc) - pc); if (d > -NEAR && d < NEAR) ADD(target(w, pc)); break; }
            else if (k == IND) break;
            else if (k == STOP && (w == 0 || w >> 24 == 0xd4)) { if (w >> 24 != 0xd4 || w != 0xd4000001u) break; }
        }
    }
    #undef ADD
    free(todo.v);
    if (!found.n) { free(found.v); return NULL; }
    qsort(found.v, found.n, 4, by_value);
    struct region *r = calloc(1, sizeof *r);
    if (!r) abort();
    r->gone = ~0u; r->n = found.n; r->pc = found.v; r->base = low;
    r->insn = malloc(4 * r->n); r->at = malloc(2 * r->n); r->site = malloc(4 * r->n);
    if (!r->insn || !r->at || !r->site) abort();
    for (uint32_t i = 0; i < r->n; i++) { r->insn[i] = *(volatile uint32_t *) (low + r->pc[i] * 4ull); r->site[i] = ~0u; }
    r->seed = (uint32_t) index_of(r, seed);
    choose_alt(r);
    return r;
}

// Guest addresses that the slots of a batch lead to.
struct dests { uint64_t *v; uint32_t n, cap; };
static uint32_t new_slot(struct dests *d, uint64_t to) {
    if (d->n == d->cap && !(d->v = realloc(d->v, (d->cap = d->cap * 2 + 64) * 8))) abort();
    d->v[d->n] = to;
    return d->n++;
}

// Translate r at the end of o. False if it does not fit.
static bool translate(struct region *r, struct out *o, struct dests *dests, struct vec *slot_fixes) {
    const uint32_t start = o->n, slots = dests->n, nfixes = slot_fixes->n;
    uint8_t *leader = calloc(1, r->n);
    if (!leader) abort();
    struct vec fixes = {0}, exits = {0};   // word, index of target; word, slot
    bool ok = true;
    leader[0] = leader[r->seed] = 1;
    for (uint32_t i = 0; i < r->n; i++) {
        const uint64_t pc = r->base + r->pc[i] * 4ull;
        const enum how k = classify(renamed(r, r->insn[i]));
        if (k == COND || k == JUMP || k == CALL) { int t = index_of(r, target(r->insn[i], pc)); if (t >= 0) leader[t] = 1; }
        if ((k == CALL || k == IND_CALL || k == STOP || k == IND || k == JUMP) && i + 1 < r->n) leader[i + 1] = 1;
        if (i && r->pc[i] != r->pc[i - 1] + 1) leader[i] = 1;
    }
    for (uint32_t i = 0; i < r->n && ok; i++) {
        const uint32_t w = renamed(r, r->insn[i]);
        const uint64_t pc = r->base + r->pc[i] * 4ull;
        const unsigned rd = w & 31;
        const enum how k = classify(w);
        bool falls = true;
        if (o->n - start > 32000) { ok = false; break; }
        r->at[i] = (uint16_t) (o->n - start);
        switch (k) {
            case COPY: emit(o, w); break;
            case NOP: emit(o, 0xd503201fu); break;
            case STOP: emit_exit(o, new_slot(dests, pc), slot_fixes, r->alt); falls = false; break;
            case COND: {
                const uint64_t to = target(w, pc);
                const int t = index_of(r, to);
                if (t >= 0) { push(&fixes, o->n); push(&fixes, t); }
                else { push(&exits, o->n); push(&exits, new_slot(dests, to)); }
                emit(o, w);
                break;
            }
            case JUMP: case CALL: {
                const uint64_t to = target(w, pc);
                const int t = index_of(r, to);
                if (k == CALL) emit_imm(o, 30, pc + 4);
                if (t >= 0) { push(&fixes, o->n); push(&fixes, t); emit(o, 0x14000000u); }
                else { r->site[i] = new_slot(dests, to); emit_exit(o, r->site[i], slot_fixes, r->alt); }
                falls = false;
                break;
            }
            case IND:
                emit_save(o, r->alt); emit(o, MOV(16, w >> 5 & 31));
                emit(o, branch(0x14000000u, (int64_t) LOOKUP - o->n));
                falls = false;
                break;
            case IND_CALL:
                emit_save(o, r->alt); emit(o, MOV(16, w >> 5 & 31)); emit_imm(o, 15, pc + 4);
                emit(o, branch(0x94000000u, (int64_t) LOOKUP_CALL - o->n));
                emit_alt(o, r->alt);               // a C function returned, and x16 and x17 are free
                emit_imm(o, 30, pc + 4);
                // It may have changed this very code, or waited while another thread did.
                if (r->gone == ~0u) r->gone = new_slot(dests, 0);
                push(slot_fixes, o->n); push(slot_fixes, r->gone);
                emit(o, 0); emit(o, 0);
                emit(o, LDR(17, 16, 0));
                push(&exits, o->n); push(&exits, new_slot(dests, pc + 4));
                emit(o, 0xb5000000u | 17);
                break;
            case ADR: {
                const int64_t imm = sext((uint64_t) bits(w, 23, 5) << 2 | bits(w, 30, 29), 21);
                if (rd == 31) { emit(o, 0xd503201fu); break; }
                emit_imm(o, rd, bits(w, 31, 31) ? (pc & ~0xfffull) + imm * 4096 : pc + imm);
                break;
            }
            case LIT: {
                const uint64_t at = pc + sext(bits(w, 23, 5), 19) * 4;
                const uint32_t op = bits(w, 31, 30);
                if (rd == 31) { emit(o, 0xd503201fu); break; }
                emit_imm(o, rd, at);
                emit(o, (op == 0 ? 0xb9400000u : op == 1 ? 0xf9400000u : 0xb9800000u) | rd << 5 | rd);
                break;
            }
            case LIT_V: {
                const uint32_t op = bits(w, 31, 30);
                emit(o, STP(16, 17, -16));
                emit_imm(o, 16, pc + sext(bits(w, 23, 5), 19) * 4);
                emit(o, (op == 0 ? 0xbd400000u : op == 1 ? 0xfd400000u : 0x3dc00000u) | 16 << 5 | rd);
                emit(o, LDP(16, 17, -16));
                break;
            }
            case TLS: emit(o, MRS(rd)); emit(o, LDR(rd, rd, NP_TSD_KEY * 8)); emit(o, LDR(rd, rd, NP_CPU_TLS)); break;
            case CONST: if (rd == 31) emit(o, 0xd503201fu); else emit_imm(o, rd, 0x8444c004); break;
            case X18: {
                struct a64 d = a64_decode(w);
                unsigned t = 0, a;
                while (a64_uses(w, d, t)) t++;
                for (a = t + 1; a64_uses(w, d, a); a++) {}
                uint32_t v = w;
                for (int f = 0; f < 4; f++) if ((d.regs & 1 << f) && (v >> a64_field_shift[f] & 31) == 18) v = (v & ~(31u << a64_field_shift[f])) | t << a64_field_shift[f];
                emit(o, STP(t, a, -16)); emit(o, MRS(a)); emit(o, LDR(a, a, NP_TSD_KEY * 8)); emit(o, LDR(t, a, NP_CPU_X(18)));
                emit(o, v); emit(o, STR(t, a, NP_CPU_X(18))); emit(o, LDP(t, a, -16));
                break;
            }
        }
        if (falls && (i + 1 == r->n || r->pc[i + 1] != r->pc[i] + 1)) {
            // belongs to this instruction, but is past its own words
            emit_exit(o, new_slot(dests, pc + 4), slot_fixes, r->alt);
        }
    }
    for (uint32_t i = 0; i < exits.n; i += 2) {
        push(&fixes, exits.v[i]); push(&fixes, 0x80000000u | (o->n - start));
        emit_exit(o, exits.v[i + 1], slot_fixes, r->alt);
    }
    r->entry = malloc(4 * r->n);
    for (uint32_t i = 0; ok && i < r->n; i++) {
        if (!leader[i] || classify(renamed(r, r->insn[i])) == STOP) continue;   // its exit would lead back here
        if (in_exclusive(r->base + r->pc[i] * 4ull)) continue;
        r->entry[2 * r->nentry] = (uint16_t) i; r->entry[2 * r->nentry++ + 1] = (uint16_t) (o->n - start);
        emit_alt(o, r->alt);
        emit(o, LDP(14, 15, -32)); emit(o, LDP(16, 17, -16));
        emit(o, branch(0x14000000u, (int64_t) start + r->at[i] - o->n));
    }
    if (o->n - start > 65000) ok = false;
    for (uint32_t i = 0; ok && i < fixes.n; i += 2) {
        uint32_t *p = &o->w[fixes.v[i]], to = fixes.v[i + 1];
        int64_t d = (int64_t) start + (to >> 31 ? to & 0x7fffffffu : r->at[to]) - fixes.v[i];
        if (*p >> 26 == 5) *p = branch(0x14000000u, d);
        else if (bits(*p, 30, 25) == 0x1b) {
            if (d < -8192 || d > 8191) ok = false;
            *p = (*p & ~(0x3fffu << 5)) | ((uint32_t) d & 0x3fff) << 5;
        } else *p = (*p & ~(0x7ffffu << 5)) | ((uint32_t) d & 0x7ffff) << 5;
    }
    r->words = o->n - start;
    free(leader); free(fixes.v); free(exits.v);
    if (!ok) { o->n = start; dests->n = slots; slot_fixes->n = nfixes; free(r->entry); r->entry = NULL; r->nentry = 0; }
    return ok;
}
static void region_free(struct region *r) { free(r->pc); free(r->insn); free(r->at); free(r->site); free(r->entry); free(r); }

// ---- batches -------------------------------------------------------------------

static void link_slot(struct njit *j, struct dest *d, uint64_t guest, struct region *from, uint64_t lookup) {
    struct link *l = malloc(sizeof *l);
    if (!l) abort();
    struct link **b = &j->links[bucket(guest)];
    *l = (struct link) {*b, d, guest, from, lookup};
    *b = l;
    struct entry *e = find(j, guest);
    // Readers load both at once.
    atomic_store(&d->host, lookup); atomic_store(&d->guest, guest);
    if (e) atomic_store(&d->host, e->host);
}

static void kill_region(struct njit *j, struct region *r) {
    if (r->dead) return;
    r->dead = true;
    if (r->gone != ~0u) atomic_store(&r->slots[r->gone].host, 1);
    j->killed++;
    for (uint32_t i = 0; i < r->nentry; i++) {
        const uint64_t pc = r->base + r->pc[r->entry[2 * i]] * 4ull;
        table_drop(j, pc);
        for (struct entry **p = &j->entries[bucket(pc)]; *p; p = &(*p)->next)
            if ((*p)->guest == pc && (*p)->r == r) { struct entry *e = *p; *p = e->next; free(e); break; }
        for (struct link *l = j->links[bucket(pc)]; l; l = l->next) if (l->guest == pc) atomic_store(&l->d->host, l->lookup);
        uint8_t *kills = &j->kills[pc >> 2 & 65535];
        if (*kills < 248) *kills += 8 - (*kills & 7);
    }
    for (uint32_t i = 0; i < r->n; i++) {
        const uint64_t page = (r->base + r->pc[i] * 4ull) >> 12;
        if (i && page == (r->base + r->pc[i - 1] * 4ull) >> 12) continue;
        for (struct cover **p = &j->covers[page_bucket(page)]; *p; p = &(*p)->next)
            if ((*p)->page == page && (*p)->r == r) { struct cover *c = *p; *p = c->next; free(c); j->covered[page_bucket(page)]--; break; }
    }
}

// The process may end meanwhile, and then waits for this thread.
static bool read_lock(struct njit *j) {
    while (!read_wrtrylock(&j->mem->lock)) {
        if (__atomic_load_n(&j->stop, __ATOMIC_RELAXED)) return false;
        usleep(200);
    }
    return true;
}

static void publish(struct njit *j, struct region *all, struct out *o, struct dests *dests, struct vec *slot_fixes) {
    const size_t code = ((size_t) o->n * 4 + NP_PAGE - 1) & ~(size_t) (NP_PAGE - 1);
    const size_t data = (dests->n * sizeof(struct dest) + NP_PAGE) & ~(size_t) (NP_PAGE - 1);
    while (o->n * 4ull < code) emit(o, 0xd4200000u);
    char *at = mmap(NULL, code + data, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (at == MAP_FAILED || (uint64_t) at + code + data >= 1ull << NATIVE_VA_BITS) goto bad;
    for (uint32_t i = 0; i < slot_fixes->n; i += 2) {
        uint32_t *w = &o->w[slot_fixes->v[i]];
        const uint64_t to = code + slot_fixes->v[i + 1] * sizeof(struct dest);
        const int64_t pages = (int64_t) (to >> 12) - (int64_t) (slot_fixes->v[i] * 4ull >> 12);
        w[0] = 0x90000000u | (uint32_t) (pages & 3) << 29 | (uint32_t) (pages >> 2 & 0x7ffff) << 5 | 16;
        w[1] = 0x91000000u | (uint32_t) (to & 0xfff) << 10 | 16 << 5 | 16;
    }
    if (!late_sign_code(o->w, code, at)) goto bad;

    struct batch *b = calloc(1, sizeof *b);
    unsigned n = 0;
    for (struct region *r = all; r; r = r->next) n++;
    if (!b || !(b->region = malloc(n * sizeof *b->region))) abort();
    b->start = (uint64_t) at; b->end = b->start + code; b->slots = (struct dest *) (at + code); b->nregion = n;
    n = 0;
    for (struct region *r = all; r; r = r->next) b->region[n++] = r;
    for (uint32_t i = 0; i < dests->n; i++) { b->slots[i].host = dests->v[i] ? b->start + LOOKUP * 4 : 0; b->slots[i].guest = dests->v[i]; }

    if (!read_lock(j)) { free(b->region); free(b); goto bad; }
    pthread_mutex_lock(&j->lock);
    const unsigned at_batch = j->nbatch;
    if (at_batch == sizeof j->batch / sizeof *j->batch) { j->off = true; pthread_mutex_unlock(&j->lock); read_wrunlock(&j->mem->lock); goto bad; }
    atomic_store(&j->batch[at_batch], b);
    atomic_store(&j->nbatch, at_batch + 1);
    memset(&native_map[b->start >> NATIVE_PAGE_BITS], NATIVE_JIT, code >> NATIVE_PAGE_BITS);
    uint32_t slot = 0;
    for (struct region *r = all; r; r = r->next) {
        r->host = (const uint32_t *) (uintptr_t) (b->start + (uintptr_t) r->host);
        r->slots = b->slots;
        // Changed meanwhile? Changes from here on arrive through jit_changed.
        bool same = true;
        uint64_t good_page = 0;
        for (uint32_t i = 0; i < r->n && same; i++) {
            const uint64_t pc = r->base + r->pc[i] * 4ull;
            if (pc >> 14 != good_page) { same = nmem_ptr(j->mem, pc, MEM_READ) != NULL; good_page = pc >> 14; }
            if (same) same = *(volatile uint32_t *) pc == r->insn[i];
        }
        const uint32_t first = slot;
        slot += r->nslot;
        if (!same) { r->dead = true; continue; }
        j->regions++; j->insns += r->n;
        for (uint32_t i = 0; i < r->n; i++) {
            const uint64_t page = (r->base + r->pc[i] * 4ull) >> 12;
            if (i && page == (r->base + r->pc[i - 1] * 4ull) >> 12) continue;
            struct cover *c = malloc(sizeof *c), **p = &j->covers[page_bucket(page)];
            if (!c) abort();
            *c = (struct cover) {*p, page, r}; *p = c;
            j->covered[page_bucket(page)]++;
        }
        for (uint32_t i = 0; i < r->nentry; i++) {
            const uint64_t pc = r->base + r->pc[r->entry[2 * i]] * 4ull, host = (uint64_t) (r->host + r->entry[2 * i + 1]);
            if (find(j, pc)) continue;
            struct entry *e = malloc(sizeof *e), **p = &j->entries[bucket(pc)];
            if (!e) abort();
            *e = (struct entry) {*p, pc, host, r}; *p = e;
            table_put(j, pc, host);
            for (struct link *l = j->links[bucket(pc)]; l; l = l->next) if (l->guest == pc) atomic_store(&l->d->host, host);
        }
        for (uint32_t i = first; i < slot; i++) if (dests->v[i]) link_slot(j, &b->slots[i], dests->v[i], r, b->start + LOOKUP * 4);
    }
    j->bytes += code;
    pthread_mutex_unlock(&j->lock);
    read_wrunlock(&j->mem->lock);
    return;
bad:
    if (at != MAP_FAILED) munmap(at, code + data);
    for (struct region *r = all, *next; r; r = next) { next = r->next; region_free(r); }
}

static void *work(void *arg) {
    struct njit *j = arg;
    pthread_setname_np("translator");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    pthread_mutex_lock(&j->lock);
    while (!j->stop) {
        if (!j->nqueue) { pthread_cond_wait(&j->wake, &j->lock); continue; }
        pthread_mutex_unlock(&j->lock);
        usleep(2000);                      // more is on its way
        if (!read_lock(j)) return NULL;
        pthread_mutex_lock(&j->lock);
        struct out o = {0};
        struct dests dests = {0};
        struct vec slot_fixes = {0};
        struct region *all = NULL, **last = &all;
        emit_common(&o);
        while (j->nqueue && o.n * 4 < MAX_BATCH) {
            const uint64_t pc = j->queue[--j->nqueue];
            if (find(j, pc)) continue;
            if (nmem_ptr(j->mem, pc, MEM_READ) && in_exclusive(pc)) { j->refused[pc >> 2 & 65535] = (uint32_t) (pc >> 2); continue; }
            if (nmem_ptr(j->mem, pc, MEM_READ) && classify(*(volatile uint32_t *) pc) == STOP && !names(*(volatile uint32_t *) pc, 18)) {
                j->refused[pc >> 2 & 65535] = (uint32_t) (pc >> 2); continue;           // do not ask again
            }
            bool have = false;
            for (struct region *r = all; r && !have; r = r->next) {
                int i = index_of(r, pc);
                for (uint32_t k = 0; i >= 0 && k < r->nentry && !have; k++) have = r->entry[2 * k] == i;
            }
            if (have) continue;
            struct region *r = discover(j, pc);
            if (!r) continue;
            if (classify(renamed(r, r->insn[r->seed])) == STOP) { j->refused[pc >> 2 & 65535] = (uint32_t) (pc >> 2); region_free(r); continue; }
            const uint32_t start = o.n, slots = dests.n;
            if (!translate(r, &o, &dests, &slot_fixes)) { region_free(r); continue; }
            r->host = (const uint32_t *) (uintptr_t) (start * 4ull);
            r->slot = slots; r->nslot = dests.n - slots;
            *last = r; last = &r->next;
        }
        pthread_mutex_unlock(&j->lock);
        read_wrunlock(&j->mem->lock);
        if (all) publish(j, all, &o, &dests, &slot_fixes);
        free(o.w); free(dests.v); free(slot_fixes.v);
        pthread_mutex_lock(&j->lock);
    }
    pthread_mutex_unlock(&j->lock);
    return NULL;
}

// ---- changes ---------------------------------------------------------------------

// Threads must not go on in what no longer exists.
static void interrupt_others(void) {
    lock(&pids_lock);
    struct task *t;
    list_for_each_entry(&current->group->threads, t, group_links) if (t != current) native_poke(t);
    unlock(&pids_lock);
}

void jit_changed(struct mem *mem, uint64_t addr, uint64_t size) {
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    if (!j || !size) return;
    if (size <= 64) for (uint64_t pc = addr; pc < addr + size; pc += 4)
        if (j->refused[pc >> 2 & 65535] == (uint32_t) (pc >> 2)) j->refused[pc >> 2 & 65535] = 0;
    bool killed = false;
    for (uint64_t page = addr >> 12; page <= (addr + size - 1) >> 12; page++) {
        if (!atomic_load(&j->covered[page_bucket(page)])) continue;
        pthread_mutex_lock(&j->lock);
        for (struct cover *c = j->covers[page_bucket(page)], *next; c; c = next) {
            next = c->next;
            if (c->page != page) continue;
            struct region *r = c->r;
            uint64_t from = page << 12 > addr ? page << 12 : addr, to = (page + 1) << 12 < addr + size ? (page + 1) << 12 : addr + size;
            uint32_t lo = 0, hi = r->n;
            const uint32_t want = from > r->base ? (uint32_t) ((from - r->base) >> 2) : 0;
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (r->pc[mid] < want) lo = mid + 1; else hi = mid; }
            for (uint32_t i = lo; i < r->n; i++) {
                const uint64_t pc = r->base + r->pc[i] * 4ull;
                if (pc >= to) break;
                const uint32_t now = *(volatile uint32_t *) pc, was = r->insn[i];
                if (now == was) continue;
                if (r->site[i] != ~0u && now >> 26 == was >> 26 && index_of(r, target(now, pc)) < 0) {
                    struct dest *d = r->slots + r->site[i];
                    const uint64_t old = target(was, pc);
                    struct link *l = NULL;
                    for (struct link **p = &j->links[bucket(old)]; *p; p = &(*p)->next)
                        if ((*p)->d == d) { l = *p; *p = l->next; break; }
                    if (l) {
                        const uint64_t lookup = l->lookup;
                        free(l);
                        r->insn[i] = now;
                        link_slot(j, d, target(now, pc), r, lookup);
                        j->redirected++;
                        continue;
                    }
                }
                kill_region(j, r);         // frees its covers, one per page
                killed = true;
                break;
            }
            // next may have been this region's cover of another page only if
            // that page has the same hash; start over to be safe.
            if (r->dead) { next = j->covers[page_bucket(page)]; }
        }
        pthread_mutex_unlock(&j->lock);
    }
    if (killed) interrupt_others();
}

void jit_unmapped(struct mem *mem, uint64_t addr, uint64_t size) {
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    if (!j || !j->regions) return;
    pthread_mutex_lock(&j->lock);
    if (size >> 12 > BUCKETS) {
        for (unsigned b = 0; b < BUCKETS; b++)
            for (struct cover *c = j->covers[b]; c; )
                if (c->page >= addr >> 12 && c->page < (addr + size) >> 12) { kill_region(j, c->r); c = j->covers[b]; }
                else c = c->next;
    } else for (uint64_t page = addr >> 12; page < (addr + size) >> 12; page++) {
        if (!j->covered[page_bucket(page)]) continue;
        for (struct cover *c = j->covers[page_bucket(page)]; c; )
            if (c->page == page) { kill_region(j, c->r); c = j->covers[page_bucket(page)]; }
            else c = c->next;
    }
    pthread_mutex_unlock(&j->lock);
}

void jit_destroy(struct mem *mem) {
    struct njit *j = atomic_exchange(&mem->njit, NULL);
    if (!j) return;
    pthread_mutex_lock(&j->lock);
    j->stop = true;
    pthread_cond_signal(&j->wake);
    const bool working = j->working;
    pthread_mutex_unlock(&j->lock);
    if (working) pthread_join(j->worker, NULL);
    if (j->regions) printk("JIT: %u regions of %llu instructions in %u batches, %llu KB; %u redirected, %u dropped\n", j->regions,
        (unsigned long long) j->insns, j->nbatch, (unsigned long long) j->bytes >> 10, j->redirected, j->killed);
    for (unsigned i = 0; i < j->nbatch; i++) {
        struct batch *b = j->batch[i];
        memset(&native_map[b->start >> NATIVE_PAGE_BITS], 0, (b->end - b->start) >> NATIVE_PAGE_BITS);
        size_t data = 0;
        for (unsigned k = 0; k < b->nregion; k++) { data += b->region[k]->nslot; region_free(b->region[k]); }
        munmap((void *) b->start, b->end - b->start + ((data * sizeof(struct dest) + NP_PAGE) & ~(size_t) (NP_PAGE - 1)));
        free(b->region); free(b);
    }
    for (unsigned b = 0; b < BUCKETS; b++) {
        for (struct entry *e = j->entries[b], *n; e; e = n) { n = e->next; free(e); }
        for (struct link *e = j->links[b], *n; e; e = n) { n = e->next; free(e); }
        for (struct cover *e = j->covers[b], *n; e; e = n) { n = e->next; free(e); }
    }
    munmap(j->table, sizeof *j->table << JIT_TABLE_BITS);
    pthread_mutex_destroy(&j->lock); pthread_cond_destroy(&j->wake);
    free(j);
}

// ---- stopping in the middle ----------------------------------------------------------

// Registers that emit_save put away, when the thread stopped at word n after it began.
static void unsave(struct cpu_state *cpu, uint32_t n) {
    const uint64_t *save = (void *) cpu->sp;
    if (n >= 1) { cpu->regs[16] = save[-2]; cpu->regs[17] = save[-1]; }
    if (n >= 2) { cpu->regs[14] = save[-4]; cpu->regs[15] = save[-3]; }
}

static void unalt(struct cpu_state *cpu, const struct region *r) {
    if (!r->alt) return;
    cpu->regs[18] = cpu->regs[r->alt];
    cpu->regs[r->alt] = cpu->jit_alt;
}
// Stopped at word n of emit_save and what follows it.
static void unexit(struct cpu_state *cpu, const struct region *r, uint32_t n) {
    if (n < 2 + ALT_WORDS) unalt(cpu, r);  // storing x18 again does no harm
    unsave(cpu, n);
}

// Takes no locks: this runs in a signal handler.
bool jit_recover(struct mem *mem, struct cpu_state *cpu) {
    struct njit *j = atomic_load_explicit(&mem->njit, memory_order_acquire);
    if (!j) return false;
    const struct batch *b = NULL;
    for (unsigned i = j->nbatch; i-- > 0; ) {
        b = j->batch[i];
        if (cpu->pc >= b->start && cpu->pc < b->end) break;
        b = NULL;
    }
    if (!b) return false;
    const uint32_t word = (uint32_t) ((cpu->pc - b->start) / 4);
    if (word < COMMON_WORDS) {
        const bool call = word >= LOOKUP_CALL;
        const uint64_t to = cpu->regs[16];
        if (call && (word <= LOOKUP_CALL + 8 || (word > LOOKUP_CALL + 9 && word != native_ret_word && word <= CALL_LEAVES))) cpu->regs[30] = cpu->regs[15];
        unsave(cpu, 2);
        cpu->pc = to;
        return true;
    }
    uint32_t lo = 0, hi = b->nregion;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if ((uint64_t) b->region[mid]->host <= cpu->pc) lo = mid + 1; else hi = mid; }
    if (!lo) return false;
    const struct region *r = b->region[lo - 1];
    const uint32_t w = (uint32_t) ((const uint32_t *) cpu->pc - r->host);
    #define GUEST(i) (r->base + r->pc[i] * 4ull)
    // an entry stub?
    if (r->nentry && w >= r->entry[1]) {
        const uint32_t extra = r->alt ? ALT_WORDS : 0, k = (w - r->entry[1]) / (3 + extra), step = (w - r->entry[1]) % (3 + extra);
        if (k >= r->nentry) return false;
        const uint64_t *save = (void *) cpu->sp;
        if (step >= extra) unalt(cpu, r);
        if (step < extra + 1) { cpu->regs[14] = save[-4]; cpu->regs[15] = save[-3]; }
        if (step < extra + 2) { cpu->regs[16] = save[-2]; cpu->regs[17] = save[-1]; }
        cpu->pc = GUEST(r->entry[2 * k]);
        return true;
    }
    lo = 0; hi = r->n;
    while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (r->at[mid] <= w) lo = mid + 1; else hi = mid; }
    if (!lo) return false;
    const uint32_t i = lo - 1, insn = renamed(r, r->insn[i]), extra = r->alt ? ALT_WORDS : 0, EXIT_WORDS = exit_words(r);
    uint32_t n = w - r->at[i], own;
    const enum how k = classify(insn);
    switch (k) {
        case COPY: case NOP: case COND: own = 1; break;
        case ADR: case CONST: own = (insn & 31) == 31 ? 1 : 3; break;
        case LIT: own = (insn & 31) == 31 ? 1 : 4; break;
        case TLS: own = 3; break;
        case LIT_V: own = 6; break;
        case X18: own = 7; break;
        case IND: own = 4 + extra; break;
        case IND_CALL: own = 14 + 2 * extra; break;
        case STOP: own = EXIT_WORDS; break;
        case JUMP: case CALL: own = (k == CALL ? 3 : 0) + (r->site[i] == ~0u ? 1 : EXIT_WORDS); break;
        default: return false;
    }
    cpu->pc = GUEST(i);
    if (n >= own) {
        // An exit that follows the code: to where execution falls through, or
        // the taken side of a conditional branch. Its slot tells which.
        const uint32_t falls = i + 1 == r->n || r->pc[i + 1] != r->pc[i] + 1;
        uint32_t e = n - own;
        if (falls && k != IND && k != JUMP && k != CALL && k != STOP) {
            if (e < EXIT_WORDS) { unexit(cpu, r, e); cpu->pc += 4; return true; }
            e -= EXIT_WORDS;
        }
        const uint32_t *p = r->host + w - e % EXIT_WORDS + extra;       // stp, stp, adrp, add
        const uint64_t page = ((uint64_t) (p + 2) & ~0xfffull) + (sext((uint64_t) bits(p[2], 23, 5) << 2 | bits(p[2], 30, 29), 21) << 12);
        const struct dest *d = (void *) (page + bits(p[3], 21, 10));
        unexit(cpu, r, e % EXIT_WORDS);
        cpu->pc = d->guest;
        return true;
    }
    switch (k) {
        case STOP: case IND: unexit(cpu, r, n); break;
        case JUMP: unexit(cpu, r, r->site[i] == ~0u ? 0 : n); break;
        case CALL: unexit(cpu, r, r->site[i] != ~0u && n > 3 ? n - 3 : 0); break;        // x30 is about to be set anyway
        case IND_CALL:
            if (n < 7 + extra) unexit(cpu, r, n);
            else {                                                                       // it returned
                if (n >= 7 + 2 * extra) unalt(cpu, r);
                cpu->pc += 4; cpu->regs[30] = cpu->pc;
            }
            break;
        case LIT_V: unalt(cpu, r); if (n) unsave(cpu, 1); break;
        case X18: {
            struct a64 d = a64_decode(insn);
            unsigned t = 0, a;
            while (a64_uses(insn, d, t)) t++;
            for (a = t + 1; a64_uses(insn, d, a); a++) {}
            if (n == 5) cpu->regs[18] = cpu->regs[t];
            if (n >= 5) cpu->pc += 4;
            if (n) { const uint64_t *save = (void *) cpu->sp; cpu->regs[t] = save[-2]; cpu->regs[a] = save[-1]; }
            break;
        }
        default: unalt(cpu, r); break;     // starting over does no harm
    }
    return true;
}
