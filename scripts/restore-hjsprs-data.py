#!/usr/bin/env python3
"""Verify and expand an HJSPRS01 gzip sparse APFS Data seed (from scripts/make-data-seed-225g.py).

Binary format (matches scripts/make-data-seed-225g.py):
  Header (68 B): <8s "HJSPRS01", I version=1, I block_size=4096,
                 Q expected_bytes, I run_count, I reserved=0, 36s volume_uuid
  Runs (run_count * (48 B + length)):
                 <Q byte_offset, Q byte_length, 32s sha256(data), uint8 data[byte_length]

Usage:
  # Verify archive integrity without writing anything
  python3 scripts/restore-hjsprs-data.py verify owner-data-225g.hjsprs.gz

  # Expand into a local sparse file (host verification / fsck_apfs)
  python3 scripts/restore-hjsprs-data.py expand owner-data-225g.hjsprs.gz --out data.raw

  # Write directly into a block device (e.g. inside TWRP Recovery at SHNGROOT win[1] offset)
  python3 scripts/restore-hjsprs-data.py write-device owner-data-225g.hjsprs.gz \
      --device /dev/block/by-name/userdata --offset <win1_byte_offset> --confirm
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import struct
import tempfile
from pathlib import Path

MAGIC = b"HJSPRS01"
HDR_FMT = "<8sIIQII36s"
HDR_SIZE = struct.calcsize(HDR_FMT)
RUN_FMT = "<QQ32s"
RUN_SIZE = struct.calcsize(RUN_FMT)


def iter_hjsprs(gz_path: Path):
    with gzip.open(gz_path, "rb") as gz:
        hdr = gz.read(HDR_SIZE)
        if len(hdr) != HDR_SIZE:
            raise ValueError("Truncated HJSPRS01 header")
        magic, ver, blk_sz, total_bytes, run_count, reserved, uuid_raw = struct.unpack(HDR_FMT, hdr)
        if magic != MAGIC or ver != 1 or blk_sz != 4096 or reserved != 0:
            raise ValueError(f"Invalid HJSPRS01 header: magic={magic!r} ver={ver} blk={blk_sz}")
        vol_uuid = uuid_raw.split(b"\0", 1)[0].decode("ascii", "replace")
        meta = {
            "version": ver,
            "block_size": blk_sz,
            "expected_bytes": total_bytes,
            "run_count": run_count,
            "volume_uuid": vol_uuid,
        }
        yield meta
        prev_end = 0
        for idx in range(run_count):
            rhdr = gz.read(RUN_SIZE)
            if len(rhdr) != RUN_SIZE:
                raise ValueError(f"Truncated run header {idx}")
            off, length, expected_sha = struct.unpack(RUN_FMT, rhdr)
            if (off % 4096) or (length % 4096) or length == 0 or off < prev_end or off + length > total_bytes:
                raise ValueError(f"Invalid run {idx}: off={off} len={length} total={total_bytes}")
            data = gz.read(length)
            if len(data) != length:
                raise ValueError(f"Truncated run data {idx}: got {len(data)} != {length}")
            if hashlib.sha256(data).digest() != expected_sha:
                raise ValueError(f"SHA-256 mismatch in HJSPRS01 run {idx} @ off={off}")
            prev_end = off + length
            yield off, length, data
        if gz.read(1):
            raise ValueError("Unexpected trailing bytes after last HJSPRS01 run")


def verify_archive(gz_path: Path) -> dict:
    it = iter_hjsprs(gz_path)
    meta = next(it)
    nonzero = 0
    max_end = 0
    for off, length, _ in it:
        nonzero += length
        max_end = max(max_end, off + length)
    meta["nonzero_bytes"] = nonzero
    meta["max_nonzero_end"] = max_end
    meta["gz_bytes"] = gz_path.stat().st_size
    return meta


def expand_to_file(gz_path: Path, out_path: Path, force: bool = False) -> dict:
    if not force and out_path.exists():
        raise FileExistsError(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    it = iter_hjsprs(gz_path)
    meta = next(it)
    fd = os.open(out_path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
    try:
        os.ftruncate(fd, meta["expected_bytes"])
        nonzero = 0
        for off, length, data in it:
            os.pwrite(fd, data, off)
            nonzero += length
    finally:
        os.close(fd)
    meta["nonzero_bytes"] = nonzero
    meta["output"] = str(out_path)
    return meta


def write_to_device(gz_path: Path, device: Path, base_offset: int, zero_head_mib: int = 16) -> dict:
    if base_offset % 4096 != 0:
        raise ValueError(f"base_offset {base_offset} is not 4096-byte aligned")
    it = iter_hjsprs(gz_path)
    meta = next(it)
    fd = os.open(device, os.O_RDWR)
    try:
        # Clear initial APFS superblock/checkpoint metadata area so stale blocks cannot confuse mount
        zero_bytes = min(zero_head_mib << 20, meta["expected_bytes"])
        zero_chunk = bytes(1 << 20)
        for rel in range(0, zero_bytes, len(zero_chunk)):
            n = min(len(zero_chunk), zero_bytes - rel)
            os.pwrite(fd, zero_chunk[:n], base_offset + rel)
        nonzero = 0
        for off, length, data in it:
            os.pwrite(fd, data, base_offset + off)
            nonzero += length
        os.fsync(fd)
    finally:
        os.close(fd)
    meta["nonzero_bytes"] = nonzero
    meta["device"] = str(device)
    meta["base_offset"] = base_offset
    return meta


def selftest() -> int:
    with tempfile.TemporaryDirectory(prefix="hjsprs-test-") as td_str:
        td = Path(td_str)
        gz_path = td / "sample.hjsprs.gz"
        raw_out = td / "expanded.raw"
        total = 64 * 4096
        r1 = b"NXSB" + bytes(4092)
        r2 = b"APSB" + bytes(8188)
        uuid_b = b"11111111-2222-3333-4444-555555555555"
        hdr = struct.pack(HDR_FMT, MAGIC, 1, 4096, total, 2, 0, uuid_b)
        with gzip.open(gz_path, "wb") as gz:
            gz.write(hdr)
            gz.write(struct.pack(RUN_FMT, 0, len(r1), hashlib.sha256(r1).digest()) + r1)
            gz.write(struct.pack(RUN_FMT, 16 * 4096, len(r2), hashlib.sha256(r2).digest()) + r2)
        v = verify_archive(gz_path)
        assert v["nonzero_bytes"] == len(r1) + len(r2)
        expand_to_file(gz_path, raw_out)
        got = raw_out.read_bytes()
        assert len(got) == total
        assert got[:4096] == r1
        assert got[4096:16 * 4096] == bytes(15 * 4096)
        assert got[16 * 4096:18 * 4096] == r2
    print("[OK] restore-hjsprs-data.py selftest PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("selftest")

    p_ver = sub.add_parser("verify")
    p_ver.add_argument("archive", type=Path)

    p_exp = sub.add_parser("expand")
    p_exp.add_argument("archive", type=Path)
    p_exp.add_argument("--out", type=Path, required=True)
    p_exp.add_argument("--force", action="store_true")

    p_dev = sub.add_parser("write-device")
    p_dev.add_argument("archive", type=Path)
    p_dev.add_argument("--device", type=Path, required=True)
    p_dev.add_argument("--offset", type=lambda s: int(s, 0), required=True)
    p_dev.add_argument("--zero-head-mib", type=int, default=16)
    p_dev.add_argument("--confirm", action="store_true", help="Required safety confirmation before writing a block device")

    args = ap.parse_args()
    if args.cmd == "selftest":
        return selftest()
    if args.cmd == "verify":
        print(json.dumps(verify_archive(args.archive), indent=2))
        return 0
    if args.cmd == "expand":
        print(json.dumps(expand_to_file(args.archive, args.out, args.force), indent=2))
        return 0
    if args.cmd == "write-device":
        if not args.confirm:
            raise SystemExit("Refusing to write block device without --confirm")
        print(json.dumps(write_to_device(args.archive, args.device, args.offset, args.zero_head_mib), indent=2))
        return 0
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
