#!/usr/bin/env python3
"""Replace the DarwinBoot PE module inside a compiled SILICIUM_UEFI.fd volume."""
from __future__ import annotations

import argparse
import hashlib
from pathlib import Path

from uefi_firmware import AutoParser

MODULE_NAME = "DarwinBoot"


def find_module(firmware):
    stack = list(firmware.iterate_objects())
    while stack:
        obj = stack.pop()
        if not isinstance(obj, dict):
            continue
        if obj.get("type") == "FirmwareFile":
            for section in obj.get("objects", []):
                if section.get("attrs", {}).get("type") == 0x15 and section["_self"].name == MODULE_NAME:
                    return obj
        stack.extend(obj.get("objects", []))
    raise ValueError("DarwinBoot module not found in firmware volume")


def pe_section(module):
    return next(s for s in module["objects"] if s.get("attrs", {}).get("type") == 0x10)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, required=True, help="Input SILICIUM_UEFI.fd")
    parser.add_argument("--pe", type=Path, required=True, help="Compiled DarwinBoot.efi")
    parser.add_argument("--output", type=Path, required=True, help="Output patched SILICIUM_UEFI.fd")
    parser.add_argument("--force", action="store_true")
    args = parser.parse_args()
    if not args.force and args.output.exists():
        raise FileExistsError(args.output)

    source = args.source.read_bytes()
    replacement = args.pe.read_bytes()
    firmware = AutoParser(source).parse()
    module = find_module(firmware)
    section = pe_section(module)
    original = bytes(section["_self"].data)
    if len(replacement) > len(original):
        raise ValueError(f"Replacement DarwinBoot PE ({len(replacement)} B) exceeds original slot ({len(original)} B)")
    padded = replacement + bytes(len(original) - len(replacement))
    section["_self"].data = padded
    patched = firmware.build(generate_checksum=True)
    if len(patched) != len(source):
        raise ValueError("Firmware volume size changed unexpectedly")

    verify = AutoParser(patched).parse()
    verified = bytes(pe_section(find_module(verify))["_self"].data)
    if verified != padded:
        raise ValueError("DarwinBoot readback mismatch")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(patched)
    print(f"[OK] Patched DarwinBoot -> {args.output} (sha256={hashlib.sha256(patched).hexdigest()})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
