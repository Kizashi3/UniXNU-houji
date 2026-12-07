#!/usr/bin/env python3
"""Generate an Apple Device Tree (ADT) for Xiaomi 14 (houji / SM8650).

Supports two modes:
  - `full` (iOS 16.7.16 p3w-4 production topology):
      Builds the complete D22AP + qcom,pineapple ADT including:
      * 8-core SM8650 Kryo CPUs (MPIDR Aff1 0x000..0x700) + PSCI SMC
      * /chosen (8 GiB dram-size/darwinboot-memory-size, 8 KiB nvram-proxy-data,
        display-scale=3, chip-id=0x8015, UniXNU.Houji.DevelopmentBootContext.v1,
        168-byte HWF1 houji-wifi-pcie handoff slot, mac-address-wifi0,
        embedded-panic-log-size=0x400000, optional unique-chip-id)
      * /chosen/memory-map (RAMDisk, TrustCache, GpuAddon placeholders)
      * /chosen/manifest-properties (BNCH)
      * /product (68 D22AP properties imported from user's Apple 20H392
        DeviceTree.d22ap.im4p — zero Apple data is committed to Git)
      * /arm-io (GICv3 intc, ARMv8 timer, and /arm-io/wlan qcom,wcn7850)
      * /pram (0xA7000000 / 0x400000 stock ramoops panic log window)
  - `first-entry` (default when --apple-devicetree is omitted, backward-compatible
      with scripts/prepare-houji-xnu.sh and scripts/verify-houji-port.py).
"""
from __future__ import annotations

import argparse
import hashlib
import os
import secrets
import shutil
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path


def align4(n: int) -> int:
    return (n + 3) & ~3


def u32(v: int) -> bytes:
    return struct.pack("<I", v)


def u64(v: int) -> bytes:
    return struct.pack("<Q", v)


def cstr(s: str) -> bytes:
    return s.encode("ascii") + b"\0"


def encode_prop(name: str, value: bytes) -> bytes:
    raw_name = name.encode("ascii")
    if len(raw_name) >= 32:
        raise ValueError(f"ADT property name exceeds 31 bytes: {name}")
    return struct.pack("<32sI", raw_name, len(value)) + value + bytes(-len(value) % 4)


def encode_node(props: list[tuple[str, bytes]], children: list[bytes] | None = None) -> bytes:
    kids = children or []
    out = bytearray(struct.pack("<II", len(props), len(kids)))
    for k, v in props:
        out.extend(encode_prop(k, v))
    for child in kids:
        out.extend(child)
    return bytes(out)


def parse_adt_tree(buf: bytes) -> dict[str, list[tuple[str, bytes]]]:
    nodes: dict[str, list[tuple[str, bytes]]] = {}

    def visit(off: int, parent: str) -> int:
        nprops, nchildren = struct.unpack_from("<II", buf, off)
        off += 8
        props: list[tuple[str, bytes]] = []
        node_name = None
        for _ in range(nprops):
            key = buf[off:off + 32].split(b"\0", 1)[0].decode("ascii")
            sz = struct.unpack_from("<I", buf, off + 32)[0] & 0x00FFFFFF
            val = buf[off + 36:off + 36 + sz]
            off += 36 + align4(sz)
            props.append((key, val))
            if key == "name":
                node_name = val.split(b"\0", 1)[0].decode("ascii")
        if node_name is None:
            raise ValueError("ADT node missing name property")
        path = f"{parent}/{node_name}"
        nodes[path] = props
        for _ in range(nchildren):
            off = visit(off, path)
        return off

    end = visit(0, "")
    if end != len(buf):
        raise ValueError(f"ADT trailing bytes: parsed {end} != {len(buf)}")
    return nodes


def _read_der_len(buf: bytes, off: int) -> tuple[int, int]:
    first = buf[off]
    off += 1
    if first < 0x80:
        return first, off
    n = first & 0x7F
    length = int.from_bytes(buf[off:off + n], "big")
    return length, off + n


