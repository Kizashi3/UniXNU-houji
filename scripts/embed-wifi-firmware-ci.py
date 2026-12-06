#!/usr/bin/env python3
"""Embed a locally generated WCN7850 GWFWPK1 firmware pack into a built kernel.macho."""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
from pathlib import Path

DEFAULT_EMBEDDER = Path(__file__).resolve().with_name("embed-wifi-firmware.py")


def load_append_pack(source: Path):
    if not source.is_file():
        raise SystemExit(f"Firmware embedder not found: {source}")
    spec = importlib.util.spec_from_file_location("embed_wifi_firmware", source)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module.append_pack


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--pack", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--embedder", type=Path, default=DEFAULT_EMBEDDER)
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()

    if not args.force and (args.out.exists() or args.out.with_suffix(".json").exists()):
        raise FileExistsError(args.out)

    kernel = args.kernel.read_bytes()
    pack = args.pack.read_bytes()
    digest = hashlib.sha256(pack).digest()
    if digest not in kernel:
        raise SystemExit("Kernel does not carry the SHA-256 pin matching this WCN7850 firmware pack")

    append_pack = load_append_pack(args.embedder)
    output, firmware = append_pack(kernel, pack, digest, required=False)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(output)
    metadata = {
        "input_sha256": hashlib.sha256(kernel).hexdigest(),
        "output_sha256": hashlib.sha256(output).hexdigest(),
        "bytes": len(output),
        "wifi_firmware": firmware,
        "wifi_runtime_included": True,
    }
    args.out.with_suffix(".json").write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(metadata, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
