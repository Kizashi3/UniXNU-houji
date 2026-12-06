#!/usr/bin/env python3
"""Build, validate, and plan Xiaomi 14 (houji) SHNGROOT dual-window userdata layouts.

Matches vendor/drivers/NativeUfs/RootLayout.h byte-for-byte:
  Block 0 (4096 B) of `userdata`:
    [0..8]     "SHNGROOT"
    [8..24]    <IIQ version=1, windows=2, total_image_bytes (4 KiB aligned)
    [24..152]  Window 0 ("OS"):   offset=0x100000 (1 MiB), size=len(merged-root.raw),
                                  sector=512, flags=1, sha256(OS)
    [152..280] Window 1 ("Data"): offset=align4k(1 MiB + len(OS)), size=data_bytes (e.g. 225 GiB),
                                  sector=512, flags=1, sha256(Data)
    [4064..4096] SHA-256(header[0..4064])

Never touches a connected phone automatically; `plan-twrp` emits verified geometry,
a 4096-byte SHNGROOT manifest block, and explicit TWRP recovery deployment commands.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import struct
import tempfile
from pathlib import Path

MIB = 1 << 20
OS_OFFSET = MIB


def align4k(n: int) -> int:
    return (n + 4095) & ~4095


def sha256_file(path: Path) -> bytes:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    return h.digest()


def build_shngroot_header(
    os_size: int,
    os_sha256: bytes,
    data_size: int,
    data_sha256: bytes,
    os_offset: int = OS_OFFSET,
) -> tuple[bytes, dict]:
    if os_offset < 4096 or (os_offset % 4096) != 0:
        raise ValueError(f"os_offset {os_offset} must be >= 4096 and 4 KiB aligned")
    if os_size == 0 or (os_size % 512) != 0:
        raise ValueError(f"os_size {os_size} must be non-zero and 512-byte aligned")
    if data_size == 0 or (data_size % 512) != 0:
        raise ValueError(f"data_size {data_size} must be non-zero and 512-byte aligned")
    if len(os_sha256) != 32 or len(data_sha256) != 32:
        raise ValueError("SHA-256 digests must be 32 bytes")

    data_offset = align4k(os_offset + os_size)
    total_bytes = align4k(data_offset + data_size)

    hdr = bytearray(4096)
    hdr[0:8] = b"SHNGROOT"
    struct.pack_into("<IIQ", hdr, 8, 1, 2, total_bytes)
    struct.pack_into("<32sQQII32s40s", hdr, 24, b"OS", os_offset, os_size, 512, 1, os_sha256, bytes(40))
    struct.pack_into("<32sQQII32s40s", hdr, 24 + 128, b"Data", data_offset, data_size, 512, 1, data_sha256, bytes(40))
    hdr[4064:4096] = hashlib.sha256(hdr[:4064]).digest()

    validate_shngroot_header(bytes(hdr))
    layout = {
        "magic": "SHNGROOT",
        "version": 1,
        "windows": 2,
        "image_bytes": total_bytes,
        "os": {
            "name": "OS",
            "offset_bytes": os_offset,
            "offset_4k_blocks": os_offset // 4096,
            "size_bytes": os_size,
            "sha256": os_sha256.hex(),
        },
        "data": {
            "name": "Data",
            "offset_bytes": data_offset,
            "offset_4k_blocks": data_offset // 4096,
            "size_bytes": data_size,
            "sha256": data_sha256.hex(),
        },
        "header_sha256": hdr[4064:4096].hex(),
    }
    return bytes(hdr), layout


def validate_shngroot_header(hdr: bytes, partition_bytes: int | None = None) -> dict:
    """Enforce every invariant checked by vendor/drivers/NativeUfs/RootLayout.h."""
    if len(hdr) != 4096:
        raise ValueError(f"SHNGROOT header must be 4096 B, got {len(hdr)}")
    if hdr[0:8] != b"SHNGROOT":
        raise ValueError("Bad SHNGROOT magic")
    ver, count, image_bytes = struct.unpack_from("<IIQ", hdr, 8)
    if ver != 1 or not (1 <= count <= 4):
        raise ValueError(f"Bad version/count: ver={ver} count={count}")
    if hashlib.sha256(hdr[:4064]).digest() != hdr[4064:4096]:
        raise ValueError("SHNGROOT header SHA-256 checksum mismatch")
    if image_bytes < 4096 or (image_bytes & 4095) != 0:
        raise ValueError(f"Unaligned image_bytes={image_bytes}")
    if partition_bytes is not None and image_bytes > partition_bytes:
        raise ValueError(f"image_bytes {image_bytes} exceeds partition_bytes {partition_bytes}")

    windows = []
    for i in range(count):
        entry = hdr[24 + 128 * i:24 + 128 * (i + 1)]
        raw_name = entry[:32]
        nul = raw_name.find(0)
        if nul <= 0 or nul >= 32:
            raise ValueError(f"Window {i} has invalid name")
        name = raw_name[:nul].decode("ascii")
        off, sz, sec, flags = struct.unpack_from("<QQII", entry, 32)
        if (off & 4095) or off < 4096 or (sz & 511) or sz == 0 or off >= image_bytes or align4k(sz) > image_bytes - off:
            raise ValueError(f"Window {name} bounds invalid: off={off} sz={sz} total={image_bytes}")
        if sec != 512 or flags != 1:
            raise ValueError(f"Window {name} bad attributes: sec={sec} flags={flags}")
        for prev in windows:
            if prev["name"] == name:
                raise ValueError(f"Duplicate window name {name}")
            if off < prev["offset"] + align4k(prev["size"]) and prev["offset"] < off + align4k(sz):
                raise ValueError(f"Overlapping windows {prev['name']} and {name}")
        windows.append({"name": name, "offset": off, "size": sz, "sha256": entry[56:88].hex()})
    return {"version": ver, "image_bytes": image_bytes, "windows": windows}


def load_hjsprs_helper():
    path = Path(__file__).resolve().with_name("restore-hjsprs-data.py")
    spec = importlib.util.spec_from_file_location("restore_hjsprs_data", path)
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def selftest() -> int:
    hjsprs = load_hjsprs_helper()
    with tempfile.TemporaryDirectory(prefix="shngroot-test-") as td_str:
        td = Path(td_str)
        os_img = td / "os.raw"
        os_img.write_bytes(b"NXSB" + bytes((1 << 20) - 4))
        gz = td / "data.hjsprs.gz"
        total_data = 16 * 4096
        import gzip
        r1 = b"NXSB" + bytes(4092)
        hdr_s = struct.pack(hjsprs.HDR_FMT, hjsprs.MAGIC, 1, 4096, total_data, 1, 0, b"00000000-1111-2222-3333-444444444444")
        with gzip.open(gz, "wb") as f:
            f.write(hdr_s)
            f.write(struct.pack(hjsprs.RUN_FMT, 0, len(r1), hashlib.sha256(r1).digest()) + r1)
        data_meta = hjsprs.verify_archive(gz)
        sh_hdr, layout = build_shngroot_header(
            os_img.stat().st_size,
            sha256_file(os_img),
            data_meta["expected_bytes"],
            hashlib.sha256(gz.read_bytes()).digest(),
        )
        parsed = validate_shngroot_header(sh_hdr, partition_bytes=256 * (1 << 30))
        assert parsed["windows"][0]["name"] == "OS" and parsed["windows"][0]["offset"] == OS_OFFSET
        assert parsed["windows"][1]["name"] == "Data" and parsed["windows"][1]["offset"] == 2 * MIB
        assert layout["image_bytes"] == 2 * MIB + total_data
    print("[OK] deploy-shngroot-userdata.py selftest PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("selftest")

    p_plan = sub.add_parser("plan-twrp", help="Generate SHNGROOT 4K header and TWRP deployment plan")
    p_plan.add_argument("--os-image", type=Path, required=True, help="Merged APFS root image (merged-root.raw)")
    p_plan.add_argument("--data-hjsprs", type=Path, required=True, help="Sparse APFS Data seed (owner-data-225g.hjsprs.gz)")
    p_plan.add_argument("--out-dir", type=Path, required=True, help="Directory to write shngroot-header.bin and plan.json")

    p_hdr = sub.add_parser("make-header", help="Generate only the 4096-byte SHNGROOT header block")
    p_hdr.add_argument("--os-image", type=Path, required=True)
    p_hdr.add_argument("--data-bytes", type=int, required=True)
    p_hdr.add_argument("--data-sha256", default="00" * 32)
    p_hdr.add_argument("--out", type=Path, required=True)

    p_chk = sub.add_parser("verify-header", help="Validate an existing 4096-byte SHNGROOT header block")
    p_chk.add_argument("header", type=Path)
    p_chk.add_argument("--partition-bytes", type=int, default=None)

    args = ap.parse_args()
    if args.cmd == "selftest":
        return selftest()

    if args.cmd == "verify-header":
        print(json.dumps(validate_shngroot_header(args.header.read_bytes(), args.partition_bytes), indent=2))
        return 0

    if args.cmd == "make-header":
        hdr, layout = build_shngroot_header(
            args.os_image.stat().st_size,
            sha256_file(args.os_image),
            args.data_bytes,
            bytes.fromhex(args.data_sha256),
        )
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(hdr)
        print(json.dumps(layout, indent=2))
        return 0

    if args.cmd == "plan-twrp":
        hjsprs = load_hjsprs_helper()
        data_meta = hjsprs.verify_archive(args.data_hjsprs)
        os_size = args.os_image.stat().st_size
        if os_size > 10_527_662_080:
            raise SystemExit(f"OS image ({os_size} B) exceeds Xiaomi 14 win[0] budget (10,527,662,080 B)")
        os_sha = sha256_file(args.os_image)
        data_seed_sha = sha256_file(args.data_hjsprs)
        hdr, layout = build_shngroot_header(os_size, os_sha, data_meta["expected_bytes"], data_seed_sha)

        args.out_dir.mkdir(parents=True, exist_ok=True)
        hdr_path = args.out_dir / "shngroot-header.bin"
        hdr_path.write_bytes(hdr)
        plan = {
            "layout": layout,
            "data_seed_meta": data_meta,
            "twrp_steps": [
                "0. Back up all personal data and GPT before writing userdata.",
                "1. Boot device into TWRP Recovery and resolve USERDATA=$(adb shell readlink -f /dev/block/by-name/userdata).",
                f"2. Confirm userdata capacity >= {layout['image_bytes']} bytes ({layout['image_bytes'] / (1 << 30):.2f} GiB).",
                f"3. Write win[0] OS image at offset 1 MiB (256 x 4 KiB blocks): dd of=$USERDATA bs=4096 seek=256 conv=notrunc < {args.os_image.name}",
                f"4. Push {args.data_hjsprs.name} and scripts/restore-hjsprs-data.py to /tmp in TWRP, then run: "
                f"python3 /tmp/restore-hjsprs-data.py write-device /tmp/{args.data_hjsprs.name} --device $USERDATA --offset {layout['data']['offset_bytes']} --confirm",
                f"5. Write 4096-byte SHNGROOT manifest at offset 0: dd of=$USERDATA bs=4096 seek=0 count=1 conv=notrunc < {hdr_path.name}",
            ],
        }
        (args.out_dir / "shngroot-plan.json").write_text(json.dumps(plan, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(plan, indent=2))
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
