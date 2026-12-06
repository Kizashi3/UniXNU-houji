#!/usr/bin/env python3
"""Extract Xiaomi 14 (houji) Qualcomm DXE binaries and RawFiles from stock uefi.img,
generate EDK II INF wrappers under `<uefi>/Binaries/houji/`, and generate `GpuZapAssets.h`
from `.cache/firmware/gpu/gen70900_zap.mbn`.

Vendor firmware bytes stay strictly outside Git (generated locally or in CI preflight).
"""
from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
import platform
import shutil
import struct
import subprocess
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

UEFIEXTRACT_PINS = {
    "Darwin": (
        "https://github.com/LongSoft/UEFITool/releases/download/A76/UEFIExtract_NE_A76_universal_mac.zip",
        "f3c5ca9402df3c14b28242dcd04b527791a12c1c0bf3c1cbbb3d1a0445168ec5",
        "UEFIExtract",
    ),
    "Linux": (
        "https://github.com/LongSoft/UEFITool/releases/download/A76/UEFIExtract_NE_A76_linux_x86_64.zip",
        "0d1b9d86c2f5b4a7b5a1e6911e61f61f0d87a1cbdb6f508090425f1f659337ea",
        "uefiextract",
    ),
}

# Exact 29 Qualcomm DXE modules referenced by Platforms/Xiaomi/houjiPkg/Include/DXE.inc
REQUIRED_DXE: list[tuple[str, str, bool]] = [
    ("EnvDxeEnhanced", "90A49AFD-422F-08AE-9611-E788D3804845", True),
    ("SmemDxe", "F541D663-4A48-40AA-AABF-FF158CCAE34C", True),
    ("DALSys", "8E9BD160-B184-11DF-94E2-0800200C9A66", True),
    ("HWIODxeDriver", "AF9763A2-033B-4109-8E17-56A98D380C92", True),
    ("ChipInfo", "10E193DF-9966-44E7-B17C-59DD831E20FC", True),
    ("PlatformInfoDxeDriver", "B105211B-BBBD-4ADD-A3B0-D1CF4A52154C", True),
    ("ProjectInfoDxe", "0A8D6360-7EF3-11EA-B20F-B3A524584400", True),
    ("HALIOMMU", "9A00771F-36D4-4DD5-8916-C48ED9B16B86", True),
    ("ULogDxe", "E43128A8-8692-42B6-8AFA-676158578D18", True),
    ("IPCCDxe", "42031F68-1F0B-429B-93F1-0EB0CF89DDBF", True),
    ("Smp2pDxe", "23F4E10E-3050-4073-B94C-B80D7EBC959E", True),
    ("SSRDxe", "6B593A13-4E39-4CF5-B4E2-50B9540A324A", True),
    ("CmdDbDxe", "ABA01FF8-2CCB-4E12-8B2E-CD3F4A742993", True),
    ("PwrUtilsDxe", "0401B830-BFF9-44A2-A5F6-95734A33C017", True),
    ("RpmhDxe", "CB29F4D1-7F37-4692-A416-93E82E219766", True),
    ("NpaDxe", "CB29F4D1-7F37-4692-A416-93E82E219711", True),
    ("VcsDxe", "8BD3B475-401A-4B0B-9315-EDEE61A1EAE5", True),
    ("ClockDxe", "4DB5DEA6-5302-4D1A-8A82-677A683B0D29", True),
    ("ICBDxe", "5824F9DE-17D2-4B1F-A5FE-5EB77FA53093", True),
    ("ShmBridgeDxeLA", "41EBB6A6-2C19-4C02-841D-848CE004A282", False),
    ("ScmDxeCompat", "4B4973EE-401B-4F36-A6A9-533DFCCDFC33", False),
    ("DALTLMM", "8681CC5A-0DF6-441E-B4B8-E915C538F067", True),
    ("I2C", "04DE8591-D2B3-4077-BBBE-B12070094EB6", True),
    ("UFSDxe", "0D35CD8E-97EA-4F9A-96AF-0F0D89F76567", True),
    ("TzDxeLA", "CF6DFC66-14AB-4E13-84DB-9C02912D1404", False),
    ("DDRInfoDxe", "7DB0793A-4402-4BE1-906E-D0FABAD2707E", True),
    ("ConfigWordsDxe", "95FC4DC3-47D4-44D6-8D04-CA48CDF53312", True),
    ("PILProxyDxe", "8CF9C920-D5E6-4DAC-BEF9-6E6A4EEC7ADD", True),
    ("ButtonsDxe", "5BD181DB-0487-4F1A-AE73-820E165611B3", True),
]

