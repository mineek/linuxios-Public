// Native execution of code that guest programs generate while they run, such
// as Java's. iOS runs only signed code, so what is executed often is copied
// into signed batches at other addresses (jit.c). The original stays ordinary
// memory: guests see their own addresses in registers, on the stack and in
// signal contexts, and "ic ivau" tells which copies are out of date.
#ifndef NATIVE_JIT_H
#define NATIVE_JIT_H
#include <stdbool.h>
#include <stdint.h>
struct mem;
struct njit;
struct cpu_state;

#define JIT_TABLE_BITS 17
struct jit_slot { uint64_t guest, host; };  // the table that translated code looks in

void jit_init(void);                       // once there is a signer
// Does the interpreter have to ask jit_wants at every block of this process?
bool jit_counts(struct mem *mem);
// The interpreter is about to run guest code at pc. True if there is a native
// copy to run instead; counts how often it is asked otherwise.
bool jit_wants(struct mem *mem, uint64_t pc);
// Where to enter the copy of pc, or 0. x14 to x17 go below sp for it.
uint64_t jit_entry(struct mem *mem, uint64_t pc);
struct jit_slot *jit_table(struct mem *mem);
// The guest changed code in [addr, addr + size), or unmapped it.
void jit_changed(struct mem *mem, uint64_t addr, uint64_t size);
void jit_unmapped(struct mem *mem, uint64_t addr, uint64_t size);
void jit_destroy(struct mem *mem);
void jit_off(struct mem *mem);             // this process takes care of itself (box64)
// *cpu has the registers of a thread that stopped at host address cpu->pc in
// a copy: turn them into the guest's, between two of its instructions.
bool jit_recover(struct mem *mem, struct cpu_state *cpu);
#endif
