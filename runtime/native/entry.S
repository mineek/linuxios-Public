// Switching between host code and native guest code.
#include "native/pack_format.h"

#ifdef __APPLE__
#define SYM(x) _##x
#else
#define SYM(x) x
#endif
#define FN(x) .globl SYM(x) %% .p2align 4 %% SYM(x):

.text

// int native_enter(struct cpu_state *cpu)
FN(native_enter)
    sub sp, sp, #176
    stp x19, x20, [sp]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    mov x1, sp
    str x1, [x0, #NP_CPU_HOST_SP]
    mov x16, x0
    // From here the signal handler may redirect to native_leave.
FN(native_enter_window)
    mov w0, #32                         // INT_TIMER
    ldrb w1, [x16, #NP_CPU_POKED]
    cbnz w1, SYM(native_leave)
    ldr x1, [x16, #NP_CPU_GO + 8]
    cbnz x1, 1f
FN(native_exact)
    brk #0x4c59                         // the signal handler loads everything
1:
    ldp q0, q1, [x16, #NP_CPU_V]
    ldp q2, q3, [x16, #(NP_CPU_V + 32)]
    ldp q4, q5, [x16, #(NP_CPU_V + 64)]
    ldp q6, q7, [x16, #(NP_CPU_V + 96)]
    ldp q8, q9, [x16, #(NP_CPU_V + 128)]
    ldp q10, q11, [x16, #(NP_CPU_V + 160)]
    ldp q12, q13, [x16, #(NP_CPU_V + 192)]
    ldp q14, q15, [x16, #(NP_CPU_V + 224)]
    ldp q16, q17, [x16, #(NP_CPU_V + 256)]
    ldp q18, q19, [x16, #(NP_CPU_V + 288)]
    ldp q20, q21, [x16, #(NP_CPU_V + 320)]
    ldp q22, q23, [x16, #(NP_CPU_V + 352)]
    ldp q24, q25, [x16, #(NP_CPU_V + 384)]
    ldp q26, q27, [x16, #(NP_CPU_V + 416)]
    ldp q28, q29, [x16, #(NP_CPU_V + 448)]
    ldp q30, q31, [x16, #(NP_CPU_V + 480)]
    ldr w1, [x16, #NP_CPU_FPCR]
    ldr w2, [x16, #NP_CPU_FPSR]
    msr fpcr, x1
    msr fpsr, x2
    ldr w1, [x16, #NP_CPU_NZCV]
    msr nzcv, x1
    ldr x1, [x16, #NP_CPU_SP]
    mov sp, x1
    ldr x2, [x16, #NP_CPU_JIT_ENTER]
    cbz x2, 2f
    ldp x2, x3, [x16, #NP_CPU_X(14)]
    ldp x4, x5, [x16, #NP_CPU_X(16)]
    stp x4, x5, [sp, #-16]              // may fault: x16 and *cpu are intact
    stp x2, x3, [sp, #-32]
2:
    ldp x2, x3, [x16, #NP_CPU_X(2)]
    ldp x4, x5, [x16, #NP_CPU_X(4)]
    ldp x6, x7, [x16, #NP_CPU_X(6)]
    ldp x8, x9, [x16, #NP_CPU_X(8)]
    ldp x10, x11, [x16, #NP_CPU_X(10)]
    ldp x12, x13, [x16, #NP_CPU_X(12)]
    ldp x14, x15, [x16, #NP_CPU_X(14)]
    ldp x19, x20, [x16, #NP_CPU_X(19)]
    ldp x21, x22, [x16, #NP_CPU_X(21)]
    ldp x23, x24, [x16, #NP_CPU_X(23)]
    ldp x25, x26, [x16, #NP_CPU_X(25)]
    ldp x27, x28, [x16, #NP_CPU_X(27)]
    ldp x29, x30, [x16, #NP_CPU_X(29)]
    ldp x0, x1, [x16, #NP_CPU_X(0)]
    // x18 cannot hold the target: the kernel zeroes it at every interrupt.
    add x16, x16, #NP_CPU_GO
    ldp x16, x17, [x16]
    br x17
FN(native_enter_window_end)

// Reached from a stub: x16 = cpu, x17 saved in cpu, guest x16/x30 at
// [sp, #-16], x30 = where the stub continues, or the guest pc.
.macro save_state to=NP_CPU_PC
    str x30, [x16, #\to]
    stp x0, x1, [x16, #NP_CPU_X(0)]
    stp x2, x3, [x16, #NP_CPU_X(2)]
    stp x4, x5, [x16, #NP_CPU_X(4)]
    stp x6, x7, [x16, #NP_CPU_X(6)]
    stp x8, x9, [x16, #NP_CPU_X(8)]
    stp x10, x11, [x16, #NP_CPU_X(10)]
    stp x12, x13, [x16, #NP_CPU_X(12)]
    stp x14, x15, [x16, #NP_CPU_X(14)]
    stp x19, x20, [x16, #NP_CPU_X(19)]
    stp x21, x22, [x16, #NP_CPU_X(21)]
    stp x23, x24, [x16, #NP_CPU_X(23)]
    stp x25, x26, [x16, #NP_CPU_X(25)]
    stp x27, x28, [x16, #NP_CPU_X(27)]
    str x29, [x16, #NP_CPU_X(29)]
    ldp x0, x1, [sp, #-16]
    str x0, [x16, #NP_CPU_X(16)]
    str x1, [x16, #NP_CPU_X(30)]
    mov x0, sp
    str x0, [x16, #NP_CPU_SP]
    mrs x0, nzcv
    str w0, [x16, #NP_CPU_NZCV]
    mrs x0, fpcr
    mrs x1, fpsr
    str w0, [x16, #NP_CPU_FPCR]
    str w1, [x16, #NP_CPU_FPSR]
    stp q0, q1, [x16, #NP_CPU_V]
    stp q2, q3, [x16, #(NP_CPU_V + 32)]
    stp q4, q5, [x16, #(NP_CPU_V + 64)]
    stp q6, q7, [x16, #(NP_CPU_V + 96)]
    stp q8, q9, [x16, #(NP_CPU_V + 128)]
    stp q10, q11, [x16, #(NP_CPU_V + 160)]
    stp q12, q13, [x16, #(NP_CPU_V + 192)]
    stp q14, q15, [x16, #(NP_CPU_V + 224)]
    stp q16, q17, [x16, #(NP_CPU_V + 256)]
    stp q18, q19, [x16, #(NP_CPU_V + 288)]
    stp q20, q21, [x16, #(NP_CPU_V + 320)]
    stp q22, q23, [x16, #(NP_CPU_V + 352)]
    stp q24, q25, [x16, #(NP_CPU_V + 384)]
    stp q26, q27, [x16, #(NP_CPU_V + 416)]
    stp q28, q29, [x16, #(NP_CPU_V + 448)]
    stp q30, q31, [x16, #(NP_CPU_V + 480)]
.endm

FN(native_svc)
    save_state NP_CPU_TAIL
    mov w0, #0x80                       // INT_SYSCALL
    b SYM(native_leave)

FN(native_icache)
    save_state NP_CPU_TAIL
    mov w0, #0x103
    b SYM(native_leave)

FN(native_unwind)
    save_state NP_CPU_TAIL
    mov w0, #0x106
    b SYM(native_leave)

FN(native_branch)
    save_state
    mov w0, #0x105
    b SYM(native_leave)

// From a copy of generated code: x16 = the guest address to go to, x17 = cpu,
// x14 to x17 below sp.
FN(native_jit)
    str x16, [x17, #NP_CPU_PC]
    ldp x14, x16, [sp, #-16]
    str x16, [x17, #NP_CPU_X(17)]
    stp x14, x30, [sp, #-16]
    mov x16, x17
    ldr x30, [x16, #NP_CPU_PC]
    ldp x14, x15, [sp, #-32]
    save_state
    mov w0, #0x10a
    b SYM(native_leave)

// Interpreted code calls native functions with this as the return address.
// The caller may be using a private convention (TLS descriptors), so every
// register is preserved.
FN(native_return)
    stp x16, x30, [sp, #-16]
    mrs x16, tpidrro_el0
    ldr x16, [x16, #(NP_TSD_KEY * 8)]
    str x17, [x16, #NP_CPU_X(17)]
    adr x30, SYM(native_return)
    save_state
    mov w0, #0x107

// w0 = interrupt, x16 = cpu
FN(native_leave)
    ldr x1, [x16, #NP_CPU_HOST_SP]
    mov sp, x1
    msr fpcr, xzr
    ldp x19, x20, [sp]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #96]
    ldp d10, d11, [sp, #112]
    ldp d12, d13, [sp, #128]
    ldp d14, d15, [sp, #144]
    add sp, sp, #176
    ret

// uint64_t gpu_on_stack(uint64_t (*f)(const uint64_t *), const uint64_t *a, void *stack_end)
FN(gpu_on_stack)
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    mov x8, x0
    mov x0, x1
    mov sp, x2
    blr x8
    mov sp, x29
    ldp x29, x30, [sp], #16
    ret
