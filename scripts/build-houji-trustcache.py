#!/usr/bin/env python3
"""Build a UniXNU/DarwinBoot multi-module kernel.macho.trustcache from scratch.

Combines:
  - Official Apple 20H392 TrustCaches extracted locally from the Restore IPSW
    (StaticTrustCache, Cryptex1 SystemTrustCache, Cryptex1 AppTrustCache) —
    accepts either raw IM4P ASN.1 files or decoded v2 TrustCache blobs.
  - Userland GPU CDHashes from `cdhashes.json` (NativeAdrenoMetal + Turnip Darwin),
    encoded into a deterministic UUIDv5 v2 TrustCache module.

Output binary format (read by DarwinBoot / XNU TrustCache runtime):
  uint32_t module_count;
  uint32_t module_offsets[module_count];
  uint8_t  v2_modules[];   // each: <I version=2, 16s uuid, I count, count * (20s cdhash + 4B flags)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import struct
import uuid
from pathlib import Path


def _read_der_len(buf: bytes, off: int) -> tuple[int, int]:
    first = buf[off]
    off += 1
    if first < 0x80:
        return first, off
    n = first & 0x7F
    return int.from_bytes(buf[off:off + n], "big"), off + n


def unwrap_im4p(data: bytes) -> bytes:
    """Strip an Apple IM4P ASN.1 envelope if present; return raw TrustCache payload."""
    if not data or data[0] != 0x30:
        return data
    seq_len, off = _read_der_len(data, 1)
    end = off + seq_len
    if end > len(data):
        return data
    items = []
    while off < end:
        tag = data[off]
        ln, val_off = _read_der_len(data, off + 1)
        items.append((tag, data[val_off:val_off + ln]))
        off = val_off + ln
    if len(items) >= 4 and items[0][1] == b"IM4P" and items[3][0] == 0x04:
        return items[3][1]
    return data


def validate_v2_module(raw: bytes, label: str) -> bytes:
    if len(raw) < 24:
        raise ValueError(f"{label}: truncated TrustCache module ({len(raw)} B)")
    ver, mod_uuid, count = struct.unpack_from("<I16sI", raw, 0)
    expected_len = 24 + 24 * count
    if ver != 2 or count < 1 or len(raw) != expected_len:
        raise ValueError(
            f"{label}: invalid v2 TrustCache module (ver={ver}, count={count}, len={len(raw)}, expected={expected_len})"
        )
    # Verify CDHashes are sorted lexicographically as required by XNU binary search
    prev = b""
    for i in range(count):
        cdhash = raw[24 + 24 * i:24 + 24 * i + 20]
        if prev and cdhash < prev:
            raise ValueError(f"{label}: TrustCache entries not sorted at index {i}")
        prev = cdhash
    return raw


def build_cdhash_module(hex_cdhashes: list[str], namespace_prefix: str = "org.unixnu.houji.m2v:") -> bytes:
    hashes = sorted({bytes.fromhex(h.strip()) for h in hex_cdhashes if h.strip()})
    if not hashes:
        raise ValueError("No CDHashes provided")
    for h in hashes:
        if len(h) != 20:
            raise ValueError(f"Expected 20-byte CDHash, got {len(h)} bytes: {h.hex()}")
    ident = uuid.uuid5(uuid.NAMESPACE_URL, namespace_prefix + "".join(h.hex() for h in hashes)).bytes
    raw = struct.pack("<I16sI", 2, ident, len(hashes)) + b"".join(h + bytes([2, 0, 0, 0]) for h in hashes)
    return validate_v2_module(raw, "cdhashes")


def pack_bundle(modules: list[bytes]) -> bytes:
    deduped: list[bytes] = []
    seen_uuids: set[bytes] = set()
    for mod in modules:
        mod_uuid = mod[4:20]
        if mod_uuid not in seen_uuids:
            deduped.append(mod)
            seen_uuids.add(mod_uuid)
    cursor = 4 + 4 * len(deduped)
    offsets = []
    for mod in deduped:
        offsets.append(cursor)
        cursor += len(mod)
    return struct.pack("<I", len(deduped)) + struct.pack(f"<{len(deduped)}I", *offsets) + b"".join(deduped)


def selftest() -> int:
    # Synthesize fake IM4P-wrapped v2 module + cdhash module and verify bundle round-trip
    h1 = hashlib.sha256(b"entry-1").digest()[:20]
    h2 = hashlib.sha256(b"entry-2").digest()[:20]
    m_apple = build_cdhash_module([h1.hex()], "test:apple:")
    # Minimal DER SEQUENCE { IA5 "IM4P", IA5 "trst", IA5 "desc", OCTET STRING m_apple }
    def der_tlv(tag: int, body: bytes) -> bytes:
        ln = len(body)
        if ln < 0x80:
            lbytes = bytes([ln])
        else:
            eb = ln.to_bytes((ln.bit_length() + 7) // 8, "big")
            lbytes = bytes([0x80 | len(eb)]) + eb
        return bytes([tag]) + lbytes + body
    im4p = der_tlv(0x30, der_tlv(0x16, b"IM4P") + der_tlv(0x16, b"trst") + der_tlv(0x16, b"test") + der_tlv(0x04, m_apple))
    assert unwrap_im4p(im4p) == m_apple
    m_gpu = build_cdhash_module([h2.hex()])
    bundle = pack_bundle([m_apple, m_gpu])
    n = struct.unpack_from("<I", bundle, 0)[0]
    assert n == 2
    offs = struct.unpack_from("<2I", bundle, 4)
    assert bundle[offs[0]:offs[1]] == m_apple
    assert bundle[offs[1]:] == m_gpu
    print("[OK] build-houji-trustcache.py selftest PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--selftest", action="store_true", help="Run offline unit self-test and exit")
    ap.add_argument("--module", type=Path, action="append", default=[],
                    help="Apple IM4P or raw v2 TrustCache file (repeatable: Static, SystemOS, AppOS)")
    ap.add_argument("--cdhashes-json", type=Path, default=None,
                    help="Userland cdhashes.json containing executables[].cdhash")
    ap.add_argument("--extra-cdhash", action="append", default=[],
                    help="Additional 40-hex-char CDHash to trust (repeatable)")
    ap.add_argument("--out", type=Path, default=None, help="Output kernel.macho.trustcache path")
    args = ap.parse_args()

    if args.selftest:
        return selftest()
    if not args.out:
        ap.error("--out is required unless --selftest is specified")
    if not args.module and not args.cdhashes_json and not args.extra_cdhash:
        ap.error("Specify at least one --module or --cdhashes-json")

    modules: list[bytes] = []
    for path in args.module:
        raw = unwrap_im4p(path.read_bytes())
        mod = validate_v2_module(raw, str(path))
        _, mod_uuid, cnt = struct.unpack_from("<I16sI", mod, 0)
        print(f"  [OK] loaded {path.name}: v2 uuid={mod_uuid.hex()} entries={cnt} ({len(mod)} B)")
        modules.append(mod)

    cdhashes: list[str] = list(args.extra_cdhash)
    if args.cdhashes_json:
        meta = json.loads(args.cdhashes_json.read_text(encoding="utf-8"))
        cdhashes.extend(e["cdhash"] for e in meta.get("executables", []))
    if cdhashes:
        mod = build_cdhash_module(cdhashes)
        _, mod_uuid, cnt = struct.unpack_from("<I16sI", mod, 0)
        print(f"  [OK] built userland GPU module: v2 uuid={mod_uuid.hex()} entries={cnt} ({len(mod)} B)")
        modules.append(mod)

    bundle = pack_bundle(modules)
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(bundle)
    print(f"[OK] Wrote {args.out}: {len(bundle)} B, {len(modules)} modules, sha256={hashlib.sha256(bundle).hexdigest()}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
