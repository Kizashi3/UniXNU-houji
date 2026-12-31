#!/usr/bin/env python3
"""UniXNU [kernel.prelink] wrapper for Xiaomi 14 (houji) iOS 18.6.2 (22G100).

Runs kits/XnuPrelink/emit_prelink.py and then automatically executes the mandatory
22G100 post-processing stages before moving the final Mach-O into --output:
  0. Auto-resolve or build --fileset-reference (mach.release.bcm2837.unstripped.noctf)
  1. 34-root XnuPrelink
  2. patch-22G100-4k-amfi.py (4 KiB AMFI stack-guard + CoreTrust 8B patch)
  3. patch-22g100-edge-latch.py --sym-kernel <kernel> (hard-asserts PASS)
  4. embed-wifi-firmware.py (when WCN7850 .gwfw is available)
  5. embed-iris-firmware.py (when Iris33 vpu33_4v.mbn is available)
  6. Opt-in embed-fp-seed.py (ONLY when local env HOUJI_FP_SEED_DIR is explicitly set)
  7. Refresh candidate_sha256 & candidate_bytes in kernel.json so kernel.require_adreno_abi() passes
"""
import hashlib
import json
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
    fw_link = unixnu_root / ".cache/firmware"
    if fw_link.exists():
        cand = Path(os.path.realpath(fw_link)).parents[1]
        if (cand / "board.toml").is_file():
            return cand.resolve()
    here = Path(__file__).resolve().parents[1]
    if (here / "scripts/patch-22G100-4k-amfi.py").is_file():
        return here
    for cand in (unixnu_root.parent / "device", unixnu_root.parent / "houji-ios18", unixnu_root.parent / "UniXNU-houji"):
        if (cand / "board.toml").is_file():
            return cand.resolve()
    raise SystemExit("Cannot locate houji device repository; set UNIXNU_DEVICE")


def resolve_real_unixnu(tree_root: Path) -> Path:
    comp = tree_root / "components.toml"
    if comp.exists():
        return Path(os.path.realpath(comp)).parent
    return tree_root


def run_checked(cmd, capture=False, cwd=None, env=None):
    r = subprocess.run(cmd, text=True, capture_output=capture, cwd=cwd, env=env)
    if capture:
        if r.stdout:
            print(r.stdout, end="", flush=True)
        if r.stderr:
            print(r.stderr, end="", file=sys.stderr, flush=True)
    if r.returncode != 0:
        raise SystemExit(f"FAILED ({r.returncode}): {cmd}")
    return r


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def ensure_fileset_reference(tree_root: Path, ref_arg: str) -> None:
    ref_path = Path(ref_arg)
    if not ref_path.is_absolute():
        ref_path = tree_root / ref_path
    if ref_path.is_file():
        return
    real_unixnu = resolve_real_unixnu(tree_root)
    rel = Path(ref_arg)
    if not rel.is_absolute():
        cached = real_unixnu / rel
        if cached.is_file():
            ref_path.parent.mkdir(parents=True, exist_ok=True)
            ref_path.symlink_to(cached.resolve())
            print(f"=== [houji-prelink 0/4] Linked fileset reference from {cached} ===", flush=True)
            return
    builder = tree_root / "scripts/build-fileset-release-reference.py"
    if not builder.is_file():
        builder = real_unixnu / "scripts/build-fileset-release-reference.py"
    if not builder.is_file():
        raise SystemExit(f"Missing fileset reference {ref_path} and builder script {builder}")
    ref_env = dict(os.environ)
    prof_defaults = {
        "UNIXNU_IOS_VERSION": "18.6",
        "UNIXNU_XNU_DARWIN": "24.6.0",
        "UNIXNU_XNU_VERSION": "11417.140.69",
        "UNIXNU_XNU_ARCH": "arm64e",
        "UNIXNU_XNU_TARGET": "ios",
        "XNU_KERNEL_CHAINED_FIXUPS": "1",
    }
    try:
        import tomllib
        for prof_cand in (
            tree_root / "profiles/os/ios-18.6.2-22G100/profile.toml",
            real_unixnu / "profiles/os/ios-18.6.2-22G100/profile.toml",
        ):
            if prof_cand.is_file():
                os_tbl = tomllib.loads(prof_cand.read_text()).get("os", {})
                if os_tbl.get("ios_version"):
                    prof_defaults["UNIXNU_IOS_VERSION"] = str(os_tbl["ios_version"])
                if os_tbl.get("darwin"):
                    prof_defaults["UNIXNU_XNU_DARWIN"] = str(os_tbl["darwin"])
                if os_tbl.get("xnu_version"):
                    prof_defaults["UNIXNU_XNU_VERSION"] = str(os_tbl["xnu_version"])
                if os_tbl.get("arch"):
                    prof_defaults["UNIXNU_XNU_ARCH"] = str(os_tbl["arch"])
                if os_tbl.get("target"):
                    prof_defaults["UNIXNU_XNU_TARGET"] = str(os_tbl["target"])
                break
    except Exception:
        pass
    for k, v in prof_defaults.items():
        ref_env.setdefault(k, v)
    print(f"=== [houji-prelink 0/4] Building RELEASE LTO fileset reference (iOS {ref_env['UNIXNU_IOS_VERSION']} / Darwin {ref_env['UNIXNU_XNU_DARWIN']} / XNU {ref_env['UNIXNU_XNU_VERSION']}) ===", flush=True)
    run_checked([sys.executable, str(builder), "--tree", str(tree_root), "--lto"], cwd=str(tree_root), env=ref_env)
    if not ref_path.is_file():
        raise SystemExit(f"Fileset reference build finished without producing {ref_path}")


