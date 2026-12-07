#!/usr/bin/env python3
"""Cross-platform (macOS + Linux) EDK II + BootShim builder for Kizashi3/uefi-houji.

Builds:
  - BootShim.bin (352 B ARM64 relocation + cache-maintenance shim)
  - SILICIUM_UEFI.fd (0x300000 B compressed UEFI firmware volume)
  - DarwinBoot.efi (with HoujiWifiBindAdt + GpuPowerAdt handoff)
  - BOOTAA64.EFI (copied from UniXNU.efi)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def resolve_clang_bin(work_dir: Path, explicit: str | None = None) -> Path:
    """Create a unified CLANG_BIN directory containing clang, lld-link, llvm-lib, llvm-rc, llvm-nm, llvm-objcopy."""
    if explicit:
        p = Path(explicit).resolve()
        if (p / "clang").is_file() and (p / "lld-link").is_file():
            return p

    search_dirs = [
        Path(d)
        for d in (
            "/opt/homebrew/opt/llvm/bin",
            "/opt/homebrew/opt/lld/bin",
            "/usr/local/opt/llvm/bin",
            "/usr/local/opt/lld/bin",
            "/usr/lib/llvm-21/bin",
            "/usr/lib/llvm-20/bin",
            "/usr/lib/llvm-19/bin",
            "/usr/lib/llvm-18/bin",
            "/usr/bin",
        )
        if Path(d).is_dir()
    ]
    for env_d in os.environ.get("PATH", "").split(os.pathsep):
        if env_d and Path(env_d).is_dir():
            search_dirs.append(Path(env_d))

    required = ("clang", "clang++", "lld-link", "llvm-lib", "llvm-rc", "llvm-objcopy", "llvm-nm")
    optional = ("llvm-ar", "llvm-mt", "ld.lld")
    tc_dir = work_dir / "toolchain-bin"
    tc_dir.mkdir(parents=True, exist_ok=True)

    missing = []
    for name in required + optional:
        found = None
        for d in search_dirs:
            cand = d / name
            if cand.is_file() and os.access(cand, os.X_OK):
                found = cand
                break
        if found:
            link = tc_dir / name
            if link.is_symlink() or link.exists():
                link.unlink()
            link.symlink_to(found)
        elif name in required:
            missing.append(name)

    if missing:
        raise SystemExit(
            f"Missing LLVM/LLD tools for EDK II CLANGPDB build: {', '.join(missing)}. "
            "On macOS run: brew install llvm lld"
        )
    return tc_dir


def compile_bootshim(uefi: Path, base: int, size: int, requires_header: bool, clang_dir: Path, out_bin: Path) -> bytes:
    src = uefi / "BootShim/BootShim.S"
    if not src.is_file():
        raise SystemExit(f"Missing {src}")
    obj = out_bin.with_suffix(".o")
    subprocess.run(
        [
            str(clang_dir / "clang"),
            "--target=aarch64-none-elf",
            "-c",
            f"-DFD_BASE={base:#x}",
            f"-DFD_SIZE={size:#x}",
            f"-DREQUIRES_KERNEL_HEADER={int(requires_header)}",
            str(src),
            "-o",
            str(obj),
        ],
        check=True,
    )
    subprocess.run([str(clang_dir / "llvm-objcopy"), "-O", "binary", str(obj), str(out_bin)], check=True)
    shim = out_bin.read_bytes()
    syms = subprocess.run([str(clang_dir / "llvm-nm"), "-n", str(obj)], check=True, capture_output=True, text=True).stdout
    payload_off = next((int(line.split()[0], 16) for line in syms.splitlines() if line.endswith(" _Payload")), None)
    if payload_off != len(shim):
        raise SystemExit(f"BootShim _Payload offset {payload_off} != binary length {len(shim)}")
    if requires_header and shim[56:60] != b"ARM\x64":
        raise SystemExit("BootShim missing ARM64 kernel header magic")
    obj.unlink(missing_ok=True)
    print(f"[OK] BootShim.bin: {len(shim)} B sha256={hashlib.sha256(shim).hexdigest()[:16]}...")
    return shim


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--device", type=Path, default=Path(os.environ.get("UNIXNU_DEVICE") or ROOT))
    ap.add_argument("--uefi", type=Path, required=True, help="Path to Kizashi3/uefi-houji checkout")
    ap.add_argument("--out-dir", type=Path, required=True, help="Destination directory for built UEFI artifacts")
    ap.add_argument("--target", choices=("DEBUG", "RELEASE"), default="DEBUG")
    ap.add_argument("--jobs", "-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--clang-bin", default=os.environ.get("CLANG_BIN"))
    ap.add_argument("--skip-import", action="store_true", help="Skip import-houji-uefi.py (assume Binaries/houji staged)")
    args = ap.parse_args()

    device = args.device.resolve()
    uefi = args.uefi.resolve()
    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    board = tomllib.load((device / "board.toml").open("rb"))
    fw = board["firmware"]
    cfg_path = uefi / "Resources/Configs" / f"{fw['config']}.toml"
    cfg = tomllib.load(cfg_path.open("rb"))
    fd_base = int(cfg["uefi_fd"]["base"])
    fd_size = int(cfg["uefi_fd"]["size"])
    req_hdr = bool(cfg.get("boot_shim", {}).get("requires_kernel_header", True))

    if not args.skip_import:
        subprocess.run(
            ["python3", str(device / "scripts/import-houji-uefi.py"), "--device", str(device), "--uefi", str(uefi)],
            check=True,
        )

    edk2 = uefi / "Mu_Basecore"
    if not (edk2 / "MdePkg/MdePkg.dec").is_file():
        raise SystemExit(f"Mu_Basecore submodule missing in {uefi}; run: git submodule update --init --recursive")

    clang_dir = resolve_clang_bin(out_dir, args.clang_bin)
    compile_bootshim(uefi, fd_base, fd_size, req_hdr, clang_dir, out_dir / "BootShim.bin")

    tools = edk2 / "BaseTools"
    if not (tools / "Source/C/bin/GenFw").is_file():
        print(f"[INFO] Building EDK II BaseTools (-j{args.jobs})...", flush=True)
        subprocess.run(["make", "-C", str(tools / "Source/C"), f"-j{args.jobs}"], check=True)

    conf = out_dir / "edk2-conf"
    conf.mkdir(parents=True, exist_ok=True)
    for name in ("target", "tools_def", "build_rule"):
        shutil.copy2(tools / "Conf" / f"{name}.template", conf / f"{name}.txt")

    packages = os.pathsep.join(
        str(p)
        for p in (
            uefi,
            uefi / "Platforms/Xiaomi",
            uefi / "Common/Mu",
            uefi / "Common/Mu_OEM_Sample",
            edk2,
            uefi / "Silicon/Qualcomm",
            uefi / "Silicon/Silicium",
            uefi / "Silicium-ACPI",
            uefi / "Silicium-ACPI/Platforms/Xiaomi",
            uefi / "Silicium-ACPI/Silicon/Qualcomm",
        )
    )

    sde = subprocess.run(["git", "-C", str(uefi), "log", "-1", "--format=%ct"], capture_output=True, text=True).stdout.strip() or "1793450499"
    env = dict(os.environ)
    env.update(
        {
            "WORKSPACE": str(uefi),
            "PACKAGES_PATH": packages,
            "EDK_TOOLS_PATH": str(tools),
            "CONF_PATH": str(conf),
            "CLANG_BIN": str(clang_dir) + os.sep,
            "PYTHON_COMMAND": shutil.which("python3") or "python3",
            "PYTHONPATH": str(tools / "Source/Python"),
            "SOURCE_DATE_EPOCH": sde,
            "PATH": os.pathsep.join(
                [
                    str(tools / "BinWrappers/PosixLike"),
                    str(tools / "Source/C/bin"),
                    str(clang_dir),
                    os.environ.get("PATH", ""),
                ]
            ),
        }
    )

    applied: list[Path] = []
    try:
        for rel_patch in fw.get("patches", []):
            p = uefi / rel_patch
            subprocess.run(["git", "-C", str(edk2), "apply", "--check", str(p)], check=True)
            subprocess.run(["git", "-C", str(edk2), "apply", str(p)], check=True)
            applied.append(p)
            print(f"[OK] Applied {rel_patch} to Mu_Basecore", flush=True)

        defines = {
            "FD_BASE": hex(fd_base),
            "FD_SIZE": hex(fd_size),
            "FD_BLOCKS": hex(fd_size // 0x1000),
        }
        defines.update({k: str(v) for k, v in fw.get("defines", {}).items()})

        cmd = [
            env["PYTHON_COMMAND"],
            str(tools / "Source/Python/build/build.py"),
            "-p",
            fw["dsc"],
            "-a",
            "AARCH64",
            "-b",
            args.target,
            "-t",
            "CLANGPDB",
            "-n",
            str(args.jobs),
        ]
        for k, v in defines.items():
            cmd += ["-D", f"{k}={v}"]

        log_path = out_dir / "uefi-build.log"
        print(f"[INFO] Building {fw['dsc']} ({args.target}_CLANGPDB)...", flush=True)
        with log_path.open("w", encoding="utf-8") as lf:
            r = subprocess.run(cmd, cwd=uefi, env=env, stdout=lf, stderr=subprocess.STDOUT)
        if r.returncode != 0:
            tail = log_path.read_text(errors="replace").splitlines()[-80:]
            print("\n".join(tail))
            raise SystemExit(f"EDK II build failed (rc={r.returncode}); see {log_path}")
    finally:
        for p in reversed(applied):
            subprocess.run(["git", "-C", str(edk2), "apply", "--reverse", str(p)], check=False)

    fd_src = uefi / fw["fd"].format(target=args.target)
    if not fd_src.is_file() or fd_src.stat().st_size != fd_size:
        raise SystemExit(f"Expected {fd_size:#x}-byte FD at {fd_src}")

    out_base = uefi / f"Build/houjiPkg/{args.target}_CLANGPDB/AARCH64"
    darwinboot_src = out_base / "UniXNUPkg/Driver/DarwinBoot/DarwinBoot/OUTPUT/DarwinBoot.efi"
    unixnu_src = out_base / "UniXNUPkg/Application/UniXNU/UniXNU/OUTPUT/UniXNU.efi"
    for req in (darwinboot_src, unixnu_src):
        if not req.is_file():
            raise SystemExit(f"Missing expected EFI output: {req}")

    shutil.copy2(fd_src, out_dir / "SILICIUM_UEFI.fd")
    shutil.copy2(darwinboot_src, out_dir / "DarwinBoot.efi")
    shutil.copy2(unixnu_src, out_dir / "BOOTAA64.EFI")

    meta = {}
    for name in ("BootShim.bin", "SILICIUM_UEFI.fd", "DarwinBoot.efi", "BOOTAA64.EFI"):
        p = out_dir / name
        meta[name] = {"bytes": p.stat().st_size, "sha256": hashlib.sha256(p.read_bytes()).hexdigest()}
        print(f"[OK] {name}: {meta[name]['bytes']} B sha256={meta[name]['sha256'][:16]}...")
    (out_dir / "uefi-manifest.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
