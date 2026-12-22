#!/usr/bin/env python3
"""Update an NGPUADD2 gpuaddon archive and external TrustCache bundle with a newly built
4 KiB-page arm64e NativeAdrenoMetal.bundle (NativeMetal V2) and optional air-cache.nmpack."""
import argparse
import re
import shutil
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path


def extract_cdhash(path: Path) -> str:
    res = subprocess.run(
        ["codesign", "--display", "--verbose=4", str(path)],
        capture_output=True, text=True, check=True,
    )
    m = re.search(r"^CDHash=([0-9a-f]{40})$", res.stderr, re.M)
    if not m or "Page size=4096" not in res.stderr:
        raise SystemExit(f"4K codesign verification failed for {path}:\n{res.stderr}")
    return m.group(1)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bundle", type=Path, required=True, help="Path to NativeAdrenoMetal.bundle")
    ap.add_argument("--seed-pack", type=Path, default=None, help="Optional air-cache.nmpack to embed")
    ap.add_argument("--base-addon", type=Path, required=True, help="Existing NGPUADD2 addon to update")
    ap.add_argument("--base-trustcache", type=Path, required=True, help="Existing TrustCache bundle to update")
    ap.add_argument("--out-addon", type=Path, required=True, help="Output NGPUADD2 addon path")
    ap.add_argument("--out-trustcache", type=Path, required=True, help="Output TrustCache bundle path")
    args = ap.parse_args()

    bundle_dir = args.bundle.resolve()
    if args.seed_pack:
        shutil.copy2(args.seed_pack.resolve(), bundle_dir / "air-cache.nmpack")

    subprocess.run([
        "/usr/bin/codesign", "--force", "--sign", "-", "--pagesize", "4096",
        "--identifier", "org.blu-sharky.NativeAdrenoMetal", str(bundle_dir),
    ], check=True)
    subprocess.run(["/usr/bin/codesign", "--verify", "--strict", str(bundle_dir)], check=True)
    new_hash = extract_cdhash(bundle_dir / "NativeAdrenoMetal")
    print(f"NativeAdrenoMetal 4K CDHash={new_hash}", flush=True)

    # Read existing NGPUADD2 entries, replacing NativeAdrenoMetal.bundle/*
    data = args.base_addon.read_bytes()
    magic, cnt, _res, _total = struct.unpack_from("<8sIIQ", data, 0)
    if magic != b"NGPUADD2":
        raise SystemExit(f"Unexpected addon magic: {magic!r}")
    off = 24
    kept_entries = []
    old_hashes = set()
    has_publish_marker = False
    for _ in range(cnt):
        nlen, mode, _ulen, clen = struct.unpack_from("<IIQQ", data, off)
        off += 24
        name = data[off:off + nlen].rstrip(b"\0").decode("utf-8")
        off += nlen + ((-nlen) % 8)
        raw = zlib.decompress(data[off:off + clen])
        off += clen + ((-clen) % 8)
        if name.startswith("addons/NativeAdrenoMetal.bundle/"):
            if name.endswith("NativeAdrenoMetal") or name.endswith(".dylib"):
                with tempfile.NamedTemporaryFile(suffix=".bin") as tf:
                    tf.write(raw)
                    tf.flush()
                    try:
                        old_hashes.add(extract_cdhash(Path(tf.name)))
                    except SystemExit:
                        pass
            continue
        if name == "addons/NativeAdrenoMetal.publish":
            has_publish_marker = True
        kept_entries.append((name, mode, raw))

    if not has_publish_marker:
        kept_entries.append(("addons/NativeAdrenoMetal.publish", 0o644, b"1\n"))

    for fp in sorted(bundle_dir.rglob("*")):
        if not fp.is_file():
            continue
        rel = fp.relative_to(bundle_dir).as_posix()
        mode = 0o755 if rel == "NativeAdrenoMetal" else 0o644
        kept_entries.append((f"addons/NativeAdrenoMetal.bundle/{rel}", mode, fp.read_bytes()))

    body = bytearray()
    for name, mode, raw in kept_entries:
        nb = name.encode("utf-8") + b"\0"
        packed = zlib.compress(raw, 6)
        body += struct.pack("<IIQQ", len(nb), mode, len(raw), len(packed))
        body += nb + bytes((-len(nb)) % 8)
        body += packed + bytes((-len(packed)) % 8)
    args.out_addon.write_bytes(b"NGPUADD2" + struct.pack("<IIQ", len(kept_entries), 0, 24 + len(body)) + body)
    print(f"Wrote {args.out_addon} ({len(kept_entries)} entries)", flush=True)

    # Update TrustCache bundle: replace old Metal bundle CDHash(es) with new_hash
    tc_in = args.base_trustcache.read_bytes()
    mod_cnt = struct.unpack_from("<I", tc_in, 0)[0]
    starts = list(struct.unpack_from(f"<{mod_cnt}I", tc_in, 4)) + [len(tc_in)]
    out_modules = []
    inserted = False
    for i in range(mod_cnt):
        blob = tc_in[starts[i]:starts[i + 1]]
        ver, uid, mcnt = struct.unpack_from("<I16sI", blob, 0)
        if ver not in (1, 2) or len(blob) != 24 + mcnt * 24:
            raise SystemExit(f"Invalid TrustCache module {i}")
        ents = []
        changed = False
        for j in range(mcnt):
            ent = blob[24 + j * 24:24 + (j + 1) * 24]
            hhex = ent[:20].hex()
            if hhex in old_hashes:
                changed = True
                if not inserted:
                    ents.append(bytes.fromhex(new_hash) + ent[20:])
                    inserted = True
                continue
            ents.append(ent)
        if changed:
            if not ents:
                continue
            ents.sort(key=lambda e: e[:20])
            blob = struct.pack("<I16sI", ver, uid, len(ents)) + b"".join(ents)
        out_modules.append(blob)
    if not inserted:
        raise SystemExit(f"Did not find prior NativeAdrenoMetal CDHash ({old_hashes}) in TrustCache bundle")

    cur = 4 + 4 * len(out_modules)
    new_starts = []
    for m in out_modules:
        new_starts.append(cur)
        cur += len(m)
    args.out_trustcache.write_bytes(
        struct.pack("<I", len(out_modules)) + struct.pack(f"<{len(out_modules)}I", *new_starts) + b"".join(out_modules)
    )
    print(f"Wrote {args.out_trustcache} ({len(out_modules)} modules)", flush=True)


if __name__ == "__main__":
    main()
