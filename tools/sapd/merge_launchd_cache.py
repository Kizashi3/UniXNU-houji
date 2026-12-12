#!/usr/bin/env python3
"""Merge com.houji.sapd into a local 22G100 launchd.plist and emit a 4K-paged detached CodeDirectory signature."""
import argparse
import hashlib
import json
import platform
import plistlib
import re
import struct
import subprocess
import tempfile
from pathlib import Path

DEFAULT_IDENTIFIER = "com.houji.launchd-cache"
DEFAULT_JOB_KEY = "/System/Library/LaunchDaemons/com.houji.sapd.plist"

SAPD_JOB = {
    "Label": "com.houji.sapd",
    "ProgramArguments": ["/usr/libexec/sapd-ios"],
    "EnvironmentVariables": {
        "HOME": "/private/var/ngpu/sapd-home",
        "SAPD_HOME": "/private/var/ngpu/sapd-home",
    },
    "RunAtLoad": True,
    "KeepAlive": True,
    "ThrottleInterval": 5,
    "UserName": "root",
    "ProcessType": "Interactive",
    "StandardOutPath": "/dev/console",
    "StandardErrorPath": "/dev/console",
}


def build_detached_signature(data: bytes, identifier: str = DEFAULT_IDENTIFIER) -> tuple[bytes, str]:
    """Build a detached CSMAGIC_EMBEDDED_SIGNATURE with a 4K-page SHA-256 CodeDirectory."""
    page_size = 4096
    page_shift = 12
    hash_size = 32
    hash_type = 2  # CS_HASHTYPE_SHA256
    version = 0x20400
    flags = 0x2  # CS_ADHOC
    n_special = 2
    code_limit = len(data)
    n_code = (code_limit + page_size - 1) // page_size

    # Requirements slot (-2): minimal empty RequirementSet (CSMAGIC_REQUIREMENTS = 0xfade0c01)
    req_blob = struct.pack(">III", 0xFADE0C01, 12, 0)
    # CMS signature wrapper slot (0x10000): empty CSMAGIC_BLOBWRAPPER = 0xfade0b01
    cms_blob = struct.pack(">II", 0xFADE0B01, 8)

    ident_bytes = identifier.encode("utf-8") + b"\x00"
    cd_header_size = 88  # struct CS_CodeDirectory through execSegFlags (v0x20400)
    ident_offset = cd_header_size
    hash_offset = ident_offset + len(ident_bytes) + n_special * hash_size

    special_slots = (
        hashlib.sha256(req_blob).digest()  # slot -2: kSecCodeRequirementsSlot
        + b"\x00" * hash_size              # slot -1: kSecCodeInfoSlot (absent)
    )
    code_hashes = b"".join(
        hashlib.sha256(data[i * page_size : (i + 1) * page_size]).digest()
        for i in range(n_code)
    )

    cd_len = hash_offset + len(code_hashes)
    cd_hdr = struct.pack(
        ">IIIIIIIIIBBBBIIIIQQQQ",
        0xFADE0C02,    # magic = CSMAGIC_CODEDIRECTORY
        cd_len,        # length
        version,       # version = 0x20400
        flags,         # flags = CS_ADHOC
        hash_offset,   # hashOffset
        ident_offset,  # identOffset
        n_special,     # nSpecialSlots
        n_code,        # nCodeSlots
        code_limit if code_limit < 0x100000000 else 0,  # codeLimit
        hash_size,     # hashSize
        hash_type,     # hashType
        0,             # platform
        page_shift,    # pageSize log2
        0,             # spare2
        0,             # scatterOffset
        0,             # teamOffset
        0,             # spare3
        code_limit if code_limit >= 0x100000000 else 0,  # codeLimit64
        0,             # execSegBase
        0,             # execSegLimit
        0,             # execSegFlags
    )
    assert len(cd_hdr) == cd_header_size
    cd_blob = cd_hdr + ident_bytes + special_slots + code_hashes
    assert len(cd_blob) == cd_len

    # SuperBlob with 3 entries: slot 0 (CodeDirectory), slot 2 (Requirements), slot 0x10000 (CMS)
    count = 3
    index_size = 12 + count * 8
    off0 = index_size
    off1 = off0 + len(cd_blob)
    off2 = off1 + len(req_blob)
    total_len = off2 + len(cms_blob)

    super_hdr = struct.pack(
        ">IIIIIIIII",
        0xFADE0CC0, total_len, count,
        0, off0,
        2, off1,
        0x10000, off2,
    )
    sig = super_hdr + cd_blob + req_blob + cms_blob
    assert len(sig) == total_len
    cdhash = hashlib.sha256(cd_blob).digest()[:20].hex()
    return sig, cdhash


