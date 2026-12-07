#!/usr/bin/env python3
"""Download pinned Xiaomi 14 (houji) official fastboot archive and linux-firmware SQE blob.

Reads `[firmware.image]` and `[firmware.linux_firmware]` from `board.toml`.
Uses 32-connection resumable HTTP Range transfers for the fastboot `.tgz` archive
and verifies byte length, MD5, and (when pinned) SHA-256 before writing the download
manifest. Proprietary firmware stays strictly under `.cache/firmware/` (git-ignored).
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import threading
import time
import tomllib
import urllib.error
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
USER_AGENT = "UniXNU-houji-packager/1.0"


def load_board(device_dir: Path) -> dict:
    with (device_dir / "board.toml").open("rb") as f:
        return tomllib.load(f)


def fetch_small_pinned(urls: list[str], dest: Path, expected_bytes: int, expected_sha256: str) -> None:
    if dest.is_file() and dest.stat().st_size == expected_bytes:
        if hashlib.sha256(dest.read_bytes()).hexdigest() == expected_sha256:
            print(f"[OK] {dest.name} already verified ({expected_bytes} B)")
            return
    dest.parent.mkdir(parents=True, exist_ok=True)
    last_err: Exception | None = None
    for url in urls:
        for attempt in range(1, 4):
            try:
                req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
                with urllib.request.urlopen(req, timeout=30) as resp:
                    blob = resp.read(expected_bytes + 4096)
                if len(blob) != expected_bytes:
                    raise ValueError(f"size mismatch: got {len(blob)}, expected {expected_bytes}")
                digest = hashlib.sha256(blob).hexdigest()
                if digest != expected_sha256:
                    raise ValueError(f"sha256 mismatch: got {digest}, expected {expected_sha256}")
                tmp = dest.with_suffix(dest.suffix + ".part")
                tmp.write_bytes(blob)
                tmp.replace(dest)
                print(f"[OK] Fetched {dest.name} ({expected_bytes} B, sha256={digest[:16]}...)")
                return
            except Exception as exc:
                last_err = exc
                print(f"[WARN] {url} attempt {attempt}: {exc}", flush=True)
                time.sleep(min(attempt * 2, 6))
    raise SystemExit(f"Failed to download {dest.name}: {last_err}")


def probe_range_url(urls: list[str], expected_bytes: int) -> tuple[str, int]:
    last_err: Exception | None = None
    for url in urls:
        for attempt in range(1, 4):
            try:
                req = urllib.request.Request(url, headers={"Range": "bytes=0-0", "User-Agent": USER_AGENT})
                with urllib.request.urlopen(req, timeout=30) as resp:
                    cr = resp.headers.get("Content-Range", "")
                    m = re.fullmatch(r"bytes 0-0/(\d+)", cr)
                    if not m:
                        raise ValueError(f"server did not return Content-Range bytes 0-0/N: {cr!r}")
                    total = int(m.group(1))
                    if expected_bytes and total != expected_bytes:
                        raise ValueError(f"remote size {total} != board.toml bytes {expected_bytes}")
                    return url, total
            except Exception as exc:
                last_err = exc
                print(f"[WARN] probe {url} attempt {attempt}: {exc}", flush=True)
                time.sleep(min(attempt * 2, 6))
    raise SystemExit(f"No working Range-capable Xiaomi CDN mirror found: {last_err}")


def download_archive(
    urls: list[str],
    directory: Path,
    expected_bytes: int,
    expected_md5: str,
    expected_sha256: str,
    connections: int,
    chunk_mib: int,
) -> Path:
    retained = directory / "porting-inputs.json"
    filename = urls[0].rsplit("/", 1)[1]
    if retained.is_file():
        record = json.loads(retained.read_text(encoding="utf-8"))
        if (
            record.get("archive_deleted")
            and record.get("archive_md5") == expected_md5
            and record.get("archive_bytes") == expected_bytes
        ):
            print(f"[OK] Firmware inputs already extracted from {filename} (archive deleted)")
            return directory / filename

    directory.mkdir(parents=True, exist_ok=True)
    target = directory / filename
    partial = target.with_suffix(".tgz.part")
    state_path = target.with_suffix(".tgz.ranges.json")

    if target.is_file() and state_path.is_file():
        st = json.loads(state_path.read_text(encoding="utf-8"))
        if (
            st.get("verified")
            and st.get("md5") == expected_md5
            and st.get("bytes") == expected_bytes
            and target.stat().st_size == expected_bytes
        ):
            print(f"[OK] Verified archive already present: {target.name}")
            return target

    active_url, total = probe_range_url(urls, expected_bytes)
    print(f"[INFO] Downloading {filename} ({total / 1024**3:.2f} GiB) via {connections} Range workers from {active_url.split('/')[2]}", flush=True)

    chunk_size = chunk_mib * 1024 * 1024
    chunks = [(start, min(start + chunk_size - 1, total - 1)) for start in range(0, total, chunk_size)]

    completed: set[int] = set()
    if state_path.is_file() and partial.is_file() and partial.stat().st_size == total:
        old = json.loads(state_path.read_text(encoding="utf-8"))
        if old.get("bytes") == total and old.get("chunk_size") == chunk_size and old.get("md5") == expected_md5:
            completed = set(old.get("completed", []))
            print(f"[INFO] Resuming download: {len(completed)}/{len(chunks)} chunks complete", flush=True)
    else:
        with partial.open("wb") as f:
            f.truncate(total)

    lock = threading.Lock()
    done_bytes = sum((chunks[i][1] - chunks[i][0] + 1) for i in completed)
    started = time.monotonic()
    last_log = started
    fd = os.open(str(partial), os.O_RDWR)

    def fetch_chunk(idx: int) -> None:
        nonlocal done_bytes, last_log
        start, end = chunks[idx]
        want = end - start + 1
        last_exc: Exception | None = None
        for attempt in range(1, 8):
            url = active_url if attempt <= 4 else urls[(attempt - 1) % len(urls)]
            try:
                req = urllib.request.Request(
                    url,
                    headers={"Range": f"bytes={start}-{end}", "User-Agent": USER_AGENT},
                )
                with urllib.request.urlopen(req, timeout=60) as resp:
                    if resp.status not in (200, 206):
                        raise ValueError(f"HTTP {resp.status}")
                    buf = bytearray()
                    while len(buf) < want:
                        piece = resp.read(min(1024 * 1024, want - len(buf)))
                        if not piece:
                            break
                        buf.extend(piece)
                if len(buf) != want:
                    raise ValueError(f"short read {len(buf)} != {want}")
                view = memoryview(buf)
                written = 0
                while written < want:
                    written += os.pwrite(fd, view[written:], start + written)
                with lock:
                    completed.add(idx)
                    done_bytes += want
                    now = time.monotonic()
                    if now - last_log >= 10 or len(completed) == len(chunks):
                        rate = done_bytes / max(now - started, 0.01) / 1024**2
                        pct = 100.0 * done_bytes / total
                        print(f"  {pct:5.1f}% ({done_bytes / 1024**3:.2f}/{total / 1024**3:.2f} GiB) @ {rate:.1f} MiB/s", flush=True)
                        state_path.write_text(
                            json.dumps(
                                {
                                    "url": urls[0],
                                    "active_url": active_url,
                                    "bytes": total,
                                    "chunk_size": chunk_size,
                                    "md5": expected_md5,
                                    "completed": sorted(completed),
                                    "verified": False,
                                },
                                indent=2,
                            )
                            + "\n",
                            encoding="utf-8",
                        )
                        last_log = now
                return
            except Exception as exc:
                last_exc = exc
                time.sleep(min(attempt * 2, 10))
        raise RuntimeError(f"chunk {idx} ({start}-{end}) failed: {last_exc}")

    try:
        pending = [i for i in range(len(chunks)) if i not in completed]
        with concurrent.futures.ThreadPoolExecutor(max_workers=connections) as pool:
            futs = [pool.submit(fetch_chunk, i) for i in pending]
            for fut in concurrent.futures.as_completed(futs):
                fut.result()
    finally:
        os.close(fd)

    print("[INFO] Hashing downloaded archive (MD5 + SHA-256)...", flush=True)
    h_md5 = hashlib.md5()
    h_sha = hashlib.sha256()
    with partial.open("rb") as f:
        while blk := f.read(8 * 1024 * 1024):
            h_md5.update(blk)
            h_sha.update(blk)
    got_md5 = h_md5.hexdigest()
    got_sha = h_sha.hexdigest()
    if got_md5 != expected_md5:
        raise SystemExit(f"Archive MD5 mismatch: got {got_md5}, expected {expected_md5}")
    if expected_sha256 and got_sha != expected_sha256:
        raise SystemExit(f"Archive SHA-256 mismatch: got {got_sha}, expected {expected_sha256}")

    partial.replace(target)
    state_path.write_text(
        json.dumps(
            {
                "url": urls[0],
                "active_url": active_url,
                "bytes": total,
                "md5": got_md5,
                "sha256": got_sha,
                "verified": True,
                "seconds": round(time.monotonic() - started, 2),
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    print(f"[OK] Verified {target.name}: {total} B md5={got_md5} sha256={got_sha}", flush=True)
    return target


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--device", type=Path, default=Path(os.environ.get("UNIXNU_DEVICE") or ROOT))
    ap.add_argument("--connections", type=int, default=32)
    ap.add_argument("--chunk-mib", type=int, default=16)
    ap.add_argument("--sqe-only", action="store_true", help="Only fetch linux-firmware gen70900_sqe.fw")
    ap.add_argument("--url-override", default=os.environ.get("HOUJI_FIRMWARE_URL", ""))
    args = ap.parse_args()

    if not 1 <= args.connections <= 64:
        ap.error("Use between 1 and 64 connections")

    board = load_board(args.device)
    fw = board.get("firmware", {})
    lf = fw.get("linux_firmware", {})
    if lf:
        sqe_urls = [lf["sqe_url"]] + list(lf.get("sqe_mirrors", []))
        fetch_small_pinned(
            sqe_urls,
            args.device / ".cache/firmware/gpu/gen70900_sqe.fw",
            int(lf["sqe_bytes"]),
            str(lf["sqe_sha256"]).lower(),
        )
    if args.sqe_only:
        return 0

    img = fw.get("image")
    if not img:
        raise SystemExit("board.toml missing [firmware.image]")
    urls = [args.url_override] if args.url_override else [img["url"]] + list(img.get("mirrors", []))
    download_archive(
        urls=urls,
        directory=args.device / ".cache/firmware/houji",
        expected_bytes=int(img["bytes"]),
        expected_md5=str(img["md5"]).lower(),
        expected_sha256=str(img.get("sha256", "")).lower(),
        connections=args.connections,
        chunk_mib=args.chunk_mib,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
