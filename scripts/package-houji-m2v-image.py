#!/usr/bin/env python3
"""Post-CI verification and Android boot image packaging pipeline for UniXNU-houji.

Combines locally supplied / CI-built artifacts into a pure-RAM `fastboot boot` image:
  1. Verifies required Houji kernel markers and symbols in `kernel.macho`.
  2. Applies the 2-site APFS prelink compatibility patch.
  3. Confirms native Adreno740 ownedCoherent + ASID-wide TLBI support.
  4. Applies symbolic 8-core ARM64 SMP secondary reset bypass stubs.
  5. Applies the 2-instruction symbolic native edge-latch touch hook.
  6. Embeds the locally built WCN7850 `houji-wcn7850.gwfw` firmware pack (`__WIFI_FW`).
  7. Validates `NGPUADD2` (`addons-m2v/` isolation + optional unsealed `cryptex-app.apfs`),
     merges CDHashes + official AppOS TrustCache into `kernel.macho.trustcache`,
     rewrites `unixnu.toml` enforcing `< 1024 B` boot-args, solves GF(2) FAT volume
     serial CRC32, and runs `verify-boot-image.py` host gate.

Requires: capstone, pyfatfs.
All external binary inputs (base UEFI boot image, ADT, WCN7850 firmware pack,
kernel.macho, gpuaddon) are supplied by the user outside Git per UniXNU policy.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import uuid
import zlib
from pathlib import Path

from capstone import CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN, Cs
from pyfatfs.PyFatFS import PyFatFS

SCRIPTS_DIR = Path(__file__).resolve().parent
KERNEL_PATH = "/EFI/UniXNU/Payloads/kernel.macho"
ADT_PATH = "/EFI/UniXNU/Payloads/kernel.macho.adt"
TRUST_PATH = "/EFI/UniXNU/Payloads/kernel.macho.trustcache"
ADDON_PATH = "/EFI/UniXNU/Payloads/kernel.macho.gpuaddon"
CONFIG_PATH = "/EFI/UniXNU/unixnu.toml"

APFS_PATCHES = (
    (bytes.fromhex("e88f40b9a801f837"), bytes.fromhex("08008052a801f837"), "apfs-fsidx"),
    (bytes.fromhex("e0031baa24d5fe97e00d0034"), bytes.fromhex("e0031baa24d5fe976f000014"), "apfs-eligibility"),
)
EDGE_HOOK_VA = 0xFFFFFFF0047479E4
EDGE_RESUME_TARGET_VA = 0xFFFFFFF0047479E8
EXPECTED_HOOK_WORD = 0xF94002A8  # ldr x8, [x21]
EXPECTED_NOP_WORD = 0xD503201F   # nop

REQUIRED_STRINGS = [
    b"HoujiWiFi",
    b"HOUJI WIFI: PCIe/MHI/QMI/WMI ready;",
    b"IONetworkStack",
    b"IONetworkInterface",
    b"HOUJI-PMICBTN: ready, kPower=1 kVolumeUp=2 kVolumeDown=4",
    b"HOUJI-RTC: apid=%u rtc=%u unix=%llu",
    b"HOUJI-PANEL: backboardd requested on=%u",
    b"HOUJI-BL: applied DCS=51 level=%u result=%d",
    b"HOUJI-NATIVE-EDGE: id=%u x=%u y=%u add-mask=0x800",
    b"HOUJI-KB400: patched UIKitCore 0x1897514b0",
    b"HOUJI-DB: p0=%x p1=%x m=%x",
    b"HOUJI-120HZ: TimingElements+IOMFBDisplayRefresh=120Hz",
    b"HOUJI-COH: io=1 owned=1 walk=1 (WB+ISH + ASID-unmap)",
    b"HOUJI-CPUF: d=%u old=%u new=%u idx=%u",
    b"HOUJI-UUID: published IOPlatformUUID",
    b"HOUJI-GPU-ADDON: files=%u written=%d same=%d failed=%d err=%d",
    b"NativeRamBlock: GpuAddon ready phys=0x%llx",
    b"gpu-status-page",
]

REQUIRED_SYMBOLS = [
    "_LowResetVectorBase",
    "_ExceptionVectorsBase",
    "_houji_native_edge_hook",
    "_houji_native_edge_resume",
    "_houji_pmic_buttons_start",
    "_houji_panel_power_start",
    "_houji_panel_observe",
    "_houji_panel_frame_presented",
    "_houji_panel_try_set_properties",
    "_houji_phasegov_tick",
    "_native_adreno_present_capture_fence",
    "_native_adreno_present_begin_frame",
    "_native_ram_block_gpu_addon",
]


def file_digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(8 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_macho(data: bytes):
    ncmds = struct.unpack_from("<I", data, 16)[0]
    off = 32
    segments = []
    symbols = {}
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from("<II", data, off)
        if cmd == 0x19:
            name = data[off + 8:off + 24].split(b"\0", 1)[0].decode("ascii", "replace")
            va, vmsz, foff, fsz = struct.unpack_from("<QQQQ", data, off + 24)
            segments.append((name, va, vmsz, foff, fsz))
        elif cmd == 0x02:
            symoff, nsyms, stroff, _ = struct.unpack_from("<IIII", data, off + 8)
            for i in range(nsyms):
                n_strx, _, _, _, n_value = struct.unpack_from("<IBBHQ", data, symoff + i * 16)
                if n_value:
                    end = data.find(b"\0", stroff + n_strx)
                    sym = data[stroff + n_strx:end].decode("ascii", "replace")
                    symbols.setdefault(sym, n_value)
        off += sz
    return segments, symbols


def va_to_foff(segments, va: int) -> int:
    matches = [
        foff + (va - s_va)
        for _, s_va, vmsz, foff, fsz in segments
        if s_va <= va < s_va + vmsz and (va - s_va) < fsz
    ]
    if len(matches) != 1:
        raise RuntimeError(f"VA {va:#x} resolved to {len(matches)} segments")
    return matches[0]


def foff_to_va(segments, foff_target: int) -> int:
    matches = [
        s_va + (foff_target - foff)
        for _, s_va, _, foff, fsz in segments
        if foff <= foff_target < foff + fsz
    ]
    if len(matches) != 1:
        raise RuntimeError(f"file offset {foff_target:#x} resolved to {len(matches)} segments")
    return matches[0]


def encode_b(pc: int, target: int) -> int:
    delta = target - pc
    if delta % 4 != 0 or not -(1 << 27) <= delta < (1 << 27):
        raise RuntimeError(f"ARM64 branch out of range: {pc:#x} -> {target:#x}")
    return 0x14000000 | ((delta // 4) & 0x03FFFFFF)


def encode_adrp(pc: int, target: int, rd: int = 0) -> int:
    page_delta = (target >> 12) - (pc >> 12)
    if not -(1 << 20) <= page_delta < (1 << 20):
        raise RuntimeError(f"ARM64 ADRP out of range: {pc:#x} -> {target:#x}")
    imm21 = page_delta & 0x1FFFFF
    immlo = imm21 & 0x3
    immhi = (imm21 >> 2) & 0x7FFFF
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1F)


def encode_cbz64(pc: int, target: int, rt: int) -> int:
    delta = target - pc
    if delta % 4 != 0 or not -(1 << 20) <= delta < (1 << 20):
        raise RuntimeError(f"ARM64 CBZ out of range: {pc:#x} -> {target:#x}")
    imm19 = (delta // 4) & 0x7FFFF
    return 0xB4000000 | (imm19 << 5) | (rt & 0x1F)


def verify_raw_kernel(kernel_path: Path) -> None:
    data = kernel_path.read_bytes()
    print(f"[1/7] Inspecting {kernel_path} ({len(data)} bytes)")
    if data.count(b"GiuliaWiFi") != 0:
        raise RuntimeError("Unexpected GiuliaWiFi string in kernel")
    for marker in REQUIRED_STRINGS:
        cnt = data.count(marker)
        if cnt < 1:
            raise RuntimeError(f"Missing required string: {marker!r}")
        print(f"  [OK] string {marker.decode('ascii', 'replace')[:65]} (count={cnt})")
    if data.count(b"shared_region: -> get(") != 0:
        raise RuntimeError("SHARED_REGION_TRACE is not silenced")
    _, symbols = parse_macho(data)
    for sym in REQUIRED_SYMBOLS:
        if sym not in symbols:
            raise RuntimeError(f"Missing required symbol: {sym}")
        print(f"  [OK] symbol {sym} @ {symbols[sym]:#x}")


def apply_apfs_patches(src: Path, dst: Path) -> None:
    print(f"[2/7] Applying 2-site APFS patch -> {dst.name}")
    buf = bytearray(src.read_bytes())
    for old, new, name in APFS_PATCHES:
        if buf.count(old) != 1 or buf.count(new) != 0:
            raise RuntimeError(f"APFS patch {name}: old={buf.count(old)} new={buf.count(new)}")
        idx = buf.index(old)
        buf[idx:idx + len(old)] = new
        print(f"  [OK] {name} @ foff={idx:#x}")
    dst.write_bytes(buf)


def apply_smp_reset_bypass(src: Path, dst: Path) -> None:
    print(f"[4/7] Applying symbolic 8-core SMP reset bypass -> {dst.name}")
    buf = bytearray(src.read_bytes())
    segments, symbols = parse_macho(bytes(buf))
    lrv = symbols["_LowResetVectorBase"]
    evb = symbols["_ExceptionVectorsBase"]
    stub1_va = lrv + 0x150
    stub2_va = lrv + 0x80

    pat_site2 = struct.pack("<IIII", 0xF28B27A0, 0xD5181000, 0xD5033FDF, 0xF2E00001)
    hits = []
    pos = 0
    while True:
        pos = buf.find(pat_site2, pos)
        if pos < 0:
            break
        if pos >= 0x24 and struct.unpack_from("<I", buf, pos - 0x24)[0] == 0xD5182020:
            hits.append(pos)
        pos += 4
    if len(hits) != 1:
        raise RuntimeError(f"Expected 1 common_start SMP site, found {len(hits)}")

    site2_foff = hits[0]
    site1_foff = site2_foff - 0x24
    site1_va = foff_to_va(segments, site1_foff)
    site2_va = foff_to_va(segments, site2_foff)

    md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)

    # Pure-Python ARM64 encoding for the 14 fixed SMP reset bypass instructions
    # (avoids native keystone-engine build issues on macOS/Python 3.15), verified
    # instruction-by-instruction below via Capstone disassembly.
    stub1 = struct.pack(
        "<6I",
        0xD5182020,                                  # msr ttbr1_el1, x0
        encode_adrp(stub1_va + 4, evb, rd=0),        # adrp x0, evb
        0x8B160000,                                  # add x0, x0, x22
        0xCB170000,                                  # sub x0, x0, x23
        0xD518C000,                                  # msr vbar_el1, x0
        encode_b(stub1_va + 20, site1_va + 0x18),    # b site1_va + 0x18
    )
    stub2 = struct.pack(
        "<8I",
        encode_cbz64(stub2_va + 0, stub2_va + 0x18, rt=21),  # cbz x21, stub2_va + 0x18
        0xF28B27A0,                                          # movk x0, #0x593d
        0xD5181000,                                          # msr sctlr_el1, x0
        0xD5033FDF,                                          # isb
        0xF2E00001,                                          # movk x1, #0, lsl #48
        encode_b(stub2_va + 20, site2_va + 0x10),            # b site2_va + 0x10
        0xF28B27A0,                                          # movk x0, #0x593d
        encode_b(stub2_va + 28, site2_va + 0x4),             # b site2_va + 0x4
    )

    s1_insns = list(md.disasm(stub1, stub1_va))
    s2_insns = list(md.disasm(stub2, stub2_va))
    assert [i.mnemonic for i in s1_insns] == ["msr", "adrp", "add", "sub", "msr", "b"], [
        (i.mnemonic, i.op_str) for i in s1_insns
    ]
    assert [i.mnemonic for i in s2_insns] == ["cbz", "movk", "msr", "isb", "movk", "b", "movk", "b"], [
        (i.mnemonic, i.op_str) for i in s2_insns
    ]
    assert int(s1_insns[1].op_str.split(",")[-1].strip().lstrip("#"), 16) == (evb & ~0xFFF)
    assert int(s1_insns[5].op_str.lstrip("#"), 16) == site1_va + 0x18
    assert int(s2_insns[0].op_str.split(",")[-1].strip().lstrip("#"), 16) == stub2_va + 0x18
    assert int(s2_insns[5].op_str.lstrip("#"), 16) == site2_va + 0x10
    assert int(s2_insns[7].op_str.lstrip("#"), 16) == site2_va + 0x4
    for va, raw, label in ((stub1_va, stub1, "SMP stub1"), (stub2_va, stub2, "SMP stub2")):
        fo = va_to_foff(segments, va)
        expected_nops = struct.pack("<I", EXPECTED_NOP_WORD) * (len(raw) // 4)
        if bytes(buf[fo:fo + len(raw)]) != expected_nops:
            raise RuntimeError(f"{label} cave @ {va:#x} is not NOP-filled")
        buf[fo:fo + len(raw)] = raw

    struct.pack_into("<I", buf, site1_foff, encode_b(site1_va, stub1_va))
    struct.pack_into("<I", buf, site2_foff, encode_b(site2_va, stub2_va))

    i1 = list(md.disasm(bytes(buf[site1_foff:site1_foff + 4]), site1_va))[0]
    i2 = list(md.disasm(bytes(buf[site2_foff:site2_foff + 4]), site2_va))[0]
    assert i1.mnemonic == "b" and int(i1.op_str.lstrip("#"), 16) == stub1_va
    assert i2.mnemonic == "b" and int(i2.op_str.lstrip("#"), 16) == stub2_va
    print(f"  [OK] Capstone verified SMP stubs @ {stub1_va:#x}, {stub2_va:#x}")
    dst.write_bytes(buf)


def apply_edge_latch_hook(src: Path, dst: Path) -> None:
    print(f"[5/7] Applying 2-instruction symbolic edge-latch hook -> {dst.name}")
    buf = bytearray(src.read_bytes())
    segments, symbols = parse_macho(bytes(buf))
    hook_target = symbols["_houji_native_edge_hook"]
    resume_va = symbols["_houji_native_edge_resume"]

    hook_foff = va_to_foff(segments, EDGE_HOOK_VA)
    resume_foff = va_to_foff(segments, resume_va)
    if struct.unpack_from("<I", buf, hook_foff)[0] != EXPECTED_HOOK_WORD:
        raise RuntimeError(f"Unexpected word at {EDGE_HOOK_VA:#x}")
    if struct.unpack_from("<I", buf, resume_foff)[0] != EXPECTED_NOP_WORD:
        raise RuntimeError(f"Unexpected word at _houji_native_edge_resume {resume_va:#x}")

    struct.pack_into("<I", buf, hook_foff, encode_b(EDGE_HOOK_VA, hook_target))
    struct.pack_into("<I", buf, resume_foff, encode_b(resume_va, EDGE_RESUME_TARGET_VA))

    md = Cs(CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN)
    ins1 = list(md.disasm(bytes(buf[hook_foff:hook_foff + 4]), EDGE_HOOK_VA))
    ins2 = list(md.disasm(bytes(buf[resume_foff:resume_foff + 4]), resume_va))
    assert len(ins1) == 1 and ins1[0].mnemonic == "b" and int(ins1[0].op_str.lstrip("#"), 16) == hook_target
    assert len(ins2) == 1 and ins2[0].mnemonic == "b" and int(ins2[0].op_str.lstrip("#"), 16) == EDGE_RESUME_TARGET_VA
    print(f"  [OK] Capstone verified Edge-Latch hook @ {EDGE_HOOK_VA:#x} -> {hook_target:#x}")
    dst.write_bytes(buf)


def validate_ngpuadd2(addon: bytes) -> list[tuple[str, int, int]]:
    if len(addon) < 24 or addon[:8] != b"NGPUADD2":
        raise ValueError("Invalid NGPUADD2 magic/size")
    count, _, total = struct.unpack_from("<IIQ", addon, 8)
    if total != len(addon) or not (1 <= count <= 256):
        raise ValueError(f"Invalid NGPUADD2 header: count={count} total={total} actual={len(addon)}")
    at = 24
    seen = []
    for i in range(count):
        if len(addon) - at < 24:
            raise ValueError(f"Truncated NGPUADD2 entry {i}")
        nb, mode, sz, pk = struct.unpack_from("<IIQQ", addon, at)
        at += 24
        nb_pad = (nb + 7) & ~7
        pk_pad = (pk + 7) & ~7
        raw_name = addon[at:at + nb]
        if len(raw_name) != nb or raw_name[-1] != 0:
            raise ValueError(f"Bad entry name terminator at {i}")
        name = raw_name[:-1].decode("ascii")
        if not name.startswith("addons-m2v/") or ".." in name or "//" in name or name.endswith("/"):
            raise ValueError(f"NGPUADD2 entry violates addons-m2v/ isolation: {name!r}")
        if mode & ~0o777:
            raise ValueError(f"Invalid mode {oct(mode)} for {name}")
        at += nb_pad
        raw = zlib.decompress(addon[at:at + pk])
        if len(raw) != sz:
            raise ValueError(f"Decompressed size mismatch for {name}: {len(raw)} != {sz}")
        if name == "addons-m2v/cryptex-app.apfs":
            if sz < 4096 or sz > (32 << 20) or (sz % 4096) != 0 or raw[32:36] != b"NXSB":
                raise ValueError(f"Invalid cryptex-app.apfs container ({sz} B)")
            apsb_cnt = 0
            for off in range(0, sz, 4096):
                if raw[off + 32:off + 36] == b"APSB":
                    _, _, _, incompat = struct.unpack_from("<IQQQ", raw, off + 36)
                    if incompat & 0x20:
                        raise ValueError(f"cryptex-app.apfs APSB @ {off:#x} is sealed")
                    apsb_cnt += 1
            if apsb_cnt < 1:
                raise ValueError("cryptex-app.apfs contains no APSB superblock")
        at += pk_pad
        seen.append((name, sz, pk))
    if at != len(addon):
        raise ValueError(f"Trailing bytes in NGPUADD2: {at} != {len(addon)}")
    names = {n for n, _, _ in seen}
    for req in (
        "addons-m2v/NativeAdrenoMetal.bundle/NativeAdrenoMetal",
        "addons-m2v/NativeAdrenoMetal.bundle/Info.plist",
        "addons-m2v/NativeAdrenoMetal.bundle/libvulkan_freedreno.dylib",
        "addons-m2v/NativeAdrenoMetal.publish",
    ):
        if req not in names:
            raise ValueError(f"Missing required NGPUADD2 entry: {req}")
    return seen


def append_trustcache_module(trust_in: bytes, hex_cdhashes: list[str], extra_raw_modules: list[bytes] | None = None) -> bytes:
    n = struct.unpack_from("<I", trust_in, 0)[0]
    starts = list(struct.unpack_from(f"<{n}I", trust_in, 4)) + [len(trust_in)]
    modules = [trust_in[starts[i]:starts[i + 1]] for i in range(n)]
    existing_uuids = {m[4:20] for m in modules if len(m) >= 24}
    hashes = sorted({bytes.fromhex(h) for h in hex_cdhashes})
    for h in hashes:
        if len(h) != 20:
            raise ValueError(f"Invalid CDHash length: {h.hex()}")
    ident = uuid.uuid5(uuid.NAMESPACE_URL, "org.unixnu.houji.m2v:" + "".join(h.hex() for h in hashes)).bytes
    new_mod = struct.pack("<I16sI", 2, ident, len(hashes)) + b"".join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules.append(new_mod)
    existing_uuids.add(ident)
    for raw_mod in (extra_raw_modules or []):
        ver, mod_uuid, cnt = struct.unpack_from("<I16sI", raw_mod, 0)
        if ver != 2 or cnt < 1 or len(raw_mod) != 24 + 24 * cnt:
            raise ValueError(f"Invalid extra trustcache v2 module: ver={ver} cnt={cnt} len={len(raw_mod)}")
        if mod_uuid not in existing_uuids:
            modules.append(raw_mod)
            existing_uuids.add(mod_uuid)
    cursor = 4 + 4 * len(modules)
    offsets = []
    for m in modules:
        offsets.append(cursor)
        cursor += len(m)
    return struct.pack("<I", len(modules)) + struct.pack(f"<{len(modules)}I", *offsets) + b"".join(modules)


def rewrite_unixnu_toml(
    config_bytes: bytes,
    tag: str,
    keep_alive: bool,
    gpu_prime: int,
    extra_args: list[str] | None = None,
    autoreboot: int | None = None,
) -> tuple[bytes, str]:
    text = config_bytes.decode("utf-8")
    m = re.search(r'(?m)^args = "([^"]+)"$', text)
    if not m:
        raise ValueError("Could not find args line in unixnu.toml")
    tokens = m.group(1).split()
    drop_exact = {"diag=1", "pandora_gpu_metal=1", "pandora_tu_debug=nocb", "tum=g"}
    out_tokens = []
    saw_round = False
    saw_ext = False
    override_keys = {tok.split("=", 1)[0] for tok in (extra_args or []) if "=" in tok}
    for tok in tokens:
        if tok in drop_exact:
            continue
        if "=" in tok and tok.split("=", 1)[0] in override_keys:
            continue
        if tok.startswith("houji-round="):
            out_tokens.append(f"houji-round={tag}")
            saw_round = True
        elif tok.startswith("houji-extensions-bind="):
            out_tokens.append("houji-extensions-bind=2")
            saw_ext = True
        elif keep_alive and tok.startswith("houji-autoreboot="):
            out_tokens.append("houji-autoreboot=0")
        elif autoreboot is not None and tok.startswith("houji-autoreboot="):
            out_tokens.append(f"houji-autoreboot={autoreboot}")
        elif keep_alive and tok.startswith("houji-hardreboot="):
            continue
        elif tok.startswith("gpu-prime="):
            continue
        else:
            out_tokens.append(tok)
    if not saw_round or not saw_ext:
        raise ValueError(f"Base unixnu.toml missing expected tokens (round={saw_round}, ext={saw_ext})")
    out_tokens.append(f"gpu-prime={gpu_prime}")
    out_tokens.extend(extra_args or [])
    new_args = " ".join(out_tokens)
    if len(new_args.encode("ascii")) >= 1024:
        raise ValueError(f"boot-args too long ({len(new_args)} B >= 1024 B hard limit)")
    revised = text[:m.start(1)] + new_args + text[m.end(1):]
    return revised.encode("utf-8"), new_args


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--kernel-run-dir", type=Path, required=True, help="Directory containing kernel.macho")
    ap.add_argument("--userland-dir", type=Path, required=True, help="Directory containing houji-m2v2303.gpuaddon & cdhashes.json")
    ap.add_argument("--base-image", type=Path, required=True, help="Base UEFI/DarwinBoot Android boot image (user-built)")
    ap.add_argument("--adt", type=Path, required=True, help="Generated Houji Apple Device Tree (.adt)")
    ap.add_argument("--fw-pack", type=Path, required=True, help="Locally built WCN7850 firmware pack (houji-wcn7850.gwfw)")
    ap.add_argument("--payload-crc", default="0525501f", help="Expected UEFI HoujiInitrdDxe FAT payload CRC32 hex")
    ap.add_argument("--config-template", type=Path, default=None, help="Optional configs/unixnu.toml.template to render instead of rewriting existing unixnu.toml")
    ap.add_argument("--output-image", type=Path, required=True, help="Destination boot image path")
    ap.add_argument("--tag", required=True, help="houji-round=<tag> run identifier")
    ap.add_argument("--keep-alive", action="store_true", help="Set houji-autoreboot=0 for interactive sessions")
    ap.add_argument("--autoreboot", type=int, default=None, help="Override houji-autoreboot=<seconds>")
    ap.add_argument("--gpu-prime", type=int, default=0, choices=(0, 1))
    ap.add_argument("--extra-boot-arg", action="append", default=[], help="Append/override boot-arg token (repeatable)")
    ap.add_argument("--force", action="store_true", help="Overwrite output image if it already exists")
    args = ap.parse_args()

    if not args.force and (args.output_image.exists() or args.output_image.with_suffix(".verify.json").exists()):
        raise FileExistsError(args.output_image)
    args.output_image.parent.mkdir(parents=True, exist_ok=True)

    raw_kernel = args.kernel_run_dir / "kernel" / "kernel.macho"
    if not raw_kernel.is_file():
        raw_kernel = args.kernel_run_dir / "kernel.macho"
    addon_path = args.userland_dir / "houji-m2v2303.gpuaddon"
    cdhashes_path = args.userland_dir / "cdhashes.json"
    for req in (raw_kernel, addon_path, cdhashes_path, args.base_image, args.adt, args.fw_pack):
        if not req.is_file():
            raise FileNotFoundError(req)

    with tempfile.TemporaryDirectory(prefix="houji-stage-") as stage_tmp:
        work_dir = Path(stage_tmp)
        apfs_kernel = work_dir / "kernel-apfs.macho"
        smp_kernel = work_dir / "kernel-apfs-smp.macho"
        edge_kernel = work_dir / "kernel-apfs-smp-edge.macho"
        fw_kernel = work_dir / "kernel-with-fw.macho"

        verify_raw_kernel(raw_kernel)
        apply_apfs_patches(raw_kernel, apfs_kernel)
        print("[3/7] Adreno740 uses native ownedCoherent + ASID-wide TLBI")
        apply_smp_reset_bypass(apfs_kernel, smp_kernel)
        apply_edge_latch_hook(smp_kernel, edge_kernel)

        print(f"[6/7] Embedding WCN7850 firmware pack -> {fw_kernel.name}")
        subprocess.run([
            sys.executable, str(SCRIPTS_DIR / "embed-wifi-firmware-ci.py"),
            "--kernel", str(edge_kernel),
            "--pack", str(args.fw_pack),
            "--out", str(fw_kernel),
            "--embedder", str(SCRIPTS_DIR / "embed-wifi-firmware.py"),
        ], check=True)

        print(f"[7/7] Packing FAT payload -> {args.output_image.name}")
        kernel_bytes = fw_kernel.read_bytes()
        adt_bytes = args.adt.read_bytes()
        addon_bytes = addon_path.read_bytes()
        entries = validate_ngpuadd2(addon_bytes)
        print(f"  [OK] NGPUADD2 validated: {len(entries)} entries, {len(addon_bytes)} B")

        has_cryptex_app = any(name == "addons-m2v/cryptex-app.apfs" for name, _, _ in entries)
        cryptex_tc_path = args.userland_dir / "cryptex-app.trustcache"
        extra_tc_modules: list[bytes] = []
        cryptex_tc_entries = 0
        if has_cryptex_app and not cryptex_tc_path.is_file():
            raise FileNotFoundError(f"NGPUADD2 contains cryptex-app.apfs but missing {cryptex_tc_path}")
        if cryptex_tc_path.is_file():
            cryptex_tc_bytes = cryptex_tc_path.read_bytes()
            tc_ver, _, tc_cnt = struct.unpack_from("<I16sI", cryptex_tc_bytes, 0)
            if tc_ver != 2 or len(cryptex_tc_bytes) != 24 + 24 * tc_cnt:
                raise ValueError(f"Invalid {cryptex_tc_path}")
            extra_tc_modules.append(cryptex_tc_bytes)
            cryptex_tc_entries = tc_cnt

        cd_meta = json.loads(cdhashes_path.read_text(encoding="utf-8"))
        hex_hashes = [e["cdhash"] for e in cd_meta["executables"]]

        with args.base_image.open("rb") as f:
            hdr = f.read(48)
        if hdr[:8] != b"ANDROID!":
            raise ValueError("Invalid Android boot header")
        k_sz, _, p_sz, _, _, _, _, pg_sz = struct.unpack_from("<8I", hdr, 8)
        fat_offset = ((k_sz + pg_sz - 1) // pg_sz + 1) * pg_sz
        if fat_offset + p_sz != args.base_image.stat().st_size:
            raise ValueError("Unexpected base image layout")

        with tempfile.TemporaryDirectory(dir=args.output_image.parent) as staging:
            image = Path(staging) / args.output_image.name
            sidecar = image.with_suffix(".verify.json")
            shutil.copyfile(args.base_image, image)

            with PyFatFS(str(image), offset=fat_offset, read_only=False, preserve_case=True) as fat:
                old_trust = fat.readbytes(TRUST_PATH)
                new_trust = append_trustcache_module(old_trust, hex_hashes, extra_raw_modules=extra_tc_modules)
                if args.config_template:
                    ar = "0" if args.keep_alive else str(args.autoreboot if args.autoreboot is not None else 360)
                    tpl = (
                        args.config_template.read_text(encoding="utf-8")
                        .replace("__HOUJI_ROUND__", args.tag)
                        .replace("__HOUJI_AUTOREBOOT__", ar)
                        .replace("__GPU_PRIME__", str(args.gpu_prime))
                    )
                    old_cfg = tpl.encode("utf-8")
                else:
                    old_cfg = fat.readbytes(CONFIG_PATH)
                new_cfg, new_args = rewrite_unixnu_toml(
                    old_cfg, args.tag, args.keep_alive, args.gpu_prime, args.extra_boot_arg, args.autoreboot
                )
                for path in (KERNEL_PATH, ADT_PATH, TRUST_PATH, ADDON_PATH, CONFIG_PATH):
                    if fat.exists(path):
                        fat.remove(path)
                for path, payload in (
                    (KERNEL_PATH, kernel_bytes),
                    (ADT_PATH, adt_bytes),
                    (TRUST_PATH, new_trust),
                    (ADDON_PATH, addon_bytes),
                    (CONFIG_PATH, new_cfg),
                ):
                    fat.writebytes(path, payload)
                    if fat.readbytes(path) != payload:
                        raise ValueError(f"FAT readback mismatch for {path}")

            report = {
                "tag": args.tag,
                "base_image_sha256": file_digest(args.base_image),
                "kernel_size": len(kernel_bytes),
                "kernel_sha256": hashlib.sha256(kernel_bytes).hexdigest(),
                "adt_size": len(adt_bytes),
                "adt_sha256": hashlib.sha256(adt_bytes).hexdigest(),
                "trustcache_size": len(new_trust),
                "trustcache_sha256": hashlib.sha256(new_trust).hexdigest(),
                "gpuaddon_size": len(addon_bytes),
                "gpuaddon_sha256": hashlib.sha256(addon_bytes).hexdigest(),
                "gpu_cdhashes": hex_hashes,
                "cryptex_app_bundled": has_cryptex_app,
                "cryptex_app_trustcache_entries": cryptex_tc_entries,
                "boot_args_length": len(new_args),
                "image_bytes": image.stat().st_size,
                "image_sha256": file_digest(image),
            }
            sidecar.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")

            subprocess.run([
                sys.executable, str(SCRIPTS_DIR / "fix-payload-crc.py"),
                "--image", str(image), "--sidecar", str(sidecar), "--target", args.payload_crc,
            ], check=True)

            verify_cmd = [
                sys.executable, str(SCRIPTS_DIR / "verify-boot-image.py"),
                "--image", str(image), "--tag", args.tag, "--sidecar", str(sidecar),
            ]
            if args.keep_alive:
                verify_cmd.append("--allow-no-autoreboot")
            subprocess.run(verify_cmd, check=True)

            if args.force:
                args.output_image.unlink(missing_ok=True)
                args.output_image.with_suffix(".verify.json").unlink(missing_ok=True)
            image.replace(args.output_image)
            sidecar.replace(args.output_image.with_suffix(".verify.json"))

    print(f"[DONE] Boot image ready: {args.output_image} ({args.output_image.stat().st_size} B)")
    print(f"       SHA256 = {file_digest(args.output_image)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
