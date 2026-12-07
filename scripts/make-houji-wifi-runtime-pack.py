#!/usr/bin/env python3
"""Pack the four SHA-256-verified Xiaomi 14 (houji) WCN7850 firmware blobs into GWFWPK1.

Proprietary firmware files are never committed to Git (see proprietary-files.txt).
Extract the four files from your Xiaomi 14 stock ROM into `.cache/firmware/wifi/`
and run this script to build `houji-wcn7850.gwfw` locally before packaging.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

WCN7850_FIRMWARE_SHA256 = {
    "amss20.bin": ("4db7b0e1aa7e4ec071708359c9d0db8d3d7872390cd8e88ffa0bbb30d560bcc8",),
    # Verified Xiaomi 14 (houji) HyperOS CN stock regdb.bin digests (OS3.0.305.0 & OS3.0.307.0)
    "regdb_xiaomi.bin": (
        "237fc60976e5eb383ef0832e67d530d8b032e08e974fbe88a35f25c8c5784210",
        "dfd788a4302391118b45d6d350aeb71a4f51633fa4d7a0c7cdc2d2d330d606dc",
    ),
    "bd_n3.elf": ("866c520d8f3546af587801e2f98e9280c9eeea55fd0d8be9aca76b4790d6f0c7",),
    "phy_ucode20.elf": ("97c6accd597026a116a36ed2a167a1d229bd00d62653bbe381c2ec814cbbe3a7",),
}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "assets",
        type=Path,
        help="Directory containing amss20.bin, regdb_xiaomi.bin, bd_n3.elf, phy_ucode20.elf",
    )
    parser.add_argument(
        "output_dir",
        type=Path,
        help="Output directory for houji-wcn7850.gwfw and digest header (git-ignored)",
    )
    args = parser.parse_args()

    entries: dict[str, tuple[bytes, bytes]] = {}
    for name, expected in WCN7850_FIRMWARE_SHA256.items():
        path = args.assets / name
        if not path.is_file():
            raise FileNotFoundError(
                f"Missing {path}. Extract Xiaomi 14 WCN7850 firmware per proprietary-files.txt."
            )
        payload = path.read_bytes()
        got = hashlib.sha256(payload).hexdigest()
        if got not in expected:
            raise ValueError(f"WCN7850 firmware SHA-256 mismatch for {name}: got {got}, expected one of {expected}")
        runtime_name = "regdb.bin" if name == "regdb_xiaomi.bin" else name
        entries[f"kiwi/{runtime_name}"] = (payload, bytes.fromhex(got))

    start = (64 + 112 * len(entries) + 0x3FFF) & ~0x3FFF
    pack = bytearray(start)
    for index, (name, (payload, digest)) in enumerate(sorted(entries.items())):
        pack.extend(bytes(-len(pack) % 64))
        struct.pack_into(
            "<64sII32sI",
            pack,
            64 + index * 112,
            name.encode("ascii"),
            len(pack),
            len(payload),
            digest,
            int(payload.startswith(b"\x7fELF")),
        )
        pack.extend(payload)

    struct.pack_into(
        "<8s9I",
        pack,
        0,
        b"GWFWPK1\0",
        1,
        len(entries),
        len(pack),
        64,
        112,
        start,
        0x8650,
        0x4E43,
        0x110717CB,
    )
    digest = hashlib.sha256(pack).digest()
    args.output_dir.mkdir(parents=True, exist_ok=True)
    out_pack = args.output_dir / "houji-wcn7850.gwfw"
    out_pack.write_bytes(pack)
    (args.output_dir / "houji_wifi_firmware_pin.h").write_text(
        "/* Xiaomi 14 (houji) WCN7850 firmware digest. Generated locally; never commit. */\n"
        "#ifndef HOUJI_WIFI_FIRMWARE_PIN_H\n#define HOUJI_WIFI_FIRMWARE_PIN_H\n"
        "#define GW_FIRMWARE_PACK_HOUJI 1\n"
        "static const unsigned char gw_firmware_pack_sha256[32] __attribute__((used))={"
        + ",".join(f"0x{value:02x}" for value in digest)
        + "};\n"
        + f"#define GW_FIRMWARE_PACK_BYTES {len(pack)}u\n#endif\n",
        encoding="ascii",
        newline="\n",
    )
    print(f"[OK] {out_pack} ({len(pack)} B) sha256={digest.hex()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