# Exact 3 active Freeform RawFiles referenced by Platforms/Xiaomi/houjiPkg/Include/RAW.inc
REQUIRED_RAW: list[tuple[str, str]] = [
    ("SecParti.cfg", "A1E235DE-E825-4591-9623-C43175811826"),
    ("uefipil.cfg", "21E9BDD9-6C3F-4F10-84A5-BBEC322741F1"),
    ("QcomChargerCfg.cfg", "45FE4B7C-150C-45DA-A021-4BEB2048EC6F"),
]


def ensure_uefiextract(device_dir: Path) -> Path:
    for cand in ("UEFIExtract", "uefiextract"):
        p = shutil.which(cand)
        if p:
            return Path(p)
    tool = device_dir / "build/tools/uefiextract/uefiextract"
    if tool.is_file():
        return tool
    sys_name = platform.system()
    if sys_name not in UEFIEXTRACT_PINS:
        raise SystemExit(f"Unsupported host OS for UEFIExtract auto-download: {sys_name}")
    url, pinned_sha, member = UEFIEXTRACT_PINS[sys_name]
    print(f"[INFO] Downloading UEFIExtract A76 for {sys_name}...", flush=True)
    req = urllib.request.Request(url, headers={"User-Agent": "UniXNU-houji-packager/1.0"})
    blob = urllib.request.urlopen(req, timeout=60).read()
    got = hashlib.sha256(blob).hexdigest()
    if sys_name == "Darwin" and got != pinned_sha:
        raise SystemExit(f"UEFIExtract A76 macOS SHA-256 mismatch: {got} != {pinned_sha}")
    tool.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(io.BytesIO(blob)) as zf:
        found = next((n for n in zf.namelist() if Path(n).name.lower() == member.lower()), None)
        if not found:
            raise SystemExit(f"Binary {member} not found in UEFIExtract archive")
        with zf.open(found) as src, tool.open("wb") as dst:
            shutil.copyfileobj(src, dst)
    tool.chmod(0o755)
    return tool


def parse_info(path: Path) -> dict[str, str]:
    res: dict[str, str] = {}
    for line in path.read_text(errors="replace").splitlines():
        if ": " in line:
            k, v = line.split(": ", 1)
            res.setdefault(k.strip(), v.strip())
    return res


def unpack_uefi_fv(uefi_img: Path, tool: Path) -> Path:
    dump = uefi_img.with_name(uefi_img.name + ".dump")
    if dump.is_dir() and any(dump.rglob("info.txt")):
        return dump
    shutil.rmtree(dump, ignore_errors=True)
    r = subprocess.run([str(tool), str(uefi_img), "all"], capture_output=True, text=True)
    if dump.is_dir() and any(dump.rglob("info.txt")):
        return dump
    # Fallback: slice from _FVH signature if ELF wrapper wasn't traversed automatically
    raw = uefi_img.read_bytes()
    fvh = raw.find(b"_FVH")
    if fvh >= 40:
        fv_slice = uefi_img.with_name("uefi-fv.bin")
        fv_slice.write_bytes(raw[fvh - 40 :])
        dump2 = fv_slice.with_name(fv_slice.name + ".dump")
        shutil.rmtree(dump2, ignore_errors=True)
        subprocess.run([str(tool), str(fv_slice), "all"], check=True)
        if dump2.is_dir() and any(dump2.rglob("info.txt")):
            return dump2
    raise SystemExit(f"UEFIExtract failed on {uefi_img}: {r.stdout}\n{r.stderr}")


