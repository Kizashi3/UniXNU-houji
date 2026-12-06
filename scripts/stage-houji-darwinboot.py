#!/usr/bin/env python3
"""Wire HoujiWifiBindAdt() into UniXNU drivers/DarwinBoot/DarwinBoot.c."""
from __future__ import annotations

import argparse
import shutil
from pathlib import Path

HANDOFF_DIR = Path(__file__).resolve().parents[1] / "uefi" / "houji-wifi-handoff"


def install_loader(driver_dir: Path) -> None:
    source = driver_dir / "DarwinBoot.c"
    if not source.is_file():
        raise FileNotFoundError(f"DarwinBoot.c not found under {driver_dir}")
    text = source.read_text(encoding="utf-8")
    copied = "  CopyMem ((VOID *)(UINTN)TreeAddress, Tree, TreeSize);"
    mapped = "  Status = GetMap (&Map, &Capacity, &MapSize, &Key, &Stride);"
    call = "  (VOID)HoujiWifiBindAdt ((VOID *)(UINTN)TreeAddress, TreeSize);"
    include = '#include "HoujiWifiAdtHandoff.h"'

    if text.count(copied) != 1 or text.count(mapped) != 1 or text.index(copied) > text.index(mapped):
        raise ValueError("DarwinBoot.c ADT copy or GetMap anchor changed")
    if include not in text:
        lines = text.splitlines(keepends=True)
        at = max(i for i, line in enumerate(lines) if line.startswith("#include ")) + 1
        lines.insert(at, include + "\n")
        text = "".join(lines)
    if call not in text:
        text = text.replace(mapped, call + "\n" + mapped, 1)
    if not (text.count(include) == 1 and text.count(call) == 1 and
            text.index(copied) < text.index(call) < text.index(mapped)):
        raise ValueError("HoujiWifiBindAdt placement check failed")

    for hdr in ("HoujiWifiReport.h", "HoujiWifiAdtHandoff.h"):
        shutil.copyfile(HANDOFF_DIR / hdr, driver_dir / hdr)
    source.write_text(text, encoding="utf-8", newline="\n")
    print(f"[OK] Wired HoujiWifiBindAdt into {source}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("driver_dir", type=Path, help="Path to UniXNU/drivers/DarwinBoot")
    args = ap.parse_args()
    install_loader(args.driver_dir)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
