#!/usr/bin/env python3
"""Build Xiaomi 14 (houji) HoujiCameraHal.dylib (arm64e + Adreno 750 Metal Compute ISP metallib),
4K ad-hoc sign it, and inject it into an NGPUADD2 .gpuaddon + external TrustCache bundle."""
import argparse
import hashlib
import re
import struct
import subprocess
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


def parse_ngpuadd2(raw: bytes) -> list[tuple[str, int, bytes]]:
    if raw[:8] != b"NGPUADD2":
        raise SystemExit("Invalid NGPUADD2 magic")
    cnt, _flags, _total = struct.unpack_from("<IIQ", raw, 8)
    off = 24
    out = []
    for _ in range(cnt):
        nlen, mode, ulen, plen = struct.unpack_from("<IIQQ", raw, off)
        off += 24
        name = raw[off:off + nlen].rstrip(b"\x00").decode("utf-8")
        off += nlen + ((-nlen) % 8)
        packed = raw[off:off + plen]
        off += plen + ((-plen) % 8)
        data = zlib.decompress(packed)
        if len(data) != ulen:
            raise SystemExit(f"Decompressed size mismatch for {name}")
        out.append((name, mode, data))
    return out


def pack_ngpuadd2(entries: list[tuple[str, int, bytes]]) -> bytes:
    body = bytearray()
    for name, mode, raw in entries:
        nb = name.encode("utf-8") + b"\x00"
        packed = zlib.compress(raw, 6)
        body += struct.pack("<IIQQ", len(nb), mode, len(raw), len(packed))
        body += nb + bytes((-len(nb)) % 8)
        body += packed + bytes((-len(packed)) % 8)
    return b"NGPUADD2" + struct.pack("<IIQ", len(entries), 0, 24 + len(body)) + body


def parse_tc_bundle(raw: bytes) -> list[bytes]:
    n = struct.unpack_from("<I", raw, 0)[0]
    offs = list(struct.unpack_from(f"<{n}I", raw, 4))
    offs.append(len(raw))
    return [raw[offs[i]:offs[i + 1]] for i in range(n)]


def pack_tc_bundle(mods: list[bytes]) -> bytes:
    cur = 4 + 4 * len(mods)
    starts = []
    for m in mods:
        starts.append(cur)
        cur += len(m)
    return struct.pack("<I", len(mods)) + struct.pack(f"<{len(mods)}I", *starts) + b"".join(mods)


