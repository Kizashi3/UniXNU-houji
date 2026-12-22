#!/usr/bin/env python3
"""Assemble houji-dualboot-boot_a.img from stock HyperOS 4 boot.img + BootShim.Dualboot.bin + SILICIUM_UEFI-arm64e.fd."""
import hashlib
import struct
import sys
from pathlib import Path

FD_BASE = 0xA2D00000
FD_SIZE = 0x00300000


def align_up(v: int, a: int) -> int:
    return (v + a - 1) & ~(a - 1)


def wrap_avb_96m(stock_boot: bytes, core_img: bytes) -> bytes:
    """Wrap raw dualboot core image into full 96 MiB AVB0+AVBf image preserving stock PropertyDescriptors."""
    part_sz = len(stock_boot)
    assert part_sz == 0x6000000, f"Expected 96 MiB stock boot.img, got 0x{part_sz:x}"
    s_ft = stock_boot[-64:]
    magic, _, _, _, s_vb_off, s_vb_sz = struct.unpack_from(">4sIIQQQ", s_ft, 0)
    assert magic == b"AVBf", f"Stock boot.img missing AVBf footer: {magic!r}"
    s_vb = stock_boot[s_vb_off : s_vb_off + s_vb_sz]
    assert s_vb[:4] == b"AVB0", f"Stock boot.img missing AVB0 header: {s_vb[:4]!r}"
    s_auth_sz = struct.unpack_from(">Q", s_vb, 12)[0]
    s_desc_off, s_desc_sz = struct.unpack_from(">QQ", s_vb, 96)
    s_rbi = struct.unpack_from(">Q", s_vb, 112)[0]
    s_descs = s_vb[256 + s_auth_sz + s_desc_off : 256 + s_auth_sz + s_desc_off + s_desc_sz]

    prop_descs = bytearray()
    p = 0
    while p < len(s_descs):
        tag, nbytes = struct.unpack_from(">QQ", s_descs, p)
        if tag == 0:
            prop_descs += s_descs[p : p + 16 + nbytes]
        p += 16 + nbytes
    assert len(prop_descs) > 0, "Stock boot.img had no AVB PropertyDescriptors"

    # Build AvbHashDescriptor (tag=2) for "boot"
    pname = b"boot"
    salt = bytes.fromhex("0123456789abcdef" * 4)
    digest = hashlib.sha256(salt + core_img).digest()
    hash_body = (
        struct.pack(
            ">Q32sIIII60s",
            len(core_img),
            b"sha256".ljust(32, b"\x00"),
            len(pname),
            len(salt),
            len(digest),
            0,
            b"\x00" * 60,
        )
        + pname
        + salt
        + digest
    )
    hash_body += b"\x00" * (align_up(len(hash_body), 8) - len(hash_body))
    hash_desc = struct.pack(">QQ", 2, len(hash_body)) + hash_body

    descs = hash_desc + bytes(prop_descs)
    aux_sz = align_up(len(descs), 64)
    aux = descs.ljust(aux_sz, b"\x00")

    vb_hdr = bytearray(256)
    vb_hdr[0:4] = b"AVB0"
    struct.pack_into(">II", vb_hdr, 4, 1, 0)         # required_libavb_version 1.0
    struct.pack_into(">QQ", vb_hdr, 12, 0, aux_sz)   # auth_sz=0 (NONE), aux_sz
    struct.pack_into(">I", vb_hdr, 28, 0)            # AVB_ALGORITHM_TYPE_NONE
    struct.pack_into(">QQ", vb_hdr, 96, 0, len(descs))
    struct.pack_into(">Q", vb_hdr, 112, s_rbi)       # stock rollback_index
    vb_hdr[128:128 + 13] = b"avbtool 1.4.0"

    vbmeta = bytes(vb_hdr) + aux
    vb_off = align_up(len(core_img), 4096)
    assert vb_off + len(vbmeta) + 64 <= part_sz

    footer = bytearray(64)
    struct.pack_into(">4sIIQQQ", footer, 0, b"AVBf", 1, 0, len(core_img), vb_off, len(vbmeta))

    out = bytearray(part_sz)
    out[0 : len(core_img)] = core_img
    out[vb_off : vb_off + len(vbmeta)] = vbmeta
    out[part_sz - 64 : part_sz] = footer
    return bytes(out)


