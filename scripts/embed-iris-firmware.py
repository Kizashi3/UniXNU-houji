#!/usr/bin/env python3
"""Append Xiaomi 14 OEM-signed vpu33_4v.mbn as a bounded DarwinBoot __IRIS_FW Mach-O segment.

Matches embed-wifi-firmware.py: vendor firmware bytes never enter source control or
CI kernel artifacts, and never consume fixed XnuPrelink __DATA_CONST / __DATA space.
"""
import argparse
import hashlib
import json
import struct
from pathlib import Path

EXPECTED_SHA256 = "34a23b36dbfe88c9c199534a4734654de995ce068dcbfca02640bb38a7ac4487"


def append_iris_fw(kernel: bytes, fw: bytes, expected_sha: str | None = EXPECTED_SHA256):
    def require(ok, msg):
        if not ok:
            raise ValueError(msg)

    require(len(fw) >= 4096 and len(fw) <= 8 * 1024 * 1024, f"Invalid Iris firmware length: {len(fw)}")
    require(fw[:4] == b"\x7fELF", f"Iris firmware is not ELF/MBN: {fw[:4]!r}")
    digest = hashlib.sha256(fw).hexdigest()
    if expected_sha:
        require(digest == expected_sha, f"Iris firmware SHA-256 mismatch: {digest} != {expected_sha}")

    require(len(kernel) >= 32, "Truncated kernel")
    magic, cpu, subtype, kind, count, size, _, _ = struct.unpack_from("<8I", kernel)
    require((magic, cpu) == (0xfeedfacf, 0x100000c) and subtype in (0, 2) and kind in (2, 12),
            "Expected ARM64 executable or fileset")
    require(0 < count < 512 and size <= len(kernel) - 32, "Invalid Mach-O commands")
    require(b"HOUJI-IRIS33: __IRIS_FW mapped read-only" in kernel,
            "Kernel does not contain Houji Iris33 __IRIS_FW segment loader")

    end = 32 + size
    require(end + 72 <= len(kernel) and not any(kernel[end:end + 72]),
            "No zero header space for __IRIS_FW segment")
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
            require(name.rstrip(b"\0") != b"__IRIS_FW", "__IRIS_FW segment already present")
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
    va, offset, vm = align(max(stop for _, stop in segments)), align(len(kernel)), align(len(fw))
    require(va + vm < 2**64 and va + vm - (min(x for x, _ in segments) & ~0x1ffffff) <= 0x20000000 - 0x200000,
            "Firmware exceeds the bounded loader image window")

    output = bytearray(kernel)
    output[end:end + 72] = struct.pack(
        "<II16sQQQQiiII", 0x19, 72, b"__IRIS_FW", va, vm, offset, len(fw), 1, 1, 0, 0
    )
    struct.pack_into("<II", output, 16, count + 1, size + 72)
    output.extend(bytes(offset - len(output)))
    output.extend(fw)
    return bytes(output), {
        "segment": "__IRIS_FW",
        "virtual_address": hex(va),
        "virtual_bytes": vm,
        "file_offset": offset,
        "bytes": len(fw),
        "sha256": digest,
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", type=Path, required=True)
    p.add_argument("--fw", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--no-sha-check", action="store_true")
    a = p.parse_args()
    if a.out.exists():
        a.out.unlink()
    kernel = a.kernel.read_bytes()
    fw = a.fw.read_bytes()
    output, info = append_iris_fw(kernel, fw, None if a.no_sha_check else EXPECTED_SHA256)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(output)
    meta = {
        "input_sha256": hashlib.sha256(kernel).hexdigest(),
        "output_sha256": hashlib.sha256(output).hexdigest(),
        "bytes": len(output),
        "iris_firmware": info,
    }
    a.out.with_suffix(".iris.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(meta, indent=2))


if __name__ == "__main__":
    main()
