#!/usr/bin/env python3
"""Prepare a clean local UniXNU checkout for Xiaomi 14 (houji) iOS 18.6.2 (22G100) builds.

Idempotently stages the device's OS profile, UniXNU build overlay/patches, Mesa IR3 patches,
XnuPrelink fixtures/patches, Adreno740 ABI/driver patches, and DarwinBoot UEFI patches into
--unixnu (default: ../UniXNU). All modifications occur strictly inside the local build
checkout; nothing is pushed upstream.
"""
import argparse
import hashlib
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


def apply_patch_series(target_dir: Path, patch_files: list[Path]) -> None:
    if not patch_files:
        return
    h = hashlib.sha256()
    for pf in patch_files:
        h.update(pf.name.encode("utf-8") + b"\0" + pf.read_bytes() + b"\0")
    digest = h.hexdigest()
    stamp = target_dir / ".houji-patch-stamp"
    if stamp.is_file() and stamp.read_text().strip() == digest:
        print(f"  [SKIP] patch series already applied ({len(patch_files)} patches) -> {target_dir.name}")
        return
    for pf in patch_files:
        apply_patch_if_needed(target_dir, pf)
    stamp.write_text(digest + "\n")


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
        print("=== [1/6] Initializing required UniXNU submodules ===", flush=True)
        subprocess.run([
            "git", "-C", str(unixnu), "submodule", "update", "--init", "--depth", "1",
            "drivers/ArmDTPlatform", "drivers/ArmCpu", "drivers/DarwinBoot", "kits/XnuPrelink",
            "drivers/RamBlock", "drivers/AppleKeyStoreState", "drivers/GopFramebuffer",
            "drivers/Adreno740", "kits/AdrenoFirmware", "kits/AdrenoPM4", "kits/ArmSmmu4K",
        ], check=True)

    print("=== [2/6] Staging ios-18.6.2-22G100 OS profile & UniXNU overlay ===", flush=True)
    prof_dst = unixnu / "profiles/os/ios-18.6.2-22G100"
    if prof_dst.exists():
        shutil.rmtree(prof_dst)
    shutil.copytree(DEVICE_ROOT / "profiles/os/ios-18.6.2-22G100", prof_dst)

    overlay = DEVICE_ROOT / "patches/unixnu/overlay"
    if overlay.is_dir():
        shutil.copytree(overlay, unixnu, dirs_exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/unixnu").glob("*.patch")):
        apply_patch_if_needed(unixnu, pf)

    print("=== [3/6] Staging Mesa IR3 optimization patches ===", flush=True)
    mesa_dst = unixnu / "patches/mesa"
    mesa_dst.mkdir(parents=True, exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/mesa").glob("*.patch")):
        shutil.copy2(pf, mesa_dst / pf.name)

    print("=== [4/6] Staging XnuPrelink 22G100 fixtures & patches ===", flush=True)
    prelink_dir = unixnu / "kits/XnuPrelink"
    if prelink_dir.is_dir():
        (prelink_dir / "fixtures").mkdir(parents=True, exist_ok=True)
        for fx in sorted((DEVICE_ROOT / "patches/xnuprelink").glob("fileset-*-symbols.json")):
            shutil.copy2(fx, prelink_dir / "fixtures" / fx.name)
        apply_patch_series(prelink_dir, sorted((DEVICE_ROOT / "patches/xnuprelink").glob("*.patch")))

    print("=== [5/6] Applying Adreno740 ABI & driver patches ===", flush=True)
    adreno_dir = unixnu / "drivers/Adreno740"
    if adreno_dir.is_dir():
        apply_patch_series(adreno_dir, sorted((DEVICE_ROOT / "patches/drivers/Adreno740").glob("*.patch")))

    print("=== [6/6] Applying DarwinBoot UEFI patches ===", flush=True)
    db_dir = unixnu / "drivers/DarwinBoot"
    if db_dir.is_dir():
        apply_patch_series(db_dir, sorted((DEVICE_ROOT / "patches/uefi").glob("*.patch")))

    print(f"READY: {unixnu} is configured for Xiaomi 14 iOS 18.6.2 (22G100).", flush=True)


if __name__ == "__main__":
    main()
