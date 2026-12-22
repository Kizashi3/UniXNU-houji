#!/usr/bin/env python3
"""UniXNU [kernel.prelink] wrapper for Xiaomi 14 (houji) iOS 18.6.2 (22G100).

Runs kits/XnuPrelink/emit_prelink.py and then automatically executes the mandatory
22G100 post-processing stages before moving the final Mach-O into --output:
  1. 34-root XnuPrelink
  2. patch-22G100-4k-amfi.py (4 KiB AMFI stack-guard + CoreTrust 8B patch)
  3. patch-22g100-edge-latch.py --sym-kernel <kernel> (hard-asserts PASS)
  4. embed-wifi-firmware.py (when WCN7850 .gwfw is available)
  5. embed-iris-firmware.py (when Iris33 vpu33_4v.mbn is available)
  6. Opt-in embed-fp-seed.py (ONLY when local env HOUJI_FP_SEED_DIR is explicitly set)
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path


def resolve_device_dir(unixnu_root: Path) -> Path:
    env_dev = os.environ.get("UNIXNU_DEVICE")
    if env_dev and Path(env_dev).is_dir():
        return Path(env_dev).resolve()
    here = Path(__file__).resolve().parents[1]
    if (here / "board.toml").is_file() and (here / "scripts/patch-22G100-4k-amfi.py").is_file():
        return here
    for cand in (unixnu_root.parent / "device", unixnu_root.parent / "houji-ios18", unixnu_root.parent / "UniXNU-houji"):
        if (cand / "board.toml").is_file():
            return cand.resolve()
    raise SystemExit("Cannot locate houji device repository; set UNIXNU_DEVICE")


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


def main() -> None:
    argv = list(sys.argv[1:])
    unixnu_root = Path.cwd().resolve()
    device_dir = resolve_device_dir(unixnu_root)

    kernel_path = None
    output_path = None
    fwd = []
    i = 0
    while i < len(argv):
        if argv[i] == "--kernel" and i + 1 < len(argv):
            kernel_path = Path(argv[i + 1]).resolve()
            fwd += [argv[i], argv[i + 1]]
            i += 2
        elif argv[i] == "--output" and i + 1 < len(argv):
            output_path = Path(argv[i + 1]).resolve()
            i += 2
        else:
            fwd.append(argv[i])
            i += 1
    if not kernel_path or not output_path:
        raise SystemExit("Expected --kernel and --output arguments")

    emit_prelink = unixnu_root / "kits/XnuPrelink/emit_prelink.py"
    with tempfile.TemporaryDirectory(prefix="houji-postprelink-", dir=output_path.parent) as td:
        td_p = Path(td)
        k_pre = td_p / "kernel-pre.macho"
        k_amfi = td_p / "kernel-amfi4k.macho"
        k_edge = td_p / "kernel-edge.macho"

        print("=== [houji-prelink 1/4] XnuPrelink ===", flush=True)
        run_checked([sys.executable, str(emit_prelink), *fwd, "--output", str(k_pre)])

        for suffix in (".json", ".map.json"):
            src_sc = k_pre.with_suffix(suffix)
            if src_sc.is_file():
                shutil.copy2(src_sc, output_path.with_suffix(suffix))

        print("=== [houji-prelink 2/4] 4K AMFI + CoreTrust patch ===", flush=True)
        run_checked([sys.executable, str(device_dir / "scripts/patch-22G100-4k-amfi.py"), str(k_pre), str(k_amfi)])

        print("=== [houji-prelink 3/4] 22G100 Edge-Latch patch (hard assert) ===", flush=True)
        r_edge = run_checked([
            sys.executable, str(device_dir / "scripts/patch-22g100-edge-latch.py"),
            "--sym-kernel", str(kernel_path),
            str(k_amfi), str(k_edge),
        ], capture=True)
        if "PASS:" not in r_edge.stdout:
            raise SystemExit("ABORT: patch-22g100-edge-latch.py did not report PASS!")

        cur = k_edge
        wifi_cands = [
            os.environ.get("HOUJI_WIFI_GWFW", ""),
            str(device_dir / ".cache/firmware/wifi/houji-wcn7850.gwfw"),
        ]
        wifi_fw = next((Path(c) for c in wifi_cands if c and Path(c).is_file()), None)
        if wifi_fw:
            k_wifi = td_p / "kernel-wifi.macho"
            print(f"=== [houji-prelink 4a] Embed WCN7850 firmware ({wifi_fw.name}) ===", flush=True)
            run_checked([
                sys.executable, str(device_dir / "scripts/embed-wifi-firmware.py"),
                "--kernel", str(cur), "--pack", str(wifi_fw), "--out", str(k_wifi),
            ])
            cur = k_wifi

        iris_cands = [
            os.environ.get("HOUJI_IRIS_FW", ""),
            str(device_dir / ".cache/firmware/video/vpu33_4v.mbn"),
        ]
        iris_fw = next((Path(c) for c in iris_cands if c and Path(c).is_file()), None)
        if iris_fw and b"HOUJI-IRIS33: __IRIS_FW mapped read-only" in kernel_path.read_bytes():
            k_iris = td_p / "kernel-iris.macho"
            print(f"=== [houji-prelink 4b] Embed Iris33 firmware ({iris_fw.name}) ===", flush=True)
            run_checked([
                sys.executable, str(device_dir / "scripts/embed-iris-firmware.py"),
                "--kernel", str(cur), "--fw", str(iris_fw), "--out", str(k_iris),
            ])
            cur = k_iris

        fp_dir = os.environ.get("HOUJI_FP_SEED_DIR", "")
        if fp_dir and Path(fp_dir).is_dir():
            k_fp = td_p / "kernel-fp.macho"
            print("=== [houji-prelink 4c] Embed local private __FP_SEED ===", flush=True)
            run_checked([
                sys.executable, str(device_dir / "scripts/embed-fp-seed.py"),
                "--kernel", str(cur), "--seed-dir", fp_dir, "--out", str(k_fp),
            ])
            cur = k_fp

        shutil.copy2(cur, output_path)
        print(f"=== [houji-prelink DONE] {output_path} ({output_path.stat().st_size:,} B) ===", flush=True)


if __name__ == "__main__":
    main()
