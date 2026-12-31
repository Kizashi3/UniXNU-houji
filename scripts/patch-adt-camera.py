#!/usr/bin/env python3
"""Patch houji-ios18-22G100-bt.adt with clean-room /arm-io/isp and /product/camera nodes
derived from donor DeviceTree.d73ap.adt so iOS 18.6.2 MobileGestalt & SpringBoard enable
the quad-camera stack (Wide + UltraWide + Telephoto + Front) without loading AppleH13CamIn."""
import argparse
import struct
from pathlib import Path


def align4(n: int) -> int:
    return (n + 3) & ~3


def parse_node(data: bytes, off: int):
    nprops, nchildren = struct.unpack_from("<II", data, off)
    off += 8
    props = []
    for _ in range(nprops):
        raw_name = data[off:off + 32]
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", "ignore")
        raw_sz = struct.unpack_from("<I", data, off + 32)[0]
        sz = raw_sz & 0x7FFFFFFF
        val = data[off + 36:off + 36 + sz]
        props.append((name, val))
        off += 36 + align4(sz)
    children = []
    for _ in range(nchildren):
        child, off = parse_node(data, off)
        children.append(child)
    return {"props": props, "children": children}, off


def serialize_node(node: dict) -> bytes:
    props = node["props"]
    children = node["children"]
    out = bytearray(struct.pack("<II", len(props), len(children)))
    for name, val in props:
        nb = name.encode("ascii")[:31]
        out += nb + b"\x00" * (32 - len(nb))
        out += struct.pack("<I", len(val))
        out += val + b"\x00" * (align4(len(val)) - len(val))
    for ch in children:
        out += serialize_node(ch)
    return bytes(out)


def node_name(node: dict) -> str:
    for k, v in node["props"]:
        if k == "name":
            return v.split(b"\x00", 1)[0].decode("ascii", "ignore")
    return ""


def find_child(node: dict, target: str):
    for ch in node["children"]:
        if node_name(ch) == target:
            return ch
    return None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--in-adt", type=Path, required=True)
    ap.add_argument("--donor-adt", type=Path, required=True)
    ap.add_argument("--out-adt", type=Path, required=True)
    args = ap.parse_args()

    root, end = parse_node(args.in_adt.read_bytes(), 0)
    donor, _ = parse_node(args.donor_adt.read_bytes(), 0)

    arm_io = find_child(root, "arm-io")
    product = find_child(root, "product")
    if not arm_io or not product:
        raise SystemExit("Missing arm-io or product node in input ADT")

    # 1. Add /device-tree/arm-io/isp (non-Apple compatible so AppleH13CamIn kext never touches Apple MMIO,
    #    while MobileGestalt / SpringBoard detect rear + front camera hardware!)
    if not find_child(arm_io, "isp"):
        isp_node = {
            "props": [
                ("name", b"isp\x00"),
                ("device_type", b"isp\x00"),
                ("compatible", b"houji,isp\x00"),
                ("camera-rear", struct.pack("<I", 1)),
                ("camera-front", struct.pack("<I", 1)),
                ("has-sphere", struct.pack("<I", 1)),
                ("face-detection-support", struct.pack("<I", 1)),
            ],
            "children": [],
        }
        arm_io["children"].append(isp_node)
        print("Added /arm-io/isp node (compatible=houji,isp, rear=1, front=1)")

    # 2. Copy /device-tree/product/camera from D73 donor, stripping FaceID IR (pearl) & LiDAR (jasper)
    donor_prod = find_child(donor, "product")
    donor_cam = find_child(donor_prod, "camera") if donor_prod else None
    if donor_cam and not find_child(product, "camera"):
        skip = {"pearl-camera", "jasper-camera", "AAPL,phandle"}
        kept = [(k, v) for (k, v) in donor_cam["props"] if k not in skip]
        product["children"].append({"props": kept, "children": []})
        print(f"Added /product/camera node ({len(kept)} props from D73, stripped pearl/jasper)")

    out_bytes = serialize_node(root)
    args.out_adt.write_bytes(out_bytes)
    print(f"Wrote {args.out_adt} ({len(out_bytes)} B)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