def unwrap_im4p_payload(data: bytes) -> bytes:
    """Unwrap an Apple IM4P ASN.1 container if present; otherwise return raw bytes."""
    if not data or data[0] != 0x30:
        return data
    seq_len, off = _read_der_len(data, 1)
    end = off + seq_len
    if end > len(data):
        return data
    # Expect IA5String "IM4P", IA5String type, IA5String desc, OCTET STRING payload
    tags = []
    while off < end:
        tag = data[off]
        ln, val_off = _read_der_len(data, off + 1)
        val = data[val_off:val_off + ln]
        tags.append((tag, val))
        off = val_off + ln
    if len(tags) >= 4 and tags[0][1] == b"IM4P" and tags[3][0] == 0x04:
        return tags[3][1]
    return data


def decompress_lzfse_if_needed(data: bytes) -> bytes:
    """Decompress Apple LZFSE (bvx2/bvx1/bvx-/bvxn) IM4P payloads when present."""
    if len(data) < 4 or data[:4] not in (b"bvx2", b"bvx1", b"bvx-", b"bvxn"):
        return data

    # 1. macOS built-in /usr/bin/compression_tool (always available on macOS / CI runners)
    comp_tool = shutil.which("compression_tool") or (
        "/usr/bin/compression_tool" if Path("/usr/bin/compression_tool").is_file() else None
    )
    if comp_tool:
        with tempfile.TemporaryDirectory(prefix="houji-lzfse-") as td:
            src = Path(td) / "in.lzfse"
            dst = Path(td) / "out.bin"
            src.write_bytes(data)
            subprocess.run([comp_tool, "-decode", "-a", "lzfse", "-i", str(src), "-o", str(dst)], check=True)
            return dst.read_bytes()

    # 2. Standalone lzfse CLI (Linux/Homebrew lzfse package)
    lzfse_bin = shutil.which("lzfse")
    if lzfse_bin:
        with tempfile.TemporaryDirectory(prefix="houji-lzfse-") as td:
            src = Path(td) / "in.lzfse"
            dst = Path(td) / "out.bin"
            src.write_bytes(data)
            subprocess.run([lzfse_bin, "-decode", "-i", str(src), "-o", str(dst)], check=True)
            return dst.read_bytes()

    # 3. Python pylzfse / lzfse module
    try:
        import lzfse as _lzfse  # type: ignore
        return bytes(_lzfse.decompress(data))
    except ImportError:
        pass

    raise RuntimeError(
        "Apple DeviceTree IM4P payload is LZFSE-compressed (bvx2), but neither "
        "`compression_tool` (macOS), `lzfse` CLI, nor Python `pylzfse` is available."
    )


def load_apple_product_props(path: Path) -> list[tuple[str, bytes]]:
    raw = decompress_lzfse_if_needed(unwrap_im4p_payload(path.read_bytes()))
    nodes = parse_adt_tree(raw)
    for cand in ("/device-tree/product", "/product"):
        if cand in nodes:
            return nodes[cand]
    raise ValueError(f"Could not find /device-tree/product in {path}")


def parse_mac(mac_str: str | None) -> bytes:
    if not mac_str:
        # Locally administered unicast MAC (bit 1 set, bit 0 clear)
        b = bytearray(secrets.token_bytes(6))
        b[0] = (b[0] | 0x02) & 0xFE
        return bytes(b)
    parts = mac_str.split(":")
    if len(parts) != 6:
        raise ValueError(f"Invalid MAC address: {mac_str}")
    return bytes(int(p, 16) for p in parts)


def build_cpus(cpu_count: int) -> bytes:
    cpus = []
    for i in range(cpu_count):
        cpus.append(encode_node([
            ("name", cstr(f"cpu{i}")),
            ("state", cstr("running" if i == 0 else "halted")),
            ("reg", u32(i << 8)),
            ("device_type", cstr("cpu")),
            ("compatible", cstr("qcom,kryo")),
            ("timebase-frequency", u32(19_200_000)),
        ]))
    return encode_node([("name", cstr("cpus"))], cpus)


