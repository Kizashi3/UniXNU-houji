#!/usr/bin/env python3
"""Stream-extract Xiaomi 14 (houji) firmware inputs from the verified official fastboot `.tgz`.

Performs zero root mounts and works identically on macOS and Linux:
  1. Streams gzip+tar from `.cache/firmware/houji/*.tgz` retaining ONLY `uefi.img`/`uefi.elf`,
     `vendor_boot.img`, `dtbo.img`, `modem.img` (or `NON-HLOS.bin`), and `super.img`.
  2. Parses Android `vendor_boot` v4 + `dtbo.img` and merges SM8650 v2 (`msm-id 0x22d 0x20000`)
     base DTB with Xiaomi 14 DTBO via `fdtoverlay` + `fdtput` -> `build/houji/houji.dtb`.
  3. Extracts WCN7850 Wi-Fi firmware (`amss20.bin`, `regdb_xiaomi.bin`, `bd_n3.elf`,
     `phy_ucode20.elf`) from `modem.img` FAT filesystem via `mtools` (`mdir`/`mcopy`).
  4. Parses Android sparse + LP dynamic partition metadata directly from `super.img` (never
     expanding the full `super.img`), extracts `vendor`/`odm` slices, and reads Adreno 750 GPU
     firmware (`gmu_gen70900.bin`, `gen70900_aqe.fw`, `gen70900_zap.mbn`) via `fsck.erofs`
     (EROFS) or `debugfs` (EXT4).
  5. Deletes large intermediate images (`modem.img`, `super.img`, `vendor.img`, `odm.img`) and,
     when `--delete-archive` is passed, deletes the source `.tgz` archive after verifying the
     gzip trailer CRC.
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tarfile
import tempfile
import time
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

# Exact verified Xiaomi 14 (houji) firmware digests (from proprietary-files.txt)
EXPECTED_GPU_SHA256 = {
    "gmu_gen70900.bin": "9685f62c42543befcaee68d25355e16bf55cdb0d573bddcc9f6633f59eec3f72",
    "gen70900_aqe.fw": "25237c161d727b8ea92b4beb837a31651b44ea78bfc34d95672af8f346a45825",
    "gen70900_zap.mbn": "ab6035deaf3df20b52f1fc0b27b10f2ad392398e2eb802b68746d5511981931e",
}
EXPECTED_WIFI_SHA256 = {
    "amss20.bin": "4db7b0e1aa7e4ec071708359c9d0db8d3d7872390cd8e88ffa0bbb30d560bcc8",
    "regdb_xiaomi.bin": "237fc60976e5eb383ef0832e67d530d8b032e08e974fbe88a35f25c8c5784210",
    "bd_n3.elf": "866c520d8f3546af587801e2f98e9280c9eeea55fd0d8be9aca76b4790d6f0c7",
    "phy_ucode20.elf": "97c6accd597026a116a36ed2a167a1d229bd00d62653bbe381c2ec814cbbe3a7",
}
EXPECTED_BT_SHA256 = {
    "hmtbtfw20.tlv": "1f4948c6656268edd2ac872b2c00e8197201f90b6f5153709bece5f63f1bace9",
    "hmtnv20.bin": "d2efc2ea06d7b69a42255d5a9294840f58ea4c9aad8a7f8c07ca033f2e2f1975",
}


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while blk := f.read(4 * 1024 * 1024):
            h.update(blk)
    return h.hexdigest()


def find_tool(name: str, extra_dirs: tuple[str, ...] = ()) -> str:
    found = shutil.which(name)
    if found:
        return found
    for d in extra_dirs + ("/opt/homebrew/sbin", "/opt/homebrew/bin", "/opt/homebrew/opt/e2fsprogs/sbin", "/usr/sbin", "/sbin"):
        cand = Path(d) / name
        if cand.is_file() and os.access(cand, os.X_OK):
            return str(cand)
    raise SystemExit(f"Required host tool missing: {name}")


# ---------------------------------------------------------------------------
# 1. Pure-Python Android sparse reader (random-access without full expansion)
# ---------------------------------------------------------------------------
SPARSE_MAGIC = 0xED26FF3A
CHUNK_RAW = 0xCAC1
CHUNK_FILL = 0xCAC2
CHUNK_DONT_CARE = 0xCAC3
CHUNK_CRC32 = 0xCAC4


class SparseImage:
    """Read-only logical reader for an Android sparse image (or raw image)."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self.fp = path.open("rb")
        hdr = self.fp.read(28)
        if len(hdr) == 28 and struct.unpack_from("<I", hdr, 0)[0] == SPARSE_MAGIC:
            (
                _magic,
                _major,
                _minor,
                file_hdr_sz,
                chunk_hdr_sz,
                blk_sz,
                total_blks,
                total_chunks,
                _checksum,
            ) = struct.unpack("<IHHHHIIII", hdr)
            self.is_sparse = True
            self.blk_sz = blk_sz
            self.total_bytes = blk_sz * total_blks
            # Build sorted extent index: (out_start, out_end, kind, data_off_or_fill)
            self.extents: list[tuple[int, int, int, int]] = []
            pos = file_hdr_sz
            out_off = 0
            for _ in range(total_chunks):
                self.fp.seek(pos)
                ch = self.fp.read(12)
                ctype, _res, chunk_blks, total_sz = struct.unpack("<HHII", ch)
                data_off = pos + chunk_hdr_sz
                out_len = chunk_blks * blk_sz
                if ctype == CHUNK_RAW:
                    self.extents.append((out_off, out_off + out_len, CHUNK_RAW, data_off))
                elif ctype == CHUNK_FILL:
                    self.fp.seek(data_off)
                    fill_word = struct.unpack("<I", self.fp.read(4))[0]
                    self.extents.append((out_off, out_off + out_len, CHUNK_FILL, fill_word))
                elif ctype == CHUNK_DONT_CARE:
                    self.extents.append((out_off, out_off + out_len, CHUNK_DONT_CARE, 0))
                elif ctype == CHUNK_CRC32:
                    pass
                else:
                    raise ValueError(f"Unknown sparse chunk type {ctype:#x}")
                out_off += out_len
                pos += total_sz
            self._starts = [e[0] for e in self.extents]
        else:
            self.is_sparse = False
            self.blk_sz = 4096
            self.total_bytes = path.stat().st_size
            self.extents = []
            self._starts = []

    def close(self) -> None:
        self.fp.close()

    def __enter__(self) -> "SparseImage":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def read_at(self, offset: int, length: int) -> bytes:
        if not self.is_sparse:
            self.fp.seek(offset)
            return self.fp.read(length)
        import bisect

        out = bytearray()
        cur = offset
        end = offset + length
        idx = max(0, bisect.bisect_right(self._starts, cur) - 1)
        while cur < end and idx < len(self.extents):
            e_start, e_end, kind, val = self.extents[idx]
            if e_end <= cur:
                idx += 1
                continue
            if e_start > cur:
                gap = min(e_start, end) - cur
                out.extend(b"\x00" * gap)
                cur += gap
                continue
            take = min(e_end, end) - cur
            if kind == CHUNK_RAW:
                self.fp.seek(val + (cur - e_start))
                out.extend(self.fp.read(take))
            elif kind == CHUNK_FILL:
                if val == 0:
                    out.extend(b"\x00" * take)
                else:
                    pat = struct.pack("<I", val)
                    shift = (cur - e_start) & 3
                    rep = (pat * ((take + shift + 3) // 4))[shift : shift + take]
                    out.extend(rep)
            else:
                out.extend(b"\x00" * take)
            cur += take
            if cur >= e_end:
                idx += 1
        if len(out) < length:
            out.extend(b"\x00" * (length - len(out)))
        return bytes(out)

    def copy_range_to(self, offset: int, length: int, dst_fp) -> None:
        rem = length
        pos = offset
        while rem > 0:
            step = min(rem, 8 * 1024 * 1024)
            dst_fp.write(self.read_at(pos, step))
            pos += step
            rem -= step


# ---------------------------------------------------------------------------
# 2. Pure-Python Android LP dynamic partition table parser (super.img)
# ---------------------------------------------------------------------------
LP_GEOM_MAGIC = 0x616C4467
LP_META_MAGIC = 0x414C5030
LP_SECTOR_SIZE = 512


def parse_lp_partitions(super_img: SparseImage) -> dict[str, list[tuple[int, int]]]:
    """Return {partition_name: [(byte_offset, byte_length), ...]} from super.img."""
    geom_off = None
    for cand in (4096, 8192):
        g = super_img.read_at(cand, 64)
        if len(g) >= 52 and struct.unpack_from("<I", g, 0)[0] == LP_GEOM_MAGIC:
            geom_off = cand
            break
    if geom_off is None:
        raise ValueError("LP metadata geometry magic not found in super.img")
    g = super_img.read_at(geom_off, 64)
    _magic, _struct_sz = struct.unpack_from("<II", g, 0)
    meta_max_sz, meta_slot_cnt, _logical_blk_sz = struct.unpack_from("<III", g, 40)

    meta_base = 12288  # LP_PARTITION_RESERVED_BYTES (4096) + 2 * LP_METADATA_GEOMETRY_SIZE (4096)
    meta_hdr = super_img.read_at(meta_base, 256)
    if struct.unpack_from("<I", meta_hdr, 0)[0] != LP_META_MAGIC:
        raise ValueError(f"LP metadata header magic missing at {meta_base}")
    _m_magic, major, minor, hdr_sz = struct.unpack_from("<IHHI", meta_hdr, 0)
    tables_sz = struct.unpack_from("<I", meta_hdr, 44)[0]
    # Table descriptors start at offset 80 in LpMetadataHeader (v10.0/v10.2):
    # partitions (12B), extents (12B), groups (12B), block_devices (12B)
    p_off, p_num, p_esz = struct.unpack_from("<III", meta_hdr, 80)
    e_off, e_num, e_esz = struct.unpack_from("<III", meta_hdr, 92)
    tables = super_img.read_at(meta_base + hdr_sz, tables_sz)

    extents: list[tuple[int, int, int]] = []
    for i in range(e_num):
        base = e_off + i * e_esz
        num_sectors, target_type, target_data, _target_src = struct.unpack_from("<QIQI", tables, base)
        extents.append((num_sectors, target_type, target_data))

    parts: dict[str, list[tuple[int, int]]] = {}
    for i in range(p_num):
        base = p_off + i * p_esz
        raw_name = tables[base : base + 36]
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="replace")
        _attrs, first_ext, num_exts = struct.unpack_from("<III", tables, base + 36)
        runs: list[tuple[int, int]] = []
        for j in range(first_ext, first_ext + num_exts):
            num_sectors, target_type, target_data = extents[j]
            if target_type == 0:  # LP_TARGET_TYPE_LINEAR
                runs.append((target_data * LP_SECTOR_SIZE, num_sectors * LP_SECTOR_SIZE))
            elif target_type == 1:  # LP_TARGET_TYPE_ZERO
                runs.append((-1, num_sectors * LP_SECTOR_SIZE))
        if name and runs:
            parts[name] = runs
    return parts


def extract_fs_files(img_path: Path, wanted: list[tuple[str, Path]]) -> None:
    """Extract files from an EROFS or EXT4 partition image without root mounting."""
    with img_path.open("rb") as f:
        f.seek(1024)
        sb = f.read(128)
    is_erofs = len(sb) >= 4 and struct.unpack_from("<I", sb, 0)[0] == 0xE0F5E1E2
    is_ext = len(sb) >= 64 and struct.unpack_from("<H", sb, 56)[0] == 0xEF53

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        if is_erofs:
            dump_tool = shutil.which("dump.erofs")
            if not dump_tool:
                for d in ("/opt/homebrew/bin", "/opt/homebrew/sbin", "/usr/bin", "/usr/sbin"):
                    if (Path(d) / "dump.erofs").is_file():
                        dump_tool = str(Path(d) / "dump.erofs")
                        break
            extracted_ok = False
            if dump_tool:
                extracted_ok = True
                for inner_rel, out_path in wanted:
                    out_path.parent.mkdir(parents=True, exist_ok=True)
                    r = subprocess.run(
                        [dump_tool, "--cat", "--path", f"/{inner_rel.lstrip('/')}", str(img_path)],
                        capture_output=True,
                    )
                    if r.returncode == 0 and len(r.stdout) > 0:
                        out_path.write_bytes(r.stdout)
                    else:
                        extracted_ok = False
                        break
            if not extracted_ok:
                fsck = find_tool("fsck.erofs")
                out_dir = td_path / "full"
                out_dir.mkdir(parents=True, exist_ok=True)
                subprocess.run([fsck, f"--extract={out_dir}", "--no-preserve", str(img_path)], check=True)
                for inner_rel, out_path in wanted:
                    cand = out_dir / inner_rel.lstrip("/")
                    if not cand.is_file():
                        raise FileNotFoundError(f"/{inner_rel} not found inside EROFS {img_path.name}")
                    out_path.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(cand, out_path)
        elif is_ext:
            debugfs = find_tool("debugfs")
            for inner_rel, out_path in wanted:
                out_path.parent.mkdir(parents=True, exist_ok=True)
                subprocess.run(
                    [debugfs, "-R", f"dump /{inner_rel.lstrip('/')} {out_path}", str(img_path)],
                    check=True,
                    capture_output=True,
                )
                if not out_path.is_file() or out_path.stat().st_size == 0:
                    raise FileNotFoundError(f"/{inner_rel} not found inside EXT4 {img_path.name}")
        else:
            raise ValueError(f"Unsupported partition filesystem in {img_path.name} (expected EROFS or EXT4)")


def extract_gpu_from_super(super_path: Path, gpu_out_dir: Path) -> list[dict]:
    gpu_out_dir.mkdir(parents=True, exist_ok=True)
    extracted: list[dict] = []
    with SparseImage(super_path) as simg:
        parts = parse_lp_partitions(simg)
        vendor_name = next((n for n in ("vendor_a", "vendor") if n in parts), None)
        odm_name = next((n for n in ("odm_a", "odm") if n in parts), None)
        if not vendor_name or not odm_name:
            raise SystemExit(f"super.img missing vendor/odm partitions; found: {sorted(parts)}")

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            for pname, file_specs in (
                (
                    vendor_name,
                    [
                        ("firmware/gmu_gen70900.bin", gpu_out_dir / "gmu_gen70900.bin"),
                        ("firmware/gen70900_aqe.fw", gpu_out_dir / "gen70900_aqe.fw"),
                    ],
                ),
                (
                    odm_name,
                    [
                        ("firmware/gen70900_zap.mbn", gpu_out_dir / "gen70900_zap.mbn"),
                    ],
                ),
            ):
                pimg = td_path / f"{pname}.img"
                with pimg.open("wb") as out_fp:
                    for off, length in parts[pname]:
                        if off < 0:
                            rem = length
                            zero = b"\x00" * (1024 * 1024)
                            while rem > 0:
                                step = min(rem, len(zero))
                                out_fp.write(zero[:step])
                                rem -= step
                        else:
                            simg.copy_range_to(off, length, out_fp)
                extract_fs_files(pimg, file_specs)
                pimg.unlink()
                for _, dst in file_specs:
                    digest = sha256_file(dst)
                    exp = EXPECTED_GPU_SHA256.get(dst.name)
                    status = "exact-match" if digest == exp else "rom-variant"
                    print(f"[OK] GPU {dst.name}: {dst.stat().st_size} B sha256={digest[:16]}... ({status})", flush=True)
                    extracted.append({"file": dst.name, "bytes": dst.stat().st_size, "sha256": digest, "status": status})
    return extracted

def extract_video_from_super(super_path: Path, video_out_dir: Path) -> list[dict]:
    """Extract Xiaomi 14 OEM-signed Iris33 VPU3.3 firmware (vpu33_4v.mbn) from super.img."""
    video_out_dir.mkdir(parents=True, exist_ok=True)
    out_path = video_out_dir / "vpu33_4v.mbn"
    with SparseImage(super_path) as simg:
        parts = parse_lp_partitions(simg)
        cand_parts = [n for n in ("vendor_a", "vendor", "odm_a", "odm") if n in parts]
        if not cand_parts:
            raise SystemExit(f"super.img missing vendor/odm partitions; found: {sorted(parts)}")

        dump_tool = shutil.which("dump.erofs")
        if not dump_tool:
            for d in ("/opt/homebrew/bin", "/opt/homebrew/sbin", "/usr/local/bin", "/usr/bin", "/usr/sbin"):
                if (Path(d) / "dump.erofs").is_file():
                    dump_tool = str(Path(d) / "dump.erofs")
                    break

        with tempfile.TemporaryDirectory() as td:
            td_path = Path(td)
            found_rel = None
            found_part = None
            for pname in cand_parts:
                pimg = td_path / f"{pname}.img"
                with pimg.open("wb") as out_fp:
                    for off, length in parts[pname]:
                        if off < 0:
                            rem = length
                            zero = b"\x00" * (1024 * 1024)
                            while rem > 0:
                                step = min(rem, len(zero))
                                out_fp.write(zero[:step])
                                rem -= step
                        else:
                            simg.copy_range_to(off, length, out_fp)

                # Fast path: dump.erofs --cat on known Qualcomm SM8650 VPU3.3 paths
                if dump_tool:
                    for rel in (
                        "firmware/vpu33_4v.mbn",
                        "firmware/vpu33_p4.mbn",
                        "firmware/qcom/sm8650/vpu33_4v.mbn",
                        "firmware/qcom/sm8650/vpu33_p4.mbn",
                    ):
                        r = subprocess.run(
                            [dump_tool, "--cat", "--path", f"/{rel}", str(pimg)],
                            capture_output=True,
                        )
                        if r.returncode == 0 and len(r.stdout) >= 65536 and r.stdout[:4] == b"\x7fELF":
                            out_path.write_bytes(r.stdout)
                            found_rel = rel
                            found_part = pname
                            break
                if not found_rel:
                    # Fallback: fsck.erofs extract and glob for *vpu33*.mbn
                    fsck = shutil.which("fsck.erofs")
                    if not fsck:
                        for d in ("/opt/homebrew/bin", "/opt/homebrew/sbin", "/usr/local/bin", "/usr/bin", "/usr/sbin"):
                            if (Path(d) / "fsck.erofs").is_file():
                                fsck = str(Path(d) / "fsck.erofs")
                                break
                    if fsck:
                        ex_dir = td_path / f"ex_{pname}"
                        ex_dir.mkdir(parents=True, exist_ok=True)
                        subprocess.run([fsck, f"--extract={ex_dir}", "--no-preserve", str(pimg)], check=False)
                        hits = sorted(ex_dir.rglob("*vpu33*.mbn")) + sorted(ex_dir.rglob("*vpu*.mbn"))
                        for h in hits:
                            if h.is_file() and h.stat().st_size >= 65536 and h.read_bytes()[:4] == b"\x7fELF":
                                shutil.copy2(h, out_path)
                                found_rel = str(h.relative_to(ex_dir))
                                found_part = pname
                                break
                        shutil.rmtree(ex_dir, ignore_errors=True)
                pimg.unlink(missing_ok=True)
                if found_rel:
                    break

            if not found_rel:
                raise SystemExit(f"Xiaomi 14 vpu33*.mbn firmware not found in {cand_parts} of {super_path.name}")

    digest = sha256_file(out_path)
    sz = out_path.stat().st_size
    print(f"[OK] Video {out_path.name} (from {found_part}/{found_rel}): {sz} B sha256={digest[:16]}...", flush=True)
    return [{"file": out_path.name, "partition": found_part, "source": found_rel, "bytes": sz, "sha256": digest}]


# ---------------------------------------------------------------------------
# 3. WCN7850 Wi-Fi firmware extraction from modem.img via mtools (zero root)
# ---------------------------------------------------------------------------
def prepare_mpss(source: Path, output: Path) -> list[dict]:
    """Rejoin the stock Houji ELF segments without changing the signed metadata."""
    regions = {"modem": (0x8bc00000, 0xf400000), "modem_dtb": (0x9b000000, 0x80000)}
    output.mkdir(parents=True, exist_ok=True)
    results = []
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        for name, (base, capacity) in regions.items():
            header = (source / f"{name}.b00").read_bytes()
            if len(header) < 52 or header[:6] != b"\x7fELF\x01\x01":
                raise ValueError(f"{name}: expected little-endian ELF32")
            phoff, = struct.unpack_from("<I", header, 28)
            stride, count = struct.unpack_from("<HH", header, 42)
            if phoff != 52 or stride != 32 or not 2 <= count <= 64 or len(header) != phoff + stride * count:
                raise ValueError(f"{name}: invalid program headers")
            target = Path(tmp) / f"{name}.mbn"
            lowest, highest = base + capacity, 0
            hash_piece = None
            with target.open("wb") as stream:
                for i in range(count):
                    kind, offset, _, addr, size, mem, flags, _ = struct.unpack_from("<8I", header, phoff + i * stride)
                    piece = source / f"{name}.b{i:02d}"
                    if i == 0 and (kind or offset or size != len(header)):
                        raise ValueError(f"{name}: inconsistent header segment")
                    if ((flags >> 24) & 7) == 2:
                        if hash_piece is not None or not size:
                            raise ValueError(f"{name}: invalid hash segment")
                        hash_piece = piece
                    elif kind == 1 and mem:
                        if size > mem or addr < base or addr + mem > base + capacity:
                            raise ValueError(f"{piece.name}: outside Houji reserved memory")
                        lowest, highest = min(lowest, addr), max(highest, addr + mem)
                    elif i and size:
                        raise ValueError(f"{piece.name}: unsupported segment")
                    if not size:
                        continue
                    if offset < stream.tell() or offset + size > capacity or piece.stat().st_size != size:
                        raise ValueError(f"{piece.name}: invalid offset or length")
                    stream.seek(offset)
                    with piece.open("rb") as src:
                        shutil.copyfileobj(src, stream)
            if lowest != base or hash_piece is None or header + hash_piece.read_bytes() != (source / f"{name}.mdt").read_bytes():
                raise ValueError(f"{name}: unexpected load base or mismatched MDT")
            results.append(dict(file=target.name, bytes=target.stat().st_size, sha256=sha256_file(target),
                                base=base, span=highest-base, capacity=capacity))
        for result in results:
            (Path(tmp) / result["file"]).replace(output / result["file"])
    return results


def extract_mpss(modem: Path, output: Path) -> list[dict]:
    with tempfile.TemporaryDirectory() as tmp:
        patterns = [f"::/image/{name}.{suffix}" for name in ("modem", "modem_dtb") for suffix in ("mdt", "b??")]
        subprocess.run([find_tool("mcopy"), "-i", str(modem), *patterns, tmp],
                       env=dict(os.environ, MTOOLS_SKIP_CHECK="1"), check=True)
        return prepare_mpss(Path(tmp), output)


def extract_wifi_from_modem(modem_path: Path, wifi_out_dir: Path) -> list[dict]:
    wifi_out_dir.mkdir(parents=True, exist_ok=True)
    mdir = find_tool("mdir")
    mcopy = find_tool("mcopy")
    m_env = dict(os.environ, MTOOLS_SKIP_CHECK="1")

    def mlist(subpath: str) -> list[str]:
        r = subprocess.run([mdir, "-b", "-i", str(modem_path), f"::{subpath}"], env=m_env, capture_output=True, text=True)
        if r.returncode != 0:
            return []
        return [line.strip().lstrip(":/") for line in r.stdout.splitlines() if line.strip()]

    candidates = mlist("/image/kiwi") or mlist("/image")
    if not candidates:
        raise SystemExit(f"No /image/kiwi entries found in {modem_path.name}")
    by_lower = {Path(c).name.lower(): c for c in candidates}

    def copy_member(remote_path: str, dest: Path) -> None:
        dest.unlink(missing_ok=True)
        subprocess.run([mcopy, "-n", "-i", str(modem_path), f"::/{remote_path.lstrip('/')}", str(dest)], env=m_env, check=True)

    results: list[dict] = []
    for remote_key, out_name in (
        ("amss20.bin", "amss20.bin"),
        ("regdb.bin", "regdb_xiaomi.bin"),
        ("phy_ucode20.elf", "phy_ucode20.elf"),
    ):
        remote = by_lower.get(remote_key)
        if not remote:
            raise SystemExit(f"{remote_key} not found in {modem_path.name}:/image/kiwi")
        dst = wifi_out_dir / out_name
        copy_member(remote, dst)
        digest = sha256_file(dst)
        exp = EXPECTED_WIFI_SHA256.get(out_name)
        status = "exact-match" if digest == exp else "rom-variant"
        print(f"[OK] Wi-Fi {out_name}: {dst.stat().st_size} B sha256={digest[:16]}... ({status})", flush=True)
        results.append({"file": out_name, "source": remote, "bytes": dst.stat().st_size, "sha256": digest, "status": status})

    # Match bd_n3.elf across bdwlan* by exact Xiaomi 14 SHA-256 first, then fallback
    bd_candidates = [c for c in candidates if Path(c).name.lower().startswith(("bdwlan", "bd_n3"))]
    if not bd_candidates:
        raise SystemExit(f"No bdwlan board data file found in {modem_path.name}:/image/kiwi")
    dst_bd = wifi_out_dir / "bd_n3.elf"
    chosen_remote = None
    with tempfile.TemporaryDirectory() as td:
        for remote in sorted(bd_candidates):
            tmp = Path(td) / Path(remote).name
            copy_member(remote, tmp)
            if sha256_file(tmp) == EXPECTED_WIFI_SHA256["bd_n3.elf"]:
                shutil.copy2(tmp, dst_bd)
                chosen_remote = remote
                break
        if chosen_remote is None:
            # Prefer bdwlan.e0c / bdwlan.elf / first bdwlan.e*
            pref = next(
                (c for c in sorted(bd_candidates) if Path(c).name.lower() in ("bd_n3.elf", "bdwlan.e0c", "bdwlan.elf")),
                sorted(bd_candidates)[0],
            )
            copy_member(pref, dst_bd)
            chosen_remote = pref
    digest = sha256_file(dst_bd)
    status = "exact-match" if digest == EXPECTED_WIFI_SHA256["bd_n3.elf"] else "rom-variant"
    print(f"[OK] Wi-Fi bd_n3.elf (from {Path(chosen_remote).name}): {dst_bd.stat().st_size} B sha256={digest[:16]}... ({status})", flush=True)
    results.append({"file": "bd_n3.elf", "source": chosen_remote, "bytes": dst_bd.stat().st_size, "sha256": digest, "status": status})
    return results



def extract_bluetooth_from_img(bt_img_path: Path, bt_out_dir: Path) -> list[dict]:
    bt_out_dir.mkdir(parents=True, exist_ok=True)
    mdir = find_tool("mdir")
    mcopy = find_tool("mcopy")
    m_env = dict(os.environ, MTOOLS_SKIP_CHECK="1")

    res = subprocess.run([mdir, "-b", "-i", str(bt_img_path), "::/image"], env=m_env, capture_output=True, text=True)
    if res.returncode != 0:
        raise SystemExit(f"Failed to list {bt_img_path.name}:/image via mdir: {res.stderr.strip()}")
    candidates = [line.strip().removeprefix("::/") for line in res.stdout.splitlines() if line.strip()]
    results: list[dict] = []
    for remote in sorted(candidates):
        name = Path(remote).name.lower()
        if not (name.startswith("hmtbtfw") or name.startswith("hmtnv")):
            continue
        dst = bt_out_dir / name
        dst.unlink(missing_ok=True)
        subprocess.run([mcopy, "-n", "-i", str(bt_img_path), f"::/{remote.lstrip('/')}", str(dst)], env=m_env, check=True)
        digest = sha256_file(dst)
        exp = EXPECTED_BT_SHA256.get(name)
        status = ("exact-match" if digest == exp else "rom-variant") if exp else "nvm-variant"
        if name in EXPECTED_BT_SHA256:
            print(f"[OK] BT {name}: {dst.stat().st_size} B sha256={digest[:16]}... ({status})", flush=True)
        results.append({"file": name, "source": remote, "bytes": dst.stat().st_size, "sha256": digest, "status": status})
    for req_name in EXPECTED_BT_SHA256:
        if not (bt_out_dir / req_name).is_file():
            raise SystemExit(f"Required WCN7850 Bluetooth firmware {req_name} missing in {bt_img_path.name}")
    print(f"[OK] Bluetooth firmware extracted: {len(results)} files -> {bt_out_dir}", flush=True)
    return results

# ---------------------------------------------------------------------------
# 4. houji.dtb extraction & merge from vendor_boot.img + dtbo.img
# ---------------------------------------------------------------------------
FDT_MAGIC = 0xD00DFEED
DTBO_MAGIC = 0xD7B7AB1E


def split_concatenated_dtbs(blob: bytes) -> list[bytes]:
    out: list[bytes] = []
    pos = 0
    while pos + 8 <= len(blob):
        while pos + 4 <= len(blob) and blob[pos : pos + 4] == b"\x00\x00\x00\x00":
            pos += 4
        if pos + 8 > len(blob):
            break
        magic, size = struct.unpack_from(">II", blob, pos)
        if magic != FDT_MAGIC or size < 40 or pos + size > len(blob):
            break
        out.append(blob[pos : pos + size])
        pos += size
    return out


def extract_vendor_boot_dtbs(vendor_boot_path: Path) -> list[bytes]:
    data = vendor_boot_path.read_bytes()
    if data[:8] != b"VNDRBOOT":
        raise ValueError(f"{vendor_boot_path.name} is not an Android vendor_boot image")
    header_version, page_size = struct.unpack_from("<II", data, 8)
    if header_version not in (3, 4):
        raise ValueError(f"Unsupported vendor_boot header version {header_version}")
    ramdisk_sz = struct.unpack_from("<I", data, 24)[0]
    # AOSP vendor_boot_img_hdr_v3/v4: cmdline[2048] @28, tags_addr @2076, name[16] @2080,
    # header_size @2096, dtb_size @2100, dtb_addr @2104.
    header_sz = struct.unpack_from("<I", data, 2096)[0]
    dtb_sz = struct.unpack_from("<I", data, 2100)[0]
    def align(v: int) -> int:
        return ((v + page_size - 1) // page_size) * page_size
    dtb_off = align(header_sz) + align(ramdisk_sz)
    dtb_blob = data[dtb_off : dtb_off + dtb_sz]
    dtbs = split_concatenated_dtbs(dtb_blob)
    if not dtbs:
        raise ValueError(
            f"No FDT entries decoded from vendor_boot.img (v={header_version} pg={page_size} "
            f"hdr={header_sz} rd={ramdisk_sz} dtb_off={dtb_off} dtb_sz={dtb_sz})"
        )
    return dtbs


def extract_dtbo_entries(dtbo_path: Path) -> list[bytes]:
    data = dtbo_path.read_bytes()
    magic, _total_sz, _hdr_sz, entry_sz, entry_cnt, entry_off = struct.unpack_from(">6I", data, 0)
    if magic != DTBO_MAGIC:
        raise ValueError(f"{dtbo_path.name} missing DTBO magic {DTBO_MAGIC:#x}")
    entries: list[bytes] = []
    for i in range(entry_cnt):
        e_base = entry_off + i * entry_sz
        dt_sz, dt_off = struct.unpack_from(">II", data, e_base)
        entries.append(data[dt_off : dt_off + dt_sz])
    return entries


def build_houji_dtb(vendor_boot_path: Path, dtbo_path: Path, out_dtb: Path) -> dict:
    fdtget = find_tool("fdtget")
    fdtput = find_tool("fdtput")
    fdtoverlay = find_tool("fdtoverlay")

    dtbs = extract_vendor_boot_dtbs(vendor_boot_path)
    dtbos = extract_dtbo_entries(dtbo_path)

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        chosen_base: Path | None = None
        for idx, blob in enumerate(dtbs):
            p = td_path / f"vb_{idx}.dtb"
            p.write_bytes(blob)
            r = subprocess.run([fdtget, "-t", "x", str(p), "/", "qcom,msm-id"], capture_output=True, text=True)
            tokens = r.stdout.split()
            if "22d" in tokens and "20000" in tokens:
                chosen_base = p
                break
        if chosen_base is None:
            chosen_base = td_path / "vb_0.dtb"

        chosen_ov = td_path / "dtbo_0.dtb"
        chosen_ov.write_bytes(dtbos[0])

        out_dtb.parent.mkdir(parents=True, exist_ok=True)
        merged = td_path / "merged.dtb"
        subprocess.run([fdtoverlay, "-i", str(chosen_base), "-o", str(merged), str(chosen_ov)], check=True)
        # Ensure ABL matching properties & continuous splash reservation match stock Xiaomi 14
        subprocess.run([fdtput, "-t", "x", str(merged), "/", "qcom,board-id", "0x8", "0x0"], check=True)
        # Node may already exist after fdtoverlay; create only if absent (-p handles both)
        subprocess.run([fdtput, "-p", "-t", "s", str(merged), "/reserved-memory/splash_region", "label", "cont_splash_region"], check=True)
        subprocess.run(
            [fdtput, "-p", "-t", "x", str(merged), "/reserved-memory/splash_region", "reg", "0x0", "0xfc400000", "0x0", "0x2b00000"],
            check=True,
        )
        shutil.copy2(merged, out_dtb)

    digest = sha256_file(out_dtb)
    print(f"[OK] Built {out_dtb} ({out_dtb.stat().st_size} B, sha256={digest[:16]}...)", flush=True)
    return {"file": str(out_dtb), "bytes": out_dtb.stat().st_size, "sha256": digest}


# ---------------------------------------------------------------------------
# 5. Main streaming extraction pipeline
# ---------------------------------------------------------------------------
WANTED_TAR_RE = re.compile(r"^(uefi|vendor_boot|dtbo|modem|non-hlos|bluetooth|super)\.(img|elf|bin)$")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--device", type=Path, default=Path(os.environ.get("UNIXNU_DEVICE") or ROOT))
    ap.add_argument("--delete-archive", action="store_true", help="Delete the source .tgz after extraction")
    ap.add_argument("--selftest", action="store_true", help="Run offline unit tests for sparse/LP/DTB parsers")
    ap.add_argument("--mpss", action="store_true", help="Also stage MPSS and its DTB in the firmware cache")
    ap.add_argument("--mpss-dir", type=Path, help="Only prepare MPSS from an extracted stock image/ directory")
    ap.add_argument("--video-only", action="store_true", help="Extract only Iris33 vpu33_4v.mbn from super.img")
    args = ap.parse_args()
    if args.mpss_dir:
        print(json.dumps(prepare_mpss(args.mpss_dir, args.device / ".cache/firmware/modem"), indent=2))
        return 0
    if args.mpss and args.video_only:
        ap.error("--mpss requires the modem image")

    if args.selftest:
        return run_selftest()

    device = args.device.resolve()
    board = tomllib.load((device / "board.toml").open("rb"))
    image = board["firmware"]["image"]
    fw_root = device / ".cache/firmware/houji"
    record_path = fw_root / "porting-inputs.json"
    out_dtb = device / board.get("bootimg", {}).get("dtb", "build/houji/houji.dtb")

    if args.video_only:
        vid_file = device / ".cache/firmware/video/vpu33_4v.mbn"
        if vid_file.is_file() and vid_file.stat().st_size >= 65536 and vid_file.read_bytes()[:4] == b"\x7fELF":
            print(f"[OK] Xiaomi 14 video firmware already extracted ({vid_file.stat().st_size} B); skipping")
            return 0

    if record_path.is_file():
        rec = json.loads(record_path.read_text(encoding="utf-8"))
        if (
            rec.get("archive_md5") == image["md5"].lower()
            and rec.get("archive_bytes") == int(image["bytes"])
            and (fw_root / "porting-inputs/uefi.img").is_file()
            and out_dtb.is_file()
            and all((device / ".cache/firmware/gpu" / f).is_file() for f in EXPECTED_GPU_SHA256)
            and all((device / ".cache/firmware/wifi" / f).is_file() for f in EXPECTED_WIFI_SHA256)
            and all((device / ".cache/firmware/bluetooth" / f).is_file() for f in EXPECTED_BT_SHA256)
        ):
            print("[OK] All Xiaomi 14 firmware inputs already extracted; skipping")
            return 0

    states = list(fw_root.glob("*.tgz.ranges.json"))
    if len(states) != 1:
        raise SystemExit(f"Expected one verified download manifest in {fw_root}; run download-houji-firmware.py first")
    dl = json.loads(states[0].read_text(encoding="utf-8"))
    if not dl.get("verified") or dl.get("md5") != image["md5"].lower():
        raise SystemExit("Download manifest is not verified against board.toml [firmware.image]")

    archive = fw_root / dl["url"].rsplit("/", 1)[1]
    if not archive.is_file() or archive.stat().st_size != int(image["bytes"]):
        raise SystemExit(f"Missing or truncated archive: {archive}")

    porting_dir = fw_root / "porting-inputs"
    porting_dir.mkdir(parents=True, exist_ok=True)
    started = time.monotonic()
    last = started
    kept: dict[str, Path] = {}
    selected_meta: list[dict] = []

    with tempfile.TemporaryDirectory(dir=fw_root) as scratch_str:
        scratch = Path(scratch_str)
        print(f"[INFO] Streaming {archive.name}...", flush=True)
        with gzip.open(archive, "rb") as inflated:
            with tarfile.open(fileobj=inflated, mode="r|", bufsize=4 * 1024 * 1024) as stream:
                for member in stream:
                    if not member.isfile():
                        continue
                    base = Path(member.name).name
                    low = base.lower()
                    if args.mpss and low in ("modemfirmware.img", "modemfirmware.bin", "mdm.img", "mdm.bin"):
                        low = "modemfirmware.img"
                    elif (low != "super.img") if args.video_only else (not WANTED_TAR_RE.fullmatch(low)):
                        if time.monotonic() - last >= 15:
                            print(f"  scanning {base} ({member.size / 1024**2:.0f} MiB, skipped)", flush=True)
                            last = time.monotonic()
                        continue
                    dst = (porting_dir / "uefi.img") if low.startswith("uefi.") else (scratch / low)
                    if low in ("vendor_boot.img", "dtbo.img"):
                        dst = porting_dir / low
                    h = hashlib.sha256()
                    length = 0
                    part = dst.with_suffix(dst.suffix + ".part")
                    with stream.extractfile(member) as src_fp, part.open("wb") as out_fp:
                        while blk := src_fp.read(4 * 1024 * 1024):
                            out_fp.write(blk)
                            h.update(blk)
                            length += len(blk)
                    if length != member.size:
                        raise SystemExit(f"Truncated tar member {member.name}")
                    part.replace(dst)
                    key = "uefi" if low.startswith("uefi.") else ("modem" if low in ("modem.img", "non-hlos.bin") else ("bluetooth" if low in ("bluetooth.img", "bluetooth.bin") else low))
                    kept[key] = dst
                    selected_meta.append({"file": base, "tar_path": member.name, "bytes": length, "sha256": h.hexdigest()})
                    print(f"  extracted {base} ({length / 1024**2:.1f} MiB)", flush=True)
            # Drain gzip trailer to verify full-archive CRC
            while inflated.read(4 * 1024 * 1024):
                pass

        if args.video_only:
            if "super.img" not in kept:
                raise SystemExit(f"Required stock image 'super.img' not found in {archive.name}")
            video_meta = extract_video_from_super(kept["super.img"], device / ".cache/firmware/video")
            kept["super.img"].unlink(missing_ok=True)
            if args.delete_archive:
                archive.unlink(missing_ok=True)
            print(f"[OK] Video-only extraction complete in {round(time.monotonic() - started, 2)}s", flush=True)
            return 0

        for req_key in ("uefi", "vendor_boot.img", "dtbo.img", "modem", "super.img"):
            if req_key not in kept:
                raise SystemExit(f"Required stock image {req_key!r} not found in {archive.name}")

        dtb_meta = build_houji_dtb(kept["vendor_boot.img"], kept["dtbo.img"], out_dtb)
        wifi_meta = extract_wifi_from_modem(kept["modem"], device / ".cache/firmware/wifi")
        bt_meta = []
        if "bluetooth" in kept:
            bt_meta = extract_bluetooth_from_img(kept["bluetooth"], device / ".cache/firmware/bluetooth")
            kept["bluetooth"].unlink(missing_ok=True)
        if args.mpss:
            if "modemfirmware.img" not in kept:
                raise SystemExit("Missing MPSS image. Use --mpss-dir with the extracted modemfirmware_a image/ directory.")
            mpss_meta = extract_mpss(kept["modemfirmware.img"], device / ".cache/firmware/modem")
        kept["modem"].unlink(missing_ok=True)
        gpu_meta = extract_gpu_from_super(kept["super.img"], device / ".cache/firmware/gpu")
        video_meta = extract_video_from_super(kept["super.img"], device / ".cache/firmware/video")
        kept["super.img"].unlink(missing_ok=True)

    manifest = {
        "source_url": dl["url"],
        "archive_bytes": dl["bytes"],
        "archive_md5": dl["md5"],
        "archive_sha256": dl.get("sha256", ""),
        "gzip_integrity_verified": True,
        "selected": selected_meta,
        "dtb": dtb_meta,
        "gpu": gpu_meta,
        "video": video_meta,
        "wifi": wifi_meta,
        **({"bluetooth": bt_meta} if bt_meta else {}),
        **({"mpss": mpss_meta} if args.mpss else {}),
        "seconds": round(time.monotonic() - started, 2),
        "archive_deleted": False,
    }
    if args.delete_archive:
        archive.unlink(missing_ok=True)
        manifest["archive_deleted"] = True
    record_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[OK] Extraction complete in {manifest['seconds']}s (archive_deleted={manifest['archive_deleted']})", flush=True)
    return 0


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "test.sparse"
        blk = 4096
        # Build synthetic 3-block sparse image: RAW(blk0='A'*4096), FILL(blk1=0x11223344), DONT_CARE(blk2)
        fhdr = struct.pack("<IHHHHIIII", SPARSE_MAGIC, 1, 0, 28, 12, blk, 3, 3, 0)
        c1 = struct.pack("<HHII", CHUNK_RAW, 0, 1, 12 + blk) + b"A" * blk
        c2 = struct.pack("<HHII", CHUNK_FILL, 0, 1, 12 + 4) + struct.pack("<I", 0x11223344)
        c3 = struct.pack("<HHII", CHUNK_DONT_CARE, 0, 1, 12)
        p.write_bytes(fhdr + c1 + c2 + c3)
        with SparseImage(p) as simg:
            assert simg.is_sparse and simg.total_bytes == 3 * blk
            assert simg.read_at(0, 16) == b"A" * 16
            assert simg.read_at(blk + 2, 8) == b"\x22\x11\x44\x33\x22\x11\x44\x33"
            assert simg.read_at(2 * blk, 16) == b"\x00" * 16
            assert simg.read_at(blk - 4, 8) == b"AAAA\x44\x33\x22\x11"
        # Build synthetic LP metadata inside a raw super.img
        sp = Path(td) / "super.raw"
        buf = bytearray(64 * 1024)
        # Geometry at 4096
        struct.pack_into("<II", buf, 4096, LP_GEOM_MAGIC, 52)
        struct.pack_into("<III", buf, 4096 + 40, 65536, 2, 4096)
        # Partition table entry (52B) + Extent entry (24B, target_type=0 LINEAR)
        ptab = b"vendor_a".ljust(36, b"\x00") + struct.pack("<IIII", 0, 0, 1, 0)
        etab = struct.pack("<QIQI", 4, 0, 64, 0)  # 4 sectors @ sector 64 (offset 32768, len 2048)
        tables = ptab + etab
        hdr_sz = 128
        struct.pack_into("<IHHI", buf, 12288, LP_META_MAGIC, 10, 0, hdr_sz)
        struct.pack_into("<I", buf, 12288 + 44, len(tables))
        struct.pack_into("<III", buf, 12288 + 80, 0, 1, 52)
        struct.pack_into("<III", buf, 12288 + 92, 52, 1, 24)
        buf[12288 + hdr_sz : 12288 + hdr_sz + len(tables)] = tables
        sp.write_bytes(buf)
        with SparseImage(sp) as simg:
            parts = parse_lp_partitions(simg)
            assert parts == {"vendor_a": [(32768, 2048)]}, f"unexpected parts: {parts}"
        # Build synthetic vendor_boot v4 image with 1 minimal FDT
        vb = Path(td) / "vendor_boot.img"
        vb_buf = bytearray(3 * 4096)
        vb_buf[:8] = b"VNDRBOOT"
        struct.pack_into("<II", vb_buf, 8, 4, 4096)
        struct.pack_into("<I", vb_buf, 24, 100)    # vendor_ramdisk_size
        struct.pack_into("<I", vb_buf, 2096, 2128) # header_size
        fake_fdt = struct.pack(">II", FDT_MAGIC, 64) + b"\x00" * 56
        struct.pack_into("<I", vb_buf, 2100, len(fake_fdt)) # dtb_size
        vb_buf[2 * 4096 : 2 * 4096 + len(fake_fdt)] = fake_fdt
        vb.write_bytes(vb_buf)
        dtbs = extract_vendor_boot_dtbs(vb)
        assert len(dtbs) == 1 and dtbs[0] == fake_fdt
    print("[OK] extract-houji-firmware.py selftest PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
