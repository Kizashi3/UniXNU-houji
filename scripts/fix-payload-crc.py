#!/usr/bin/env python3
"""Adjust the FAT volume serial so the payload CRC32 matches the UEFI pin.

CRC32 is linear over GF(2). Flipping the 32 bits of the four-byte FAT volume
serial gives 32 independent 32-bit deltas; solving the 32x32 linear system sets
the whole-volume CRC without modifying any file or FAT cluster metadata.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

CHUNK = 1 << 20
SERIAL_ZERO = b"\0\0\0\0"


def solve_gf2(deltas: list[int], rhs: int) -> int:
    rows = []
    for bit in range(32):
        mask = 0
        for index, delta in enumerate(deltas):
            if (delta >> bit) & 1:
                mask |= 1 << index
        rows.append([mask, (rhs >> bit) & 1])
    where = [-1] * 32
    pivot = 0
    for column in range(32):
        selected = next((r for r in range(pivot, 32) if (rows[r][0] >> column) & 1), -1)
        if selected < 0:
            continue
        rows[pivot], rows[selected] = rows[selected], rows[pivot]
        for r in range(32):
            if r != pivot and ((rows[r][0] >> column) & 1):
                rows[r][0] ^= rows[pivot][0]
                rows[r][1] ^= rows[pivot][1]
        where[column] = pivot
        pivot += 1
    result = 0
    for column in range(32):
        if where[column] >= 0 and rows[where[column]][1]:
            result |= 1 << column
    for mask, value in rows:
        if ((result & mask).bit_count() & 1) != value:
            raise SystemExit("GF(2) solve failed")
    return result


def payload_crc(path: Path, payload_at: int, payload_size: int, offset: int, field: bytes) -> int:
    crc = 0
    remaining = payload_size
    pos = 0
    with path.open("rb") as f:
        f.seek(payload_at)
        while remaining:
            chunk = bytearray(f.read(min(CHUNK, remaining)))
            if not chunk:
                raise SystemExit("short payload read")
            if pos <= offset < pos + len(chunk):
                at = offset - pos
                chunk[at:at + 4] = field
            crc = zlib.crc32(chunk, crc)
            pos += len(chunk)
            remaining -= len(chunk)
    return crc & 0xFFFFFFFF


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(CHUNK)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--image", type=Path, required=True)
    ap.add_argument("--sidecar", type=Path, required=True)
    ap.add_argument("--target", default="0525501f", help="Expected UEFI payload CRC32 hex")
    ap.add_argument("--offset", type=int, default=67, help="Payload-relative offset of FAT volume serial")
    a = ap.parse_args()
    target = int(a.target, 16)

    with a.image.open("rb") as f:
        header = f.read(40)
    kernel_size, = struct.unpack_from("<I", header, 8)
    payload_size, = struct.unpack_from("<I", header, 16)
    page_size, = struct.unpack_from("<I", header, 36)
    payload_at = ((kernel_size + page_size - 1) // page_size + 1) * page_size

    with a.image.open("rb") as f:
        f.seek(payload_at + a.offset)
        original = f.read(4)

    base = payload_crc(a.image, payload_at, payload_size, a.offset, SERIAL_ZERO)
    deltas = []
    for bit in range(32):
        field = (1 << bit).to_bytes(4, "little")
        deltas.append(payload_crc(a.image, payload_at, payload_size, a.offset, field) ^ base)

    mask = solve_gf2(deltas, base ^ target)
    adjusted = mask.to_bytes(4, "little")
    crc = payload_crc(a.image, payload_at, payload_size, a.offset, adjusted)
    if crc != target:
        raise SystemExit(f"CRC adjustment failed: {crc:08x} != {target:08x}")

    with a.image.open("r+b") as f:
        f.seek(payload_at + a.offset)
        f.write(adjusted)

    sidecar = json.loads(a.sidecar.read_text(encoding="utf-8"))
    sidecar["image_sha256"] = file_sha256(a.image)
    sidecar["payload_crc32"] = f"{crc:08x}"
    sidecar["payload_fat_crc32"] = f"{crc:08x}"
    sidecar["fat_volume_serial_before"] = original.hex()
    sidecar["fat_volume_serial_after"] = adjusted.hex()
    a.sidecar.write_text(json.dumps(sidecar, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(sidecar, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
