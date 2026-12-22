#!/usr/bin/env python3
"""Deterministic 2-instruction symbolic edge-gesture latch patcher for iOS 18.6.2 (22G100 arm64e).

Patches IOHIDEventDriver::createDigitizerTransducerEventForReport @ 0xfffffff009c6fd9c
(`orr w2, w8, w9`, 0x2a090102) -> `b _houji_native_edge_hook`, and patches
`_houji_native_edge_resume` (`nop`, 0xd503201f) -> `b 0xfffffff009c6fda0` (`mov x0, x24`).
Computes the exact com.apple.kernel __TEXT_EXEC relocation delta inside the fileset kernelcache
and verifies the prologue word, next instruction, and nop slot before modifying a single byte.
"""
import argparse
import struct
from pathlib import Path

EDGE_HOOK_VA = 0xFFFFFFF009C6FD9C
EDGE_RESUME_TARGET_VA = 0xFFFFFFF009C6FDA0
EXPECTED_HOOK_WORD = 0x2A090102    # orr w2, w8, w9
EXPECTED_NEXT_WORD = 0xAA1803E0    # mov x0, x24
EXPECTED_NOP_WORD = 0xD503201F     # nop


def encode_b(src_va: int, dst_va: int) -> int:
    delta = dst_va - src_va
    if (delta & 3) != 0:
        raise ValueError(f"Unaligned branch delta: {delta:#x}")
    imm26 = delta >> 2
    if imm26 < -(1 << 25) or imm26 >= (1 << 25):
        raise ValueError(f"Branch out of +/-128 MiB range: {src_va:#x} -> {dst_va:#x} (delta={delta:#x})")
    return 0x14000000 | (imm26 & 0x03FFFFFF)


def parse_macho(data: bytes, off0: int = 0):
    magic, cpu, _, _, ncmds, _ = struct.unpack_from("<6I", data, off0)
    if magic != 0xFEEDFACF or cpu != 0x0100000C:
        raise RuntimeError(f"Not an arm64 Mach-O at {off0:#x}: magic={magic:#x} cpu={cpu:#x}")
    off = off0 + 32
    segments = {}
    symbols = {}
    fileset_entries = {}
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        if cmd == 0x19:  # LC_SEGMENT_64
            name = data[off + 8:off + 24].rstrip(b"\0").decode("latin1")
            vm, vs, fo, fs = struct.unpack_from("<4Q", data, off + 24)
            segments[name] = (vm, vs, fo, fs)
        elif cmd == 2:  # LC_SYMTAB
            symoff, nsyms, stroff, _ = struct.unpack_from("<4I", data, off + 8)
            for i in range(nsyms):
                ix, ntype, _, _, val = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
                end = data.index(b"\0", stroff + ix)
                nm = data[stroff + ix:end].decode("latin1", "ignore")
                if nm in ("_houji_native_edge_hook", "_houji_native_edge_resume", "_houji_native_edge_owners"):
                    symbols[nm] = val
        elif cmd == 0x80000035:  # LC_FILESET_ENTRY
            vm, fo, so = struct.unpack_from("<QQI", data, off + 8)
            eid = data[off + so:data.index(b"\0", off + so)].decode("latin1")
            fileset_entries[eid] = (vm, fo)
        off += cmdsize
    return segments, symbols, fileset_entries


def va_to_foff(segments: dict, va: int) -> int:
    for _, (vm, _, fo, fs) in segments.items():
        if vm <= va < vm + fs:
            return fo + (va - vm)
    raise RuntimeError(f"VA {va:#x} not found in any Mach-O segment")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path)
    ap.add_argument("--sym-kernel", type=Path, default=None,
                    help="Unstripped Mach-O kernel providing symbol VAs if prelinked output is stripped")
    args = ap.parse_args()

    buf = bytearray(args.input.read_bytes())
    segments, symbols, entries = parse_macho(bytes(buf))
    kernel_delta = 0
    if args.sym_kernel is not None and "_houji_native_edge_hook" not in symbols:
        sym_segs, sym_k, _ = parse_macho(args.sym_kernel.read_bytes())
        if "com.apple.kernel" in entries:
            _, k_fo = entries["com.apple.kernel"]
            k_segs, _, _ = parse_macho(bytes(buf), k_fo)
            kernel_delta = k_segs["__TEXT_EXEC"][0] - sym_segs["__TEXT_EXEC"][0]
        for k, v in sym_k.items():
            symbols[k] = v + kernel_delta

    for req in ("_houji_native_edge_hook", "_houji_native_edge_resume"):
        if req not in symbols:
            raise SystemExit(f"Missing required symbol {req} in {args.input} (pass --sym-kernel)")

    hook_va = symbols["_houji_native_edge_hook"]
    resume_va = symbols["_houji_native_edge_resume"]
    site_foff = va_to_foff(segments, EDGE_HOOK_VA)
    next_foff = va_to_foff(segments, EDGE_RESUME_TARGET_VA)
    hook_foff = va_to_foff(segments, hook_va)
    resume_foff = va_to_foff(segments, resume_va)

    site_word = struct.unpack_from("<I", buf, site_foff)[0]
    next_word = struct.unpack_from("<I", buf, next_foff)[0]
    hook_first_word = struct.unpack_from("<I", buf, hook_foff)[0]
    resume_word = struct.unpack_from("<I", buf, resume_foff)[0]

    if hook_first_word != EXPECTED_HOOK_WORD:
        raise SystemExit(f"Hook prologue at {hook_va:#x} (delta={kernel_delta:+#x}) mismatch: got {hook_first_word:#010x}, expected {EXPECTED_HOOK_WORD:#010x}")

    b_to_hook = encode_b(EDGE_HOOK_VA, hook_va)
    b_to_resume = encode_b(resume_va, EDGE_RESUME_TARGET_VA)

    if site_word == b_to_hook and resume_word == b_to_resume and next_word == EXPECTED_NEXT_WORD:
        print(f"ALREADY PATCHED: {EDGE_HOOK_VA:#x} -> {hook_va:#x}, {resume_va:#x} -> {EDGE_RESUME_TARGET_VA:#x}")
        if args.output != args.input:
            args.output.write_bytes(buf)
        return 0

    if site_word != EXPECTED_HOOK_WORD:
        raise SystemExit(f"Hook site {EDGE_HOOK_VA:#x} mismatch: got {site_word:#010x}, expected {EXPECTED_HOOK_WORD:#010x}")
    if next_word != EXPECTED_NEXT_WORD:
        raise SystemExit(f"Next insn {EDGE_RESUME_TARGET_VA:#x} mismatch: got {next_word:#010x}, expected {EXPECTED_NEXT_WORD:#010x}")
    if resume_word != EXPECTED_NOP_WORD:
        raise SystemExit(f"Resume slot {resume_va:#x} mismatch: got {resume_word:#010x}, expected {EXPECTED_NOP_WORD:#010x}")

    struct.pack_into("<I", buf, site_foff, b_to_hook)
    struct.pack_into("<I", buf, resume_foff, b_to_resume)
    args.output.write_bytes(buf)
    print(f"PASS: patched 22G100 edge latch (kernel delta={kernel_delta:+#x}): "
          f"{EDGE_HOOK_VA:#x} ({b_to_hook:#010x}) -> {hook_va:#x}; "
          f"{resume_va:#x} ({b_to_resume:#010x}) -> {EDGE_RESUME_TARGET_VA:#x}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
