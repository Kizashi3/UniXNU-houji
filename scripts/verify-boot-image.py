#!/usr/bin/env python3
"""Host-side pre-boot gate for assembled Xiaomi 14 (houji) Android boot images.

Verifies the outer ARM64 BootShim header, FAT payload CRC32, EFI/UniXNU/unixnu.toml
schema, hard <1024-byte boot-args ceiling, required houji boot tokens, and embedded
kernel Mach-O SHA-256 before running `fastboot boot`.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import io
import json
import mmap
import os
import re
import struct
import sys
import tomllib
import zlib

REQUIRED_ARGS = [
    "rd=md0",
    "ufs-md=1",
    "houji-bcb=recovery",
    "houji-sweet-display=1",
    "houji-legacy-display=1",
    "amfi_get_out_of_my_way=1",
]


def boot_payload(blob: mmap.mmap):
    if blob[:8] != b"ANDROID!" or len(blob) < 44:
        return None
    kernel_size, _, ramdisk_size, _, _, _, _, page_size = struct.unpack_from("<8I", blob, 8)
    if page_size <= 0 or page_size > (1 << 20):
        return None
    offset = ((kernel_size + page_size - 1) // page_size + 1) * page_size
    if offset + ramdisk_size > len(blob):
        return None
    return {
        "offset": offset,
        "size": ramdisk_size,
        "crc32": zlib.crc32(memoryview(blob)[offset:offset + ramdisk_size]) & 0xFFFFFFFF,
    }


def config_from_payload(image: str, payload: dict):
    try:
        from pyfatfs.PyFatFS import PyFatFS
    except Exception as exc:
        return None, f"pyfatfs unavailable: {exc}"
    try:
        with PyFatFS(image, offset=payload["offset"], read_only=True, preserve_case=True) as fs:
            return fs.readbytes("/EFI/UniXNU/unixnu.toml"), ""
    except Exception as exc:
        return None, str(exc)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--image", required=True)
    ap.add_argument("--tag", required=True)
    ap.add_argument("--kernel-sha256", default="")
    ap.add_argument("--image-sha256", default="")
    ap.add_argument("--kernel-size", type=int, default=0)
    ap.add_argument("--payload-crc32", default="")
    ap.add_argument("--sidecar", default="")
    ap.add_argument("--max-mib", type=int, default=200)
    ap.add_argument("--allow-no-autoreboot", action="store_true")
    a = ap.parse_args()

    if a.sidecar and os.path.isfile(a.sidecar):
        with open(a.sidecar, encoding="utf-8") as fp:
            sc = json.load(fp)
        a.kernel_sha256 = a.kernel_sha256 or sc.get("kernel_sha256", "")
        a.image_sha256 = a.image_sha256 or sc.get("image_sha256", "")
        a.kernel_size = a.kernel_size or int(sc.get("kernel_size") or 0)
        a.payload_crc32 = a.payload_crc32 or sc.get("payload_crc32", "")

    if not os.path.isfile(a.image):
        print(f"IMAGE_REJECT missing image {a.image}")
        return 2

    with open(a.image, "rb") as stream:
        blob = mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ)
    try:
        size = len(blob)
        bad: list[str] = []

        if not (100 << 20) <= size <= (a.max_mib << 20):
            bad.append(f"size {size} outside 100..{a.max_mib} MiB fastboot boot window")
        if a.image_sha256:
            got = hashlib.sha256(blob).hexdigest()
            if got != a.image_sha256.lower():
                bad.append(f"image sha256 {got[:16]} != expected {a.image_sha256[:16]}")
        else:
            bad.append("no image sha256 on record (sidecar missing)")

        payload = boot_payload(blob)
        if not payload:
            bad.append("invalid Android boot header or payload layout")
            cfg = {}
        else:
            k_sz, _, _, _, _, _, _, pg_sz = struct.unpack_from("<8I", blob, 8)
            outer = bytes(blob[pg_sz:pg_sz + k_sz])
            if outer[:2] == b"\x1f\x8b":
                try:
                    dec = gzip.GzipFile(fileobj=io.BytesIO(outer)).read(0x200)
                    if len(dec) < 0x160 or dec[0x38:0x3C] != b"ARM\x64":
                        bad.append("outer gzipped UEFI kernel missing ARM64 BootShim magic at +0x38")
                    else:
                        print("outer bootshim=OK magic=ARM64")
                except Exception as exc:
                    bad.append(f"outer gzipped UEFI kernel decompression failed: {exc}")

            print(f"payload offset={payload['offset']} size={payload['size']} crc32={payload['crc32']:08x}")
            if a.payload_crc32:
                expected = int(str(a.payload_crc32).lower().removeprefix("0x"), 16)
                if payload["crc32"] != expected:
                    bad.append(f"payload crc32 {payload['crc32']:08x} != expected {expected:08x}")

            config_bytes, why = config_from_payload(a.image, payload)
            if config_bytes is None:
                bad.append(f"cannot read EFI/UniXNU/unixnu.toml: {why}")
                cfg = {}
            else:
                try:
                    cfg = tomllib.loads(config_bytes.decode("utf-8"))
                except Exception as exc:
                    bad.append(f"EFI/UniXNU/unixnu.toml parse error: {exc}")
                    cfg = {}

        boot = cfg.get("boot") or {}
        entries = [e for e in (cfg.get("entry") or []) if isinstance(e, dict)]
        ids = [e.get("id") for e in entries]
        default, timeout = boot.get("default"), boot.get("timeout")
        if default not in ids:
            bad.append(f"boot.default={default!r} not in menu ids {ids!r}")
        if not isinstance(timeout, int) or timeout <= 0:
            bad.append(f"boot.timeout={timeout!r} must be positive")

        chosen = next((e for e in entries if e.get("id") == default and e.get("type") == "xnu"), None)
        args = (chosen or {}).get("args") or ""
        if not args:
            bad.append("no xnu boot entry with args")
        else:
            if len(args.encode("ascii", "replace")) >= 1024:
                bad.append(f"boot-args length {len(args)} B >= 1024 B hard limit")
            for need in REQUIRED_ARGS:
                if need not in args:
                    bad.append(f"args missing {need!r}")
            if f"houji-round={a.tag}" not in args:
                bad.append(f"args missing houji-round={a.tag}")
            m = re.search(r"houji-autoreboot=(\d+)", args)
            if not m:
                bad.append("args missing houji-autoreboot")
            elif int(m.group(1)) == 0 and not a.allow_no_autoreboot:
                bad.append("houji-autoreboot=0 requires --allow-no-autoreboot")

        if a.kernel_size and payload:
            from pyfatfs.PyFatFS import PyFatFS
            with PyFatFS(a.image, offset=payload["offset"], read_only=True, preserve_case=True) as fs:
                packed = fs.readbytes("/EFI/UniXNU/Payloads/kernel.macho")
            packed_sha = hashlib.sha256(packed).hexdigest()
            print(f"payload kernel size={len(packed)} sha256={packed_sha}")
            if len(packed) != a.kernel_size:
                bad.append(f"payload kernel size {len(packed)} != expected {a.kernel_size}")
            elif a.kernel_sha256 and packed_sha != a.kernel_sha256.lower():
                bad.append(f"payload kernel sha256 {packed_sha[:16]} != expected {a.kernel_sha256[:16]}")
        elif not a.kernel_size:
            bad.append("no kernel size recorded in sidecar")

        print(f"image={os.path.basename(a.image)} size={size} ids={ids!r} default={default!r} timeout={timeout!r}")
        if bad:
            for item in bad:
                print(f"  REJECT: {item}")
            print(f"IMAGE_REJECT {len(bad)} problem(s)")
            return 1
        print(f"IMAGE_OK tag={a.tag}")
        return 0
    finally:
        blob.close()


if __name__ == "__main__":
    raise SystemExit(main())
