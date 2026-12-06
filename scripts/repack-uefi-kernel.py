#!/usr/bin/env python3
"""Replace the outer UEFI kernel (BootShim + SILICIUM_UEFI.fd + houji.dtb) in an Android boot image.

Preserves the FAT payload ramdisk byte-for-byte (keeping payload CRC32 and boot-args untouched).
Pure Python Android boot header v0 builder — does not require external mkbootimg.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import struct
from pathlib import Path


def align(value: int, page: int) -> int:
    return (value + page - 1) // page * page


def sha256_hex(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def build_android_v0(
    kernel: bytes,
    ramdisk: bytes,
    *,
    kernel_addr: int,
    ramdisk_addr: int,
    second_addr: int,
    tags_addr: int,
    page_size: int,
    cmdline: bytes = b"",
) -> bytes:
    header = bytearray(page_size)
    header[0:8] = b"ANDROID!"
    struct.pack_into(
        "<8I",
        header,
        8,
        len(kernel),
        kernel_addr,
        len(ramdisk),
        ramdisk_addr,
        0,
        second_addr,
        tags_addr,
        page_size,
    )
    # header_version = 0 at offset 40, os_version = 0 at offset 44
    header[64:64 + min(len(cmdline), 512)] = cmdline[:512]
    sha1 = hashlib.sha1()
    sha1.update(kernel)
    sha1.update(struct.pack("<I", len(kernel)))
    sha1.update(ramdisk)
    sha1.update(struct.pack("<I", len(ramdisk)))
    sha1.update(struct.pack("<I", 0))
    header[576:596] = sha1.digest()

    out = bytearray(header)
    out.extend(kernel)
    out.extend(bytes(align(len(kernel), page_size) - len(kernel)))
    out.extend(ramdisk)
    out.extend(bytes(align(len(ramdisk), page_size) - len(ramdisk)))
    return bytes(out)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--base", type=Path, required=True, help="Existing Android boot image to preserve ramdisk from")
    ap.add_argument("--firmware", type=Path, required=True, help="SILICIUM_UEFI.fd (0x300000 B)")
    ap.add_argument("--bootshim", type=Path, required=True, help="ARM64 BootShim.bin (352 B)")
    ap.add_argument("--dtb", type=Path, required=True, help="Xiaomi 14 houji.dtb")
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--force", action="store_true")
    a = ap.parse_args()

    if not a.force and a.output.exists():
        raise SystemExit(f"Refusing to overwrite {a.output} (pass --force)")

    base = a.base.read_bytes()
    if base[:8] != b"ANDROID!":
        raise SystemExit("Base file is not an Android boot image")
    k_sz, k_addr, r_sz, r_addr, _, s_addr, t_addr, pg_sz = struct.unpack_from("<8I", base, 8)
    if pg_sz <= 0 or pg_sz > (1 << 20):
        raise SystemExit(f"Invalid page size: {pg_sz}")
    r_at = align(k_sz, pg_sz) + pg_sz
    if r_at + r_sz > len(base):
        raise SystemExit("Ramdisk exceeds base image bounds")
    ramdisk = base[r_at:r_at + r_sz]
    cmdline = base[64:576].split(b"\0", 1)[0]

    shim = a.bootshim.read_bytes()
    fd = a.firmware.read_bytes()
    dtb = a.dtb.read_bytes()
    if len(shim) != 352 or shim[0x38:0x3C] != b"ARM\x64":
        raise SystemExit("BootShim must be a 352-byte ARM64 header with magic ARM\\x64 at +0x38")
    if len(fd) != 0x300000:
        raise SystemExit(f"Unexpected SILICIUM_UEFI.fd size {len(fd):#x} (expected 0x300000)")

    uefi_kernel = gzip.compress(shim + fd, mtime=0) + dtb
    out = build_android_v0(
        uefi_kernel,
        ramdisk,
        kernel_addr=k_addr,
        ramdisk_addr=r_addr,
        second_addr=s_addr,
        tags_addr=t_addr,
        page_size=pg_sz,
        cmdline=cmdline,
    )
    a.output.parent.mkdir(parents=True, exist_ok=True)
    a.output.write_bytes(out)

    report = {
        "base_sha256": sha256_hex(base),
        "firmware_sha256": sha256_hex(fd),
        "uefi_kernel_sha256": sha256_hex(uefi_kernel),
        "uefi_kernel_bytes": len(uefi_kernel),
        "ramdisk_sha256": sha256_hex(ramdisk),
        "ramdisk_bytes": len(ramdisk),
        "image_sha256": sha256_hex(out),
        "image_bytes": len(out),
        "page_size": pg_sz,
    }
    a.output.with_suffix(".repack.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
