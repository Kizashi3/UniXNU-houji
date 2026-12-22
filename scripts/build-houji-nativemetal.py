#!/usr/bin/env python3
"""Build 4 KiB-page arm64e NativeAdrenoMetal.bundle for Xiaomi 14 (houji) iOS 18.6.2 (22G100).

Applies device patches cleanly onto a staged copy of UniXNU/NativeMetal (pinned base
24d15979cf470f90b312c2c5db42f41a80638e0b), ensures UniXNU iOS 18 build support and Mesa
IR3 optimization patches are present, and delegates to UniXNU/scripts/build-native-metal-plugin.py.
"""
import argparse
import os
import shutil
import subprocess
import sys
from pathlib import Path


DEVICE_ROOT = Path(__file__).resolve().parents[1]


def apply_patch_if_needed(target_dir: Path, patch_file: Path) -> None:
    rev = subprocess.run(
        ["patch", "-p1", "-R", "--dry-run", "--silent", "--force", "-d", str(target_dir), "-i", str(patch_file)],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    if rev.returncode == 0:
        return
    print(f"Applying {patch_file.relative_to(DEVICE_ROOT)} -> {target_dir}", flush=True)
    subprocess.run(
        ["patch", "-p1", "--forward", "--quiet", "-d", str(target_dir), "-i", str(patch_file)],
        check=True,
    )


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--unixnu", type=Path, required=True, help="Path to UniXNU checkout")
    ap.add_argument("--source", type=Path, required=True, help="Path to UniXNU/NativeMetal checkout")
    ap.add_argument("--stage", type=Path, default=None, help="Optional staging dir for patched NativeMetal copy")
    ap.add_argument("--in-place", action="store_true", help="Patch --source in place instead of staging a copy")
    ap.add_argument("--out", type=Path, default=None, help="Output NativeAdrenoMetal.bundle path")
    ap.add_argument("--pagesize", type=int, default=4096, choices=(4096, 16384))
    ap.add_argument("--offline", action="store_true", help="Set CARGO_NET_OFFLINE=true")
    ap.add_argument("--seed-pack", type=Path, default=None, help="Optional prebuilt air-cache.nmpack to embed and re-sign")
    args = ap.parse_args()

    unixnu = args.unixnu.resolve()
    nm_src = args.source.resolve()

    # 1. Ensure Mesa IR3 optimization patches and UniXNU iOS 18 overlay are installed
    mesa_patch_dst = unixnu / "patches/mesa"
    mesa_patch_dst.mkdir(parents=True, exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/mesa").glob("*.patch")):
        shutil.copy2(pf, mesa_patch_dst / pf.name)

    overlay = DEVICE_ROOT / "patches/unixnu/overlay"
    if overlay.is_dir():
        shutil.copytree(overlay, unixnu, dirs_exist_ok=True)
    for pf in sorted((DEVICE_ROOT / "patches/unixnu").glob("*.patch")):
        apply_patch_if_needed(unixnu, pf)

    # 2. Stage (or patch in-place) NativeMetal V2 with ordered houji patch series
    if args.in_place:
        nm_work = nm_src
    else:
        nm_work = (args.stage or (unixnu / "build/houji-nativemetal-src")).resolve()
        if nm_work.exists():
            shutil.rmtree(nm_work)
        shutil.copytree(nm_src, nm_work, ignore=shutil.ignore_patterns(".git", "target", ".DS_Store"))

    for pf in sorted((DEVICE_ROOT / "patches/drivers/NativeMetal").glob("*.patch")):
        apply_patch_if_needed(nm_work, pf)

    # 3. Build arm64e iOS 18 NativeAdrenoMetal.bundle
    env = os.environ.copy()
    for k in ("SDKROOT", "IPHONEOS_DEPLOYMENT_TARGET", "MACOSX_DEPLOYMENT_TARGET", "DEVELOPER_DIR"):
        env.pop(k, None)
    if args.offline:
        env["CARGO_NET_OFFLINE"] = "true"

    bundle_out = (args.out or (unixnu / "build/native-metal-plugin-ios18/NativeAdrenoMetal.bundle")).resolve()
    cmd = [
        sys.executable,
        str(unixnu / "scripts/build-native-metal-plugin.py"),
        "--target", "ios18",
        "--pagesize", str(args.pagesize),
        "--no-seed-cache",
        "--source", str(nm_work),
        "--out", str(bundle_out),
    ]
    subprocess.run(cmd, cwd=str(unixnu), env=env, check=True)

    # 4. Optionally embed air-cache.nmpack and 4K-sign the final bundle
    if args.seed_pack:
        seed_path = args.seed_pack.resolve()
        if not seed_path.is_file():
            raise SystemExit(f"Missing seed pack: {seed_path}")
        shutil.copy2(seed_path, bundle_out / "air-cache.nmpack")
        subprocess.run([
            "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", str(args.pagesize),
            "--identifier", "org.blu-sharky.NativeAdrenoMetal", str(bundle_out),
        ], check=True)
        subprocess.run(["/usr/bin/codesign", "--verify", "--strict", str(bundle_out)], check=True)
        print(f"Embedded {seed_path.name} and verified 4K signature on {bundle_out}", flush=True)


if __name__ == "__main__":
    main()