def main():
    if len(sys.argv) not in (5, 6):
        print(f"Usage: {sys.argv[0]} <stock_boot.img> <BootShim.Dualboot.bin> <SILICIUM_UEFI.fd> <out_dualboot.img> [out_final_96m_avb.img]")
        sys.exit(2)

    boot_path, shim_path, fd_path, out_path = [Path(p) for p in sys.argv[1:5]]
    final_path = Path(sys.argv[5]) if len(sys.argv) == 6 else None
    boot = boot_path.read_bytes()
    shim = bytearray(shim_path.read_bytes())
    fd = fd_path.read_bytes()

    assert boot[:8] == b"ANDROID!", f"Bad Android boot magic: {boot[:8]!r}"
    ksize, rsize, os_ver, hdr_sz = struct.unpack_from("<IIII", boot, 8)
    hdr_ver = struct.unpack_from("<I", boot, 40)[0]
    sig_sz = struct.unpack_from("<I", boot, 1580)[0] if hdr_ver >= 4 else 0
    print(f"Stock boot.img: size={len(boot)} hdr_ver={hdr_ver} hdr_sz={hdr_sz} ksize={ksize} rsize={rsize} sig_sz={sig_sz}")
    assert hdr_ver == 4, f"Expected boot header v4, got {hdr_ver}"
    assert rsize == 0, f"Expected rsize=0, got {rsize}"
    assert len(shim) <= 512, f"BootShim too large: {len(shim)} B"
    if len(shim) < 512:
        shim.extend(b"\x00" * (512 - len(shim)))
    assert len(fd) == FD_SIZE, f"Expected UEFI FD size 0x{FD_SIZE:x}, got 0x{len(fd):x}"

    kernel = boot[4096 : 4096 + ksize]
    assert kernel[0x38:0x3C] == b"ARMd", f"Stock kernel is not raw uncompressed ARM64 Image: {kernel[0x38:0x3C]!r}"

    orig_code0_code1 = struct.unpack_from("<Q", kernel, 0x00)[0]
    orig_code1 = struct.unpack_from("<I", kernel, 0x04)[0]
    orig_text_off = struct.unpack_from("<Q", kernel, 0x08)[0]
    orig_img_sz = struct.unpack_from("<Q", kernel, 0x10)[0]
    orig_flags = struct.unpack_from("<Q", kernel, 0x18)[0]
    orig_pe_res5 = struct.unpack_from("<I", kernel, 0x3C)[0]

    ksz_aligned = align_up(ksize, 4096)
    new_img_sz = align_up(max(orig_img_sz, ksz_aligned + len(fd)), 0x200000)
    print(
        f"Stock ARM64 Image: code1=0x{orig_code1:08x} text_off=0x{orig_text_off:x} "
        f"orig_img_sz=0x{orig_img_sz:x} flags=0x{orig_flags:x} pe_res5=0x{orig_pe_res5:x}"
    )
    print(f"Dualboot layout: ksz_aligned=0x{ksz_aligned:x} fd_size=0x{len(fd):x} new_img_sz=0x{new_img_sz:x}")

    assert shim[0x38:0x3C] == b"ARMd", "Shim missing ARMd magic"
    assert shim[0x40:0x48] == b"EDK2-MSM", "Shim missing EDK2-MSM magic"
    assert shim[0x60:0x68] == b"SHKYDB01", "Shim missing SHKYDB01 magic"

    struct.pack_into("<I", shim, 0x04, orig_code1)
    struct.pack_into("<Q", shim, 0x08, orig_text_off)
    struct.pack_into("<Q", shim, 0x10, new_img_sz)
    struct.pack_into("<Q", shim, 0x18, orig_flags)
    struct.pack_into("<Q", shim, 0x20, FD_BASE)
    struct.pack_into("<Q", shim, 0x28, FD_SIZE)
    struct.pack_into("<Q", shim, 0x30, ksz_aligned)
    struct.pack_into("<I", shim, 0x3C, 0)
    struct.pack_into("<Q", shim, 0x48, orig_img_sz)
    struct.pack_into("<Q", shim, 0x50, orig_code0_code1)
    struct.pack_into("<Q", shim, 0x58, ksize | (orig_pe_res5 << 32))

    new_kernel = bytearray(ksz_aligned + len(fd))
    new_kernel[0:512] = shim
    new_kernel[512:ksize] = kernel[512:ksize]
    new_kernel[ksz_aligned : ksz_aligned + len(fd)] = fd

    new_hdr = bytearray(boot[:4096])
    struct.pack_into("<I", new_hdr, 8, len(new_kernel))
    # Clear v4 boot_signature size (unlocked bootloader; unsigned dualboot image)
    struct.pack_into("<I", new_hdr, 1580, 0)

    out_bytes = bytes(new_hdr) + bytes(new_kernel)
    assert len(out_bytes) % 4096 == 0
    assert len(out_bytes) <= len(boot), f"Output ({len(out_bytes)}) exceeds boot_a size ({len(boot)})!"

    out_path.write_bytes(out_bytes)
    print(f"Wrote {out_path} ({len(out_bytes)} B = {len(out_bytes) / 1048576:.2f} MiB)")

    if final_path is not None:
        final_bytes = wrap_avb_96m(boot, out_bytes)
        final_path.write_bytes(final_bytes)
        print(f"Wrote {final_path} ({len(final_bytes)} B = {len(final_bytes) / 1048576:.2f} MiB, AVB0+AVBf ready for boot_a)")


if __name__ == "__main__":
    main()
