#!/usr/bin/env python3
"""Canonical 5-stage Xiaomi 14 (houji) iOS 18.6.2 (22G100) boot image packer.

Always executes and hard-verifies all 5 mandatory stages:
  1. XnuPrelink 34-root emit_prelink.py
  2. patch-22G100-4k-amfi.py (4K AMFI stack-guard + CoreTrust 8B patch)
  3. patch-22g100-edge-latch.py --sym-kernel <mach> (HARD ASSERT: edge gestures!)
  4. embed-wifi-firmware.py (WCN7850 gwfw embed)
     + Stage 4b: embed-iris-firmware.py (__IRIS_FW vpu33_4v.mbn embed)
     + Stage 4c (opt-in --fp-seed): embed-fp-seed.py (__FP_SEED local FairPlay seed embed)
  5. make-houji-ios18-bootimg.py (UEFI timeout=5, 3-entry menu, autoreboot)
"""
import argparse
import os
import subprocess
import sys
import tomllib
from pathlib import Path


COMMON_ARGS = (
    "-v debug=0x14e cpus=8 smp=1 smp-gic=1 armcpu-self-ipi=1 wdt=-1 serial=3 "
    "sheng-log=1 msgbuf=4194304 houji_log_ms=5000 amfi_get_out_of_my_way=1 "
    "cs_integrity_skip=1 cs_blob_lax=1 no-lc=1 houji-rootauth-skip=1 "
    "native-ufs-root=1 houji-root-partition=ios18 aks=1 sheng-data-persist=2 "
    "offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4 "
    "offline-legacy-unit-scale=3 offline-legacy-gop=1 offline-legacy-pm=1 "
    "offline-legacy-validate=1 offline-legacy-transfer=1 offline-legacy-cpu-present=1 "
    "vsync=120 fb-gpu=1 dpu-scanout=2 houji-dpu-scanout=1 houji-native-touch=1 "
    "houji-touchprobe=1 houji-panel-power=1 houji-pmic-buttons=1 houji-battery-mode=2 "
    "nx769j-gpu=11 nx769j-gpu-zap=1 gpu-addon=1 pgz=0 -no_vnode_jetsam houji-bootui=1 "
    "owner-dataprotect=1 houji-bcb=recovery usb=1 houji-usb3-off=0 aks-sls=3 armcpu-edge=1 gpu-preempt=1 houji-gpu-coh=7"
)