def add_cdhash_to_last_tc_module(mod: bytes, new_hashes: list[str]) -> bytes:
    ver, _uid, cnt = struct.unpack_from("<I16sI", mod, 0)
    if ver != 2:
        raise SystemExit(f"Unexpected TC module version {ver}")
    existing = {}
    for i in range(cnt):
        e = mod[24 + i * 24 : 24 + (i + 1) * 24]
        existing[e[:20]] = e[20:]
    for h in new_hashes:
        existing[bytes.fromhex(h)] = bytes([2, 0, 0, 0])
    keys = sorted(existing.keys())
    uid = hashlib.sha256(b"".join(keys)).digest()[:16]
    return struct.pack("<I16sI", 2, uid, len(keys)) + b"".join(k + existing[k] for k in keys)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src-dir", type=Path, required=True)
    ap.add_argument("--uapi-dir", type=Path, required=True)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--out-dylib", type=Path, default=None,
                    help="Optional standalone output path for signed HoujiCameraHal.dylib (skips addon/TC repack)")
    ap.add_argument("--base-addon", type=Path, default=None)
    ap.add_argument("--base-tc", type=Path, default=None)
    ap.add_argument("--out-addon", type=Path, default=None)
    ap.add_argument("--out-tc", type=Path, default=None)
    args = ap.parse_args()
    if args.out_dylib is None and not (args.base_addon and args.base_tc and args.out_addon and args.out_tc):
        ap.error("Provide either --out-dylib or all of --base-addon/--base-tc/--out-addon/--out-tc")

    args.out_dir.mkdir(parents=True, exist_ok=True)
    sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()

    # 1. Compile Adreno 750 Metal Compute ISP shader offline -> .metallib -> C byte array
    air = args.out_dir / "HoujiCameraIsp.air"
    mlib = args.out_dir / "HoujiCameraIsp.metallib"
    mlib_c = args.out_dir / "HoujiCameraIspMetallib.cpp"
    subprocess.run([
        "xcrun", "-sdk", "iphoneos", "metal", "-O2", "-mios-version-min=17.0",
        "-c", str(args.src_dir / "HoujiCameraIsp.metal"), "-o", str(air),
    ], check=True)
    subprocess.run([
        "xcrun", "-sdk", "iphoneos", "metallib", str(air), "-o", str(mlib),
    ], check=True)
    mb = mlib.read_bytes()
    hex_rows = []
    for i in range(0, len(mb), 16):
        hex_rows.append("  " + ", ".join(f"0x{b:02x}" for b in mb[i:i + 16]) + ",")
    mlib_c.write_text(
        'extern "C" {\n'
        'extern const unsigned char gHoujiCameraIspMetallib[];\n'
        'extern const unsigned int gHoujiCameraIspMetallibLen;\n'
        'const unsigned char gHoujiCameraIspMetallib[] = {\n'
        + "\n".join(hex_rows)
        + f'\n}};\nconst unsigned int gHoujiCameraIspMetallibLen = {len(mb)}u;\n'
        '}\n'
    )
    print(f"Compiled Metal ISP library: {len(mb)} bytes")

    # 2. Compile HoujiCameraHal.dylib (-arch arm64e, iOS 18.0, 4K ad-hoc signed)
    dylib = args.out_dir / "HoujiCameraHal.dylib"
    subprocess.run([
        "xcrun", "-sdk", "iphoneos", "clang++",
        "-arch", "arm64e", "-isysroot", sdk, "-miphoneos-version-min=18.0",
        "-O2", "-std=c++17", "-fobjc-arc", "-dynamiclib",
        "-Wall", "-Wextra", "-Wno-unused-parameter",
        "-I", str(args.src_dir), "-I", str(args.uapi_dir),
        "-install_name", "/System/Library/Extensions/HoujiCameraHal.dylib",
        str(args.src_dir / "HoujiCameraClient.mm"),
        str(args.src_dir / "HoujiCameraIsp.mm"),
        str(args.src_dir / "HoujiCameraHal.mm"),
        str(mlib_c),
        "-framework", "Accelerate",
        "-framework", "Foundation",
        "-framework", "CoreFoundation",
        "-framework", "CoreGraphics",
        "-framework", "CoreMedia",
        "-framework", "CoreVideo",
        "-framework", "IOSurface",
        "-framework", "ImageIO",
        "-framework", "Metal",
        "-lobjc",
        "-o", str(dylib),
    ], check=True)
    subprocess.run(["strip", "-x", str(dylib)], check=True)
    subprocess.run([
        "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "org.unixnu.HoujiCameraHal", str(dylib),
    ], check=True)
    cdhash = extract_cdhash(dylib)
    print(f"Built & 4K-signed {dylib.name} ({dylib.stat().st_size} B) CDHash={cdhash}")

    if args.out_dylib is not None:
        args.out_dylib.parent.mkdir(parents=True, exist_ok=True)
        if args.out_dylib.resolve() != dylib.resolve():
            args.out_dylib.write_bytes(dylib.read_bytes())
        return 0

    # 3. Inject into NGPUADD2 .gpuaddon & external TrustCache bundle
    entries = [(n, m, d) for (n, m, d) in parse_ngpuadd2(args.base_addon.read_bytes())
               if n != "addons/HoujiCameraHal.dylib"]
    entries.append(("addons/HoujiCameraHal.dylib", 0o755, dylib.read_bytes()))
    args.out_addon.write_bytes(pack_ngpuadd2(entries))

    mods = parse_tc_bundle(args.base_tc.read_bytes())
    mods[-1] = add_cdhash_to_last_tc_module(mods[-1], [cdhash])
    args.out_tc.write_bytes(pack_tc_bundle(mods))
    print(f"Packed {args.out_addon.name} ({len(entries)} entries) + {args.out_tc.name} (+CDHash)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
