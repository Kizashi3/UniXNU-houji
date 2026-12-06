#!/usr/bin/env python3
"""Stream specific members directly from Apple's official Restore IPSW via HTTP range requests.

Avoids redistributing Apple IPSW DMGs in Git or GitHub Releases. Only the named
members are fetched to a temporary local directory and verified against optional
SHA-256 pins before use.
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import re
import struct
import subprocess
import zipfile
import zlib
from pathlib import Path

DEFAULT_IPSW_URL = (
    "https://updates.cdn-apple.com/2025FallFCS/fullrestores/122-77006/"
    "1158E502-D76D-4226-AA06-ED5E30CD1111/"
    "iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw"
)


def curl_range(url: str, start: int, end: int) -> bytes:
    return subprocess.check_output([
        "curl", "-fsSL", "--retry", "5", "--retry-all-errors",
        "-r", f"{start}-{end}", url,
    ])


def content_length(url: str) -> int:
    hdrs = subprocess.check_output(
        ["curl", "-fsSLI", "--retry", "5", "--retry-all-errors", url],
        text=True,
    )
    matches = [int(m.group(1)) for m in re.finditer(r"(?im)^content-length:\s*(\d+)", hdrs)]
    if not matches:
        raise RuntimeError(f"Could not determine Content-Length for {url}")
    return matches[-1]


class CurlRangeFile(io.RawIOBase):
    def __init__(self, url: str, total: int):
        self.url = url
        self.sz = total
        self.pos = 0

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def seek(self, off: int, wh: int = io.SEEK_SET) -> int:
        if wh == io.SEEK_SET:
            self.pos = off
        elif wh == io.SEEK_CUR:
            self.pos += off
        else:
            self.pos = self.sz + off
        return self.pos

    def tell(self) -> int:
        return self.pos

    def readinto(self, b) -> int:
        if self.pos >= self.sz:
            return 0
        n = min(len(b), self.sz - self.pos)
        chunk = curl_range(self.url, self.pos, self.pos + n - 1)
        b[:len(chunk)] = chunk
        self.pos += len(chunk)
        return len(chunk)


def stream_member(url: str, zf: zipfile.ZipFile, member: str, dst: Path) -> tuple[int, str]:
    info = zf.getinfo(member)
    lh = curl_range(url, info.header_offset, info.header_offset + 29)
    if lh[:4] != b"PK\x03\x04":
        raise RuntimeError(f"Invalid local ZIP header for {member}")
    fn_len, ex_len = struct.unpack_from("<HH", lh, 26)
    data_off = info.header_offset + 30 + fn_len + ex_len
    data_end = data_off + info.compress_size - 1

    dst.parent.mkdir(parents=True, exist_ok=True)
    h = hashlib.sha256()
    written = 0

    if info.compress_type == zipfile.ZIP_STORED:
        # Stream directly with curl -r to avoid buffering multi-GiB DMGs in RAM
        proc = subprocess.Popen(
            ["curl", "-fsSL", "--retry", "5", "--retry-all-errors", "-r", f"{data_off}-{data_end}", url],
            stdout=subprocess.PIPE,
        )
        assert proc.stdout is not None
        with dst.open("wb") as out:
            while True:
                buf = proc.stdout.read(8 << 20)
                if not buf:
                    break
                out.write(buf)
                h.update(buf)
                written += len(buf)
        rc = proc.wait()
        if rc != 0:
            raise RuntimeError(f"curl failed with rc={rc} while streaming {member}")
    elif info.compress_type == zipfile.ZIP_DEFLATED:
        decomp = zlib.decompressobj(-15)
        proc = subprocess.Popen(
            ["curl", "-fsSL", "--retry", "5", "--retry-all-errors", "-r", f"{data_off}-{data_end}", url],
            stdout=subprocess.PIPE,
        )
        assert proc.stdout is not None
        with dst.open("wb") as out:
            while True:
                buf = proc.stdout.read(4 << 20)
                if not buf:
                    break
                plain = decomp.decompress(buf)
                if plain:
                    out.write(plain)
                    h.update(plain)
                    written += len(plain)
            tail = decomp.flush()
            if tail:
                out.write(tail)
                h.update(tail)
                written += len(tail)
        rc = proc.wait()
        if rc != 0:
            raise RuntimeError(f"curl failed with rc={rc} while streaming {member}")
    else:
        raise RuntimeError(f"Unsupported ZIP compression method {info.compress_type} for {member}")

    if written != info.file_size:
        raise RuntimeError(f"Size mismatch for {member}: got {written}, expected {info.file_size}")
    return written, h.hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--url", default=DEFAULT_IPSW_URL, help="Official Apple Restore IPSW URL")
    ap.add_argument("--out-dir", type=Path, required=True, help="Destination directory for extracted members")
    ap.add_argument("--member", action="append", required=True,
                    help="ZIP member name, optionally suffixed with =<expected_sha256>")
    ap.add_argument("--manifest", type=Path, help="Optional JSON report path")
    args = ap.parse_args()

    total = content_length(args.url)
    results = []
    with zipfile.ZipFile(io.BufferedReader(CurlRangeFile(args.url, total), buffer_size=131072)) as zf:
        for spec in args.member:
            if "=" in spec:
                member, expected_sha = spec.split("=", 1)
            else:
                member, expected_sha = spec, ""
            dst = args.out_dir / Path(member).name
            size, digest = stream_member(args.url, zf, member, dst)
            if expected_sha and digest.lower() != expected_sha.lower():
                dst.unlink(missing_ok=True)
                raise SystemExit(f"SHA-256 mismatch for {member}: got {digest}, expected {expected_sha}")
            print(f"[OK] {member} -> {dst} ({size} B, sha256={digest})")
            results.append({"member": member, "path": str(dst), "bytes": size, "sha256": digest})
    if args.manifest:
        args.manifest.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