def run_checked(cmd, capture=False):
    r = subprocess.run(cmd, text=True, capture_output=capture)
    if capture:
        if r.stdout:
            print(r.stdout, end="", flush=True)
        if r.stderr:
            print(r.stderr, end="", file=sys.stderr, flush=True)
    if r.returncode != 0:
        raise SystemExit(f"FAILED ({r.returncode}): {cmd}")
    return r


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tag", required=True, help="Build tag, e.g. boot53")
    ap.add_argument("--mach", required=True, type=Path, help="CI unprelinked mach.development.*.arm64e")
    ap.add_argument("--work", type=Path, default=Path(os.environ.get("HOUJI_WORK_DIR", "./work/prelink-assets")))
    ap.add_argument("--repo", type=Path, default=Path(__file__).resolve().parents[1])
    ap.add_argument("--donor", type=Path, default=Path(os.environ.get("HOUJI_DONOR_DIR", "./work/donor-22G100")))
    ap.add_argument("--darwinboot", type=Path, default=Path(os.environ.get("HOUJI_DARWINBOOT_DIR", "./work/uefi-darwinboot")))
    ap.add_argument("--adt", type=Path, default=None,
                    help="ADT path (defaults to <work>/houji-ios18-22G100-p1.adt)")
    ap.add_argument("--gpu-addon", type=Path, default=None,
                    help="Addon path (defaults to <work>/houji-ios18-p1-nativemetal-v2.gpuaddon)")
    ap.add_argument("--trust-cache", type=Path, default=None,
                    help="TrustCache bundle path (defaults to <work>/trustcache-22G100-p1-nativemetal-v2.bundle)")
    ap.add_argument("--iris-fw", type=Path, default=None,
                    help="Optional Xiaomi 14 vpu33_4v.mbn to embed as __IRIS_FW (defaults to <work>/houji-vpu33_4v.mbn)")
    ap.add_argument("--camera-tables", type=Path, default=None,
                    help="Optional local houji-camera-tables.bin to embed as __CAM_TBL (Stage 4d, local-only)")
    ap.add_argument("--fp-seed", type=Path, default=None,
                    help="Optional local private FairPlay credential/seed directory to embed as __FP_SEED (Stage 4c, local-only)")
    ap.add_argument("--fp-seed-file", action="append", default=[],
                    help="Optional explicit NAME=PATH file(s) to embed into __FP_SEED (Stage 4c, repeatable)")
    ap.add_argument("--variant", action="append", default=[],
                    help="Variant spec NAME:EXTRA_ARGS (repeatable). Default builds <tag>-test.img (autoreboot=150) and <tag>.img (daily, autoreboot=0) with sapd/mpss/audio enabled.")
    args = ap.parse_args()

    mach = args.mach.resolve()
    if not mach.is_file():
        raise SystemExit(f"Missing mach kernel: {mach}")

    k_pre = args.work / f"kernel-22G100-{args.tag}.macho"
    k_amfi = args.work / f"kernel-22G100-{args.tag}-amfi4k.macho"
    k_edge = args.work / f"kernel-22G100-{args.tag}-edge.macho"
    k_wifi = args.work / f"kernel-22G100-{args.tag}-wifi.macho"
    k_iris = args.work / f"kernel-22G100-{args.tag}-iris.macho"
    k_fp   = args.work / f"kernel-22G100-{args.tag}-fp.macho"
    k_final = args.work / f"kernel-22G100-{args.tag}-final.macho"

    for p in (
        k_pre, k_amfi, k_edge, k_wifi, k_wifi.with_suffix(".json"),
        k_iris, k_iris.with_suffix(".iris.json"),
        k_fp, k_fp.with_suffix(".fpseed.json"),
        k_final, k_final.with_suffix(".json"), k_final.with_suffix(".iris.json"), k_final.with_suffix(".fpseed.json"),
    ):
        if p.exists():
            p.unlink()

    print(f"=== [1/5] XnuPrelink prelink emit ({args.tag}) ===", flush=True)
    prof = tomllib.load((args.repo / "profiles/os/ios-18.6.2-22G100/profile.toml").open("rb"))
    roots = prof.get("prelink", {}).get("roots") or prof["kernel"]["prelink"]["roots"]
    for req_usb in ("com.apple.iokit.IOUSBDeviceFamily", "com.apple.driver.AppleUSBXDCI", "com.apple.driver.AppleUSBDeviceMux"):
        if req_usb not in roots:
            raise SystemExit(f"ABORT: profile.toml missing required USB prelink root: {req_usb}")
    cmd1 = [
        sys.executable, str(args.work / "XnuPrelink/emit_prelink.py"),
        "--kernel", str(mach),
        "--prelinked", str(args.donor / "kernelcache.release.iphone15.macho"),
        "--fileset-reference", str(args.work / "mach.release.bcm2837.unstripped.noctf"),
        "--early-security-init", "com.apple.driver.AppleMobileFileIntegrity=0xfffffff0091b469c",
        "--slide", "0",
        "--output", str(k_pre),
    ]
    for r in roots:
        cmd1 += ["--root", r]
    run_checked(cmd1)

    print("=== [2/5] 4K AMFI stack-guard patch ===", flush=True)
    run_checked([sys.executable, str(args.repo / "scripts/patch-22G100-4k-amfi.py"), str(k_pre), str(k_amfi)])

    print("=== [3/5] 22G100 Edge-Latch patch (MANDATORY + VERIFIED) ===", flush=True)
    r_edge = run_checked([
        sys.executable, str(args.repo / "scripts/patch-22g100-edge-latch.py"),
        "--sym-kernel", str(mach),
        str(k_amfi), str(k_edge),
    ], capture=True)
    if "PASS:" not in r_edge.stdout:
        raise SystemExit("ABORT: patch-22g100-edge-latch.py did not report PASS!")

    mach_bytes = mach.read_bytes()
    iris_fw = args.iris_fw or (args.work / "houji-vpu33_4v.mbn")
    has_iris_loader = b"HOUJI-IRIS33: __IRIS_FW mapped read-only" in mach_bytes
    want_fp_seed = (args.fp_seed is not None) or bool(args.fp_seed_file)
    has_fp_loader = b"HOUJI-FP-SEED: __FP_SEED mapped read-only" in mach_bytes
    if want_fp_seed and not has_fp_loader:
        raise SystemExit("ABORT: --fp-seed requested, but kernel lacks __FP_SEED loader (zzyz8-houji-fp-seed.patch)")
    cam_tbl = args.camera_tables
    if cam_tbl is None:
        env_cam = os.environ.get("HOUJI_CAMERA_TABLES", "")
        if env_cam and Path(env_cam).is_file():
            cam_tbl = Path(env_cam)
    want_cam_tbl = (cam_tbl is not None) and (b"HOUJI-CAM: IOService published" in mach_bytes)

    print("=== [4/5] Embed WCN7850 Wi-Fi firmware ===", flush=True)
    wifi_out = k_wifi if (has_iris_loader or want_fp_seed or want_cam_tbl) else k_final
    run_checked([
        sys.executable, str(args.repo / "scripts/embed-wifi-firmware.py"),
        "--kernel", str(k_edge),
        "--pack", str(args.work / "houji-wcn7850.gwfw"),
        "--out", str(wifi_out),
    ])
    cur_k = wifi_out
    if has_iris_loader:
        if not iris_fw.is_file():
            raise SystemExit(f"ABORT: Kernel expects __IRIS_FW but missing {iris_fw}")
        print("=== [4b/5] Embed Xiaomi 14 Iris33 VPU3.3 firmware (__IRIS_FW) ===", flush=True)
        iris_out = k_iris if (want_fp_seed or want_cam_tbl) else k_final
        run_checked([
            sys.executable, str(args.repo / "scripts/embed-iris-firmware.py"),
            "--kernel", str(cur_k),
            "--fw", str(iris_fw),
            "--out", str(iris_out),
        ])
        cur_k = iris_out
    if want_fp_seed:
        print("=== [4c/5] Embed local FairPlay credential seed (__FP_SEED) ===", flush=True)
        fp_out = k_fp if want_cam_tbl else k_final
        cmd4c = [
            sys.executable, str(args.repo / "scripts/embed-fp-seed.py"),
            "--kernel", str(cur_k),
            "--out", str(fp_out),
        ]
        if args.fp_seed is not None:
            cmd4c += ["--seed-dir", str(args.fp_seed)]
        for fspec in args.fp_seed_file:
            cmd4c += ["--file", fspec]
        run_checked(cmd4c)
        cur_k = fp_out
    if want_cam_tbl:
        if not cam_tbl.is_file():
            raise SystemExit(f"ABORT: --camera-tables missing {cam_tbl}")
        print("=== [4d/5] Embed local Xiaomi 14 camera tables (__CAM_TBL) ===", flush=True)
        run_checked([
            sys.executable, str(args.repo / "scripts/embed-camera-tables.py"), "embed",
            "--kernel", str(cur_k),
            "--tables", str(cam_tbl),
            "--out", str(k_final),
        ])
        cur_k = k_final

    variants = []
    if args.variant:
        for spec in args.variant:
            vname, vextra = spec.split(":", 1)
            variants.append((vname, vextra))
    else:
        base_extra = "houji-sapd=1 houji-mpss-probe=3 houji-mpss-low=1 houji-rmtfs=1 houji-audio=1"
        if want_cam_tbl:
            base_extra += " houji-cam=5"
        variants = [
            (f"houji-ios18-22G100-{args.tag}-test.img", f"{base_extra} houji-autoreboot=150"),
            (f"houji-ios18-22G100-{args.tag}.img", f"{base_extra} houji-autoreboot=0"),
        ]

    print(f"=== [5/5] Pack {len(variants)} boot image(s) ===", flush=True)
    for img_name, extra in variants:
        boot_args = f"{COMMON_ARGS} {extra}".strip()
        if "houji-bcb=recovery" not in boot_args or "houji-autoreboot=" not in boot_args:
            raise SystemExit(f"ABORT: boot_args missing auto-return to TWRP: {boot_args}")
        if len(boot_args) >= 980:
            raise SystemExit(f"ABORT: boot_args too long ({len(boot_args)} >= 980)")
        out_img = args.work / img_name
        print(f"Packing {out_img.name} (args={len(boot_args)} chars)...", flush=True)
        run_checked([
            sys.executable, str(args.repo / "scripts/make-houji-ios18-bootimg.py"),
            "--bootshim", str(args.darwinboot / "bootshim.bin"),
            "--fd", str(args.darwinboot / "SILICIUM_UEFI-arm64e.fd"),
            "--dtb", str(args.darwinboot / "houji.dtb"),
            "--kernel", str(k_final),
            "--adt", str(args.adt or (args.work / "houji-ios18-22G100-p1.adt")),
            "--trust-cache", str(args.trust_cache or (args.work / "trustcache-22G100-p1-nativemetal-v2.bundle")),
            "--data-ramdisk", str(args.work / "data-22G100-100g.dbr"),
            "--gpu-addon", str(args.gpu_addon or (args.work / "houji-ios18-p1-nativemetal-v2.gpuaddon")),
            "--args", boot_args,
            "--timeout", "5",
            "-o", str(out_img),
        ])
        print(f"  [OK] {out_img} ({out_img.stat().st_size} bytes)", flush=True)

    fp_note = " + __FP_SEED" if want_fp_seed else ""
    cam_note = " + __CAM_TBL" if want_cam_tbl else ""
    print(f"ALL 5 STAGES PASSED FOR {args.tag} (4K AMFI + Edge Latch + WCN7850 + Iris33{fp_note}{cam_note} + UEFI).", flush=True)


if __name__ == "__main__":
    main()