def build_full_adt(args: argparse.Namespace) -> bytes:
    product_props = load_apple_product_props(args.apple_devicetree)
    unique_id = args.unique_chip_id or os.environ.get("UNIXNU_UNIQUE_CHIP_ID")
    if unique_id:
        ecid = int(unique_id, 16)
    else:
        ecid = None

    mac_bytes = parse_mac(args.mac_address)
    seed64 = secrets.token_bytes(64)
    nonce32 = secrets.token_bytes(32)
    manifest_hash = hashlib.sha384(b"UniXNU.Houji.DevelopmentBootContext.v1" + nonce32).digest()

    chosen_props: list[tuple[str, bytes]] = [
        ("name", cstr("chosen")),
        ("random-seed", seed64),
        ("osenvironment", cstr("main")),
        ("ephemeral-storage", u32(1)),
        ("dram-base", u64(0x80000000)),
        ("dram-size", u64(args.dram_size)),
        ("darwinboot-memory-size", u64(args.dram_size)),
        ("crypto-hash-method", cstr("sha2-384")),
        ("mix-n-match-prevention-status", u32(1)),
        ("amfi-only-platform-code", u32(1)),
        ("nvram-bank-size", u32(0x2000)),
        ("nvram-bank-count", u32(1)),
        ("nvram-current-bank", u32(0)),
        ("nvram-proxy-data", bytes(8192)),
        ("display-scale", u32(3)),
        ("certificate-production-status", u32(0)),
        ("effective-production-status-ap", u32(0)),
        ("certificate-security-mode", u32(1)),
        ("effective-security-mode-sep", u32(1)),
        ("chip-id", u32(0x8015)),
        ("owner-boot-context-version", u32(1)),
        ("owner-boot-manifest-domain", cstr("UniXNU.Houji.DevelopmentBootContext.v1")),
        ("owner-boot-nonce", nonce32),
        ("boot-manifest-hash", manifest_hash),
        ("houji-wifi-pcie", b"HWF1" + bytes(164)),
        ("mac-address-wifi0", mac_bytes),
        ("embedded-panic-log-size", u32(args.panic_size)),
    ]
    if ecid is not None:
        chosen_props.append(("unique-chip-id", u64(ecid)))
    if args.root_match_volume_uuid:
        chosen_props.append(("root-matching", cstr(f"<dict><key>UUID</key><string>{str(args.root_match_volume_uuid).upper()}</string></dict>")))

    mem_map = encode_node([
        ("name", cstr("memory-map")),
        ("RAMDisk", bytes(16)),
        ("TrustCache", bytes(16)),
        ("GpuAddon", bytes(16)),
    ])
    manifest_props = encode_node([
        ("name", cstr("manifest-properties")),
        ("BNCH", manifest_hash),
    ])
    chosen = encode_node(chosen_props, [mem_map, manifest_props])

    intc = encode_node([
        ("name", cstr("intc")),
        ("compatible", cstr("arm,gic-v3")),
        ("reg", struct.pack("<QQQQ", 0x100000, 0x10000, 0x180000, 0x200000)),
        ("redistributor-stride", u64(0x40000)),
        ("interrupt-controller", cstr("master")),
        ("device_type", cstr("interrupt-controller")),
        ("#interrupt-cells", u32(3)),
        ("#redistributor-regions", u32(1)),
    ])
    timer = encode_node([
        ("name", cstr("timer")),
        ("device_type", cstr("timer")),
        ("compatible", cstr("arm,armv8-timer")),
        ("reg", struct.pack("<QQ", 0x420000, 0x1000)),
    ])
    wlan = encode_node([
        ("name", cstr("wlan")),
        ("device_type", cstr("wlan")),
        ("compatible", b"qcom,wcn7850\0qcom,cnss-kiwi\0"),
        ("status", cstr("okay")),
        ("qcom,pci-vendor-id", u32(0x17CB)),
        ("qcom,pci-device-id", u32(0x1107)),
        ("qcom,pcie-root-complex", u32(0)),
    ])
    arm_io = encode_node([
        ("name", cstr("arm-io")),
        ("device_type", cstr("arm-io")),
        ("#address-cells", u32(2)),
        ("#size-cells", u32(2)),
        ("ranges", struct.pack("<QQQ", 0, 0x17000000, 0x8000000)),
    ], [intc, timer, wlan])

    pram = encode_node([
        ("name", cstr("pram")),
        ("reg", struct.pack("<QQ", args.panic_base, args.panic_size)),
    ])

    root_compat = b"D22AP" + bytes(15) + b"qcom,pineapple\0"
    return encode_node([
        ("name", cstr("device-tree")),
        ("model", b"iPhone10,3" + bytes(6)),
        ("compatible", root_compat),
        ("#address-cells", u32(2)),
        ("#size-cells", u32(2)),
    ], [
        chosen,
        build_cpus(args.cpu_count),
        encode_node([
            ("name", cstr("psci")),
            ("compatible", b"arm,psci-1.0\0arm,psci-0.2\0"),
            ("method", cstr(args.psci_method)),
        ]),
        encode_node([("name", cstr("defaults")), ("sleep-disabled", u32(1))]),
        encode_node([("name", cstr("options"))]),
        encode_node(product_props),
        arm_io,
        pram,
    ])


