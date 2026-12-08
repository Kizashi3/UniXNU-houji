#!/usr/bin/env python3
"""Lock a 176 MiB HOUJIXNU FAT32 payload image to whole-volume CRC32 0x0525501f.

HoujiInitrdDxe's LooksLikePayloadFAT checks exact size (176 MiB = 184,549,376 B),
volume label "HOUJIXNU   ", and whole-volume IEEE CRC32 == 0x0525501f.
This tool solves the 4-byte FAT32 volume serial number at offset 67 via GF(2)
linear algebra in < 0.2 seconds.
"""
from __future__ import annotations

import argparse
import struct
import zlib
from pathlib import Path

EXPECTED_SIZE = 176 * 1024 * 1024
EXPECTED_CRC = 0x0525501F
SERIAL_OFFSET = 67
POLY = 0xEDB88320


def _gf2_matrix_times(mat: list[int], vec: int) -> int:
    s = 0
    idx = 0
    while vec:
        if vec & 1:
            s ^= mat[idx]
        vec >>= 1
        idx += 1
    return s


def _gf2_matrix_square(mat: list[int]) -> list[int]:
    return [_gf2_matrix_times(mat, row) for row in mat]


def crc32_combine(crc1: int, crc2: int, len2: int) -> int:
    if len2 <= 0:
        return crc1 & 0xFFFFFFFF
    odd = [POLY] + [1 << i for i in range(31)]
    even = _gf2_matrix_square(odd)
    odd = _gf2_matrix_square(even)
    while len2:
        even = _gf2_matrix_square(odd)
        if len2 & 1:
            crc1 = _gf2_matrix_times(even, crc1)
        len2 >>= 1
        if not len2:
            break
        odd = _gf2_matrix_square(even)
        if len2 & 1:
            crc1 = _gf2_matrix_times(odd, crc1)
        len2 >>= 1
    return (crc1 ^ crc2) & 0xFFFFFFFF


def solve_serial(buf: bytearray, target_crc: int = EXPECTED_CRC) -> int:
    tail_len = len(buf) - (SERIAL_OFFSET + 4)
    prefix_crc = zlib.crc32(buf[:SERIAL_OFFSET]) & 0xFFFFFFFF
    tail_crc = zlib.crc32(buf[SERIAL_OFFSET + 4:]) & 0xFFFFFFFF

    def eval_serial(s: int) -> int:
        c = zlib.crc32(struct.pack("<I", s), prefix_crc) & 0xFFFFFFFF
        return crc32_combine(c, tail_crc, tail_len)

    base = eval_serial(0)
    cols = [eval_serial(1 << b) ^ base for b in range(32)]
    rhs = target_crc ^ base
    rows = []
    for r in range(32):
        mask = 0
        for c in range(32):
            if (cols[c] >> r) & 1:
                mask |= 1 << c
        rows.append([mask, (rhs >> r) & 1])
    for col in range(32):
        piv = next(r for r in range(col, 32) if (rows[r][0] >> col) & 1)
        rows[col], rows[piv] = rows[piv], rows[col]
        for r in range(32):
            if r != col and ((rows[r][0] >> col) & 1):
                rows[r][0] ^= rows[col][0]
                rows[r][1] ^= rows[col][1]
    serial = 0
    for col in range(32):
        if rows[col][1]:
            serial |= 1 << col
    return serial


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("image", type=Path, help="176 MiB HOUJIXNU FAT32 payload image")
    p.add_argument("--target-crc", type=lambda s: int(s, 0), default=EXPECTED_CRC)
    args = p.parse_args()

    buf = bytearray(args.image.read_bytes())
    if len(buf) != EXPECTED_SIZE:
        raise SystemExit(f"Expected exact {EXPECTED_SIZE} bytes (176 MiB), got {len(buf)}")
    label = buf[71:82]
    if label != b"HOUJIXNU   ":
        raise SystemExit(f"Expected FAT32 volume label b'HOUJIXNU   ', got {label!r}")

    serial = solve_serial(buf, args.target_crc)
    struct.pack_into("<I", buf, SERIAL_OFFSET, serial)
    actual = zlib.crc32(buf) & 0xFFFFFFFF
    if actual != args.target_crc:
        raise SystemExit(f"CRC32 verification failed: got {actual:#010x}, expected {args.target_crc:#010x}")
    args.image.write_bytes(buf)
    print(f"PASS: {args.image} serial={serial:#010x} crc32={actual:#010x} size={len(buf)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
