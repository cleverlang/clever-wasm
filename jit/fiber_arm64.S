/* Native ARM64 fiber context switching for cleverWASM (Apple Silicon macOS).
 *
 * void cw_fiber_switch(void **save_sp, void *new_sp);
 *   x0 = save_sp (pointer to store current sp; NULL if exiting/dead fiber)
 *   x1 = new_sp  (saved sp of target fiber)
 *
 * Preserves all AAPCS64 callee-saved registers (x19..x30, d8..d15).
 * Never touches x18 (Apple platform register).
 */
.text
.align 4
.globl _cw_fiber_switch
_cw_fiber_switch:
    cbz     x0, L_restore
    sub     sp, sp, #160
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     d8,  d9,  [sp, #96]
    stp     d10, d11, [sp, #112]
    stp     d12, d13, [sp, #128]
    stp     d14, d15, [sp, #144]
    mov     x2, sp
    str     x2, [x0]
L_restore:
    mov     sp, x1
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    ldp     d8,  d9,  [sp, #96]
    ldp     d10, d11, [sp, #112]
    ldp     d12, d13, [sp, #128]
    ldp     d14, d15, [sp, #144]
    add     sp, sp, #160
    ret

.align 4
.globl _cw_fiber_trampoline
_cw_fiber_trampoline:
    /* Initial frame popped x19 = entry_fn, x20 = arg, x29 = 0, x30 = _cw_fiber_trampoline */
    mov     x0, x20
    blr     x19
    brk     #1
