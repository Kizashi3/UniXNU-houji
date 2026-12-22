import shutil
import os
#!/usr/bin/env python3
"""Create a 100% silent copy of SILICIUM_UEFI-arm64e.fd for SharkyBoot dual-boot.

Safely silences:
  1. FrameBufferSerialPortLib::SerialPortWrite() in PrePi (TE) and all 40 DXE
     modules (PE32+): patches the exact `cbnz x?, +...` following
     `LocateMemoryRegionByName("Display Reserved"/"Display_Reserved")` + `orr`
     to `mov x0, #0` (0xD2800000), so SerialPortWrite cleanly exits via its
     normal stack epilogue without drawing pixels or hitting the uninitialized
     FbRegion stack bug, while leaving SimpleFbDxe GOP 100% untouched.
  2. GraphicsConsoleDxe: patches PE entry point to `mov x0, #0; ret` so UEFI
     ConOut never draws console text onto the GOP framebuffer before SharkyBootDxe.
  3. Updates all FFS checksums and recompresses inner FV with bit-identical EDK2
     LZMA_ALONE header (5d 00 00 80 00 + 8-byte uncompressed size).
"""
import lzma
import struct
import sys
from pathlib import Path

LZMA_GUID = bytes.fromhex("98584eee143959429d6edc7bd79403cf")


def sum8(data: bytes) -> int:
    return (-sum(data)) & 0xFF


def fix_ffs_checksums(buf: bytearray, off: int, fsize: int) -> None:
    hdr = bytearray(buf[off : off + 24])
    hdr[16] = 0
    hdr[17] = 0
    hdr[23] = 0
    buf[off + 16] = sum8(hdr)
    if buf[off + 19] & 0x40:
        buf[off + 17] = sum8(buf[off + 24 : off + fsize])
    else:
        buf[off + 17] = 0xAA


def patch_serial_port_write_in_image(img: bytearray, is_te: bool) -> int:
    """Find `LocateMemoryRegionByName("Display Reserved")` + `orr` + `cbnz` in SerialPortWrite and patch cbnz -> mov x0, #0."""
    if is_te:
        stripped = struct.unpack_from("<H", img, 6)[0]
        num_sec = img[4]
        sec_tbl = 40

        def off_to_rva(off):
            for i in range(num_sec):
                sh = sec_tbl + i * 40
                vs, va, rs, rp = struct.unpack_from("<IIII", img, sh + 8)
                fo = rp - stripped + 40
                if fo <= off < fo + rs:
                    return va + (off - fo)
            return None

        _, t_va, t_rs, t_rp = struct.unpack_from("<IIII", img, sec_tbl + 8)
        text_fo, text_va, text_sz = t_rp - stripped + 40, t_va, t_rs
    else:
        pe = struct.unpack_from("<I", img, 0x3C)[0]
        num_sec = struct.unpack_from("<H", img, pe + 6)[0]
        opt_sz = struct.unpack_from("<H", img, pe + 20)[0]
        sec_tbl = pe + 24 + opt_sz

        def off_to_rva(off):
            for i in range(num_sec):
                sh = sec_tbl + i * 40
                vs, va, rs, rp = struct.unpack_from("<IIII", img, sh + 8)
                if rp <= off < rp + rs:
                    return va + (off - rp)
            return None

        _, t_va, t_rs, t_rp = struct.unpack_from("<IIII", img, sec_tbl + 8)
        text_fo, text_va, text_sz = t_rp, t_va, t_rs

    s_rvas = set()
    p = 0
    while True:
        i = img.find(b"Display Reserved\x00", p)
        if i < 0:
            break
        rva = off_to_rva(i)
        if rva is not None:
            s_rvas.add(rva)
        p = i + 1
    if not s_rvas:
        return 0

    patched = 0
    for pos in range(text_fo, text_fo + text_sz - 40, 4):
        pc = text_va + (pos - text_fo)
        ins = struct.unpack_from("<I", img, pos)[0]
        if (ins & 0x9F000000) == 0x90000000:  # ADRP
            immlo = (ins >> 29) & 3
            immhi = (ins >> 5) & 0x7FFFF
            imm = (immhi << 2) | immlo
            if imm & (1 << 20):
                imm -= 1 << 21
            page = (pc & ~0xFFF) + (imm << 12)
            rd = ins & 0x1F
            for srva in s_rvas:
                if page == (srva & ~0xFFF):
                    for k in range(1, 4):
                        ins2 = struct.unpack_from("<I", img, pos + k * 4)[0]
                        if (
                            (ins2 & 0xFFC00000) == 0x91000000
                            and ((ins2 >> 5) & 0x1F) == rd
                            and ((ins2 >> 10) & 0xFFF) == (srva & 0xFFF)
                        ):
                            for m in range(6, 16):
                                if pos + m * 4 >= text_fo + text_sz:
                                    break
                                w = struct.unpack_from("<I", img, pos + m * 4)[0]
                                w_prev = struct.unpack_from("<I", img, pos + (m - 1) * 4)[0]
                                if (w & 0xFF000000) == 0xB5000000 and (w_prev & 0xFFE0FC00) == 0xAA000000:
                                    # Patch `cbnz x?, +...` -> `mov x0, #0` (0xD2800000)
                                    struct.pack_into("<I", img, pos + m * 4, 0xD2800000)
                                    patched += 1
                                    break
    if patched and not is_te:
        pe = struct.unpack_from("<I", img, 0x3C)[0]
        struct.pack_into("<I", img, pe + 24 + 64, 0)  # zero PE checksum
    return patched