def merge_plist(src_plist: Path, out_plist: Path, out_sig: Path, out_meta: Path | None) -> dict:
    original = plistlib.loads(src_plist.read_bytes())
    merged = plistlib.loads(src_plist.read_bytes())
    jobs = merged.get("LaunchDaemons")
    if not isinstance(jobs, dict):
        raise SystemExit(f"{src_plist}: missing LaunchDaemons dictionary")
    if DEFAULT_JOB_KEY in jobs:
        raise SystemExit(f"{src_plist}: already contains {DEFAULT_JOB_KEY}")
    jobs[DEFAULT_JOB_KEY] = SAPD_JOB
    for k, v in original.items():
        if k != "LaunchDaemons" and merged.get(k) != v:
            raise SystemExit("unexpected mutation outside LaunchDaemons")

    out_plist.parent.mkdir(parents=True, exist_ok=True)
    out_sig.parent.mkdir(parents=True, exist_ok=True)
    raw = plistlib.dumps(merged, fmt=plistlib.FMT_BINARY, sort_keys=False)
    out_plist.write_bytes(raw)
    if plistlib.loads(out_plist.read_bytes()) != merged:
        raise SystemExit("binary plist round-trip mismatch")

    sig, cdhash = build_detached_signature(raw, DEFAULT_IDENTIFIER)
    out_sig.write_bytes(sig)

    meta = {
        "identifier": DEFAULT_IDENTIFIER,
        "plist_bytes": len(raw),
        "sig_bytes": len(sig),
        "cdhash": cdhash,
        "original_jobs": len(original["LaunchDaemons"]),
        "merged_jobs": len(jobs),
        "added_job": DEFAULT_JOB_KEY,
    }
    if out_meta is not None:
        out_meta.write_text(json.dumps(meta, indent=2) + "\n")
    return meta


def run_self_test() -> None:
    sample = {
        "VersionNumber": 7,
        "LaunchDaemons": {
            "/System/Library/LaunchDaemons/com.example.existing.plist": {
                "Label": "com.example.existing",
                "ProgramArguments": ["/usr/libexec/example"],
            }
        },
        "Symlinks": {},
    }
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        src = tmp / "orig-launchd.plist"
        dst = tmp / "launchd.plist"
        sig = tmp / "launchd.plist.sig"
        src.write_bytes(plistlib.dumps(sample, fmt=plistlib.FMT_BINARY, sort_keys=False))
        meta = merge_plist(src, dst, sig, None)
        parsed = plistlib.loads(dst.read_bytes())
        assert parsed["LaunchDaemons"][DEFAULT_JOB_KEY] == SAPD_JOB
        assert meta["merged_jobs"] == 2

        if platform.system() == "Darwin":
            subprocess.run(["plutil", "-lint", str(dst)], check=True)
            subprocess.run(
                ["codesign", "--verify", "--strict", "--detached", str(sig), str(dst)],
                check=True,
            )
            detail = subprocess.run(
                ["codesign", "--display", "--verbose=4", "--detached", str(sig), str(dst)],
                capture_output=True, text=True, check=True,
            ).stderr
            m = re.search(r"^CDHash=([0-9a-f]{40})$", detail, re.M)
            if not m or m[1] != meta["cdhash"]:
                raise SystemExit(f"CDHash mismatch: python={meta['cdhash']} codesign={m[1] if m else None}")
            if not re.search(r"^Page size=4096$", detail, re.M):
                raise SystemExit(f"Expected Page size=4096 in codesign display:\n{detail}")

            import ctypes
            xpc = ctypes.CDLL("/usr/lib/system/libxpc.dylib")
            xpc.xpc_create_from_plist.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
            xpc.xpc_create_from_plist.restype = ctypes.c_void_p
            xpc.xpc_dictionary_get_value.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
            xpc.xpc_dictionary_get_value.restype = ctypes.c_void_p
            xpc.xpc_dictionary_get_count.argtypes = [ctypes.c_void_p]
            xpc.xpc_dictionary_get_count.restype = ctypes.c_size_t
            xpc.xpc_release.argtypes = [ctypes.c_void_p]
            raw = dst.read_bytes()
            obj = xpc.xpc_create_from_plist(ctypes.create_string_buffer(raw), len(raw))
            assert obj, "xpc_create_from_plist failed"
            daemons = xpc.xpc_dictionary_get_value(obj, b"LaunchDaemons")
            assert xpc.xpc_dictionary_get_count(daemons) == 2
            xpc.xpc_release(obj)
            print(f"  [OK] merge_launchd_cache Darwin verification passed (cdhash={meta['cdhash']}, Page size=4096)")
        else:
            print(f"  [OK] merge_launchd_cache syntax/format check passed (cdhash={meta['cdhash']})")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run synthetic binary plist + detached codesign test")
    parser.add_argument("src_plist", nargs="?", type=Path)
    parser.add_argument("out_plist", nargs="?", type=Path)
    parser.add_argument("out_sig", nargs="?", type=Path)
    parser.add_argument("--meta", type=Path, default=None)
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return
    if not args.src_plist or not args.out_plist or not args.out_sig:
        parser.error("src_plist, out_plist, and out_sig are required unless --self-test is passed")
    meta = merge_plist(args.src_plist, args.out_plist, args.out_sig, args.meta)
    print(json.dumps(meta, indent=2))


if __name__ == "__main__":
    main()