def index_ffs_by_guid(dump_dir: Path) -> dict[str, dict[str, bytes]]:
    index: dict[str, dict[str, bytes]] = {}
    for info_path in dump_dir.rglob("info.txt"):
        entry = parse_info(info_path)
        if entry.get("Type") != "File":
            continue
        guid = entry.get("File GUID", "").upper()
        if not guid:
            continue
        sections: dict[str, bytes] = {}
        for child in info_path.parent.rglob("info.txt"):
            sec = parse_info(child)
            if sec.get("Type") != "Section":
                continue
            kind = sec.get("Subtype", "")
            body = child.with_name("body.bin")
            if body.is_file() and kind in ("PE32 image", "TE image", "DXE dependency", "Raw", "User interface"):
                sections.setdefault(kind, body.read_bytes())
        if sections:
            index.setdefault(guid, sections)
    return index


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--device", type=Path, default=Path(os.environ.get("UNIXNU_DEVICE") or ROOT))
    ap.add_argument("--uefi", type=Path, default=Path(os.environ.get("UNIXNU_UEFI") or ROOT.parent / "uefi-houji"))
    ap.add_argument("--uefi-img", type=Path, default=None, help="Path to stock uefi.img / uefi.elf")
    ap.add_argument("--zap-mbn", type=Path, default=None, help="Path to stock gen70900_zap.mbn")
    args = ap.parse_args()

    device = args.device.resolve()
    uefi = args.uefi.resolve()
    if not (uefi / "Platforms/Xiaomi/houjiPkg/houji.dsc").is_file():
        raise SystemExit(f"Not a uefi-houji checkout: {uefi}")

    uefi_img = args.uefi_img or (device / ".cache/firmware/houji/porting-inputs/uefi.img")
    if not uefi_img.is_file():
        raise SystemExit(f"Missing stock uefi.img: {uefi_img} (run extract-houji-firmware.py first)")

    tool = ensure_uefiextract(device)
    dump = unpack_uefi_fv(uefi_img, tool)
    by_guid = index_ffs_by_guid(dump)

    bin_root = uefi / "Binaries/houji"
    drivers_root = bin_root / "QcomPkg/Drivers"
    raw_root = bin_root / "RawFiles"
    drivers_root.mkdir(parents=True, exist_ok=True)
    raw_root.mkdir(parents=True, exist_ok=True)

    missing: list[str] = []
    for name, guid, expect_depex in REQUIRED_DXE:
        secs = by_guid.get(guid.upper())
        if not secs:
            missing.append(f"DXE {name} ({guid})")
            continue
        code_kind = "PE32 image" if "PE32 image" in secs else ("TE image" if "TE image" in secs else "")
        if not code_kind:
            missing.append(f"DXE {name} ({guid}): missing PE32/TE section")
            continue
        code = secs[code_kind]
        if code_kind == "PE32 image":
            pe_off = struct.unpack_from("<I", code, 0x3C)[0]
            if code[pe_off : pe_off + 4] != b"PE\0\0" or struct.unpack_from("<H", code, pe_off + 4)[0] != 0xAA64:
                raise SystemExit(f"{name} ({guid}) is not a valid AArch64 PE32 image")
        out_dir = drivers_root / name
        out_dir.mkdir(parents=True, exist_ok=True)
        (out_dir / f"{name}.efi").write_bytes(code)
        bin_type = "PE32" if code_kind == "PE32 image" else "TE"
        depex = secs.get("DXE dependency")
        bin_lines = []
        if depex and expect_depex:
            (out_dir / f"{name}.depex").write_bytes(depex)
            bin_lines.append(f"  DXE_DEPEX|{name}.depex|*")
        bin_lines.append(f"  {bin_type}|{name}.efi|*")
        inf_text = (
            "# Generated from verified stock Xiaomi 14 uefi.img; vendor bytes stay outside Git.\n"
            "[Defines]\n"
            "  INF_VERSION                    = 0x0001001B\n"
            f"  BASE_NAME                      = {name}\n"
            f"  FILE_GUID                      = {guid}\n"
            "  MODULE_TYPE                    = DXE_DRIVER\n"
            "  VERSION_STRING                 = 1.0\n"
            "  ENTRY_POINT                    = EfiEntry\n\n"
            "[Binaries.AARCH64]\n"
            + "\n".join(bin_lines)
            + "\n\n[Depex]\n  TRUE\n"
        )
        (out_dir / f"{name}.inf").write_text(inf_text, encoding="utf-8")

    for fname, guid in REQUIRED_RAW:
        secs = by_guid.get(guid.upper())
        if not secs or "Raw" not in secs:
            missing.append(f"RawFile {fname} ({guid})")
            continue
        (raw_root / fname).write_bytes(secs["Raw"])

    if missing:
        raise SystemExit("Stock uefi.img missing required Xiaomi 14 modules:\n  - " + "\n  - ".join(missing))

    print(f"[OK] Imported {len(REQUIRED_DXE)} Qualcomm DXE drivers and {len(REQUIRED_RAW)} RawFiles into {bin_root}")

    # Generate GpuZapAssets.h from extracted gen70900_zap.mbn
    zap_mbn = args.zap_mbn or (device / ".cache/firmware/gpu/gen70900_zap.mbn")
    if not zap_mbn.is_file():
        raise SystemExit(f"Missing gen70900_zap.mbn: {zap_mbn}")
    zap_hdr = uefi / "Platforms/Xiaomi/houjiPkg/Drivers/HoujiGpuPowerDxe/GpuZapAssets.h"
    zap_manifest = device / ".cache/firmware/houji/zap-assets-manifest.json"
    subprocess.run(
        [
            "python3",
            str(device / "scripts/make-gpu-zap-assets.py"),
            "--source",
            str(zap_mbn),
            "--output-header",
            str(zap_hdr),
            "--output-manifest",
            str(zap_manifest),
        ],
        check=True,
    )
    print(f"[OK] Generated {zap_hdr}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
