/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Xiaomi 14 (houji) iOS 18.6.2 (22G100 arm64e) native edge-gesture latch hook.
 *
 * Hooked at 0xfffffff009c6fd9c inside IOHIDEventDriver::createDigitizerTransducerEventForReport
 * (original instruction: 0x2a090102 = `orr w2, w8, w9`, followed by 0xfffffff009c6fda0 `mov x0, x24`).
 *
 * Live register contract at 0xfffffff009c6fd9c (verified against 22G100 IOHIDFamily):
 *   x23          = TransducerState* ([x23,#0x10]=contact_id, [x23,#0x14]=prev_touch)
 *   x24          = IOHIDEvent* digitizer event
 *   w22          = current touch/tip state (0 or 1)
 *   [x29, #-104] = calibrated X in 16.16 fixed-point (0..0x10000)
 *   [x29, #-116] = calibrated Y in 16.16 fixed-point (0..0x10000)
 *   w8, w9       = eventMask halves (dead after `orr w2, w8, w9`)
 *   x10, x11     = PAC-signed vtable fn ptr & slot ptr for setIntegerValue (MUST preserve!)
 *   w2           = output eventMask; bit 11 (0x800) = kIOHIDDigitizerEventFromEdgeTip
 */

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
    orr     w2, w8, w9
    ldr     w12, [x23, #0x10]
    cmp     w12, #0xff
    b.hi    L_edge_normal
    ldur    w13, [x29, #-104]
    ldur    w14, [x29, #-116]
    cmp     w13, #0x10, lsl #12
    b.hi    L_edge_normal
    cmp     w14, #0x10, lsl #12
    b.hi    L_edge_normal
    adrp    x15, _houji_native_edge_owners@PAGE
    add     x15, x15, _houji_native_edge_owners@PAGEOFF
    add     x15, x15, x12, lsl #3
    ldr     w16, [x23, #0x14]
    cbnz    w16, L_edge_check_owner
    cbz     w22, L_edge_normal
    str     xzr, [x15]
    /* Narrow left edge (~6 pt = 18 px) + top edge (~21 pt = 64 px) + bottom edge (~21 pt = 64 px, Home Bar). */
    cmp     w13, #0x3d0
    b.lo    L_edge_latch
    cmp     w14, #0x626
    b.lo    L_edge_latch
    mov     w16, #0xf9da
    cmp     w14, w16
    b.lo    L_edge_normal
L_edge_latch:
    str     x23, [x15]
    sub     sp, sp, #0x40
    stp     x10, x11, [sp, #0x30]
    stp     x2,  x30, [sp, #0x20]
    stp     x12, x13, [sp, #0x00]
    str     x14, [sp, #0x10]
    adrp    x0, L_edge_fmt@PAGE
    add     x0, x0, L_edge_fmt@PAGEOFF
    bl      _IOLog
    ldp     x2,  x30, [sp, #0x20]
    ldp     x10, x11, [sp, #0x30]
    add     sp, sp, #0x40
    b       L_edge_add_mask
L_edge_check_owner:
    ldr     x16, [x15]
    cmp     x16, x23
    b.ne    L_edge_normal
L_edge_add_mask:
    orr     w2, w2, #0x800
L_edge_normal:
.globl _houji_native_edge_resume
_houji_native_edge_resume:
    nop
