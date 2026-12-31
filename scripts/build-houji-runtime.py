#!/usr/bin/env python3
"""UniXNU [payload.runtime] builder for Xiaomi 14 (houji) iOS 18.6.2 (22G100).

Invoked by UniXNU/scripts/unixnu/runtime.py with --request <request.json>.
Builds or stages:
  - 100 GiB APFS Data seed (data.dbr, preserved across rebuilds unless --init-data)
  - 4 KiB-signed arm64e NativeAdrenoMetal.bundle (NativeMetal V2) + optional air-cache.nmpack
  - HoujiAudio.driver (CoreAudio Speaker + Actuator HAL -> audio/HoujiAudio.driver/)
  - HoujiKeyboardGeometry.dylib (keyboard geometry + flashlight + haptics clock bridge)
  - HoujiLocationEureka.dylib (forces 22G100 locationd to select CLEurekaController for SM8650 QMI_LOC)
  - NGPUADD2 gpuaddon archive + external TrustCache bundle combining Apple 22G100 TrustCaches
    and SHA-256 CDHashes of all newly built arm64e binaries.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import zlib
from pathlib import Path


def extract_cdhash(path: Path) -> str:
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        capture_output=True, text=True, check=True,
    )
    m = re.search(r"^CDHash=([0-9a-f]{40})$", res.stderr, re.M)
    if not m or "Page size=4096" not in res.stderr:
        raise SystemExit(f"4K codesign check failed for {path}:\n{res.stderr}")
    return m.group(1)


def try_extract_cdhash(path: Path) -> str | None:
    try:
        head = path.read_bytes()[:4]
    except OSError:
        return None
    if head not in (b"\xcf\xfa\xed\xfe", b"\xca\xfe\xba\xbe", b"\xbe\xba\xfe\xca"):
        return None
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        capture_output=True, text=True,
    )
    if res.returncode != 0:
        return None
    m = re.search(r"^CDHash=([0-9a-f]{40})$", res.stderr, re.M)
    return m.group(1) if m else None


def build_trustcache_module(cdhashes: list[str]) -> bytes:
    uniq = sorted({bytes.fromhex(h) for h in cdhashes})
    uid = hashlib.sha256(b"".join(uniq)).digest()[:16]
    header = struct.pack("<I16sI", 2, uid, len(uniq))
    entries = b"".join(h + bytes([2, 0, 0, 0]) for h in uniq)
    return header + entries


def bundle_trustcaches(module_blobs: list[bytes]) -> bytes:
    cur = 4 + 4 * len(module_blobs)
    starts = []
    for blob in module_blobs:
        starts.append(cur)
        cur += len(blob)
    return struct.pack("<I", len(module_blobs)) + struct.pack(f"<{len(module_blobs)}I", *starts) + b"".join(module_blobs)


def decode_trustcache_file(path: Path) -> bytes:
    raw = path.read_bytes()
    if len(raw) >= 24 and struct.unpack_from("<I", raw, 0)[0] in (1, 2):
        _ver, _uid, cnt = struct.unpack_from("<I16sI", raw, 0)
        if len(raw) == 24 + cnt * 24:
            return raw
    for off in range(len(raw) - 24):
        ver = struct.unpack_from("<I", raw, off)[0]
        if ver in (1, 2):
            cnt = struct.unpack_from("<I", raw, off + 20)[0]
            end = off + 24 + cnt * 24
            if 1 <= cnt <= 200000 and end <= len(raw) and (len(raw) - end) <= 64:
                return raw[off:end]
    raise SystemExit(f"Unable to parse TrustCache payload from {path}")


def resolve_unixnu_root(tree: Path) -> Path:
    comp = tree / "components.toml"
    if comp.exists():
        return Path(os.path.realpath(comp)).parent
    return tree


def resolve_nativemetal_source(tree: Path, unixnu_root: Path, device: Path) -> Path:
    cands = [
        os.environ.get("NATIVE_METAL_DIR", ""),
        str(tree / "drivers/NativeMetal"),
        str(unixnu_root / "drivers/NativeMetal"),
        str(device.parent / "NativeMetal"),
        str(device.parent / "UniXNU/drivers/NativeMetal"),
    ]
    for c in cands:
        if c and (Path(c) / "Cargo.toml").is_file():
            return Path(c).resolve()
    raise SystemExit(f"NativeMetal checkout not found (checked {cands}); set NATIVE_METAL_DIR")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--request", type=Path, required=True)
    args = ap.parse_args()

    req = json.loads(args.request.read_text())
    tree = Path(req["tree"]).resolve()
    device = Path(req["device"]).resolve()
    unixnu_root = resolve_unixnu_root(tree)
    out_dir = Path(req["output"]).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)

    data_path = Path(req["data_ramdisk"]).resolve()
    if not data_path.is_file():
        if not req.get("init_data"):
            raise SystemExit(f"Missing Data seed {data_path} and init_data is false")
        os_dmg = Path(req["os_image"]).resolve()
        mnt = out_dir / "os-mount"
        mnt.mkdir(parents=True, exist_ok=True)
        try:
            subprocess.run(["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mnt), str(os_dmg)], check=True)
            cmd = [
                sys.executable, str(tree / "scripts/make-data-seed.py"),
                str(mnt), str(data_path),
                "--gib", str(req.get("data_gib", 100)),
                "--build", str(req.get("build", "22G100")),
            ]
            if req.get("skip_setup", True):
                cmd.append("--skip-setup")
            subprocess.run(cmd, check=True)
        finally:
            subprocess.run(["hdiutil", "detach", str(mnt), "-force"], check=False)

    if req.get("gpu_addon") and req.get("trust_cache"):
        generated = {
            "data_ramdisk": str(data_path),
            "gpu_addon": str(Path(req["gpu_addon"]).resolve()),
            "trust_cache": str(Path(req["trust_cache"]).resolve()),
        }
        (out_dir / "generated.json").write_text(json.dumps(generated, indent=2) + "\n")
        return

    nm_src = resolve_nativemetal_source(tree, unixnu_root, device)
    nm_bundle = out_dir / "NativeAdrenoMetal.bundle"
    nm_cmd = [
        sys.executable, str(device / req.get("nativemetal_tool", "scripts/build-houji-nativemetal.py")),
        "--unixnu", str(unixnu_root),
        "--source", str(nm_src),
        "--pagesize", "4096",
        "--out", str(nm_bundle),
    ]
    if os.environ.get("CARGO_NET_OFFLINE", "").lower() in ("1", "true", "yes"):
        nm_cmd.append("--offline")
    air_seed = os.environ.get("HOUJI_AIR_SEED_PACK", "")
    if air_seed and Path(air_seed).is_file():
        nm_cmd += ["--seed-pack", str(Path(air_seed).resolve())]
    subprocess.run(nm_cmd, check=True)

    kb_dylib = out_dir / "HoujiKeyboardGeometry.dylib"
    ios_sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
    subprocess.run([
        "xcrun", "--sdk", "iphoneos", "clang++",
        "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
        "-std=c++17", "-dynamiclib", "-O2", "-fobjc-arc", "-Wall",
        "-install_name", "/usr/lib/HoujiKeyboardGeometry.dylib",
        str(device / req.get("kb_source", "userland/HoujiKeyboardGeometry.mm")),
        "-lobjc", "-framework", "Foundation", "-framework", "UIKit",
        "-framework", "CoreGraphics", "-framework", "CoreFoundation", "-framework", "Metal",
        "-o", str(kb_dylib),
    ], check=True)
    subprocess.run(["strip", "-x", str(kb_dylib)], check=True)
    subprocess.run([
        "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "com.houji.HoujiKeyboardGeometry", str(kb_dylib),
    ], check=True)

    loc_src = device / req.get("loc_source", "userland/HoujiLocationEureka.c")
    loc_dylib = out_dir / "HoujiLocationEureka.dylib"
    if loc_src.is_file():
        mg_tbd = out_dir / "libMobileGestalt.tbd"
        mg_tbd.write_text(
            "--- !tapi-tbd\n"
            "tbd-version:     4\n"
            "targets:         [ arm64e-ios, arm64-ios ]\n"
            "install-name:    '/usr/lib/libMobileGestalt.dylib'\n"
            "exports:\n"
            "  - targets:         [ arm64e-ios, arm64-ios ]\n"
            "    symbols:         [ _MGIsDeviceOfType ]\n"
            "...\n"
        )
        subprocess.run([
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
            "-dynamiclib", "-O2", "-Wall",
            "-install_name", "/System/Library/Extensions/HoujiLocationEureka.dylib",
            str(loc_src), f"-L{out_dir}", "-lMobileGestalt",
            "-o", str(loc_dylib),
        ], check=True)
        subprocess.run(["strip", "-x", str(loc_dylib)], check=True)
        subprocess.run([
            "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.HoujiLocationEureka", str(loc_dylib),
        ], check=True)

    bt_src = device / req.get("bt_source", "userland/HoujiBlueTool.c")
    bt_dylib = out_dir / "HoujiBlueTool.dylib"
    if bt_src.is_file():
        subprocess.run([
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
            "-dynamiclib", "-O2", "-Wall", "-fblocks", "-Wl,-not_for_dyld_shared_cache",
            "-install_name", "/System/Library/Extensions/HoujiBlueTool.dylib",
            str(bt_src),
            "-o", str(bt_dylib),
        ], check=True)
        subprocess.run(["strip", "-x", str(bt_dylib)], check=True)
        subprocess.run([
            "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.HoujiBlueTool", str(bt_dylib),
        ], check=True)

    bt_type0_src = device / req.get("bt_type0_source", "userland/HoujiBtType0.c")
    bt_type0_dylib = out_dir / "HoujiBtType0.dylib"
    if bt_type0_src.is_file():
        subprocess.run([
            "xcrun", "--sdk", "iphoneos", "clang",
            "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
            "-dynamiclib", "-O2", "-Wall", "-Wextra", "-Werror", "-Wl,-not_for_dyld_shared_cache",
            "-install_name", "/usr/lib/HoujiBtType0.dylib",
            str(bt_type0_src),
            "-o", str(bt_type0_dylib),
        ], check=True)
        subprocess.run(["strip", "-x", str(bt_type0_dylib)], check=True)
        subprocess.run([
            "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.HoujiBtType0", str(bt_type0_dylib),
        ], check=True)

    bt_patch_tool = device / req.get("bt_patch_tool", "scripts/patch-22G100-bluetoothd.py")
    patched_btd = out_dir / "bluetoothd"
    if bt_type0_dylib.is_file() and bt_patch_tool.is_file():
        stock_btd_env = os.environ.get("HOUJI_STOCK_BLUETOOTHD", "")
        stock_btd = Path(stock_btd_env).resolve() if stock_btd_env and Path(stock_btd_env).is_file() else None
        mnt_bt = None
        try:
            if stock_btd is None and req.get("os_image") and Path(req["os_image"]).is_file():
                mnt_bt = out_dir / "os-mount-bt"
                mnt_bt.mkdir(parents=True, exist_ok=True)
                subprocess.run(["hdiutil", "attach", "-readonly", "-nobrowse", "-mountpoint", str(mnt_bt), str(Path(req["os_image"]).resolve())], check=True)
                cand = mnt_bt / "usr/sbin/bluetoothd"
                if cand.is_file():
                    stock_btd = cand
            if stock_btd is not None and stock_btd.is_file():
                ent_plist = out_dir / "bluetoothd.entitlements.plist"
                ent_res = subprocess.run(
                    ["/usr/bin/codesign", "-d", "--entitlements", "-", "--xml", str(stock_btd)],
                    capture_output=True, check=True,
                )
                ent_plist.write_bytes(ent_res.stdout)
                subprocess.run([
                    sys.executable, str(bt_patch_tool),
                    "--input", str(stock_btd),
                    "--output", str(patched_btd),
                ], check=True)
                subprocess.run([
                    "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
                    "--identifier", "com.apple.bluetoothd",
                    "--entitlements", str(ent_plist),
                    "--generate-entitlement-der",
                    str(patched_btd),
                ], check=True)
                print(f"Runtime patched 22G100 Type0 bluetoothd from {stock_btd}", flush=True)
            else:
                print("NOTE: stock 22G100 bluetoothd not supplied (os_image/HOUJI_STOCK_BLUETOOTHD); skipping Type0 bluetoothd patch", flush=True)
        finally:
            if mnt_bt is not None:
                subprocess.run(["hdiutil", "detach", str(mnt_bt), "-force"], check=False)

    cam_hal_tool = device / req.get("camera_hal_tool", "scripts/build-houji-camera-hal.py")
    cam_src_dir = device / "userland/HoujiCameraHal"
    cam_uapi_dir = device / "drivers/HoujiCamera"
    cam_dylib = out_dir / "HoujiCameraHal.dylib"
    if cam_hal_tool.is_file() and (cam_src_dir / "HoujiCameraHal.mm").is_file():
        subprocess.run([
            sys.executable, str(cam_hal_tool),
            "--src-dir", str(cam_src_dir),
            "--uapi-dir", str(cam_uapi_dir),
            "--out-dir", str(out_dir / "camhal-build"),
            "--out-dylib", str(cam_dylib),
        ], check=True)

    voap_src = device / req.get("voap_source", "userland/HoujiVoiceOnAp.cpp")
    voap_dylib = out_dir / "HoujiVoiceOnAp.dylib"
    if voap_src.is_file():
        (out_dir / "libCommCenterBase.tbd").write_text(
            "--- !tapi-tbd\n"
            "tbd-version:     4\n"
            "targets:         [ arm64e-ios, arm64-ios ]\n"
            "install-name:    '/System/Library/Frameworks/CoreTelephony.framework/Support/libCommCenterBase.dylib'\n"
            "exports:\n"
            "  - targets:         [ arm64e-ios, arm64-ios ]\n"
            "    symbols:         [ __ZN2sd28IMSSubscriberConfigInterface21shouldUseAPMediaStackEbbb ]\n"
            "...\n"
        )
        (out_dir / "libSystemDetermination.tbd").write_text(
            "--- !tapi-tbd\n"
            "tbd-version:     4\n"
            "targets:         [ arm64e-ios, arm64-ios ]\n"
            "install-name:    '/System/Library/Frameworks/CoreTelephony.framework/Support/libSystemDetermination.dylib'\n"
            "exports:\n"
            "  - targets:         [ arm64e-ios, arm64-ios ]\n"
            "    symbols:         [ __ZNK2sd19IMSSubscriberConfig12isAPOnlyModeEb ]\n"
            "...\n"
        )
        (out_dir / "libCarrierBundleUtilities.tbd").write_text(
            "--- !tapi-tbd\n"
            "tbd-version:     4\n"
            "targets:         [ arm64e-ios, arm64-ios ]\n"
            "install-name:    '/usr/lib/CarrierBundleUtilities.dylib'\n"
            "exports:\n"
            "  - targets:         [ arm64e-ios, arm64-ios ]\n"
            "    symbols:\n"
            "      - __Z28dictAfterMergingPlistsAtPathRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEERKNS_6vectorIS5_NS3_IS5_EEEE\n"
            "      - __Z28VerifyCarrierBundleSignatureRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType16SignatureKeyType\n"
            "      - __Z35VerifyCarrierBundleSignatureForTypeRKNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE15CBSignatureType\n"
            "      - __Z50VerifyCarrierBundleVersionsXMLSignatureWithKeyTypePK14__CFDictionary16CBVersionsFormat15CBSignatureType16SignatureKeyType\n"
            "...\n"
        )
        subprocess.run([
            "xcrun", "--sdk", "iphoneos", "clang++",
            "-target", "arm64e-apple-ios18.0", "-isysroot", ios_sdk,
            "-std=c++17", "-dynamiclib", "-O2", "-Wall", "-Wextra", "-Werror", "-Wl,-not_for_dyld_shared_cache",
            "-install_name", "/System/Library/Extensions/HoujiVoiceOnAp.dylib",
            str(voap_src),
            "-framework", "CoreFoundation",
            f"-L{out_dir}", "-lCommCenterBase", "-lSystemDetermination", "-lCarrierBundleUtilities",
            "-o", str(voap_dylib),
        ], check=True)
        subprocess.run(["strip", "-x", str(voap_dylib)], check=True)
        subprocess.run([
            "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
            "--identifier", "org.unixnu.HoujiVoiceOnAp", str(voap_dylib),
        ], check=True)

    audio_out = out_dir / "audio-hal"
    audio_out.mkdir(parents=True, exist_ok=True)
    subprocess.run([
        sys.executable, str(device / req.get("audio_tool", "scripts/build-houji-audio-hal.py")),
        str(audio_out),
    ], check=True)
    audio_driver = audio_out / "HoujiAudio.driver"

    entries: list[tuple[str, int, bytes]] = [
        ("addons/NativeAdrenoMetal.clients", 0o644, b"*\n"),
        ("addons/NativeAdrenoMetal.publish", 0o644, b"1\n"),
        ("addons/HoujiKeyboardGeometry.dylib", 0o755, kb_dylib.read_bytes()),
    ]
    cdhashes = [
        extract_cdhash(nm_bundle / "NativeAdrenoMetal"),
        extract_cdhash(kb_dylib),
    ]
    if cam_dylib.is_file():
        entries.append(("addons/HoujiCameraHal.dylib", 0o755, cam_dylib.read_bytes()))
        cdhashes.append(extract_cdhash(cam_dylib))
    if loc_dylib.is_file():
        entries.append(("addons/HoujiLocationEureka.dylib", 0o755, loc_dylib.read_bytes()))
        cdhashes.append(extract_cdhash(loc_dylib))
    if bt_dylib.is_file():
        entries.append(("addons/HoujiBlueTool.dylib", 0o755, bt_dylib.read_bytes()))
        cdhashes.append(extract_cdhash(bt_dylib))
    if voap_dylib.is_file():
        entries.append(("addons/HoujiVoiceOnAp.dylib", 0o755, voap_dylib.read_bytes()))
        cdhashes.append(extract_cdhash(voap_dylib))
    if bt_type0_dylib.is_file():
        entries.append(("bt-lib/HoujiBtType0.dylib", 0o755, bt_type0_dylib.read_bytes()))
        cdhashes.append(extract_cdhash(bt_type0_dylib))
    if patched_btd.is_file():
        entries.append(("bt-sbin/bluetoothd", 0o755, patched_btd.read_bytes()))
        cdhashes.append(extract_cdhash(patched_btd))

    bt_fw_dir = Path(os.environ.get("HOUJI_BT_FW_DIR", str(device / ".cache/firmware/bluetooth")))
    if bt_fw_dir.is_dir():
        bt_fw_count = 0
        for fp in sorted(bt_fw_dir.iterdir()):
            if fp.is_file() and (fp.name.startswith("hmtbtfw") or fp.name.startswith("hmtnv")):
                entries.append((f"firmware/qca/{fp.name}", 0o644, fp.read_bytes()))
                bt_fw_count += 1
        if bt_fw_count:
            print(f"Runtime BT firmware staged: {bt_fw_count} files from {bt_fw_dir}", flush=True)

    for fp in sorted(nm_bundle.rglob("*")):
        if not fp.is_file():
            continue
        rel = fp.relative_to(nm_bundle).as_posix()
        mode = 0o755 if rel == "NativeAdrenoMetal" else 0o644
        entries.append((f"addons/NativeAdrenoMetal.bundle/{rel}", mode, fp.read_bytes()))

    if audio_driver.is_dir():
        for fp in sorted(audio_driver.rglob("*")):
            if not fp.is_file():
                continue
            rel = fp.relative_to(audio_driver).as_posix()
            is_bin = fp.name == "HoujiAudio"
            entries.append((f"audio/HoujiAudio.driver/{rel}", 0o755 if is_bin else 0o644, fp.read_bytes()))
            if is_bin:
                cdhashes.append(extract_cdhash(fp))

    extra_dir = os.environ.get("HOUJI_EXTRA_ADDON_DIR", "")
    if extra_dir and Path(extra_dir).is_dir():
        extra_root = Path(extra_dir).resolve()
        existing_names = {name for name, _, _ in entries}
        for fp in sorted(extra_root.rglob("*")):
            if not fp.is_file():
                continue
            rel = fp.relative_to(extra_root).as_posix()
            if rel in existing_names:
                continue
            mode = 0o755 if os.access(fp, os.X_OK) else 0o644
            entries.append((rel, mode, fp.read_bytes()))
            h = try_extract_cdhash(fp)
            if h:
                cdhashes.append(h)

    body = bytearray()
    for name, mode, raw in entries:
        nb = name.encode("utf-8") + b"\0"
        packed = zlib.compress(raw, 6)
        body += struct.pack("<IIQQ", len(nb), mode, len(raw), len(packed))
        body += nb + bytes((-len(nb)) % 8)
        body += packed + bytes((-len(packed)) % 8)

    out_addon = out_dir / "houji-ios18-nativemetal-v2.gpuaddon"
    out_addon.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + body)

    modules = [decode_trustcache_file(Path(p)) for p in req.get("trust_modules", [])]
    modules.append(build_trustcache_module(cdhashes))
    out_tc = out_dir / "trustcache-22G100-houji.bundle"
    out_tc.write_bytes(bundle_trustcaches(modules))

    generated = {
        "data_ramdisk": str(data_path),
        "gpu_addon": str(out_addon),
        "trust_cache": str(out_tc),
    }
    (out_dir / "generated.json").write_text(json.dumps(generated, indent=2) + "\n")
    print(f"Runtime prepared: addon={out_addon.name} ({len(entries)} entries), tc={out_tc.name} ({len(cdhashes)} extra CDHashes)", flush=True)


if __name__ == "__main__":
    main()
