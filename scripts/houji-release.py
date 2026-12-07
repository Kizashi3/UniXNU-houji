#!/usr/bin/env python3
"""Xiaomi 14 (houji) UniXNU packaging pipeline implementing the standard 6-step release contract:

  step deps      -> resolve inputs, fetch Apple 20H392 small IPSW members & stock firmware
  step preflight -> validate board.toml, defconfig, platform seed, and host tools
  step patches   -> enumerate ordered XNU & m2v patch series (stops here on --check)
  step build     -> build/stage UEFI, kernel, userland, ADT, TrustCache, Wi-Fi pack
  step pack      -> assemble boot.img, payload.img, and staged kernel.macho
  step verify    -> enforce <1000 B cmdline & boot partition size, write/check package.manifest.json

All device settings come from `board.toml`. No copyrighted binaries or per-device seeds
are stored in the repository.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAX_COMMAND_LINE = 1000

IPSW_SMALL_MEMBERS = [
    "Firmware/all_flash/DeviceTree.d22ap.im4p",
    "Firmware/087-86698-044.dmg.trustcache",
    "Firmware/087-86593-047.dmg.trustcache",
]


def log(msg: str) -> None:
    print(f"unixnu: {msg}", flush=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while blk := f.read(4 * 1024 * 1024):
            h.update(blk)
    return h.hexdigest()


def git_rev(path: Path) -> str | None:
    if not path.is_dir():
        return None
    r = subprocess.run(["git", "-C", str(path), "rev-parse", "HEAD"], capture_output=True, text=True)
    return r.stdout.strip() if r.returncode == 0 else None


def resolve_os_profile(board: dict, requested: str | None) -> str:
    pkg = board.get("package", {})
    default_os = pkg.get("os_profile", "ios-16.7.16-20H392")
    if not requested or requested in ("16", "ios-16", "ios-16.7", default_os):
        return default_os
    known = sorted(pkg.get("defconfig", {}).keys())
    raise SystemExit(f"unixnu: --os {requested}: expected 16 or one of {', '.join(known)}")


def collect_patches(device: Path) -> list[str]:
    ordered: list[str] = []
    for sub in ("patches/xnu", "patches/m2v-phase2", "patches/uefi"):
        d = device / sub
        if d.is_dir():
            for p in sorted(d.glob("*.patch")):
                ordered.append(str(p.relative_to(device)).replace("\\", "/"))
    return ordered


def check_seed(seed: str | None, required: bool) -> str:
    if not seed:
        if required:
            raise SystemExit(
                "unixnu: missing platform seed. Set UNIXNU_UNIQUE_CHIP_ID or pass --unique-chip-id <8 hex digits>."
            )
        return ""
    s = seed.strip().lower().removeprefix("0x")
    if not re.fullmatch(r"[0-9a-f]{8}", s):
        raise SystemExit(f"unixnu: invalid UNIXNU_UNIQUE_CHIP_ID {seed!r}; expected 8 hex digits")
    return s


def extract_bootimg_parts(boot_img: Path, payload_out: Path) -> tuple[int, int]:
    """Extract the exact embedded FAT32 payload ramdisk slice out of Android v0 boot.img."""
    with boot_img.open("rb") as f:
        hdr = f.read(64)
        if hdr[:8] != b"ANDROID!":
            raise SystemExit(f"unixnu: {boot_img} is not a valid Android boot image")
        k_sz, _, p_sz, _, _, _, _, pg_sz = struct.unpack_from("<8I", hdr, 8)
        fat_offset = ((k_sz + pg_sz - 1) // pg_sz + 1) * pg_sz
        if fat_offset + p_sz != boot_img.stat().st_size:
            raise SystemExit(f"unixnu: unexpected boot.img layout ({fat_offset} + {p_sz} != {boot_img.stat().st_size})")
        f.seek(fat_offset)
        payload_out.parent.mkdir(parents=True, exist_ok=True)
        with payload_out.open("wb") as out_fp:
            rem = p_sz
            while rem > 0:
                blk = f.read(min(rem, 4 * 1024 * 1024))
                if not blk:
                    break
                out_fp.write(blk)
                rem -= len(blk)
    return fat_offset, p_sz


def read_kernel_and_cmdline_from_payload(payload_img: Path, kernel_out: Path) -> str:
    """Extract staged kernel.macho and exact kernel_args string from FAT32 payload."""
    from pyfatfs.PyFatFS import PyFatFS

    with PyFatFS(str(payload_img), read_only=True, preserve_case=True) as fat:
        kbytes = fat.readbytes("/EFI/UniXNU/Payloads/kernel.macho")
        cfg_text = fat.readbytes("/EFI/UniXNU/unixnu.toml").decode("utf-8")
    kernel_out.parent.mkdir(parents=True, exist_ok=True)
    kernel_out.write_bytes(kbytes)
    cfg = tomllib.loads(cfg_text)
    entries = cfg.get("entry") or cfg.get("entries") or []
    if entries and isinstance(entries[0], dict) and "args" in entries[0]:
        return str(entries[0]["args"])
    if "boot" in cfg and "args" in cfg["boot"]:
        return str(cfg["boot"]["args"])
    m = re.search(r'(?m)^args\s*=\s*"([^"]+)"', cfg_text)
    if not m:
        raise SystemExit("unixnu: could not parse kernel command line from EFI/UniXNU/unixnu.toml")
    return m.group(1)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("-D", "--device", type=Path, default=ROOT)
    ap.add_argument("--os", default=None, help="OS profile (16 or ios-16.7.16-20H392)")
    ap.add_argument("--no-deps", action="store_true", help="Skip deps fetching step")
    ap.add_argument("--check", action="store_true", help="Run deps/preflight/patches checks and stop before build")
    ap.add_argument("--uefi", type=Path, default=None, help="Path to Kizashi3/uefi-houji checkout")
    ap.add_argument("--uefi-out", type=Path, default=None, help="Prebuilt UEFI output directory (BootShim.bin, SILICIUM_UEFI.fd, DarwinBoot.efi, BOOTAA64.EFI)")
    ap.add_argument("--dtb", type=Path, default=None, help="Override houji.dtb path")
    ap.add_argument("--kernel", type=Path, default=None, help="Prebuilt raw XNU kernel.macho")
    ap.add_argument("--userland-dir", type=Path, default=None, help="Prebuilt m2v userland directory (houji-m2v2303.gpuaddon, cdhashes.json)")
    ap.add_argument("--unique-chip-id", default=os.environ.get("UNIXNU_UNIQUE_CHIP_ID"), help="Per-device 8-hex-digit platform seed")
    ap.add_argument("--tag", default=os.environ.get("HOUJI_RELEASE_TAG", "release"), help="houji-round tag")
    ap.add_argument("--out", type=Path, default=None, help="Output root directory (default: <device>/out)")
    ap.add_argument("--skip-firmware", action="store_true", help="Skip official Xiaomi 14 firmware download/extract (use existing .cache/firmware)")
    ap.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    device = args.device.resolve()
    board = tomllib.load((device / "board.toml").open("rb"))
    board_name = board["board"]["name"]
    os_profile = resolve_os_profile(board, args.os)
    pkg = board.get("package", {})
    config_name = pkg.get("defconfig", {}).get(os_profile) or board["kernel"]["defconfig"]
    out_root = (args.out or Path(os.environ.get("UNIXNU_OUT") or (device / "out"))).resolve()
    work = out_root / board_name / os_profile / config_name

    # ---- step deps ----
    log("step deps")
    ipsw_cache = device / ".cache/ipsw" / board["ipsw"]["build"]
    if args.no_deps or args.check:
        log("deps skipped (--no-deps/--check)")
    else:
        ipsw_url = board["ipsw"]["url"]
        missing_ipsw = [m for m in IPSW_SMALL_MEMBERS if not (ipsw_cache / Path(m).name).is_file()]
        if missing_ipsw:
            cmd = [
                sys.executable,
                str(device / "scripts/fetch-ipsw-members.py"),
                "--url",
                ipsw_url,
                "--out-dir",
                str(ipsw_cache),
            ]
            for m in IPSW_SMALL_MEMBERS:
                cmd += ["--member", m]
            subprocess.run(cmd, check=True)
        else:
            log(f"Apple {board['ipsw']['build']} small IPSW members already cached")

        if not args.skip_firmware:
            subprocess.run(
                [sys.executable, str(device / "scripts/download-houji-firmware.py"), "--device", str(device)],
                check=True,
            )
            subprocess.run(
                [
                    sys.executable,
                    str(device / "scripts/extract-houji-firmware.py"),
                    "--device",
                    str(device),
                    "--delete-archive",
                ],
                check=True,
            )

    # ---- step preflight ----
    log("step preflight")
    defconfig_path = device / "configs" / config_name
    if not defconfig_path.is_file():
        raise SystemExit(f"unixnu: missing defconfig: {defconfig_path}")
    seed = check_seed(args.unique_chip_id, required=not args.check)
    if args.uefi and not (args.uefi / "Platforms/Xiaomi/houjiPkg/houji.dsc").is_file():
        raise SystemExit(f"unixnu: --uefi {args.uefi} is not a uefi-houji checkout")
    log(f"board={board_name} os_profile={os_profile} config={config_name} seed={'set' if seed else 'unset(check)'}")

    # ---- step patches ----
    log("step patches")
    patch_order = collect_patches(device)
    for idx, rel in enumerate(patch_order, 1):
        log(f"patch {idx:02d} {rel}")
    if args.check:
        log(f"check done: {len(patch_order)} patches, configuration {config_name}, OS {os_profile}")
        return 0

    # ---- step build ----
    log("step build")
    work.mkdir(parents=True, exist_ok=True)
    stage_dir = work / "stage"
    stage_dir.mkdir(parents=True, exist_ok=True)

    # Ensure Apple small IPSW members exist even when --no-deps was passed on pack job
    missing_ipsw = [m for m in IPSW_SMALL_MEMBERS if not (ipsw_cache / Path(m).name).is_file()]
    if missing_ipsw:
        cmd = [
            sys.executable,
            str(device / "scripts/fetch-ipsw-members.py"),
            "--url",
            board["ipsw"]["url"],
            "--out-dir",
            str(ipsw_cache),
        ]
        for m in IPSW_SMALL_MEMBERS:
            cmd += ["--member", m]
        subprocess.run(cmd, check=True)

    # 1. UEFI artifacts
    uefi_out = args.uefi_out
    if uefi_out is None:
        if not args.uefi:
            raise SystemExit("unixnu: pass --uefi DIR (Kizashi3/uefi-houji checkout) or --uefi-out DIR")
        uefi_out = work / "uefi"
        subprocess.run(
            [
                sys.executable,
                str(device / "scripts/build-houji-uefi.py"),
                "--device",
                str(device),
                "--uefi",
                str(args.uefi),
                "--out-dir",
                str(uefi_out),
                "-j",
                str(args.jobs),
            ],
            check=True,
        )
    bootshim = uefi_out / "BootShim.bin"
    uefi_fd = uefi_out / "SILICIUM_UEFI.fd"
    darwinboot = uefi_out / "DarwinBoot.efi"
    bootaa64 = uefi_out / "BOOTAA64.EFI"
    for p in (bootshim, uefi_fd, darwinboot, bootaa64):
        if not p.is_file():
            raise SystemExit(f"unixnu: missing UEFI build output: {p}")

    # 2. Kernel & userland inputs
    if not args.kernel or not args.kernel.is_file():
        raise SystemExit(
            "unixnu: pass --kernel <path/to/kernel.macho> (built by .github/workflows/houji-kernel.yml or local macOS build)"
        )
    if not args.userland_dir or not (args.userland_dir / "houji-m2v2303.gpuaddon").is_file():
        raise SystemExit(
            "unixnu: pass --userland-dir <dir> containing houji-m2v2303.gpuaddon and cdhashes.json "
            "(built by .github/workflows/houji-m2v-userland.yml)"
        )

    dtb_path = (args.dtb or (device / board.get("bootimg", {}).get("dtb", "build/houji/houji.dtb"))).resolve()
    if not dtb_path.is_file():
        raise SystemExit(f"unixnu: missing board DTB: {dtb_path}")

    # 3. Full Xiaomi 14 ADT with per-device UNIXNU_UNIQUE_CHIP_ID
    adt_path = stage_dir / "houji.adt"
    d22_dt = ipsw_cache / "DeviceTree.d22ap.im4p"
    adt_cfg = board.get("payload", {}).get("adt", {})
    subprocess.run(
        [
            sys.executable,
            str(device / "scripts/make-houji-adt.py"),
            "--mode",
            "full",
            "--apple-devicetree",
            str(d22_dt),
            "--dram-size",
            str(board["payload"].get("dram_size", "0x200000000")),
            "--owned-memory-size",
            str(adt_cfg.get("owned_memory_size", "0x200000000")),
            "--cpu-count",
            "8",
            "--unique-chip-id",
            f"0x{seed}",
            "--trust-cache",
            "--output",
            str(adt_path),
        ],
        check=True,
    )

    # 4. Base Apple TrustCache (Static + SystemOS; package-houji-m2v-image.py appends AppOS + m2v cdhashes)
    base_tc = stage_dir / "base-apple.trustcache"
    subprocess.run(
        [
            sys.executable,
            str(device / "scripts/build-houji-trustcache.py"),
            "--module",
            str(ipsw_cache / "087-86698-044.dmg.trustcache"),
            "--module",
            str(ipsw_cache / "087-86593-047.dmg.trustcache"),
            "--out",
            str(base_tc),
        ],
        check=True,
    )

    # 5. WCN7850 runtime firmware pack (GWFWPK1)
    wifi_fw_dir = device / ".cache/firmware/wifi"
    gwfw_dir = stage_dir / "wifi-pack"
    subprocess.run(
        [sys.executable, str(device / "scripts/make-houji-wifi-runtime-pack.py"), str(wifi_fw_dir), str(gwfw_dir)],
        check=True,
    )
    gwfw_path = gwfw_dir / "houji-wcn7850.gwfw"
    if not gwfw_path.is_file():
        raise SystemExit(f"unixnu: expected {gwfw_path} from make-houji-wifi-runtime-pack.py")

    # ---- step pack ----
    log("step pack")
    boot_dir = work / "boot"
    payload_dir = work / "payload"
    kernel_dir = work / "kernel"
    for d in (boot_dir, payload_dir, kernel_dir):
        d.mkdir(parents=True, exist_ok=True)

    payload_crc = str(board.get("bootimg", {}).get("payload_crc32", "0x0525501f")).lower().removeprefix("0x")
    vol_label = str(board["payload"].get("volume", "HOUJIXNU"))
    size_mib = int(board["payload"].get("size_mib", 176))
    cfg_template = device / board["payload"].get("config_template", "configs/unixnu.toml.template")

    base_img = stage_dir / "base-unpatched.img"
    subprocess.run(
        [
            sys.executable,
            str(device / "scripts/build-houji-bootimg.py"),
            "--bootshim",
            str(bootshim),
            "--uefi-fd",
            str(uefi_fd),
            "--dtb",
            str(dtb_path),
            "--bootaa64",
            str(bootaa64),
            "--darwinboot",
            str(darwinboot),
            "--kernel",
            str(args.kernel),
            "--adt",
            str(adt_path),
            "--trustcache",
            str(base_tc),
            "--gpuaddon",
            str(args.userland_dir / "houji-m2v2303.gpuaddon"),
            "--config-template",
            str(cfg_template),
            "--payload-mib",
            str(size_mib),
            "--volume-label",
            vol_label,
            "--payload-crc",
            payload_crc,
            "--tag",
            args.tag,
            "--keep-alive",
            "--output",
            str(base_img),
            "--skip-verify",
            "--force",
        ],
        check=True,
    )

    # Final production staging: 2-site APFS, symbolic 8-core SMP, symbolic edge-latch hook,
    # __WIFI_FW embed, TrustCache merge (AppOS + m2v cdhashes), GF(2) CRC32, verify-boot-image.py!
    k_run_dir = stage_dir / "kernel-run"
    k_run_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.kernel, k_run_dir / "kernel.macho")

    boot_img = boot_dir / "boot.img"
    subprocess.run(
        [
            sys.executable,
            str(device / "scripts/package-houji-m2v-image.py"),
            "--kernel-run-dir",
            str(k_run_dir),
            "--userland-dir",
            str(args.userland_dir),
            "--base-image",
            str(base_img),
            "--adt",
            str(adt_path),
            "--fw-pack",
            str(gwfw_path),
            "--payload-crc",
            payload_crc,
            "--config-template",
            str(cfg_template),
            "--output-image",
            str(boot_img),
            "--tag",
            args.tag,
            "--keep-alive",
            "--force",
        ],
        check=True,
    )

    payload_img = payload_dir / "payload.img"
    kernel_macho = kernel_dir / "kernel.macho"
    extract_bootimg_parts(boot_img, payload_img)
    cmdline = read_kernel_and_cmdline_from_payload(payload_img, kernel_macho)

    # ---- step verify ----
    log("step verify")
    files = {
        "boot.img": boot_img,
        "payload.img": payload_img,
        "kernel.macho": kernel_macho,
    }
    if len(cmdline) >= MAX_COMMAND_LINE:
        raise SystemExit(f"unixnu: kernel command line is {len(cmdline)} bytes; the limit is {MAX_COMMAND_LINE - 1}")
    max_boot = pkg.get("boot_partition_bytes")
    if max_boot and boot_img.stat().st_size > int(max_boot):
        raise SystemExit(f"unixnu: boot.img is {boot_img.stat().st_size} bytes; boot_partition_bytes is {max_boot}")

    revisions = {
        "device:houji": git_rev(device),
    }
    if args.uefi:
        revisions["uefi:houji"] = git_rev(args.uefi)

    manifest_data = {
        "device": board_name,
        "os_profile": os_profile,
        "configuration": config_name,
        "revisions": revisions,
        "patches": patch_order,
        "kernel_command_line": cmdline,
        "kernel_command_line_bytes": len(cmdline),
        "payload_crc32": f"0x{payload_crc}",
        "outputs": {
            name: {"bytes": path.stat().st_size, "sha256": sha256_file(path)} for name, path in files.items()
        },
    }
    manifest_path = work / "package.manifest.json"
    manifest_path.write_text(json.dumps(manifest_data, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    # Round-trip verification against written manifest
    recorded = json.loads(manifest_path.read_text(encoding="utf-8"))
    for name, path in files.items():
        if not path.is_file():
            raise SystemExit(f"unixnu: output missing: {name} ({path})")
        got_sha = sha256_file(path)
        if got_sha != recorded["outputs"][name]["sha256"]:
            raise SystemExit(f"unixnu: {name} differs from package.manifest.json")
        log(f"{name}: {path.stat().st_size} bytes sha256 {got_sha}")
    log(f"kernel command line: {len(cmdline)} bytes (limit {MAX_COMMAND_LINE - 1})")
    log(f"manifest {manifest_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