def build_first_entry_adt(args: argparse.Namespace) -> bytes:
    """Minimal static bring-up ADT (compatible with scripts/verify-houji-port.py)."""
    chosen_props = [
        ("name", cstr("chosen")),
        ("random-seed", secrets.token_bytes(64)),
        ("osenvironment", cstr("main")),
        ("dram-base", u64(0x80000000)),
        ("dram-size", u64(args.dram_size)),
        ("darwinboot-memory-size", u64(args.owned_memory_size or args.dram_size)),
        ("chip-id", u32(0x8015)),
        ("embedded-panic-log-size", u32(args.panic_size)),
    ]
    mem_map = encode_node([
        ("name", cstr("memory-map")),
        ("RAMDisk", bytes(16)),
        ("TrustCache", bytes(16)),
        ("GpuAddon", bytes(16)),
    ])
    return encode_node([
        ("name", cstr("device-tree")),
        ("model", cstr("Xiaomi-14-houji")),
        ("compatible", b"D22AP\0qcom,pineapple\0"),
        ("#address-cells", u32(2)),
        ("#size-cells", u32(2)),
    ], [
        encode_node(chosen_props, [mem_map]),
        build_cpus(args.cpu_count),
        encode_node([
            ("name", cstr("psci")),
            ("compatible", b"arm,psci-1.0\0arm,psci-0.2\0"),
            ("method", cstr(args.psci_method)),
        ]),
        encode_node([
            ("name", cstr("product")),
            ("product-name", cstr("Xiaomi 14")),
            ("product-description", cstr("houji")),
        ]),
        encode_node([
            ("name", cstr("pram")),
            ("reg", struct.pack("<QQ", args.panic_base, args.panic_size)),
        ]),
    ])


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--mode", choices=("auto", "full", "first-entry"), default="auto")
    p.add_argument("--apple-devicetree", type=Path, default=None,
                   help="Apple 20H392 DeviceTree.d22ap.im4p (or raw ADT) to import /product properties from")
    p.add_argument("--dram-size", type=lambda s: int(s, 0), default=0x200000000)
    p.add_argument("--owned-memory-size", type=lambda s: int(s, 0), default=None)
    p.add_argument("--cpu-count", type=int, choices=range(1, 9), default=8)
    p.add_argument("--cpu-regs", default=None, help="Accepted for board.toml compatibility")
    p.add_argument("--psci-method", choices=["smc"], default="smc")
    p.add_argument("--trust-cache", action="store_true")
    p.add_argument("--root-match-volume-uuid", type=uuid.UUID, default=None)
    p.add_argument("--data-ramdisk", action="store_true")
    p.add_argument("--unique-chip-id", default=None, help="Per-device hex ECID (or UNIXNU_UNIQUE_CHIP_ID env)")
    p.add_argument("--mac-address", default=None, help="Wi-Fi MAC XX:XX:XX:XX:XX:XX (default: random local MAC)")
    p.add_argument("--panic-base", type=lambda s: int(s, 0), default=0xA7000000)
    p.add_argument("--panic-size", type=lambda s: int(s, 0), default=0x400000)
    args = p.parse_args()

    mode = args.mode
    if mode == "auto":
        mode = "full" if args.apple_devicetree is not None else "first-entry"
    if mode == "full" and args.apple_devicetree is None:
        p.error("--mode full requires --apple-devicetree <DeviceTree.d22ap.im4p>")

    blob = build_full_adt(args) if mode == "full" else build_first_entry_adt(args)
    # Self-verify generated ADT round-trips cleanly
    parsed = parse_adt_tree(blob)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(blob)
    print(f"houji {mode} ADT: {len(blob)} bytes; {args.cpu_count} CPU(s); {len(parsed)} nodes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