def main() -> None:
    argv = list(sys.argv[1:])
    unixnu_root = Path.cwd().resolve()
    device_dir = resolve_device_dir(unixnu_root)

    kernel_path = None
    output_path = None
    fileset_ref = None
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
        elif argv[i] == "--fileset-reference" and i + 1 < len(argv):
            fileset_ref = argv[i + 1]
            fwd += [argv[i], argv[i + 1]]
            i += 2
        else:
            fwd.append(argv[i])
            i += 1
    if not kernel_path or not output_path:
        raise SystemExit("Expected --kernel and --output arguments")

    if fileset_ref:
        ensure_fileset_reference(unixnu_root, fileset_ref)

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

        cam_cands = [
            os.environ.get("HOUJI_CAMERA_TABLES", ""),
            str(device_dir / ".cache/firmware/camera/houji-camera-tables.bin"),
        ]
        cam_tbl = next((Path(c) for c in cam_cands if c and Path(c).is_file()), None)
        cam_tool = device_dir / "scripts/embed-camera-tables.py"
        if cam_tbl and cam_tool.is_file() and b"HOUJI-CAM: IOService published" in kernel_path.read_bytes():
            k_cam = td_p / "kernel-cam.macho"
            print(f"=== [houji-prelink 4d] Embed local camera tables ({cam_tbl.name}) ===", flush=True)
            run_checked([
                sys.executable, str(cam_tool), "embed",
                "--kernel", str(cur), "--tables", str(cam_tbl), "--out", str(k_cam),
            ])
            cur = k_cam

        shutil.copy2(cur, output_path)
        final_sha = sha256_file(output_path)
        final_size = output_path.stat().st_size
        rec_path = output_path.with_suffix(".json")
        if rec_path.is_file():
            rec = json.loads(rec_path.read_text())
            rec["pre_postprocess_sha256"] = rec.get("candidate_sha256")
            rec["candidate_sha256"] = final_sha
            rec["candidate_bytes"] = final_size
            rec_path.write_text(json.dumps(rec, indent=2) + "\n")
        print(f"=== [houji-prelink DONE] {output_path} ({final_size:,} B, sha256={final_sha[:16]}) ===", flush=True)


if __name__ == "__main__":
    main()
