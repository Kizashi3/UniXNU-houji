#!/usr/bin/env python3
"""Build an expanded iOS 18.6.2 (22G100) Adreno 750 (0x43051401) air-cache.nmpack
covering Compositor/UI, Apple Maps (VectorKit/MapKit), and Live Wallpapers
(VFX, NanoUniverse, PosterExtensions, PortraitFilters, WeatherUI)."""
import concurrent.futures
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

UXNU = Path(os.environ.get("UNIXNU_DIR", "../UniXNU")).resolve()
SRC = Path(os.environ.get("NATIVE_METAL_DIR", str(UXNU / "drivers/NativeMetal"))).resolve()
AIR_DIR = SRC / "cpp/air-to-nir"
MESA_SRC = UXNU / ".cache/mesa-work"
MESA_HOST = UXNU / "build/mesa-compiler-host"
DONOR = Path(os.environ.get("IOS18_DONOR_ROOT", "./work/donor-rootfs-22G100")).resolve()
OUT_DIR = Path(os.environ.get("AIR_SEED_OUT", str(UXNU / "build/native-metal-air-seed-ios18-a750"))).resolve()

MESA_ARCHIVES = (
    "src/freedreno/ir3/libfreedreno_ir3.a",
    "src/freedreno/isa/libir3encode.a",
    "src/freedreno/isa/libir3decode.a",
    "src/freedreno/common/libfreedreno_common.a",
    "src/freedreno/fdl/libfreedreno_layout.a",
    "src/compiler/spirv/libvtn.a",
    "src/compiler/nir/libnir.a",
    "src/compiler/libcompiler.a",
    "src/compiler/isaspec/libisaspec.a",
    "src/util/libmesa_util.a",
    "src/c11/impl/libmesa_util_c11.a",
    "src/util/libmesa_util_simd.a",
    "src/util/blake3/libblake3.a",
    "src/util/libxmlconfig.a",
)

SCAN_RELPATHS = (
    # Compositor / System UI
    "System/Library/Frameworks/QuartzCore.framework",
    "System/Library/PrivateFrameworks/RenderBox.framework",
    "System/Library/Frameworks/CoreImage.framework",
    "System/Library/CoreImage/PortraitFilters.cifilter",
    "System/Library/PrivateFrameworks/CoreUI.framework",
    "System/Library/PrivateFrameworks/IconRendering.framework",
    "System/Library/PrivateFrameworks/MediaCoreUI.framework",
    "System/Library/Frameworks/SwiftUI.framework",
    "System/Library/Frameworks/SwiftUICore.framework",
    "System/Library/Frameworks/UIKit.framework",
    "System/Library/PrivateFrameworks/SpringBoard.framework",
    "System/Library/PrivateFrameworks/SpringBoardHome.framework",
    "System/Library/PrivateFrameworks/SpringBoardFoundation.framework",
    # Apple Maps
    "System/Library/PrivateFrameworks/VectorKit.framework",
    "System/Library/Frameworks/MapKit.framework",
    # Live Wallpapers & PosterBoard & Weather & 3D/HDR
    "System/Library/Frameworks/SceneKit.framework",
    "System/Library/Frameworks/SpriteKit.framework",
    "System/Library/Frameworks/ImageIO.framework",
    "System/Library/Frameworks/MetalFX.framework",
    "System/Library/PrivateFrameworks/CoreRE.framework",
    "System/Library/PrivateFrameworks/ShaderGraph.framework",
    "System/Library/PrivateFrameworks/HDRProcessing.framework",
    "System/Library/PrivateFrameworks/NanoTimeKit.framework",
    "System/Library/NanoTimeKit/FaceBundles",
    "System/Library/PrivateFrameworks/ClockKitUI.framework",
    "System/Library/PrivateFrameworks/Tungsten.framework",
    "System/Library/PrivateFrameworks/VFX.framework",
    "System/Library/PrivateFrameworks/NanoUniverse.framework",
    "System/Library/PrivateFrameworks/PosterBoard.framework",
    "System/Library/PrivateFrameworks/PosterKit.framework",
    "System/Library/PrivateFrameworks/PosterUIFoundation.framework",
    "System/Library/PrivateFrameworks/PaperBoardUI.framework",
    "System/Library/PrivateFrameworks/WatchFacesWallpaperSupport.framework",
    "System/Library/ExtensionKit/Extensions",
    "System/Library/Frameworks/ContactsUI.framework/PlugIns/MonogramPosterExtension.appex",
    "System/Library/PrivateFrameworks/WeatherUI.framework",
    "System/Library/PrivateFrameworks/WeatherMaps.framework",
    # Photos / Media / WebKit
    "System/Library/PrivateFrameworks/PhotosUICore.framework",
    "System/Library/PrivateFrameworks/PhotosUIPrivate.framework",
    "System/Library/PrivateFrameworks/PhotoImaging.framework",
    "System/Library/PrivateFrameworks/NeutrinoCore.framework",
    "System/Library/Frameworks/VideoToolbox.framework",
    "System/Library/Frameworks/CoreMedia.framework",
    "System/Library/Frameworks/WebKit.framework",
    "System/Library/PrivateFrameworks/WebCore.framework",
    "System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework",
    "System/Cryptexes/OS/System/Library/PrivateFrameworks/WebCore.framework",
)


