#!/usr/bin/env python3
"""Append local FairPlay credential/seed files as a bounded DarwinBoot __FP_SEED Mach-O segment.

Matches embed-wifi-firmware.py and embed-iris-firmware.py: personal credential bytes
never enter source control or CI kernel artifacts, never consume fixed XnuPrelink
__DATA_CONST / __DATA space, and are only embedded locally when explicitly requested.

Container format (little-endian, stored verbatim in read-only __FP_SEED segment):
  Header (48 bytes):
    [0..8)   magic        = b"HFPSEED1"
    [8..12)  count        = uint32 (1..64)
    [12..16) total_bytes  = uint32 (48..262144)
    [16..48) sha256       = SHA-256 of bytes [48..total_bytes)
  Entries (repeated `count` times, each 4-byte padded with zeros):
    [0..2)   name_len     = uint16 (1..120, basename only, [A-Za-z0-9._-], no leading '.')
    [2..4)   mode         = uint16 (POSIX mode masked to 0777, default 0600)
    [4..8)   data_len     = uint32 (1..65536)
    [8..)    name         = ASCII bytes (no NUL)
             data         = raw file bytes
             pad          = 0..3 zero bytes to 4-byte alignment
"""
import argparse
import hashlib
import json
import re
import struct
from pathlib import Path

MAGIC = b"HFPSEED1"
MAX_FILES = 64
MAX_NAME_LEN = 120
MAX_FILE_BYTES = 65536
MAX_TOTAL_BYTES = 262144
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,119}$")
LOADER_SENTINEL = b"HOUJI-FP-SEED: __FP_SEED mapped read-only"


def validate_name(name: str) -> bytes:
    if not NAME_RE.match(name) or ".." in name or "/" in name or "\\" in name:
        raise ValueError(f"Unsafe or invalid seed filename: {name!r}")
    b = name.encode("ascii")
    if not (1 <= len(b) <= MAX_NAME_LEN):
        raise ValueError(f"Seed filename length out of range: {name!r}")
    return b


def build_seed_blob(entries: list[tuple[str, int, bytes]]) -> tuple[bytes, dict]:
    if not (1 <= len(entries) <= MAX_FILES):
        raise ValueError(f"Expected 1..{MAX_FILES} seed files, got {len(entries)}")
    seen = set()
    body = bytearray()
    meta_files = []
    for name, mode, data in entries:
        nb = validate_name(name)
        if name in seen:
            raise ValueError(f"Duplicate seed filename: {name!r}")
        seen.add(name)
        if not (1 <= len(data) <= MAX_FILE_BYTES):
            raise ValueError(f"Seed file {name!r} length {len(data)} out of range 1..{MAX_FILE_BYTES}")
        mode_clean = mode & 0o777
        body.extend(struct.pack("<HHI", len(nb), mode_clean, len(data)))
        body.extend(nb)
        body.extend(data)
        pad = (4 - ((8 + len(nb) + len(data)) & 3)) & 3
        if pad:
            body.extend(bytes(pad))
        meta_files.append({"name": name, "mode": oct(mode_clean), "bytes": len(data)})

    total = 48 + len(body)
    if total > MAX_TOTAL_BYTES:
        raise ValueError(f"Total __FP_SEED container size {total} exceeds limit {MAX_TOTAL_BYTES}")
    payload_sha = hashlib.sha256(body).digest()
    blob = bytearray()
    blob.extend(MAGIC)
    blob.extend(struct.pack("<II", len(entries), total))
    blob.extend(payload_sha)
    blob.extend(body)
    assert len(blob) == total
    return bytes(blob), {
        "format": MAGIC.decode("ascii"),
        "count": len(entries),
        "bytes": total,
        "payload_sha256": payload_sha.hex(),
        "files": meta_files,
    }


