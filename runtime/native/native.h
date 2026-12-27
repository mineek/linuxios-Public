// Native execution of precompiled guest code.
//
// The original machine code of the distribution ships inside signed "packs"
// (tools/elfpack). A process created by exec of a position independent ELF
// gets an identity mapped address space: every guest address is the host
// address of the same byte. When such a process maps the text of a file that
// is in a pack, the matching slice of the pack is mapped there executable and
// the code simply runs. Everything else (programs installed later, JIT output,
// fork children until they exec) runs in the interpreter; control moves
// between the two at function calls and returns.
#ifndef NATIVE_H
#define NATIVE_H
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "native/pack_format.h"

struct cpu_state;
struct mem;
struct fd;
struct task;

#define INT_BUS 0x104
#define INT_STEP 0x108                     // interpret one instruction, then go on natively
#define INT_NATIVE 0x102                   // continue in the other engine

#define NATIVE_PAGE_BITS 14
#define NATIVE_VA_BITS 39
enum { NATIVE_TEXT = 1, NATIVE_STUB = 2, NATIVE_JIT = 3 /* jit.c */ };
extern uint8_t *native_map;                // one byte per 16K host page

static inline unsigned native_page_kind(uint64_t addr) {
    if (native_map == NULL || addr >> NATIVE_VA_BITS) return 0;
    return native_map[addr >> NATIVE_PAGE_BITS];
}

// Load DIR/native.idx and DIR/packN.dylib. Returns false, leaving the
// interpreter in charge, if the host refuses to map signed code this way.
bool native_init(const char *dir, const char *index);   // index NULL: DIR/native.idx
bool native_available(void);
const char *native_status(void);

// The pack entry for the contents of an open file, or NULL.
const struct np_mod *native_find(struct fd *fd);
// Map text and stubs of a module whose vaddr 0 is at base.
int native_map_text(const struct np_mod *mod, uint64_t base);
void native_unmap_text(const struct np_mod *mod, uint64_t base);
// Map a signed file of code, which can be deleted afterwards.
bool native_map_code(const char *path, void *at, size_t size, char *error, size_t error_size);
// Read-only host view of the patched text, valid forever; NULL without room.
const void *native_text_view(const struct np_mod *mod);
// The instruction elfpack replaced at a vaddr (insn itself if it was not).
uint32_t native_original_insn(const struct np_mod *mod, uint32_t vaddr, uint32_t insn);

// Run the current thread natively from cpu->pc until something needs the
// runtime. Returns an INT_* code; the full guest state is in *cpu.
int native_run(struct cpu_state *cpu);
// The interpreter is branching to native code: if it is a call, arrange for
// the return to come back through native_return. Native code must never
// branch or return to a page that is not executable: iOS kills the app for it.
// LX_STRICT=1 makes the host build abort in that case, too.
void native_called(struct cpu_state *cpu);
void native_arrived(struct cpu_state *cpu);   // same, wherever cpu->pc was set
extern const char native_return[];         // that return address
void native_returned(struct cpu_state *cpu);
// The pending calls belong to the guest stack: hand them to a clone, whose
// host thread adopts them; drop them on exec.
struct native_calls;
struct native_calls *native_calls_copy(void);
void native_calls_adopt(struct native_calls *calls, struct cpu_state *cpu);
void native_calls_reset(void);
void native_thread_init(void);
void native_poke(struct task *task);
// Called first by host signal handlers. True if the signal was dealt with.
bool native_handle_signal(int sig, siginfo_t *info, void *context);
void native_install_signals(void);
#endif
