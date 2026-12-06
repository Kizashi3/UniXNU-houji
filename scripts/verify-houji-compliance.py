#!/usr/bin/env python3
"""Verify UniXNU repository compliance and cleanliness for UniXNU-houji.

Checks:
  1. Zero binary files (NUL byte scan) tracked in Git.
  2. Zero forbidden proprietary/artifact file extensions tracked in Git.
  3. Zero proprietary firmware directories or generated firmware C byte arrays.
  4. Zero unrelated OEM board packages or non-houji target artifacts.
  5. Zero public binary release creation / fw-cache downloads in GitHub Actions workflows.
  6. Required UniXNU standard repository files present.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

FORBIDDEN_EXTS = {
    ".img", ".fd", ".dtb", ".dtbo", ".ipsw", ".dmg", ".cdr", ".sparseimage",
    ".raw", ".bin", ".fw", ".mbn", ".elf", ".macho", ".dylib", ".gpuaddon",
    ".gwfw", ".trustcache", ".adt", ".hjsprs", ".hjdiff", ".zip", ".gz", ".tar",
}
FORBIDDEN_PATH_PREFIXES = (
    "uefi-overlay/",
    "vendor/gpu/firmware/",
    "inputs/",
)
FORBIDDEN_PATH_TOKENS = (
    "giulia",
    "oneplus",
    "iphone17",
    "nx769jgpufirmware",
    "houjigpufirmware",
)
REQUIRED_FILES = (
    "LICENSE",
    "AGENTS.md",
    "README.md",
    ".gitignore",
    "board.toml",
    "proprietary-files.txt",
    "local.toml.example",
    "unixnu.lock",
    "configs/houji_defconfig",
    "docs/README.md",
    "docs/build-guide.md",
    "docs/compliance-and-redistribution.md",
)


def main() -> int:
    tracked = subprocess.check_output(
        ["git", "-C", str(ROOT), "ls-files"], text=True
    ).splitlines()
    errors: list[str] = []

    for rel in REQUIRED_FILES:
        if rel not in tracked:
            errors.append(f"Missing required UniXNU file: {rel}")

    for rel in tracked:
        low = rel.lower()
        p = ROOT / rel
        if not p.is_file():
            continue
        if any(low.startswith(pref) for pref in FORBIDDEN_PATH_PREFIXES):
            errors.append(f"Forbidden path prefix tracked: {rel}")
        if any(tok in low for tok in FORBIDDEN_PATH_TOKENS):
            errors.append(f"Foreign/forbidden path token tracked: {rel}")
        if any(low.endswith(ext) for ext in FORBIDDEN_EXTS):
            errors.append(f"Forbidden binary/artifact extension tracked: {rel}")
        sample = p.read_bytes()[:8192]
        if b"\x00" in sample:
            errors.append(f"Binary (NUL-containing) file tracked: {rel}")

    for wf in sorted((ROOT / ".github/workflows").glob("*.yml")):
        txt = wf.read_text(encoding="utf-8")
        for forbidden in ("gh release create", "gh release upload", "fw-cache-20H392", "ci-kernel-mrk"):
            if forbidden in txt:
                errors.append(f"Non-compliant workflow directive {forbidden!r} in {wf.relative_to(ROOT)}")
        if "contents: write" in txt:
            errors.append(f"Workflow requests contents: write in {wf.relative_to(ROOT)}")

    board_txt = (ROOT / "board.toml").read_text(encoding="utf-8")
    if "GIULIA" in board_txt.upper() or "ONEPLUS" in board_txt.upper():
        errors.append("board.toml still contains foreign board identity")

    if errors:
        print(f"COMPLIANCE_FAIL ({len(errors)} issue(s)):")
        for e in errors:
            print(f"  - {e}")
        return 1

    print(f"COMPLIANCE_PASS ({len(tracked)} tracked files audited; 0 binary/proprietary/foreign violations)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
