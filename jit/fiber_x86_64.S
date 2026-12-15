/* Native x86_64 fiber context switching for cleverWASM (SysV AMD64 ABI: Linux x86_64 / Zen 5).
 *
 * void cw_fiber_switch(void **save_sp, void *new_sp);
 *   rdi = save_sp (where to store the current rsp; NULL if exiting a dead fiber)
 *   rsi = new_sp  (saved rsp of the target fiber)
 *
 * Saves and restores every SysV callee-saved register: rbx, rbp, r12-r15, rsp, plus the
 * MXCSR control bits and the x87 control word (also callee-saved under SysV).
 * Saved frame (64 bytes, 16-byte aligned), lowest address first:
 *   [rsp+0] mxcsr (4 B) | x87 cw (2 B), [+8] r15, [+16] r14, [+24] r13, [+32] r12,
 *   [+40] rbx, [+48] rbp, [+56] return address.
 *
 * void cw_fiber_trampoline(void);
 *   First "return" target of a new fiber: calls rbx(r12) on an aligned stack, never returns.
 */
#if defined(__APPLE__)
#define SYM(x) _##x
#else
#define SYM(x) x
#endif

    .text
    .p2align 4
    .globl SYM(cw_fiber_switch)
#if defined(__ELF__)
    .type SYM(cw_fiber_switch), @function
#endif
SYM(cw_fiber_switch):
    testq   %rdi, %rdi
    jz      1f
    pushq   %rbp
    pushq   %rbx
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    subq    $8, %rsp
    stmxcsr (%rsp)
    fnstcw  4(%rsp)
    movq    %rsp, (%rdi)
1:
    movq    %rsi, %rsp
    ldmxcsr (%rsp)
    fldcw   4(%rsp)
    addq    $8, %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    ret
#if defined(__ELF__)
    .size SYM(cw_fiber_switch), . - SYM(cw_fiber_switch)
#endif

    .p2align 4
    .globl SYM(cw_fiber_trampoline)
#if defined(__ELF__)
    .type SYM(cw_fiber_trampoline), @function
#endif
SYM(cw_fiber_trampoline):
    /* rsp is 16-byte aligned here, as the SysV ABI requires at a call instruction. */
    movq    %r12, %rdi
    call    *%rbx
    ud2
#if defined(__ELF__)
    .size SYM(cw_fiber_trampoline), . - SYM(cw_fiber_trampoline)
    .section .note.GNU-stack, "", @progbits
#endif
