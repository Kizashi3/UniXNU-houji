#!/usr/bin/env python3
"""Assemble a complete Xiaomi 14 (houji) Android boot image from scratch.

Builds a fresh FAT32 payload volume (`HOUJIXNU`), populates all UEFI/DarwinBoot
and XNU payload files (no pre-existing `--base-image` required), renders
`configs/unixnu.toml.template`, packs the Android v0 boot image
(`gzip(BootShim + SILICIUM_UEFI.fd) + houji.dtb` + FAT payload), optionally
adjusts the FAT volume serial via GF(2) CRC32 (`scripts/fix-payload-crc.py`),
and runs the `scripts/verify-boot-image.py` host gate.

Host dependencies: mtools (`mformat`, `mmd`, `mcopy`) and Python 3.11+ (`pyfatfs` for verify).
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
import zlib
from pathlib import Path

SCRIPTS_DIR = Path(__file__).resolve().parent
DEFAULT_TEMPLATE = SCRIPTS_DIR.parent / "configs" / "unixnu.toml.template"


def align(val: int, page: int) -> int:
    return (val + page - 1) // page * page


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def render_unixnu_toml(
    template_path: Path,
    tag: str,
    keep_alive: bool,
    autoreboot: int | None,
    gpu_prime: int,
    extra_args: list[str],
) -> tuple[bytes, str]:
    text = template_path.read_text(encoding="utf-8")
    ar = "0" if keep_alive else str(autoreboot if autoreboot is not None else 360)
    rendered = (
        text.replace("__HOUJI_ROUND__", tag)
        .replace("__HOUJI_AUTOREBOOT__", ar)
        .replace("__GPU_PRIME__", str(gpu_prime))
    )
    cfg = tomllib.loads(rendered)
    args_str = cfg["entry"][0]["args"]
    if extra_args:
        tokens = args_str.split()
        override_keys = {t.split("=", 1)[0] for t in extra_args if "=" in t}
        kept = [t for t in tokens if not ("=" in t and t.split("=", 1)[0] in override_keys)]
        kept.extend(extra_args)
        new_args = " ".join(kept)
        rendered = rendered.replace(f'args = "{args_str}"', f'args = "{new_args}"', 1)
        args_str = new_args
    if len(args_str.encode("ascii")) >= 1024:
        raise ValueError(f"Rendered boot-args length {len(args_str)} B >= 1024 B hard limit")
    # Re-validate final TOML
    tomllib.loads(rendered)
    return rendered.encode("utf-8"), args_str


def create_fat_payload(
    out_fat: Path,
    size_mib: int,
    label: str,
    files_map: list[tuple[str, Path]],
) -> None:
    for tool in ("mformat", "mmd", "mcopy"):
        if not shutil.which(tool):
            raise SystemExit(f"Required mtools binary not found in PATH: {tool} (install mtools)")
    size_bytes = size_mib << 20
    with out_fat.open("wb") as f:
        f.truncate(size_bytes)
    mtools_env = {**os.environ, "MTOOLS_SKIP_CHECK": "1"}
    subprocess.run(["mformat", "-i", str(out_fat), "-F", "-v", label[:11], "::"], env=mtools_env, check=True)
    dirs_created: set[str] = set()
    for dst_rel, src_path in files_map:
        parts = [p for p in dst_rel.strip("/").split("/")[:-1] if p]
        cur = ""
        for p in parts:
            cur = f"{cur}/{p}"
            if cur not in dirs_created:
                subprocess.run(["mmd", "-i", str(out_fat), f"::{cur}"], env=mtools_env, check=True)
                dirs_created.add(cur)
        subprocess.run(["mcopy", "-i", str(out_fat), "-o", str(src_path), f"::{dst_rel}"], env=mtools_env, check=True)


def build_android_v0(
    kernel: bytes,
    ramdisk: bytes,
    *,
    kernel_addr: int = 0x00008000,
    ramdisk_addr: int = 0x01000000,
    second_addr: int = 0x00F00000,
    tags_addr: int = 0x00000100,
    page_size: int = 2048,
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
    ap.add_argument("--bootshim", type=Path, required=True, help="352-byte ARM64 BootShim.bin")
    ap.add_argument("--uefi-fd", type=Path, required=True, help="Compiled Mu-Silicium houji SILICIUM_UEFI.fd (0x300000 B)")
    ap.add_argument("--dtb", type=Path, required=True, help="Xiaomi 14 stock houji.dtb")
    ap.add_argument("--bootaa64", type=Path, required=True, help="UniXNU BOOTAA64.EFI")
    ap.add_argument("--darwinboot", type=Path, required=True, help="UniXNU DarwinBoot.efi (with HoujiWifiBindAdt)")
    ap.add_argument("--kernel", type=Path, required=True, help="Staged XNU kernel.macho (with APFS/SMP/Edge/__WIFI_FW)")
    ap.add_argument("--adt", type=Path, required=True, help="Full houji ADT from scripts/make-houji-adt.py --mode full")
    ap.add_argument("--trustcache", type=Path, required=True, help="TrustCache bundle from scripts/build-houji-trustcache.py")
    ap.add_argument("--gpuaddon", type=Path, required=True, help="Userland houji-m2v2303.gpuaddon (NGPUADD2)")
    ap.add_argument("--scratch-apfs", type=Path, default=None, help="Optional scratch-apfs.raw")
    ap.add_argument("--config-template", type=Path, default=DEFAULT_TEMPLATE)
    ap.add_argument("--payload-mib", type=int, default=176, help="FAT payload volume size in MiB (default: 176)")
    ap.add_argument("--volume-label", default="HOUJIXNU")
    ap.add_argument("--payload-crc", default="", help="Optional UEFI HoujiInitrdDxe pinned CRC32 hex (e.g. 0525501f)")
    ap.add_argument("--tag", required=True, help="houji-round=<tag> identifier")
    ap.add_argument("--keep-alive", action="store_true", help="Set houji-autoreboot=0")
    ap.add_argument("--autoreboot", type=int, default=None)
    ap.add_argument("--gpu-prime", type=int, default=0, choices=(0, 1))
    ap.add_argument("--extra-boot-arg", action="append", default=[])
    ap.add_argument("--output", type=Path, required=True)
    ap.add_argument("--skip-verify", action="store_true")
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    if not args.force and args.output.exists():
        raise FileExistsError(args.output)

    shim = args.bootshim.read_bytes()
    fd = args.uefi_fd.read_bytes()
    dtb = args.dtb.read_bytes()
    if len(shim) != 352 or shim[0x38:0x3C] != b"ARM\x64":
        raise SystemExit("Invalid 352-byte ARM64 BootShim (missing ARM\\x64 magic at +0x38)")
    if len(fd) != 0x300000:
        raise SystemExit(f"Unexpected SILICIUM_UEFI.fd size {len(fd):#x} (expected 0x300000)")

    cfg_bytes, rendered_args = render_unixnu_toml(
        args.config_template, args.tag, args.keep_alive, args.autoreboot, args.gpu_prime, args.extra_boot_arg
    )
    print(f"[1/4] Rendered unixnu.toml: boot-args={len(rendered_args)} B (< 1024 B)")

    with tempfile.TemporaryDirectory(prefix="houji-bootimg-") as td_str:
        td = Path(td_str)
        cfg_file = td / "unixnu.toml"
        cfg_file.write_bytes(cfg_bytes)
        fat_file = td / "payload.fat"

        files_map = [
            ("/EFI/BOOT/BOOTAA64.EFI", args.bootaa64),
            ("/EFI/UniXNU/unixnu.toml", cfg_file),
            ("/EFI/UniXNU/Payloads/DarwinBoot.efi", args.darwinboot),
            ("/EFI/UniXNU/Payloads/kernel.macho", args.kernel),
            ("/EFI/UniXNU/Payloads/kernel.macho.adt", args.adt),
            ("/EFI/UniXNU/Payloads/kernel.macho.trustcache", args.trustcache),
            ("/EFI/UniXNU/Payloads/kernel.macho.gpuaddon", args.gpuaddon),
        ]
        if args.scratch_apfs:
            files_map.append(("/EFI/UniXNU/Payloads/scratch-apfs.raw", args.scratch_apfs))

        print(f"[2/4] Formatting {args.payload_mib} MiB FAT32 payload ({args.volume_label})...")
        create_fat_payload(fat_file, args.payload_mib, args.volume_label, files_map)
        ramdisk = fat_file.read_bytes()
        crc = zlib.crc32(ramdisk) & 0xFFFFFFFF

        print("[3/4] Packing Android v0 boot image (gzip(BootShim+FD)+DTB + FAT payload)...")
        uefi_kernel = gzip.compress(shim + fd, mtime=0) + dtb
        bootimg = build_android_v0(uefi_kernel, ramdisk)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(bootimg)

        sidecar = args.output.with_suffix(".verify.json")
        report = {
            "tag": args.tag,
            "kernel_size": args.kernel.stat().st_size,
            "kernel_sha256": sha256_file(args.kernel),
            "adt_size": args.adt.stat().st_size,
            "adt_sha256": sha256_file(args.adt),
            "trustcache_size": args.trustcache.stat().st_size,
            "trustcache_sha256": sha256_file(args.trustcache),
            "gpuaddon_size": args.gpuaddon.stat().st_size,
            "gpuaddon_sha256": sha256_file(args.gpuaddon),
            "boot_args_length": len(rendered_args),
            "payload_crc32": f"{crc:08x}",
            "image_bytes": len(bootimg),
            "image_sha256": sha256_file(args.output),
        }
        sidecar.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

        if args.payload_crc:
            print(f"[4/4] Solving GF(2) FAT volume serial for CRC32={args.payload_crc}...")
            subprocess.run([
                sys.executable, str(SCRIPTS_DIR / "fix-payload-crc.py"),
                "--image", str(args.output), "--sidecar", str(sidecar), "--target", args.payload_crc,
            ], check=True)
        else:
            print(f"[4/4] Payload CRC32={crc:08x} (no --payload-crc pin override requested)")

        if not args.skip_verify:
            cmd = [
                sys.executable, str(SCRIPTS_DIR / "verify-boot-image.py"),
                "--image", str(args.output), "--tag", args.tag, "--sidecar", str(sidecar),
            ]
            if args.keep_alive:
                cmd.append("--allow-no-autoreboot")
            subprocess.run(cmd, check=True)

    print(f"[DONE] From-scratch boot image ready: {args.output} ({args.output.stat().st_size} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
