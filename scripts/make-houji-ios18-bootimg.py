#!/usr/bin/env python3
"""Assemble a Xiaomi 14 (houji) RAM-bootable Android boot.img v0 for iOS 18 arm64e.

Uses the verified houji v0 layout:
  kernel  = bootshim.bin + SILICIUM_UEFI-arm64e.fd + houji.dtb  @ 0x10008000
  ramdisk = 176 MiB HOUJIXNU FAT32 (CRC32 0x0525501f)           @ 0xa8000000
  tags    = 0x10000100, page_size = 2048
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

from fix_houji_payload_crc import EXPECTED_SIZE, solve_serial, SERIAL_OFFSET, EXPECTED_CRC
import zlib


def pack_bootimg_v0(kernel: bytes, ramdisk: bytes) -> bytes:
    page = 2048
    kaddr = 0x10008000
    raddr = 0xA8000000
    saddr = 0x00000000
    taddr = 0x10000100

    h = hashlib.sha1()
    for blob in (kernel, ramdisk, b""):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    boot_id = h.digest() + bytes(12)

    hdr = struct.pack(
        "<8s10I16s512s32s1024s",
        b"ANDROID!",
        len(kernel), kaddr,
        len(ramdisk), raddr,
        0, saddr,
        taddr, page,
        0, 0,
        b"",
        b"",
        boot_id,
        b"",
    )
    def pad(b: bytes) -> bytes:
        rem = len(b) % page
        return b if rem == 0 else b + bytes(page - rem)
    return pad(hdr) + pad(kernel) + pad(ramdisk)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bootshim", type=Path, required=True)
    p.add_argument("--fd", type=Path, required=True, help="SILICIUM_UEFI-arm64e.fd")
    p.add_argument("--dtb", type=Path, required=True, help="houji.dtb")
    p.add_argument("--kernel", type=Path, required=True, help="prelinked iOS 18 arm64e kernel.macho")
    p.add_argument("--adt", type=Path, required=True, help="houji D73AP ADT")
    p.add_argument("--trust-cache", type=Path, default=None)
    p.add_argument("--root-policies", type=Path, default=None)
    p.add_argument("--data-ramdisk", type=Path, default=None)
    p.add_argument("--args", default="-v debug=0x14e cpus=8 smp=1 smp-gic=1 armcpu-self-ipi=1 wdt=-1 amfi_get_out_of_my_way=1 cs_integrity_skip=1 cs_blob_lax=1 serial=3")
    p.add_argument("--title", default="Xiaomi 14 iOS 18.6.2 (22G100 arm64e)")
    p.add_argument("--timeout", type=int, default=5)
    p.add_argument("-o", "--output", type=Path, required=True)
    args = p.parse_args()

    with tempfile.TemporaryDirectory(prefix="houji-ios18-img-") as td:
        td_p = Path(td)
        fat = td_p / "payload.fat"
        env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
        sectors = EXPECTED_SIZE // 512
        subprocess.run(["mformat", "-C", "-F", "-T", str(sectors), "-v", "HOUJIXNU", "-i", str(fat), "::"], env=env, check=True)
        subprocess.run(["mmd", "-i", str(fat), "::/Darwin"], env=env, check=True)
        subprocess.run(["mcopy", "-i", str(fat), str(args.kernel), "::/Darwin/kernel.macho"], env=env, check=True)
        subprocess.run(["mcopy", "-i", str(fat), str(args.adt), "::/Darwin/houji.adt"], env=env, check=True)

        lines = [
            f"timeout = {args.timeout}",
            "",
            "[[entry]]",
            f'title = "{args.title}"',
            'type = "xnu"',
            'path = "Darwin/kernel.macho"',
            'device_tree = "Darwin/houji.adt"',
            f'args = "{args.args}"',
        ]
        if args.trust_cache:
            subprocess.run(["mcopy", "-i", str(fat), str(args.trust_cache), "::/Darwin/trustcache.im4p"], env=env, check=True)
            lines.append('trust_cache = "Darwin/trustcache.im4p"')
        if args.root_policies:
            subprocess.run(["mcopy", "-i", str(fat), str(args.root_policies), "::/Darwin/policies.vroot"], env=env, check=True)
            lines.append('root_policies = "Darwin/policies.vroot"')
        if args.data_ramdisk:
            subprocess.run(["mcopy", "-i", str(fat), str(args.data_ramdisk), "::/Darwin/data.dmg"], env=env, check=True)
            lines.append('ramdisk = "Darwin/data.dmg"')

        cfg = td_p / "unixnu.toml"
        cfg.write_text("\n".join(lines) + "\n")
        subprocess.run(["mcopy", "-i", str(fat), str(cfg), "::/unixnu.toml"], env=env, check=True)

        ramdisk = bytearray(fat.read_bytes())
        assert len(ramdisk) == EXPECTED_SIZE
        serial = solve_serial(ramdisk, EXPECTED_CRC)
        struct.pack_into("<I", ramdisk, SERIAL_OFFSET, serial)
        assert (zlib.crc32(ramdisk) & 0xFFFFFFFF) == EXPECTED_CRC

    uefi_kernel = args.bootshim.read_bytes() + args.fd.read_bytes() + args.dtb.read_bytes()
    bootimg = pack_bootimg_v0(uefi_kernel, bytes(ramdisk))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(bootimg)
    print(f"PASS: {args.output} ({len(bootimg)} B) sha256={hashlib.sha256(bootimg).hexdigest()} timeout={args.timeout}s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
