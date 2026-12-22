#!/usr/bin/env python3
"""Prepare a clean local UniXNU checkout for Xiaomi 14 (houji) iOS 18.6.2 (22G100) builds.

Idempotently stages the device's OS profile, UniXNU build overlay/patches, Mesa IR3 patches,
XnuPrelink fixtures/patches, and DarwinBoot UEFI patches into --unixnu (default: ../UniXNU).
All modifications occur strictly inside the local build checkout; nothing is pushed upstream.
"""
import argparse
import shutil
import subprocess
from pathlib import Path


DEVICE_ROOT = Path(__file__).resolve().parents[1]


def apply_patch_if_needed(target_dir: Path, patch_file: Path) -> None:
    rev = subprocess.run(
        ["patch", "-p1", "-R", "--dry-run", "--silent", "--force", "-d", str(target_dir), "-i", str(patch_file)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if rev.returncode == 0:
        print(f"  [SKIP] already applied: {patch_file.relative_to(DEVICE_ROOT)}")
        return
    print(f"  [APPLY] {patch_file.relative_to(DEVICE_ROOT)} -> {target_dir.name}")
    subprocess.run(
        ["patch", "-p1", "--forward", "--quiet", "-d", str(target_dir), "-i", str(patch_file)],
        check=True,
    )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--unixnu", type=Path, default=DEVICE_ROOT.parent / "UniXNU",
                    help="Path to clean UniXNU@0ae58170 checkout (default: ../UniXNU)")
    ap.add_argument("--skip-submodules", action="store_true",
                    help="Skip git submodule update (for offline/pre-staged checkouts)")
    args = ap.parse_args()

    unixnu = args.unixnu.resolve()
    if not (unixnu / "unixnu").is_file():
        raise SystemExit(f"Not a UniXNU checkout: {unixnu}")

    if not args.skip_submodules and (unixnu / ".git").exists():
        print("=== [1/5] Initializing required UniXNU submodules ===", flush=True)
        subprocess.run([
            "git", "-C", str(unixnu), "submodule", "update", "--init", "--depth", "1",
            "drivers/ArmDTPlatform", "drivers/ArmCpu", "drivers/DarwinBoot", "kits/XnuPrelink",
            "drivers/RamBlock", "drivers/AppleKeyStoreState", "drivers/GopFramebuffer",
            "drivers/Adreno740", "kits/AdrenoFirmware", "kits/AdrenoPM4", "kits/ArmSmmu4K",
        ], check=True)

    print("=== [2/5] Staging ios-18.6.2-22G100 OS profile & UniXNU overlay ===", flush=True)
    prof_dst = unixnu / "profiles/os/ios-18.6.2-22G100"
    if prof_dst.exists():
        shutil.rmtree(prof_dst)
    shutil.copytree(DEVICE_ROOT / "profiles/os/ios-18.6.2-22G100", prof_dst)

    overlay = DEVICE_ROOT / "patches/unixnu/overlay"
    if overlay.is_dir():
        shutil.copytree(overlay, unixnu, dirs_exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/unixnu").glob("*.patch")):
        apply_patch_if_needed(unixnu, pf)

    print("=== [3/5] Staging Mesa IR3 optimization patches ===", flush=True)
    mesa_dst = unixnu / "patches/mesa"
    mesa_dst.mkdir(parents=True, exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/mesa").glob("*.patch")):
        shutil.copy2(pf, mesa_dst / pf.name)

    print("=== [4/5] Staging XnuPrelink 22G100 fixtures & patches ===", flush=True)
    prelink_dir = unixnu / "kits/XnuPrelink"
    if prelink_dir.is_dir():
        (prelink_dir / "fixtures").mkdir(parents=True, exist_ok=True)
        for fx in sorted((DEVICE_ROOT / "patches/xnuprelink").glob("fileset-*-symbols.json")):
            shutil.copy2(fx, prelink_dir / "fixtures" / fx.name)
        for pf in sorted((DEVICE_ROOT / "patches/xnuprelink").glob("*.patch")):
            apply_patch_if_needed(prelink_dir, pf)

    print("=== [5/5] Applying DarwinBoot UEFI patches ===", flush=True)
    db_dir = unixnu / "drivers/DarwinBoot"
    if db_dir.is_dir():
        for pf in sorted((DEVICE_ROOT / "patches/uefi").glob("*.patch")):
            apply_patch_if_needed(db_dir, pf)

    print(f"READY: {unixnu} is configured for Xiaomi 14 iOS 18.6.2 (22G100).", flush=True)


if __name__ == "__main__":
    main()
