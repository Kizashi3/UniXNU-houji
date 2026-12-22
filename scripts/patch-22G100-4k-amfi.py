#!/usr/bin/env python3
"""Patch iOS 18.6.2 (22G100) AMFI CoreEntitlements 16K-page stack-depth check for 4K XNU.

Apple's AMFI CoreEntitlements helper at 0xfffffff0091c00d8 computes:
    rem = (sp + 0x70) & ((1u << PAGE_SHIFT_CONST) - 1);
    if (rem < 0x80) return CE_ERR_STACK_OVERFLOW (2);
which assumes PAGE_SIZE == KERNEL_STACK_SIZE (16 KiB). On a 4 KiB kernel
(PAGE_SHIFT_CONST == 12), crossing any 4 KiB page boundary inside the 16 KiB
kernel stack false-positives as a stack overflow and panics:
    "AMFI: unable to adjust without monitor: 2" @OSEntitlements.cpp:213.

Replace the b.cc branch at 0xfffffff0091c0120 with NOP (hardware guard page
below every kernel stack remains intact).
"""
import argparse, shutil, struct, sys

PATCH_VA = 0xfffffff0091c0120
# Expected 8 instructions at 0xfffffff0091c0104..0xfffffff0091c0124:
#   ldr w8, [x8]           0xb9400108
#   mov w9, #0xffffffff    0x12800009
#   lsl w8, w9, w8         0x1ac82128
#   mvn w8, w8             0x2a2803e8
#   add x9, sp, #0x70      0x9101c3e9
#   and x8, x8, x9         0x8a090108
#   cmp x8, #0x80          0xf102011f
#   b.cc +0x48 (0x91c0168) 0x54000243
EXPECTED_SEQ = [
    0xb9400108, 0x12800009, 0x1ac82128, 0x2a2803e8,
    0x9101c3e9, 0x8a090108, 0xf102011f, 0x54000243,
]
NOP = 0xd503201f

def va_to_off(buf, va):
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", buf, 0)
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", buf, off)
        if cmd == 0x19:
            vm, vs, fo, fs = struct.unpack_from("<QQQQ", buf, off + 24)
            if vm <= va < vm + fs:
                return fo + (va - vm)
        off += cmdsize
    raise RuntimeError(f"VA {hex(va)} not mapped in Mach-O")

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("input")
    ap.add_argument("output")
    args = ap.parse_args()
    if args.input != args.output:
        shutil.copy2(args.input, args.output)
    data = bytearray(open(args.output, "rb").read())
    seq_off = va_to_off(data, PATCH_VA - 28)
    got = list(struct.unpack_from("<8I", data, seq_off))
    if got == EXPECTED_SEQ[:-1] + [NOP]:
        print("AMFI 4K stack guard already patched.")
        return
    if got != EXPECTED_SEQ:
        raise RuntimeError(
            f"Unexpected instruction sequence at {hex(PATCH_VA-28)}: "
            f"{[hex(x) for x in got]} != {[hex(x) for x in EXPECTED_SEQ]}"
        )
    struct.pack_into("<I", data, seq_off + 28, NOP)
    print(f"Patched AMFI 4K stack guard at {hex(PATCH_VA)} (off {hex(seq_off+28)}): 0x54000243 -> NOP")

    # Also apply 8-byte AMFI CoreTrust patch for ldid-resigned App Store binaries:
    # 0xfffffff0091b59b8: mov w1, #0xa (0x52800141) -> mov w1, #0x4 (0x52800081, CS_VALIDATION_CATEGORY_APP_STORE)
    # 0xfffffff0091b59c0: mov w23, #0x1 (0x52800037) -> mov w23, #0x0 (0x52800017)
    AMFICT_VA = 0xfffffff0091b59b8
    ct_off = va_to_off(data, AMFICT_VA - 8)
    ct_orig = bytes.fromhex("42302b91e0031caa410180521cf6ff9737008052fb4740f9730300b4f6031baa")
    ct_pat  = bytes.fromhex("42302b91e0031caa810080521cf6ff9717008052fb4740f9730300b4f6031baa")
    cur_ct = bytes(data[ct_off:ct_off + 32])
    if cur_ct == ct_pat:
        print("AMFI CoreTrust 8-byte patch already applied.")
    elif cur_ct == ct_orig:
        data[ct_off:ct_off + 32] = ct_pat
        print(f"Patched AMFI CoreTrust at {hex(AMFICT_VA)} (off {hex(ct_off+8)}): w1=#0x4, w23=#0x0")
    else:
        raise RuntimeError(f"Unexpected AMFI CoreTrust sequence at {hex(AMFICT_VA-8)}: {cur_ct.hex()}")

    open(args.output, "wb").write(data)

if __name__ == "__main__":
    main()
