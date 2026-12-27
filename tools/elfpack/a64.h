// Minimal A64 decoder: which bit fields of an instruction name general
// purpose registers. Only what the packer needs in order to rename x18.
#ifndef A64_H
#define A64_H
#include <stdbool.h>
#include <stdint.h>

static inline uint32_t bits(uint32_t w, int hi, int lo) { return (w >> lo) & ((1u << (hi - lo + 1)) - 1); }
static inline int64_t sext(uint64_t v, int n) { return (int64_t) (v << (64 - n)) >> (64 - n); }

enum { F_D = 1, F_N = 2, F_A = 4, F_M = 8 };          // register fields at bits 0, 5, 10, 16
static const int a64_field_shift[4] = {0, 5, 10, 16};

struct a64 {
    uint8_t regs;    // F_*: fields that are GPR numbers
    uint8_t writes;  // F_*: fields written (conservative: may also be read)
    bool pairs;      // CASP-style: fields D and M name even/odd register pairs
    bool branch;     // changes control flow
    bool pcrel;      // value depends on the PC (adr/adrp/ldr literal/branches)
    bool known;
};

static inline struct a64 a64_decode(uint32_t w) {
    struct a64 r = {.known = true};
    uint32_t op0 = bits(w, 28, 25);
#define R(f, wr) do { r.regs = (f); r.writes = (wr); return r; } while (0)
    if ((op0 & 0xe) == 0x8) {                          // data processing, immediate
        switch (bits(w, 25, 23)) {
            case 0: case 1: r.pcrel = true; R(F_D, F_D);
            case 5: R(F_D, F_D);                       // movn/movz/movk
            case 7: R(F_D | F_N | F_M, F_D);           // extr
            default: R(F_D | F_N, F_D);
        }
    }
    if ((op0 & 0xe) == 0xa) {                          // branches, exceptions, system
        if (bits(w, 30, 26) == 5) { r.branch = r.pcrel = true; return r; }                 // b/bl
        if (bits(w, 30, 25) == 0x1a || bits(w, 30, 25) == 0x1b) { r.branch = r.pcrel = true; R(F_D, 0); } // cbz/tbz
        if (bits(w, 31, 25) == 0x2a) { r.branch = r.pcrel = true; return r; }              // b.cond
        if (bits(w, 31, 25) == 0x6b) { r.branch = true; R(F_N | (bits(w, 24, 24) ? F_D : 0), 0); } // br/blr/ret
        if (bits(w, 31, 24) == 0xd4) { r.branch = true; return r; }                        // svc/brk
        if (bits(w, 31, 22) == 0x354) R(F_D, bits(w, 21, 21) ? F_D : 0);                   // sys/msr/mrs
        r.known = false; return r;
    }
    if ((op0 & 0x5) == 0x4) {                          // loads and stores
        bool V = bits(w, 26, 26);
        uint32_t g = bits(w, 29, 27), size = bits(w, 31, 30), opc = bits(w, 23, 22);
        if (bits(w, 29, 24) == 0x08) {                 // exclusive, ordered, CAS
            bool o2 = bits(w, 23, 23), L = bits(w, 22, 22), o1 = bits(w, 21, 21);
            if (o1 && !o2 && size < 2) { r.pairs = true; R(F_D | F_N | F_M, F_D | F_M); }  // casp
            if (o1 && o2) R(F_D | F_N | F_M, F_M);                                         // cas
            uint8_t f = F_D | F_N | (o1 ? F_A : 0) | (!o2 && !L ? F_M : 0);
            R(f, L ? (F_D | (o1 ? F_A : 0)) : (!o2 ? F_M : 0));
        }
        if (V && (bits(w, 29, 24) == 0x0c || bits(w, 29, 24) == 0x0d))                     // ld1/st1...
            R(F_N | (bits(w, 23, 23) ? F_M : 0), bits(w, 23, 23) ? F_N : 0);
        if (g == 3 && !bits(w, 24, 24)) {              // literal
            r.pcrel = true;
            if (V || size == 3) return r;
            R(F_D, F_D);
        }
        if (g == 3) R(F_D | F_N, F_D | F_N);           // ldapur/stlur, MTE
        if (g == 5) {                                  // pairs
            bool L = bits(w, 22, 22), wb = bits(w, 23, 23);
            R(F_N | (V ? 0 : F_D | F_A), (wb ? F_N : 0) | (!V && L ? F_D | F_A : 0));
        }
        if (g == 7) {
            bool prfm = !V && size == 3 && opc == 2;
            uint8_t t = V || prfm ? 0 : F_D, tw = opc ? t : 0;
            if (bits(w, 24, 24)) R(F_N | t, tw);
            if (!bits(w, 21, 21)) {
                bool wb = bits(w, 10, 10);
                if (wb) { t = V ? 0 : F_D; tw = opc ? t : 0; }
                R(F_N | t, tw | (wb ? F_N : 0));
            }
            if (bits(w, 11, 10) == 0) R(F_D | F_N | F_M, F_D);                             // LSE atomics
            if (bits(w, 11, 10) == 2) R(F_N | F_M | t, tw);
            R(F_D | F_N, F_D | F_N);                                                       // ldraa
        }
        r.known = false; return r;
    }
    if ((op0 & 0x7) == 0x5) {                          // data processing, register
        if (!bits(w, 28, 28)) R(F_D | F_N | F_M, F_D);                                     // logical, add/sub
        if (bits(w, 24, 24)) R(F_D | F_N | F_M | F_A, F_D);                                // madd...
        switch (bits(w, 23, 21)) {
            case 0: if (bits(w, 14, 10)) R(F_N, 0); R(F_D | F_N | F_M, F_D);               // rmif/setf, adc
            case 2: R(F_N | (bits(w, 11, 11) ? 0 : F_M), 0);                               // ccmp
            case 4: R(F_D | F_N | F_M, F_D);                                               // csel
            case 6: if (bits(w, 30, 30)) R(F_D | F_N, F_D); R(F_D | F_N | F_M, F_D);       // 1/2 source
        }
        r.known = false; return r;
    }
    if ((op0 & 0x7) == 0x7) {                          // FP and SIMD
        if ((w & 0x7f200000) == 0x1e000000) goto conv;                                     // fixed point
        if ((w & 0x7f20fc00) == 0x1e200000) {
        conv:;
            uint32_t o = bits(w, 18, 16);
            if (o == 2 || o == 3 || o == 7) R(F_N, 0);
            R(F_D, F_D);
        }
        if ((w & 0x9fe08400) == 0x0e000400) {
            uint32_t i4 = bits(w, 14, 11);
            if (!bits(w, 29, 29) && (i4 == 1 || i4 == 3)) R(F_N, 0);                       // dup, ins
            if (!bits(w, 29, 29) && (i4 == 5 || i4 == 7)) R(F_D, F_D);                     // smov, umov
        }
        return r;
    }
#undef R
    r.known = false;                                   // reserved, SVE, SME
    return r;
}

static inline bool a64_uses(uint32_t w, struct a64 d, unsigned reg) {
    for (int i = 0; i < 4; i++) {
        if (!(d.regs & 1 << i)) continue;
        unsigned n = (w >> a64_field_shift[i]) & 31;
        if (n == reg || (d.pairs && (i == 0 || i == 3) && n + 1 == reg)) return true;
    }
    return false;
}
#endif