def append_fp_seed(kernel: bytes, blob: bytes):
    def require(ok, msg):
        if not ok:
            raise ValueError(msg)

    require(48 <= len(blob) <= MAX_TOTAL_BYTES and blob[:8] == MAGIC, "Invalid HFPSEED1 container")
    require(len(kernel) >= 32, "Truncated kernel")
    magic, cpu, subtype, kind, count, size, _, _ = struct.unpack_from("<8I", kernel)
    require((magic, cpu) == (0xfeedfacf, 0x100000c) and subtype in (0, 2) and kind in (2, 12),
            "Expected ARM64 executable or fileset")
    require(0 < count < 512 and size <= len(kernel) - 32, "Invalid Mach-O commands")
    require(LOADER_SENTINEL in kernel,
            "Kernel does not contain Houji __FP_SEED segment loader (zzyz8-houji-fp-seed.patch)")

    end = 32 + size
    require(end + 72 <= len(kernel) and not any(kernel[end:end + 72]),
            "No zero header space for __FP_SEED segment")
    at = 32
    segments = []
    first_data = len(kernel)
    for _ in range(count):
        require(at + 8 <= end, "Truncated load command")
        command, length = struct.unpack_from("<II", kernel, at)
        require(length >= 8 and not length % 8 and length <= end - at, "Invalid load command")
        if command == 0x1d:
            raise ValueError("Signed kernel must not be modified")
        if command == 0x19:
            require(length >= 72, "Truncated segment")
            _, _, name, va, vm, off, amount, maximum, initial, sections, flags = struct.unpack_from(
                "<II16sQQQQiiII", kernel, at)
            require(name.rstrip(b"\0") != b"__FP_SEED", "__FP_SEED segment already present")
            require(length == 72 + 80 * sections, "Invalid section table")
            require(off <= len(kernel) and amount <= len(kernel) - off, "Segment file bounds")
            if vm:
                require(amount <= vm and va <= 2**64 - vm, "Segment virtual bounds")
                for start, stop in segments:
                    require(va >= stop or va + vm <= start, "Overlapping kernel segments")
                segments.append((va, va + vm))
                if off:
                    first_data = min(first_data, off)
            for i in range(sections):
                sec = at + 72 + i * 80
                secsize = struct.unpack_from("<Q", kernel, sec + 40)[0]
                secoff = struct.unpack_from("<I", kernel, sec + 48)[0]
                if secsize and secoff:
                    first_data = min(first_data, secoff)
        at += length
    require(at == end and segments and end + 72 <= first_data, "Header padding overlaps a section")
    align = lambda n: (n + 0x3fff) & ~0x3fff
    va, offset, vm = align(max(stop for _, stop in segments)), align(len(kernel)), align(len(blob))
    require(va + vm < 2**64 and va + vm - (min(x for x, _ in segments) & ~0x1ffffff) <= 0x20000000 - 0x200000,
            "__FP_SEED exceeds the bounded loader image window")

    output = bytearray(kernel)
    output[end:end + 72] = struct.pack(
        "<II16sQQQQiiII", 0x19, 72, b"__FP_SEED", va, vm, offset, len(blob), 1, 1, 0, 0
    )
    struct.pack_into("<II", output, 16, count + 1, size + 72)
    output.extend(bytes(offset - len(output)))
    output.extend(blob)
    return bytes(output), {
        "segment": "__FP_SEED",
        "virtual_address": hex(va),
        "virtual_bytes": vm,
        "file_offset": offset,
        "bytes": len(blob),
        "container_sha256": hashlib.sha256(blob).hexdigest(),
    }


def collect_entries(seed_dir: Path | None, file_specs: list[str], mode: int) -> list[tuple[str, int, bytes]]:
    by_name: dict[str, tuple[int, bytes]] = {}
    if seed_dir is not None:
        if not seed_dir.is_dir():
            raise FileNotFoundError(f"Missing seed directory: {seed_dir}")
        for p in sorted(seed_dir.iterdir()):
            if not p.is_file() or p.name.startswith("."):
                continue
            if p.name.upper().startswith("README") or p.name.endswith(".json"):
                continue
            by_name[p.name] = (mode, p.read_bytes())
    for spec in file_specs:
        if "=" in spec:
            name, path_s = spec.split("=", 1)
            p = Path(path_s)
        else:
            p = Path(spec)
            name = p.name
        if not p.is_file():
            raise FileNotFoundError(f"Missing seed file: {p}")
        by_name[name] = (mode, p.read_bytes())
    return [(name, m, data) for name, (m, data) in sorted(by_name.items())]


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--seed-dir", type=Path, default=None,
                   help="Local private directory whose files are embedded into __FP_SEED")
    p.add_argument("--file", action="append", default=[],
                   help="Explicit file spec NAME=PATH or PATH (repeatable)")
    p.add_argument("--mode", default="0600", help="POSIX mode for seeded files (octal, default 0600)")
    p.add_argument("--out", type=Path, required=True)
    a = p.parse_args()

    mode = int(a.mode, 8)
    entries = collect_entries(a.seed_dir, a.file, mode)
    blob, blob_info = build_seed_blob(entries)

    if a.out.exists():
        a.out.unlink()
    kernel = a.kernel.read_bytes()
    output, seg_info = append_fp_seed(kernel, blob)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(output)
    meta = {
        "input_sha256": hashlib.sha256(kernel).hexdigest(),
        "output_sha256": hashlib.sha256(output).hexdigest(),
        "input_bytes": len(kernel),
        "output_bytes": len(output),
        **seg_info,
        **blob_info,
    }
    meta_path = a.out.with_suffix(".fpseed.json")
    meta_path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"Embedded __FP_SEED ({blob_info['count']} files, {len(blob)} B) at {seg_info['virtual_address']} -> {a.out}")
    print(f"Metadata written to {meta_path}")


if __name__ == "__main__":
    main()
