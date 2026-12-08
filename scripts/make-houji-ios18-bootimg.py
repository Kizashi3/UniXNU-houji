#!/usr/bin/env python3
"""Assemble a Xiaomi 14 (houji) RAM-bootable Android boot.img v0 for iOS 18 arm64e.

Matches the real-silicon verified houji v0 layout:
  kernel  = gzip(bootshim.bin + SILICIUM_UEFI-arm64e.fd) + houji.dtb  @ 0x10008000
  ramdisk = 176 MiB HOUJIXNU FAT32 (CRC32 0x0525501f)                 @ 0xa8000000
  tags    = 0x10000100, page_size = 2048
  FAT32   = /EFI/UniXNU/unixnu.toml + /EFI/UniXNU/Payloads/kernel.macho{,.adt,.trustcache,.vroot,.gpuaddon}
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import importlib.util
import os
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

_crc_path = Path(__file__).resolve().parent / "fix-houji-payload-crc.py"
_spec = importlib.util.spec_from_file_location("fix_houji_payload_crc", _crc_path)
assert _spec and _spec.loader
_crc_mod = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(_crc_mod)
EXPECTED_SIZE = _crc_mod.EXPECTED_SIZE
EXPECTED_CRC = _crc_mod.EXPECTED_CRC
SERIAL_OFFSET = _crc_mod.SERIAL_OFFSET
solve_serial = _crc_mod.solve_serial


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


def ensure_adt_memory_map_props(adt_bytes: bytes, names: list[str]) -> bytes:
    if not names:
        return adt_bytes
    def parse(buf, pos):
        np, nc = struct.unpack_from("<II", buf, pos); pos += 8
        props = []
        for _ in range(np):
            nm = buf[pos:pos+32].split(b"\0", 1)[0].decode("ascii")
            pl = struct.unpack_from("<I", buf, pos+32)[0]
            val = buf[pos+36:pos+36+pl]
            props.append([nm, pl, val])
            pos += 36 + ((pl + 3) & ~3)
        children = []
        for _ in range(nc):
            c, pos = parse(buf, pos)
            children.append(c)
        return {"props": props, "children": children}, pos
    def ser(node):
        out = bytearray(struct.pack("<II", len(node["props"]), len(node["children"])))
        for nm, pl, val in node["props"]:
            out += nm.encode("ascii")[:32].ljust(32, b"\0") + struct.pack("<I", pl) + val + b"\0" * ((-len(val)) & 3)
        for c in node["children"]:
            out += ser(c)
        return bytes(out)
    root, _ = parse(adt_bytes, 0)
    chosen = next(c for c in root["children"] if any(k == "name" and v.rstrip(b"\0") == b"chosen" for k, _, v in c["props"]))
    mmap = next(c for c in chosen["children"] if any(k == "name" and v.rstrip(b"\0") == b"memory-map" for k, _, v in c["props"]))
    existing = {k for k, _, _ in mmap["props"]}
    for nm in names:
        if nm not in existing:
            mmap["props"].append([nm, 16, bytes(16)])
            existing.add(nm)
    return ser(root)


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bootshim", type=Path, required=True)
    p.add_argument("--fd", type=Path, required=True, help="SILICIUM_UEFI-arm64e.fd")
    p.add_argument("--dtb", type=Path, required=True, help="houji.dtb")
    p.add_argument("--kernel", type=Path, required=True, help="prelinked iOS 18 arm64e kernel.macho")
    p.add_argument("--adt", type=Path, required=True, help="houji D73AP ADT -> Payloads/kernel.macho.adt")
    p.add_argument("--trust-cache", type=Path, default=None, help="v2 TrustCache bundle -> Payloads/kernel.macho.trustcache")
    p.add_argument("--root-policies", type=Path, default=None, help="VROOTB01 bundle -> Payloads/kernel.macho.vroot")
    p.add_argument("--gpu-addon", type=Path, default=None, help="NGPUADD2 bundle -> Payloads/kernel.macho.gpuaddon")
    p.add_argument("--data-ramdisk", type=Path, default=None)
    p.add_argument("--args", default="-v debug=0x14e cpus=8 smp=1 smp-gic=1 armcpu-self-ipi=1 wdt=-1 amfi_get_out_of_my_way=1 cs_integrity_skip=1 cs_blob_lax=1 serial=3")
    p.add_argument("--ui-title", default="Xiaomi 14 (houji) - iOS 18.6.2 (22G100 arm64e)")
    p.add_argument("--title", default="iOS 18.6.2 (22G100 arm64e)")
    p.add_argument("--timeout", type=int, default=5)
    p.add_argument("-o", "--output", type=Path, required=True)
    args = p.parse_args()

    with tempfile.TemporaryDirectory(prefix="houji-ios18-img-") as td:
        td_p = Path(td)
        fat = td_p / "payload.fat"
        env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
        sectors = EXPECTED_SIZE // 512
        subprocess.run(["mformat", "-C", "-F", "-T", str(sectors), "-v", "HOUJIXNU", "-i", str(fat), "::"], env=env, check=True)
        for d in ("::/EFI", "::/EFI/UniXNU", "::/EFI/UniXNU/Payloads"):
            subprocess.run(["mmd", "-i", str(fat), d], env=env, check=True)

        subprocess.run(["mcopy", "-i", str(fat), str(args.kernel), "::/EFI/UniXNU/Payloads/kernel.macho"], env=env, check=True)
        extra_mmap = []
        if args.data_ramdisk:
            extra_mmap.append("PackedRAMDisk")
        if args.gpu_addon:
            extra_mmap.append("GpuAddon")
        adt_out = td_p / "kernel.macho.adt"
        adt_out.write_bytes(ensure_adt_memory_map_props(args.adt.read_bytes(), extra_mmap))
        subprocess.run(["mcopy", "-i", str(fat), str(adt_out), "::/EFI/UniXNU/Payloads/kernel.macho.adt"], env=env, check=True)
        if args.trust_cache:
            subprocess.run(["mcopy", "-i", str(fat), str(args.trust_cache), "::/EFI/UniXNU/Payloads/kernel.macho.trustcache"], env=env, check=True)
        if args.root_policies:
            subprocess.run(["mcopy", "-i", str(fat), str(args.root_policies), "::/EFI/UniXNU/Payloads/kernel.macho.vroot"], env=env, check=True)
        if args.gpu_addon:
            subprocess.run(["mcopy", "-i", str(fat), str(args.gpu_addon), "::/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"], env=env, check=True)

        lines = [
            "version = 1",
            "[boot]",
            f"timeout = {args.timeout}",
            'default = "ios18"',
            "rotate = 0",
            "fallback_timeout = 0",
            "[kits]",
            "autoload = false",
            "[ui]",
            f'title = "{args.ui_title}"',
            "[[entry]]",
            'id = "ios18"',
            f'title = "{args.title}"',
            'type = "xnu"',
            'path = "Payloads/kernel.macho"',
            f'args = "{args.args}"',
        ]
        if args.data_ramdisk:
            subprocess.run(["mcopy", "-i", str(fat), str(args.data_ramdisk), "::/EFI/UniXNU/Payloads/data.dmg"], env=env, check=True)
            lines.append('ramdisk = "Payloads/data.dmg"')

        lines.extend([
            "",
            "[[entry]]",
            'id = "reset"',
            'title = "Reboot"',
            'type = "action"',
            'action = "reset"',
            "",
            "[[entry]]",
            'id = "shutdown"',
            'title = "Shutdown"',
            'type = "action"',
            'action = "shutdown"',
        ])

        cfg = td_p / "unixnu.toml"
        cfg.write_text("\n".join(lines) + "\n")
        subprocess.run(["mcopy", "-i", str(fat), str(cfg), "::/EFI/UniXNU/unixnu.toml"], env=env, check=True)

        # Print FAT directory contents for verification
        subprocess.run(["mdir", "-/", "-i", str(fat), "::"], env=env, check=True)

        ramdisk = bytearray(fat.read_bytes())
        assert len(ramdisk) == EXPECTED_SIZE
        serial = solve_serial(ramdisk, EXPECTED_CRC)
        struct.pack_into("<I", ramdisk, SERIAL_OFFSET, serial)
        assert (zlib.crc32(ramdisk) & 0xFFFFFFFF) == EXPECTED_CRC

    uefi_gz = gzip.compress(args.bootshim.read_bytes() + args.fd.read_bytes(), compresslevel=9, mtime=0)
    uefi_kernel = uefi_gz + args.dtb.read_bytes()
    bootimg = pack_bootimg_v0(uefi_kernel, bytes(ramdisk))
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(bootimg)
    print(f"PASS: {args.output} ({len(bootimg)} B, ksz={len(uefi_kernel)}, rsz={len(ramdisk)}) sha256={hashlib.sha256(bootimg).hexdigest()} timeout={args.timeout}s")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