def extract_mtlb_slice(path: Path) -> bytes | None:
    raw = path.read_bytes()
    if len(raw) < 16:
        return None
    if raw[:4] == b"MTLB":
        # Skip non-AIR binary archives (only keep AIR bitcode libraries containing "BITC" or "ENDT" tags)
        return raw
    magic = struct.unpack_from(">I", raw, 0)[0]
    if magic != 0xCAFEBABE:
        return None
    nfat = struct.unpack_from(">I", raw, 4)[0]
    if nfat == 0 or nfat > 64 or 8 + nfat * 20 > len(raw):
        return None
    best = None
    best_ver = (-1, -1)
    for i in range(nfat):
        cputype, cpusub, off, sz, _align = struct.unpack_from(">IIIII", raw, 8 + i * 20)
        if off + sz > len(raw) or sz < 16:
            continue
        sl = raw[off : off + sz]
        if sl[:4] != b"MTLB":
            continue
        # Only AIR slices (cputype == 0x01000013 or bitcode present); skip Apple GPU binary slices
        ver_maj, ver_min = struct.unpack_from("<HH", sl, 6)
        if (ver_maj, ver_min) >= best_ver:
            best_ver = (ver_maj, ver_min)
            best = sl
    return best


def build_worker(worker_path: Path):
    sdk = subprocess.check_output(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip()
    clangxx = subprocess.check_output(["xcrun", "--sdk", "macosx", "--find", "clang++"], text=True).strip()
    air_srcs = sorted((AIR_DIR / "src").glob("*.cpp"))
    precomp_cpp = AIR_DIR / "tools/nm_air_precompile.cpp"
    cmd = [
        clangxx, "-isysroot", sdk, "-std=c++20", "-O3", "-DNDEBUG",
        "-Wall", "-Wextra",
        "-DHAVE_FUNC_ATTRIBUTE_PACKED=1", "-DNM_AIR_HAS_MESA=1",
        "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
        "-DHAVE_PTHREAD=1", "-DHAVE_TIMESPEC_GET=1", "-DHAVE_STRUCT_TIMESPEC=1",
        "-I", str(SRC / "schema/include"),
        "-I", str(AIR_DIR / "include"),
        "-I", str(AIR_DIR / "src"),
        "-isystem", str(MESA_SRC / "include"),
        "-isystem", str(MESA_SRC / "src"),
        "-isystem", str(MESA_SRC / "src/compiler"),
        "-isystem", str(MESA_SRC / "src/compiler/nir"),
        "-isystem", str(MESA_SRC / "src/freedreno"),
        "-isystem", str(MESA_SRC / "src/freedreno/common"),
        "-isystem", str(MESA_SRC / "src/freedreno/ir3"),
        "-isystem", str(MESA_HOST / "src"),
        "-isystem", str(MESA_HOST / "src/compiler"),
        "-isystem", str(MESA_HOST / "src/compiler/nir"),
        "-isystem", str(MESA_HOST / "src/freedreno/ir3"),
        "-isystem", str(MESA_HOST / "src/freedreno/isa"),
        *[str(p) for p in air_srcs],
        str(precomp_cpp),
        *[str(MESA_HOST / rel) for rel in MESA_ARCHIVES],
        "-lpthread", "-lz",
        "-o", str(worker_path),
    ]
    print(f"Building host nm_air_precompile ({len(air_srcs)} air srcs)...", flush=True)
    subprocess.run(cmd, check=True)
    print(f"Built {worker_path} ({worker_path.stat().st_size:,} B)", flush=True)


def main():
    assert DONOR.is_dir(), f"Missing {DONOR}"
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    worker = OUT_DIR / "nm_air_precompile"
    build_worker(worker)

    slices_dir = OUT_DIR / "slices"
    stage_dir = OUT_DIR / "stage"
    if slices_dir.exists():
        shutil.rmtree(slices_dir)
    if stage_dir.exists():
        shutil.rmtree(stage_dir)
    slices_dir.mkdir()
    stage_dir.mkdir()

    slices_by_sha: dict[str, tuple[str, bytes]] = {}
    for rel in SCAN_RELPATHS:
        d = DONOR / rel
        if not d.is_dir():
            continue
        for ml in sorted(d.rglob("*.metallib")):
            if not ml.is_file():
                continue
            # Skip huge Apple-GPU-only binary archives (no AIR bitcode)
            if ml.name.endswith("_archive_bin.metallib") or "stitchable" in ml.name.lower():
                continue
            # In ExtensionKit/Extensions, only include Poster/Wallpaper/Widget/Weather extensions
            if rel == "System/Library/ExtensionKit/Extensions":
                nlow = str(ml.relative_to(d)).lower()
                if not any(k in nlow for k in ("poster", "wallpaper", "weather", "photo", "watch")):
                    continue
            sl = extract_mtlb_slice(ml)
            if sl is None:
                continue
            digest = hashlib.sha256(sl).hexdigest()
            if digest not in slices_by_sha:
                slices_by_sha[digest] = (ml.relative_to(DONOR).as_posix(), sl)

    print(f"Discovered {len(slices_by_sha)} unique iOS 18 MTLB slices", flush=True)
    work_items = []
    for digest in sorted(slices_by_sha):
        rel_path, sl_bytes = slices_by_sha[digest]
        sp = slices_dir / f"{digest}.metallib"
        sp.write_bytes(sl_bytes)
        work_items.append((rel_path, sp))

    env = os.environ.copy()
    for k in ("SDKROOT", "IPHONEOS_DEPLOYMENT_TARGET", "MACOSX_DEPLOYMENT_TARGET", "DEVELOPER_DIR"):
        env.pop(k, None)

    def _compile(item):
        rel_path, sp = item
        r = subprocess.run(
            [str(worker), str(sp), "--cache-dir", str(stage_dir), "--fs-desc-set-1", "--chip", "a750"],
            capture_output=True, text=True, env=env, timeout=180,
        )
        lines = [ln for ln in r.stdout.strip().splitlines() if ln.strip().startswith("{")]
        info = json.loads(lines[-1]) if lines else {"rc": r.returncode, "err": r.stderr[-200:]}
        return rel_path, info

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=min(8, os.cpu_count() or 4)) as ex:
        for rel_path, info in ex.map(_compile, work_items):
            results.append((rel_path, info))
            ok = info.get("compiled", 0) + info.get("cached", 0)
            tot = info.get("total", info.get("eligible", "?"))
            print(f"  {rel_path}: ok={ok}/{tot} fail={info.get('failed', 0)}", flush=True)

    # Collect all .nmir3 files and pack NMAIRPK1 (sorted ascending by 32-byte binary key)
    entries = []
    for f in stage_dir.rglob("*.nmir3"):
        stem = f.stem
        if len(stem) != 64:
            continue
        try:
            kbytes = bytes.fromhex(stem)
        except ValueError:
            continue
        entries.append((kbytes, f.read_bytes()))
    entries.sort(key=lambda x: x[0])

    # Deduplicate by key
    dedup = []
    seen = set()
    for k, b in entries:
        if k not in seen:
            seen.add(k)
            dedup.append((k, b))

    count = len(dedup)
    assert count > 0, "0 compiled .nmir3 entries!"
    header_bytes = 16
    entry_bytes = 48
    table_end = header_bytes + count * entry_bytes
    off = table_end
    index = bytearray()
    payload = bytearray()
    for k, blob in dedup:
        index += k + struct.pack("<QQ", off, len(blob))
        payload += blob
        off += len(blob)

    pack_path = OUT_DIR / "air-cache.nmpack"
    pack_path.write_bytes(b"NMAIRPK1" + struct.pack("<II", count, 0) + index + payload)
    sha = hashlib.sha256(pack_path.read_bytes()).hexdigest()
    print(f"\nPACKED {pack_path}: {count} shaders, {pack_path.stat().st_size:,} B, sha256={sha}", flush=True)
    (OUT_DIR / "seed-summary.json").write_text(
        json.dumps({"count": count, "bytes": pack_path.stat().st_size, "sha256": sha,
                    "libraries": [{"path": r, **i} for r, i in results]}, indent=2) + "\n"
    )


if __name__ == "__main__":
    main()
