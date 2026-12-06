.section __DATA,__bss
.p2align 3
.globl _houji_native_edge_owners
_houji_native_edge_owners:
    .space 2048

.section __TEXT,__cstring,cstring_literals
L_edge_fmt:
    .asciz "HOUJI-NATIVE-EDGE: id=%u x=%u y=%u add-mask=0x800\n"

.section __TEXT,__text,regular,pure_instructions
.p2align 2
.globl _houji_native_edge_hook
_houji_native_edge_hook:
    ldr     w9, [x24, #0x10]
    cmp     w9, #0xff
    b.hi    L_edge_normal
    cmp     w25, #0x10, lsl #12
    b.hi    L_edge_normal
    cmp     w23, #0x10, lsl #12
    b.hi    L_edge_normal
    adrp    x10, _houji_native_edge_owners@PAGE
    add     x10, x10, _houji_native_edge_owners@PAGEOFF
    add     x10, x10, x9, lsl #3
    ldr     w11, [x24, #0x14]
    cbnz    w11, L_edge_check_owner
    cbz     w22, L_edge_normal
    str     xzr, [x10]
    /* Narrow left edge to ~6 pt (18 px) and drop right edge so keyboard keys (123/Shift/Backspace/Join) are never hijacked. */
    cmp     w25, #0x3d0
    b.lo    L_edge_latch
    cmp     w23, #0x49b
    b.lo    L_edge_latch
    mov     w11, #0xfb66
    cmp     w23, w11
    b.lo    L_edge_normal
L_edge_latch:
    str     x24, [x10]
    sub     sp, sp, #0x30
    stp     x2, x30, [sp, #0x20]
    stp     x9, x25, [sp, #0x00]
    str     x23, [sp, #0x10]
    adrp    x0, L_edge_fmt@PAGE
    add     x0, x0, L_edge_fmt@PAGEOFF
    bl      _IOLog
    ldp     x2, x30, [sp, #0x20]
    add     sp, sp, #0x30
    b       L_edge_add_mask
L_edge_check_owner:
    ldr     x11, [x10]
    cmp     x11, x24
    b.ne    L_edge_normal
L_edge_add_mask:
    orr     w2, w2, #0x800
L_edge_normal:
    ldr     x8, [x21]
.globl _houji_native_edge_resume
_houji_native_edge_resume:
    nop
