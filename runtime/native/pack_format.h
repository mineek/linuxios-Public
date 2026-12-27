// On-disk format of native.idx and the register contract between the stubs
// that elfpack generates and the runtime (runtime/native).
#ifndef PACK_FORMAT_H
#define PACK_FORMAT_H

#define NP_MAGIC 0x344b4341504c494eULL     // "NILPACK4"
#define NP_PAGE 0x4000u

// The thread's struct cpu_state pointer lives in this pthread TSD slot.
#define NP_TSD_KEY 380   // iOS has keys up to 511, macOS up to 767; the lowest go to frameworks
// Offsets inside struct cpu_state (checked by static asserts in native.c).
#define NP_CPU_X(n) (16 + 8 * (n))
#define NP_CPU_TLS 808
#define NP_CPU_PC 272
#define NP_CPU_SP 264
#define NP_CPU_NZCV 284
#define NP_CPU_V 288
#define NP_CPU_FPCR 800
#define NP_CPU_FPSR 804
#define NP_CPU_ENTRY 896                   // void *native_entry[NP_ENTRY_COUNT]
#define NP_CPU_HOST_SP 920
#define NP_CPU_POKED 856
#define NP_CPU_BRANCH 936                  // void *native_branch_entry
#define NP_CPU_MAP 944                     // uint8_t *native_pages (native_map)
#define NP_CPU_TAIL 952                    // where the last call stub continues
#define NP_CPU_GO 960                      // x16 and x17 to enter native code with
#define NP_CPU_JIT_TABLE 984
#define NP_CPU_JIT_LEAVE 992
#define NP_CPU_JIT_ENTER 1000              // going to a copy of generated code (jit.c)
#define NP_CPU_JIT_ALT 1008
#ifndef __ASSEMBLER__
#include <stdint.h>
enum { NP_ENTRY_SVC, NP_ENTRY_ICACHE, NP_ENTRY_UNWIND, NP_ENTRY_COUNT };

struct np_header {
    uint64_t magic;
    uint32_t nmod, nsite, nfix, npack;
    uint64_t mod_off, site_off, fix_off, plain_off;
};
struct np_mod {                            // sorted by build id
    uint8_t build_id[20];
    uint32_t id_len;
    uint64_t file_size;
    uint32_t text_start, text_end;         // patched text, page aligned vaddrs
    uint32_t stub_start, stub_end;         // vaddrs past the end of the image
    uint32_t image_end;                    // page aligned end of the last PT_LOAD
    uint32_t text_off;                     // file offset of text_start
    uint32_t pack;
    uint32_t fix, nfix;
    uint32_t site, nsite;
    uint32_t plain, nplain;                // functions that look at their return address
    uint32_t flags;                        // NP_MOD_*
    uint32_t check_mask, leave_mask;       // registers that have a branch stub
    uint64_t text_pack_off, stub_pack_off;
};
enum { NP_MOD_LDSO = 1, NP_MOD_SET_SHIFT = 16 /* above: which index, at run time */ };
// Branch stubs, shared by a whole module, at the start of its stubs: first one
// of NP_CHECK_WORDS per register in check_mask, then one of NP_LEAVE_WORDS per
// register in leave_mask. "blr xN" became "bl stub", "br xN" "b stub". A check
// stub branches to xN if that is native code and otherwise leaves for the
// runtime, which a leave stub always does: branching to a page that is not
// executable is no recoverable fault on iOS, it kills the app.
#define NP_CHECK_WORDS 17
#define NP_LEAVE_WORDS 7
#define NP_LEAVE_PART (NP_CHECK_WORDS - NP_LEAVE_WORDS)
enum { NP_KIND_CALL, NP_KIND_TLS_R, NP_KIND_TLS_W, NP_KIND_CONST, NP_KIND_X18, NP_KIND_X18_FP /* spills below x29, not sp */,
    NP_KIND_CALL_X18, NP_KIND_CALL_X30 /* blr through these, by way of x16 */,
    NP_KIND_TRAP /* no stub: NP_TRAP_INSN, interpreted one at a time */ };
#define NP_TRAP_INSN 0xd4298b00u             // brk #0x4c58
// One patched instruction. Sorted by site, and because stubs are emitted in
// that order, by stub as well.
struct np_site {
    uint32_t site, stub;                   // vaddrs
    uint32_t orig;                         // the instruction that was replaced
    uint8_t kind, t, a, pad;
    int16_t save, delta;                   // x18 stubs: spill slot, sp change
};
// Recovery info for one relocated instruction inside a stub: x18 lives in
// xT, the original xT/xA are saved at [sp, #save].
struct np_fix {
    uint32_t stub, site;                   // vaddrs
    uint8_t t, a;
    int16_t save;
};
#endif
#endif
