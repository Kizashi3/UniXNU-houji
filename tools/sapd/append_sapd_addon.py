#!/usr/bin/env python3
"""Append sapd-ios, redwood_anisetted, libhouji-mescal.dylib, anisette URL, and merged launchd.plist/.sig to NGPUADD2 and TrustCache."""
import argparse
import hashlib
import json
import struct
import subprocess
import sys
import zlib
from pathlib import Path


def pad8(b: bytes) -> bytes:
    return b + bytes(-len(b) % 8)


def extract_macho_cdhash(path: Path) -> str:
    data = path.read_bytes()
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        raise ValueError(f"{path}: expected 64-bit Mach-O")
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off = 32
    cs_off = cs_sz = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", data, off)
        if cmd == 0x1D:
            cs_off, cs_sz = struct.unpack_from("<II", data, off + 8)
            break
        off += sz
    if not cs_off or not cs_sz:
        raise ValueError(f"{path}: missing LC_CODE_SIGNATURE")
    sb = data[cs_off : cs_off + cs_sz]
    sb_magic, _, sb_cnt = struct.unpack_from(">III", sb, 0)
    if sb_magic != 0xFADE0CC0:
        raise ValueError(f"{path}: bad SuperBlob magic")
    cands = []
    for i in range(sb_cnt):
        btype, boff = struct.unpack_from(">II", sb, 12 + i * 8)
        bmagic, blen = struct.unpack_from(">II", sb, boff)
        if bmagic == 0xFADE0C02:
            htype = sb[boff + 37]
            blob = sb[boff : boff + blen]
            if htype == 2:
                cands.append((btype, hashlib.sha256(blob).digest()[:20].hex()))
            elif htype == 1:
                cands.append((btype, hashlib.sha1(blob).digest()[:20].hex()))
    if not cands:
        raise ValueError(f"{path}: no CodeDirectory found")
    cands.sort(key=lambda x: x[0])
    return cands[0][1]


def extract_detached_cdhash(sig_path: Path) -> str:
    sb = sig_path.read_bytes()
    sb_magic, _, sb_cnt = struct.unpack_from(">III", sb, 0)
    if sb_magic != 0xFADE0CC0:
        raise ValueError(f"{sig_path}: bad SuperBlob magic")
    cands = []
    for i in range(sb_cnt):
        btype, boff = struct.unpack_from(">II", sb, 12 + i * 8)
        bmagic, blen = struct.unpack_from(">II", sb, boff)
        if bmagic == 0xFADE0C02:
            htype = sb[boff + 37]
            blob = sb[boff : boff + blen]
            if htype == 2:
                cands.append((btype, hashlib.sha256(blob).digest()[:20].hex()))
    if not cands:
        raise ValueError(f"{sig_path}: no SHA-256 CodeDirectory found")
    cands.sort(key=lambda x: x[0])
    return cands[0][1]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--in-addon", type=Path, required=True)
    parser.add_argument("--out-addon", type=Path, required=True)
    parser.add_argument("--in-trust", type=Path, required=True)
    parser.add_argument("--out-trust", type=Path, required=True)
    parser.add_argument("--sapd-ios", type=Path, required=True)
    parser.add_argument("--anisetted", type=Path, required=True)
    parser.add_argument("--mescal-dylib", type=Path, required=True)
    parser.add_argument("--fpdec", type=Path, default=None)
    parser.add_argument("--ldid", type=Path, default=None)
    parser.add_argument("--launchd-plist", type=Path, required=True)
    parser.add_argument("--launchd-sig", type=Path, required=True)
    parser.add_argument("--anisette-url", default="http://127.0.0.1:6969")
    parser.add_argument("--trust-tool", type=Path, default=Path("/home/yun/houji-ios18-work/UniXNU/scripts/trust-append-module.py"))
    args = parser.parse_args()

    blob = args.in_addon.read_bytes()
    assert blob[:8] == b"NGPUADD2", f"Bad magic: {blob[:8]!r}"
    count, flags, total = struct.unpack_from("<IIQ", blob, 8)
    assert total == len(blob), f"Size mismatch: header={total} actual={len(blob)}"

    items = [
        ("usr-libexec/sapd-ios", 0o755, args.sapd_ios.read_bytes()),
        ("usr-libexec/redwood_anisetted", 0o755, args.anisetted.read_bytes()),
        ("addons/libhouji-mescal.dylib", 0o755, args.mescal_dylib.read_bytes()),
        ("addons/houji-anisette-url.txt", 0o644, (args.anisette_url.strip() + "\n").encode("utf-8")),
        ("xpc/launchd.plist", 0o644, args.launchd_plist.read_bytes()),
        ("xpc/launchd.plist.sig", 0o644, args.launchd_sig.read_bytes()),
    ]
    if args.fpdec is not None:
        items.append(("usr-libexec/redwood_fpdec", 0o755, args.fpdec.read_bytes()))
    if args.ldid is not None:
        items.append(("usr-libexec/ldid", 0o755, args.ldid.read_bytes()))

    entries = bytearray()
    for name, mode, raw in items:
        encoded = name.encode("ascii") + b"\x00"
        packed = zlib.compress(raw, 9)
        entries.extend(struct.pack("<IIQQ", len(encoded), mode, len(raw), len(packed)))
        entries.extend(pad8(encoded))
        entries.extend(pad8(packed))

    new_body = blob[24:] + bytes(entries)
    new_blob = b"NGPUADD2" + struct.pack("<IIQ", count + len(items), flags, 24 + len(new_body)) + new_body
    args.out_addon.write_bytes(new_blob)
    print(f"OK gpuaddon: {count} -> {count + len(items)} files, {len(blob)} -> {len(new_blob)} bytes ({args.out_addon})")

    cdhashes = [
        extract_macho_cdhash(args.sapd_ios),
        extract_macho_cdhash(args.anisetted),
        extract_macho_cdhash(args.mescal_dylib),
        extract_detached_cdhash(args.launchd_sig),
    ]
    if args.fpdec is not None:
        cdhashes.append(extract_macho_cdhash(args.fpdec))
    if args.ldid is not None:
        cdhashes.append(extract_macho_cdhash(args.ldid))
    subprocess.run(
        [sys.executable, str(args.trust_tool), str(args.in_trust), str(args.out_trust), *cdhashes],
        check=True,
    )
    print(f"OK trustcache: appended {len(cdhashes)} cdhashes -> {args.out_trust}: {json.dumps(cdhashes)}")


if __name__ == "__main__":
    main()
