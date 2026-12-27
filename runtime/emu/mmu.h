#ifndef EMU_CPU_MEM_H
#define EMU_CPU_MEM_H

#include "misc.h"

// ARM64 page number type: 48-bit address space → 36-bit page numbers.
typedef uint64_t page_t;
typedef uint64_t pages_t;
#define BAD_PAGE 0x1000000000ULL  // Invalid page marker (beyond 36-bit page range)
#define MEM_PAGES BAD_PAGE        // Upper bound for iteration (not allocated as array)

#ifndef __KERNEL__
#define PAGE_BITS 12
#undef PAGE_SIZE // defined in system headers somewhere
#define PAGE_SIZE (1 << PAGE_BITS)
#define PAGE(addr) ((addr) >> PAGE_BITS)
#define PGOFFSET(addr) ((addr) & (PAGE_SIZE - 1))
// bytes MUST be unsigned if you would like this to overflow to zero
#define PAGE_ROUND_UP(bytes) (PAGE((bytes) + PAGE_SIZE - 1))
#endif

struct mmu {
    struct mmu_ops *ops;
    struct asbestos *asbestos;
    uint64_t changes;
};

#define MEM_READ 0
#define MEM_WRITE 1
#define MEM_WRITE_PTRACE 2
#define MEM_EXEC 3

struct mmu_ops {
    // type is MEM_READ, MEM_WRITE, MEM_WRITE_PTRACE or MEM_EXEC
    void *(*translate)(struct mmu *mmu, addr_t addr, int type);
    // Like translate(MEM_WRITE) but returns NULL instead of triggering CoW/GROWSDOWN.
    // Used by TLB to speculatively populate write permission on read miss.
    void *(*translate_write_nofault)(struct mmu *mmu, addr_t addr);
};

// Precompiled text is patched (native/); instruction fetches see the original.
uint32_t mmu_fix_insn_slow(struct mmu *mmu, addr_t addr, uint32_t insn);
static inline uint32_t mmu_fix_insn(struct mmu *mmu, addr_t addr, uint32_t insn) {
    return (insn >> 26 & 31) == 5 || insn == 0xd4298b00u /* NP_TRAP_INSN */ ? mmu_fix_insn_slow(mmu, addr, insn) : insn;
}

static inline void *mmu_translate(struct mmu *mmu, addr_t addr, int type) {
    return mmu->ops->translate(mmu, addr, type);
}

#endif