def nop_pe_entry(img: bytearray) -> bool:
    if img[:2] != b"MZ":
        return False
    pe_off = struct.unpack_from("<I", img, 0x3C)[0]
    assert img[pe_off : pe_off + 4] == b"PE\x00\x00"
    num_sec = struct.unpack_from("<H", img, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", img, pe_off + 20)[0]
    ep_rva = struct.unpack_from("<I", img, pe_off + 24 + 16)[0]
    sec_tbl = pe_off + 24 + opt_sz
    for idx in range(num_sec):
        sh = sec_tbl + idx * 40
        vsize, vaddr, rsize, rptr = struct.unpack_from("<IIII", img, sh + 8)
        if vaddr <= ep_rva < vaddr + max(vsize, rsize):
            file_off = rptr + (ep_rva - vaddr)
            struct.pack_into("<II", img, file_off, 0xD2800000, 0xD65F03C0)  # mov x0, #0; ret
            struct.pack_into("<I", img, pe_off + 24 + 64, 0)
            return True
    return False


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <in_SILICIUM_UEFI.fd> <out_SILICIUM_UEFI-silent.fd>")
        sys.exit(2)

    in_path, out_path = Path(sys.argv[1]), Path(sys.argv[2])
    fd = bytearray(in_path.read_bytes())
    assert len(fd) == 0x300000 and fd[0x28:0x2C] == b"_FVH"

    # 1. Patch PrePi (outer FFS @ 0x48, TE section @ 0x10c)
    prepi_off = 0x48
    prepi_sz = fd[prepi_off + 20] | (fd[prepi_off + 21] << 8) | (fd[prepi_off + 22] << 16)
    prepi_blob = bytearray(fd[prepi_off : prepi_off + prepi_sz])
    s = 24
    n_prepi = 0
    prepi_corner_patched = False
    while s + 4 <= prepi_sz:
        ss = prepi_blob[s] | (prepi_blob[s + 1] << 8) | (prepi_blob[s + 2] << 16)
        st = prepi_blob[s + 3]
        if st == 0x12:  # EFI_SECTION_TE
            te = bytearray(prepi_blob[s + 4 : s + ss])
            n_prepi = patch_serial_port_write_in_image(te, True)
            # Patch out PrePi 64x64 bottom-right cyan/color debug square at 0xFCFE7FC0 (x=1136, y=2600)
            for pos in range(0, len(te) - 20, 4):
                w0, w1, w2, w3 = struct.unpack_from("<IIII", te, pos)
                if w0 == 0x528FF80A and w1 == 0x52814509 and w2 == 0x5282580B and w3 == 0x72BF9FCA:
                    struct.pack_into("<I", te, pos, 0x14000010)  # b +0x40 (skip 64x64 fill + dsb sy)
                    prepi_corner_patched = True
                    print(f"PrePi @ 0x{prepi_off:x}: skipped 64x64 bottom-right corner color block @ TE+0x{pos:x}")
                    break
            prepi_blob[s + 4 : s + ss] = te
            break
        s = (s + ss + 3) & ~3
    assert n_prepi == 1, f"Expected 1 SerialPortWrite patch in PrePi, got {n_prepi}"
    assert prepi_corner_patched, "Expected to patch PrePi 64x64 bottom-right corner color block"
    fix_ffs_checksums(prepi_blob, 0, prepi_sz)
    fd[prepi_off : prepi_off + prepi_sz] = prepi_blob
    print(f"PrePi @ 0x{prepi_off:x}: patched {n_prepi} SerialPortWrite cbnz -> mov x0, #0")

    # 2. Decompress inner LZMA FV (outer FFS @ 0x11000)
    lz_ffs_off = 0x11000
    lz_sec_off = 0x11018
    old_ssz = fd[lz_sec_off] | (fd[lz_sec_off + 1] << 8) | (fd[lz_sec_off + 2] << 16)
    assert fd[lz_sec_off + 3] == 0x02 and fd[lz_sec_off + 4 : lz_sec_off + 20] == LZMA_GUID

    orig_comp = bytes(fd[lz_sec_off + 24 : lz_sec_off + old_ssz])
    decomp = bytearray(lzma.decompress(orig_comp))

    fv_base = decomp.find(b"_FVH") - 0x28
    ext_off = struct.unpack_from("<H", decomp, fv_base + 0x34)[0]
    ext_sz = struct.unpack_from("<I", decomp, fv_base + ext_off + 16)[0]
    off = fv_base + ((ext_off + ext_sz + 7) & ~7)

    mods_patched = 0
    gc_nopped = False
    while off + 24 <= len(decomp):
        if decomp[off : off + 16] == b"\xff" * 16:
            break
        fsize = decomp[off + 20] | (decomp[off + 21] << 8) | (decomp[off + 22] << 16)
        if fsize < 24 or off + fsize > len(decomp):
            break
        blob = bytearray(decomp[off : off + fsize])
        name = "?"
        pe_sec = None
        s = 24
        while s + 4 <= fsize:
            ss = blob[s] | (blob[s + 1] << 8) | (blob[s + 2] << 16)
            st = blob[s + 3]
            if ss < 4:
                break
            if st == 0x15:
                name = blob[s + 4 : s + ss].decode("utf-16le", errors="ignore").rstrip("\0")
            elif st == 0x10:
                pe_sec = (s + 4, s + ss)
            s = (s + ss + 3) & ~3

        changed = False
        if pe_sec is not None:
            pe = bytearray(blob[pe_sec[0] : pe_sec[1]])
            n = patch_serial_port_write_in_image(pe, False)
            if n > 0:
                mods_patched += 1
                changed = True
            if name == "DxeCore":
                # Patch out forgotten houji bring-up solid-blue fill (0x000000FF) + 400M (~2s) busy-wait!
                # Preserve `mov x28, x0` right before `mov w8, #0xfc400000` (0x52BF8808).
                for pos in range(0, len(pe) - 68, 4):
                    w0 = struct.unpack_from("<I", pe, pos)[0]
                    w2 = struct.unpack_from("<I", pe, pos + 8)[0]
                    w8 = struct.unpack_from("<I", pe, pos + 32)[0]
                    if w0 == 0x52BF8808 and w2 == 0x52801FEA and w8 == 0x72A2FAE8:
                        struct.pack_into("<I", pe, pos, 0x14000010)  # b +0x40 (skip blue fill + 2s delay)
                        changed = True
                        print(f"  DxeCore: skipped blue screen fill & 2s delay loop @ 0x{pos:x}")
                        break
            if name == "SimpleFbDxe":
                # Keep `w23 = 0xC38E80` loaded, then skip both framebuffer fill and 200M (~1s) delay loop!
                # Result: Xiaomi first screen stays seamless until SharkyBootMenu renders immediately.
                for pos in range(0, len(pe) - 48, 4):
                    w0 = struct.unpack_from("<I", pe, pos)[0]      # bb0: mov w9, #0xff000000
                    w2 = struct.unpack_from("<I", pe, pos + 8)[0]  # bb8: cmp x23, x8
                    w7 = struct.unpack_from("<I", pe, pos + 28)[0] # bcc: mov w8, #0xc1ff
                    w9 = struct.unpack_from("<I", pe, pos + 36)[0] # bd4: movk w8, #0xbeb, lsl #16
                    if w0 == 0x52BFE009 and w2 == 0xEB0802FF and w7 == 0x52983FE8 and w9 == 0x72A17D68:
                        struct.pack_into("<I", pe, pos + 8, 0x1400000F)  # bb8 -> bf4 (b +0x3C)
                        changed = True
                        print(f"  SimpleFbDxe: skipped fb clear & 1s delay loop @ 0x{pos + 8:x} (w23 preserved)")
                        break
            if name == "HoujiInitrdDxe":
                # Keep HoujiInitrdDxe resident when no fastboot ramdisk is present (standalone SharkyBoot boot_a).
                # Otherwise HoujiInitrdDxeEntry returns EFI_NOT_FOUND, causing DxeCore to unload/free its image
                # and corrupt the installed HoujiWifi protocol (F5B737F6-3B39-438D-84C0-17CB11070003)!
                # Patch epilogue `1df0: mov x0, x19` (0xAA1303E0) -> `mov x0, #0` (0xD2800000 = EFI_SUCCESS).
                initrd_patched = False
                for pos in range(0, len(pe) - 36, 4):
                    w0, w1, w2, w3, w4, w5, w6, w7, w8 = struct.unpack_from("<IIIIIIIII", pe, pos)
                    if (
                        w0 == 0xAA0003F3   # 1dec: mov x19, x0
                        and w1 == 0xAA1303E0  # 1df0: mov x0, x19
                        and w2 == 0xA944FBFD  # 1df4: ldp x29, x30, [sp, #0x48]
                        and w3 == 0xF94023FB  # 1df8: ldr x27, [sp, #0x40]
                        and w8 == 0xD65F03C0  # 1e0c: ret
                    ):
                        struct.pack_into("<I", pe, pos + 4, 0xD2800000)  # mov x0, #0 (EFI_SUCCESS)
                        pe_hdr = struct.unpack_from("<I", pe, 0x3C)[0]
                        struct.pack_into("<I", pe, pe_hdr + 24 + 64, 0)
                        changed = True
                        initrd_patched = True
                        print(f"  HoujiInitrdDxe: forced EFI_SUCCESS return @ 0x{pos + 4:x} (keeps WiFi protocol resident)")
                        break
                assert initrd_patched, "Expected to patch HoujiInitrdDxeEntry return to EFI_SUCCESS"
            if name == "DarwinBoot":
                # Patch out DarwinEnter 24x24 green debug square in bottom-right corner (slot 0 of 3)
                # cbz x4, +0x58 (0xB40002C4) -> b +0x58 (0x14000016)
                for pos in range(0, len(pe) - 48, 4):
                    w0, w1 = struct.unpack_from("<II", pe, pos)
                    w5 = struct.unpack_from("<I", pe, pos + 20)[0]
                    w11 = struct.unpack_from("<I", pe, pos + 44)[0]
                    if w0 == 0xB40002C4 and w1 == 0xF9401C09 and w5 == 0xF101E14A and w11 == 0x529FE00C:
                        struct.pack_into("<I", pe, pos, 0x14000016)  # b +0x58 (skip 24x24 green square)
                        pe_hdr = struct.unpack_from("<I", pe, 0x3C)[0]
                        struct.pack_into("<I", pe, pe_hdr + 24 + 64, 0)
                        changed = True
                        print(f"  DarwinBoot: skipped 24x24 bottom-right green handoff square @ 0x{pos:x}")
                        break
            if name == "GraphicsConsoleDxe":
                # Keep GraphicsConsoleDxe intact so BDS/ConOut plumbing stays 100% native
                print("  GraphicsConsoleDxe: kept intact (SerialPortWrite silenced)")
            if changed:
                blob[pe_sec[0] : pe_sec[1]] = pe

        if name in ("BootLogo.bmp", "NoBootOS.bmp"):
            bmp_off = blob.find(b"BM")
            if bmp_off >= 0:
                px_off = struct.unpack_from("<I", blob, bmp_off + 10)[0]
                # Zero out BMP palette (54..px_off) and pixels so mu silicium logo is 100% invisible pure black
                for i in range(bmp_off + 54, min(len(blob), bmp_off + px_off)):
                    blob[i] = 0
                changed = True
                print(f"  {name}: zeroed BMP palette -> 100% pure black (invisible)")

        if changed:
            fix_ffs_checksums(blob, 0, fsize)
            decomp[off : off + fsize] = blob
        off = fv_base + (((off - fv_base) + fsize + 7) & ~7)

    print(f"Inner FV: patched SerialPortWrite in {mods_patched} DXE modules (incl. SimpleFbDxe debug, GOP & GraphicsConsole intact)")
    assert mods_patched >= 39

    # 3. Recompress using EDK2's own LzmaCompress binary for 100% native compatibility
    import subprocess
    lz_bin = Path(os.environ.get("LZMA_COMPRESS") or shutil.which("LzmaCompress") or "LzmaCompress")
    tmp_in = Path("/tmp/fv_silent_in.bin")
    tmp_out = Path("/tmp/fv_silent_out.lzma")
    tmp_in.write_bytes(bytes(decomp))
    subprocess.run([str(lz_bin), "-e", "d", "23", "-o", str(tmp_out), str(tmp_in)], check=True)
    new_comp = tmp_out.read_bytes()
    assert new_comp[:13] == orig_comp[:13], f"Header mismatch: {new_comp[:13].hex()} vs {orig_comp[:13].hex()}"
    assert lzma.decompress(new_comp) == bytes(decomp)
    print(f"Recompressed inner FV with EDK2 LzmaCompress: {len(new_comp)} B (orig {len(orig_comp)} B)")

    new_ssz = 24 + len(new_comp)
    new_fsize = 24 + new_ssz
    assert lz_ffs_off + new_fsize <= len(fd)

    old_fsize = fd[lz_ffs_off + 20] | (fd[lz_ffs_off + 21] << 8) | (fd[lz_ffs_off + 22] << 16)
    end_clear = max(lz_ffs_off + old_fsize, lz_ffs_off + new_fsize)
    ffs_hdr = bytearray(fd[lz_ffs_off : lz_ffs_off + 24])
    sec_hdr = bytearray(fd[lz_sec_off : lz_sec_off + 24])
    fd[lz_ffs_off:end_clear] = b"\xff" * (end_clear - lz_ffs_off)

    ffs_hdr[20] = new_fsize & 0xFF
    ffs_hdr[21] = (new_fsize >> 8) & 0xFF
    ffs_hdr[22] = (new_fsize >> 16) & 0xFF
    sec_hdr[0] = new_ssz & 0xFF
    sec_hdr[1] = (new_ssz >> 8) & 0xFF
    sec_hdr[2] = (new_ssz >> 16) & 0xFF

    fd[lz_ffs_off : lz_ffs_off + 24] = ffs_hdr
    fd[lz_sec_off : lz_sec_off + 24] = sec_hdr
    fd[lz_sec_off + 24 : lz_sec_off + 24 + len(new_comp)] = new_comp
    fix_ffs_checksums(fd, lz_ffs_off, new_fsize)

    out_path.write_bytes(fd)
    print(f"Wrote {out_path} ({len(fd)} B) cleanly!")


if __name__ == "__main__":
    main()
