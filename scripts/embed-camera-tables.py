#!/usr/bin/env python3
"""Clean-room offline compiler and Mach-O __CAM_TBL segment embedder for Xiaomi 14 (houji / SM8650).

Two subcommands:
  1) compile --vendor-dir <dir> --out <houji-camera-tables.bin>
     Reads local user-extracted Xiaomi 14 vendor files (camera.ko + 4 sensormodule bins
     + optional BU24618 OIS firmware + optional tuned gamma15_ipe_v2 LUTs) from a
     git-ignored directory and packs them into a compact, CRC32-verified binary table
     container (`HCAM` v2). Zero vendor bytes ever enter source control.

  2) embed --kernel <final.macho> --tables <houji-camera-tables.bin> --out <final-cam.macho>
     Appends the compiled `houji-camera-tables.bin` as a bounded read-only Mach-O
     `LC_SEGMENT_64` named `__CAM_TBL` (matching embed-iris-firmware.py / embed-wifi-firmware.py).
"""
import argparse
import hashlib
import json
import struct
import zlib
from pathlib import Path

HCAM_MAGIC = 0x4D414348  # "HCAM" little-endian
HCAM_VERSION = 2
MAX_MODES = 6
TONE_LUT_LEN = 257

# Logical camera specs (order matches HoujiCam::CamId 0..3)
CAM_SPECS = [
    {
        "cam_id": 0,  # Wide OVX9000
        "name": "wide",
        "file": "com.qti.sensormodule.houji_sunny_ovx9000_wide.bin",
        "tuned": "com.qti.tuned.houji_sunny_ovx9000_wide.bin",
        "phy_idx": 5,
        "addr7": 0x10,
        "bayer": 0,  # RGGB (CamX mw[6]=3 -> 3-3=0)
        "chip_id_reg": 0x300A,
        "chip_id_expect": 0x5650,
        "lane_assign": 0x0210,
        # m[1]: 4096x3072 RAW10 30fps (primary M1-C / M2)
        # m[10]: 2240x1680 RAW10 30fps (lightweight preview)
        # m[2]: 4096x3072 RAW14 30fps (DCG HDR)
        # m[3]: 4096x2304 RAW14 60fps (4K60 video)
        # m[9]: 1920x1080 RAW10 240fps (slow-mo)
        # m[0]: 8192x6144 RAW10 30fps (50MP full)
        "modes": [1, 10, 2, 3, 9, 0],
    },
    {
        "cam_id": 1,  # Front OV32B40
        "name": "front",
        "file": "com.qti.sensormodule.houji_sunny_ov32b40_front.bin",
        "tuned": "com.qti.tuned.houji_sunny_ov32b40_front.bin",
        "phy_idx": 4,
        "addr7": 0x10,
        "bayer": 3,  # BGGR (CamX mw[6]=0 -> 3-0=3)
        "chip_id_reg": 0x300B,
        "chip_id_expect": 0x3242,
        "lane_assign": 0x3210,
        # m[1]: 3264x2448 RAW10 30fps (primary 8MP 4:3)
        # m[3]: 3264x1836 RAW10 60fps (16:9 60fps)
        # m[4]: 1632x918  RAW10 120fps
        # m[0]: 6528x4896 RAW10 30fps (32MP full)
        "modes": [1, 3, 4, 0],
    },
    {
        "cam_id": 2,  # UltraWide S5KJN1
        "name": "ultra",
        "file": "com.qti.sensormodule.houji_sunny_s5kjn1_ultra.bin",
        "tuned": "com.qti.tuned.houji_sunny_s5kjn1_ultra.bin",
        "phy_idx": 2,
        "addr7": 0x3D,
        "bayer": 1,  # GRBG (CamX mw[6]=2 -> 3-2=1)
        "chip_id_reg": 0x0000,
        "chip_id_expect": 0x38E1,
        "lane_assign": 0x3210,
        # m[1]: 4080x3072 RAW10 30fps (primary 12MP 4:3)
        # m[3]: 3840x2160 RAW10 60fps (4K60)
        # m[4]: 1920x1080 RAW10 240fps
        # m[0]: 8160x6144 RAW10 10fps (50MP full)
        "modes": [1, 3, 4, 0],
    },
    {
        "cam_id": 3,  # Tele 3.2x S5KJN1
        "name": "tele",
        "file": "com.qti.sensormodule.houji_ofilm_s5kjn1_tele.bin",
        "tuned": "com.qti.tuned.houji_ofilm_s5kjn1_tele.bin",
        "phy_idx": 1,
        "addr7": 0x2D,
        "bayer": 1,  # GRBG (CamX mw[6]=2 -> 3-2=1)
        "chip_id_reg": 0x0000,
        "chip_id_expect": 0x38E1,
        "lane_assign": 0x3210,
        # m[1]: 4080x3072 RAW10 30fps (primary 12MP 4:3)
        # m[8]: 3248x2448 RAW10 30fps (3.2x 75mm native crop / floating macro)
        # m[7]: 2560x1920 RAW10 30fps (in-sensor zoom)
        # m[3]: 3840x2160 RAW10 60fps (4K60)
        # m[4]: 1920x1080 RAW10 240fps
        # m[0]: 8160x6144 RAW10 10fps (50MP full)
        "modes": [1, 8, 7, 3, 4, 0],
    },
]


def extract_csiphy_tables(ko_path: Path) -> dict[str, list[tuple[int, int, int, int]]]:
    data = ko_path.read_bytes()
    if data[:4] != b"\x7fELF":
        raise ValueError(f"{ko_path} is not an ELF file")
    e_shoff = struct.unpack_from("<Q", data, 40)[0]
    e_shentsize, e_shnum, _ = struct.unpack_from("<HHH", data, 58)
    secs = [struct.unpack_from("<IIQQQQIIQQ", data, e_shoff + i * e_shentsize) for i in range(e_shnum)]
    symtab = next(s for s in secs if s[1] == 2)
    strtab = data[secs[symtab[6]][4]:secs[symtab[6]][4] + secs[symtab[6]][5]]

    def gstr(idx: int) -> str:
        return strtab[idx:strtab.index(b"\0", idx)].decode("utf-8", "replace")

    want = {
        "csiphy_common_reg_2_2_0",
        "csiphy_2ph_v2_2_0_reg",
        "csiphy_3ph_v2_2_0_reg",
        "datarate_220_3p5Gsps_n3",
        "csiphy_irq_reg_2_2_0",
    }
    out: dict[str, list[tuple[int, int, int, int]]] = {}
    for off in range(0, symtab[5], symtab[9]):
        st_name, _, _, st_shndx, st_value, st_size = struct.unpack_from("<IBBHQQ", data, symtab[4] + off)
        if not st_name or st_shndx >= len(secs):
            continue
        nm = gstr(st_name)
        if nm not in want:
            continue
        if st_size % 16 != 0:
            raise ValueError(f"Unexpected CSIPHY table size for {nm}: {st_size}")
        foff = secs[st_shndx][4] + st_value
        rows = []
        for idx in range(st_size // 16):
            addr, val, delay_us, param = struct.unpack_from("<IIII", data, foff + idx * 16)
            if addr > 0xFFFF or val > 0xFFFF or delay_us > 0xFFFF or param > 0xFFFF:
                raise ValueError(f"CSIPHY entry overflow in {nm}[{idx}]: {(addr, val, delay_us, param)}")
            rows.append((addr, val, delay_us, param))
        out[nm] = rows

    missing = want - set(out.keys())
    if missing:
        raise ValueError(f"Missing CSIPHY symbols in {ko_path}: {sorted(missing)}")
    return out


def parse_sensormodule(path: Path):
    b = path.read_bytes()
    tbl_off, cnt = struct.unpack_from("<II", b, 0xA0)
    sec = {
        sid: (off, sz)
        for sid, off, sz in (struct.unpack_from("<III", b, tbl_off + i * 12) for i in range(cnt))
    }
    n_off, n_sz = sec[0]
    p_off, _ = sec[1]
    nodes = {}
    for off in range(0, n_sz, 60):
        nid, name, ntype, ncnt, parent, data_off, data_sz, _ = struct.unpack_from("<I32sIIiIII", b, n_off + off)
        nodes[nid] = (name.split(b"\0", 1)[0].decode("utf-8", "replace"), ntype, ncnt, parent, p_off + data_off, data_sz)
    return b, nodes


def decode_reg_array(b: bytes, nodes: dict, cnt: int, nid: int) -> list[tuple[int, int, int, int, int]]:
    if cnt == 0 or nid not in nodes:
        return []
    nm, _, _, _, off, sz = nodes[nid]
    if sz != cnt * 40:
        raise ValueError(f"Unexpected regSetting node {nm} size {sz} != {cnt}*40")
    out = []
    for i in range(cnt):
        w = struct.unpack_from("<10I", b, off + i * 40)
        addr, dcnt, dnid, atype, dtype, op, delay_cnt, delay_nid = w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9]
        if op != 0:
            raise ValueError(f"Unsupported sensor reg op={op} at reg 0x{addr:x}")
        if dcnt != 1:
            raise ValueError(f"Unsupported burst dcnt={dcnt} at reg 0x{addr:x}")
        if atype not in (1, 2) or dtype not in (1, 2):
            raise ValueError(f"Unsupported addr/data size ({atype}/{dtype}) at reg 0x{addr:x}")
        val = struct.unpack_from("<I", b, nodes[dnid][4])[0]
        delay_us = 0
        if delay_cnt > 0 and delay_nid in nodes and nodes[delay_nid][5] >= 4:
            delay_us = struct.unpack_from("<I", b, nodes[delay_nid][4])[0]
        if addr > 0xFFFF or val > 0xFFFF or delay_us > 0xFFFF:
            raise ValueError(f"Sensor reg overflow at 0x{addr:x}: val=0x{val:x} delay={delay_us}")
        out.append((addr, val, atype, dtype, delay_us))
    return out


def decode_ois_reg_array(b: bytes, nodes: dict, nid: int) -> list[tuple[int, int, int, int, int, int]]:
    if nid not in nodes:
        return []
    _, _, _, _, off, sz = nodes[nid]
    cnt = sz // 40
    out = []
    for i in range(cnt):
        w = struct.unpack_from("<10I", b, off + i * 40)
        addr, dnid, atype, dtype, op, delay_cnt, delay_nid = w[2], w[4], w[5], w[6], w[7], w[8], w[9]
        if op not in (0, 4) or atype not in (1, 2) or dtype not in (1, 2, 4):
            continue
        val = struct.unpack_from("<I", b, nodes[dnid][4])[0] if dnid in nodes and nodes[dnid][5] >= 4 else 0
        delay_us = 0
        if delay_cnt > 0 and delay_nid in nodes and nodes[delay_nid][5] >= 4:
            delay_us = struct.unpack_from("<I", b, nodes[delay_nid][4])[0]
        delay_ms = min(65535, (delay_us + 999) // 1000) if delay_us > 0 else 0
        out.append((addr, atype, dtype, val, delay_ms, op))
    return out


def extract_tele_ois(vendor_dir: Path, tele_b: bytes, tele_nodes: dict):
    fw_dir = vendor_dir / "firmware"
    prog_p = fw_dir / "houji_s5kjn1_bu24618_ois.prog"
    coeff_p = fw_dir / "houji_s5kjn1_bu24618_ois.coeff"
    mem_p = fw_dir / "houji_s5kjn1_bu24618_ois.mem"
    if not (prog_p.is_file() and coeff_p.is_file() and mem_p.is_file()):
        return None

    def find_reg_after(parent_name: str, index: int = 0) -> list[tuple[int, int, int, int, int, int]]:
        hits = [nid for nid, info in sorted(tele_nodes.items()) if info[0] == parent_name]
        if index >= len(hits):
            return []
        reg_nid = hits[index] + 1
        if reg_nid in tele_nodes and tele_nodes[reg_nid][0] == "regSetting":
            return decode_ois_reg_array(tele_b, tele_nodes, reg_nid)
        return []

    return {
        "bus_id": 0,          # kBusCci0M0
        "addr7": 0x3E,
        "prog_addr": 0x1DC0,  # BU24618 OISFWInfo: coeff=0x1B40 (640B -> 0x1DC0), prog=0x1DC0 (4944B -> 0x3110), mem=0x4000 (1024B)
        "coeff_addr": 0x1B40,
        "mem_addr": 0x4000,
        "prog": prog_p.read_bytes(),
        "coeff": coeff_p.read_bytes(),
        "mem": mem_p.read_bytes(),
        "fw_init": find_reg_after("oisfwinitSettings", 0),
        "calib": find_reg_after("oisCalibSettings", 0),
        "gyro": find_reg_after("gyroMasterSettings", 0),  # lsm6dso default on houji
        "post_init": find_reg_after("oisPostInitSettings", 0),
        "active": find_reg_after("sceneRangeOnSettings", 0),
        "sleep": find_reg_after("centeringOffSettings", 0),
    }


def extract_tone_lut(tuned_path: Path) -> list[int]:
    if not tuned_path.is_file():
        return []
    tb, tnodes = parse_sensormodule(tuned_path)
    m_nids = [nid for nid, info in sorted(tnodes.items()) if info[0] == "mod_gamma15_trigger_data"]
    for mn in m_nids:
        for k in range(mn + 1, mn + 12):
            if k in tnodes and tnodes[k][0] == "region" and tnodes[k][5] == 3 * TONE_LUT_LEN * 4:
                off = tnodes[k][4]
                # G channel is the middle 257 float32s (0.0..4095.0)
                g_vals = struct.unpack_from(f"<{TONE_LUT_LEN}f", tb, off + TONE_LUT_LEN * 4)
                if g_vals[0] >= 0.0 and g_vals[-1] >= 1000.0 and g_vals[-1] <= 65536.0:
                    peak = g_vals[-1]
                    lut = [max(0, min(65535, int(round((v / peak) * 65535.0)))) for v in g_vals]
                    if all(lut[i] <= lut[i + 1] for i in range(TONE_LUT_LEN - 1)):
                        return lut
    return []


def compile_tables(vendor_dir: Path, out_path: Path):
    ko_path = vendor_dir / "kmod" / "camera.ko"
    if not ko_path.is_file():
        ko_path = vendor_dir / "camera.ko"
    phy_tables = extract_csiphy_tables(ko_path)

    # Header size (HCAM v2): 16 + 5*8 + 4*244 + 80 (teleOis) + 4*8 (toneLuts) = 1144
    header_size = 16 + 5 * 8 + 4 * (12 + 5 * 8 + MAX_MODES * 32) + 80 + 4 * 8
    payload = bytearray()

    def append_phy(rows: list[tuple[int, int, int, int]]) -> tuple[int, int]:
        while (header_size + len(payload)) % 4 != 0:
            payload.append(0)
        off = header_size + len(payload)
        for addr, val, delay_us, param in rows:
            payload.extend(struct.pack("<HHHH", addr, val, delay_us, param))
        return off, len(rows)

    def append_regs(rows: list[tuple[int, int, int, int, int]]) -> tuple[int, int]:
        while (header_size + len(payload)) % 4 != 0:
            payload.append(0)
        off = header_size + len(payload)
        for addr, val, atype, dtype, delay_us in rows:
            payload.extend(struct.pack("<HHBBH", addr, val, atype, dtype, delay_us))
        return off, len(rows)

    def append_bytes(raw: bytes) -> tuple[int, int]:
        if not raw:
            return 0, 0
        while (header_size + len(payload)) % 4 != 0:
            payload.append(0)
        off = header_size + len(payload)
        payload.extend(raw)
        return off, len(raw)

    def append_ois_ops(ops: list[tuple[int, int, int, int, int, int]]) -> tuple[int, int]:
        if not ops:
            return 0, 0
        while (header_size + len(payload)) % 4 != 0:
            payload.append(0)
        off = header_size + len(payload)
        for addr, atype, dtype, val, delay_ms, op in ops:
            payload.extend(struct.pack("<HBBIHBB", addr, atype, dtype, val, delay_ms, op, 0))
        return off, len(ops)

    def append_u16s(vals: list[int]) -> tuple[int, int]:
        if not vals:
            return 0, 0
        while (header_size + len(payload)) % 4 != 0:
            payload.append(0)
        off = header_size + len(payload)
        for v in vals:
            payload.extend(struct.pack("<H", v))
        return off, len(vals)

    phy_slices = [
        append_phy(phy_tables["csiphy_common_reg_2_2_0"]),
        append_phy(phy_tables["csiphy_2ph_v2_2_0_reg"]),
        append_phy(phy_tables["csiphy_3ph_v2_2_0_reg"]),
        append_phy(phy_tables["datarate_220_3p5Gsps_n3"]),
        append_phy(phy_tables["csiphy_irq_reg_2_2_0"]),
    ]

    cam_blocks = bytearray()
    summary = {"phy_counts": {k: len(v) for k, v in phy_tables.items()}, "cameras": []}
    tele_cache = None
    tone_slices = []

    for spec in CAM_SPECS:
        mod_path = vendor_dir / spec["file"]
        b, nodes = parse_sensormodule(mod_path)
        if spec["cam_id"] == 3:
            tele_cache = (b, nodes)
        sdoff = nodes[2][4]

        _, init_nid = struct.unpack_from("<II", b, sdoff + 0x208)
        iw = struct.unpack_from("<4I", b, nodes[init_nid][4])
        init_regs = decode_reg_array(b, nodes, iw[1], iw[2])

        on_cnt, on_nid = struct.unpack_from("<II", b, sdoff + 0x1B8)
        off_cnt, off_nid = struct.unpack_from("<II", b, sdoff + 0x1C0)
        ghon_cnt, ghon_nid = struct.unpack_from("<II", b, sdoff + 0x1C8)
        ghoff_cnt, ghoff_nid = struct.unpack_from("<II", b, sdoff + 0x1D0)

        on_regs = decode_reg_array(b, nodes, on_cnt, on_nid)
        off_regs = decode_reg_array(b, nodes, off_cnt, off_nid)
        ghon_regs = decode_reg_array(b, nodes, ghon_cnt, ghon_nid)
        ghoff_regs = decode_reg_array(b, nodes, ghoff_cnt, ghoff_nid)

        s_init = append_regs(init_regs)
        s_on = append_regs(on_regs)
        s_off = append_regs(off_regs)
        s_ghon = append_regs(ghon_regs)
        s_ghoff = append_regs(ghoff_regs)

        res_nid = struct.unpack_from("<I", b, sdoff + 0x118)[0]
        rw = struct.unpack_from("<4I", b, nodes[res_nid][4])
        rcnt, rdata_nid = rw[2], rw[3]
        rdoff, rdsz = nodes[rdata_nid][4], nodes[rdata_nid][5]
        stride = rdsz // rcnt

        mode_entries = bytearray()
        mode_summary = []
        chosen = spec["modes"]
        if len(chosen) > MAX_MODES:
            raise ValueError(f"Too many modes for {spec['name']}: {len(chosen)}")

        for m in chosen:
            if m >= rcnt:
                raise ValueError(f"Mode {m} out of range ({rcnt}) for {spec['name']}")
            moff = rdoff + m * stride
            mw = struct.unpack_from("<66I", b, moff)
            sw = struct.unpack_from("<10I", b, nodes[mw[8]][4])
            fps = struct.unpack_from("<d", b, moff + 20 * 4)[0]
            dt, width, height, bpp = sw[2], sw[5], sw[6], sw[7]
            llp, fll, pclk, lanes, settle, cphy = mw[11], mw[12], mw[17], mw[24], mw[27], mw[28]
            rscnt, rsnid, deskew = mw[31], mw[32], mw[63]
            mregs = decode_reg_array(b, nodes, rscnt, rsnid)
            s_mregs = append_regs(mregs)
            mode_entries.extend(struct.pack(
                "<HHHHHHBBBBHBBIII",
                m, width, height, int(round(fps * 10.0)), llp, fll,
                dt, bpp, lanes, 1 if cphy else 0,
                settle, 1 if deskew else 0, 0,
                pclk, s_mregs[0], s_mregs[1],
            ))
            mode_summary.append({
                "orig_idx": m, "w": width, "h": height, "dt": hex(dt), "bpp": bpp,
                "fps": round(fps, 1), "lanes": lanes, "cphy": bool(cphy),
                "settle": settle, "deskew": bool(deskew), "regs": len(mregs),
            })

        for _ in range(MAX_MODES - len(chosen)):
            mode_entries.extend(bytes(32))

        cam_blocks.extend(struct.pack(
            "<BBBBHHHH10I",
            spec["cam_id"], spec["phy_idx"], spec["addr7"], spec["bayer"],
            spec["chip_id_reg"], spec["chip_id_expect"], spec["lane_assign"], len(chosen),
            s_init[0], s_init[1],
            s_on[0], s_on[1],
            s_off[0], s_off[1],
            s_ghon[0], s_ghon[1],
            s_ghoff[0], s_ghoff[1],
        ))
        cam_blocks.extend(mode_entries)
        lut = extract_tone_lut(vendor_dir / spec["tuned"])
        tone_slices.append(append_u16s(lut))
        summary["cameras"].append({
            "cam_id": spec["cam_id"],
            "name": spec["name"],
            "init_regs": len(init_regs),
            "stream_on_regs": len(on_regs),
            "stream_off_regs": len(off_regs),
            "tone_lut_len": len(lut),
            "modes": mode_summary,
        })

    ois_info = extract_tele_ois(vendor_dir, tele_cache[0], tele_cache[1]) if tele_cache else None
    if ois_info:
        s_prog = append_bytes(ois_info["prog"])
        s_coeff = append_bytes(ois_info["coeff"])
        s_mem = append_bytes(ois_info["mem"])
        s_fwinit = append_ois_ops(ois_info["fw_init"])
        s_calib = append_ois_ops(ois_info["calib"])
        s_gyro = append_ois_ops(ois_info["gyro"])
        s_post = append_ois_ops(ois_info["post_init"])
        s_active = append_ois_ops(ois_info["active"])
        s_sleep = append_ois_ops(ois_info["sleep"])
        ois_hdr = struct.pack(
            "<BBHHH18I",
            ois_info["bus_id"], ois_info["addr7"],
            ois_info["prog_addr"], ois_info["coeff_addr"], ois_info["mem_addr"],
            s_prog[0], s_prog[1], s_coeff[0], s_coeff[1], s_mem[0], s_mem[1],
            s_fwinit[0], s_fwinit[1], s_calib[0], s_calib[1], s_gyro[0], s_gyro[1],
            s_post[0], s_post[1], s_active[0], s_active[1], s_sleep[0], s_sleep[1],
        )
        summary["tele_ois"] = {
            "prog_bytes": len(ois_info["prog"]),
            "coeff_bytes": len(ois_info["coeff"]),
            "mem_bytes": len(ois_info["mem"]),
            "ops": {
                "fw_init": len(ois_info["fw_init"]),
                "calib": len(ois_info["calib"]),
                "gyro": len(ois_info["gyro"]),
                "post_init": len(ois_info["post_init"]),
                "active": len(ois_info["active"]),
                "sleep": len(ois_info["sleep"]),
            },
        }
    else:
        ois_hdr = bytes(80)
        summary["tele_ois"] = None

    body = bytearray()
    for off, cnt in phy_slices:
        body.extend(struct.pack("<II", off, cnt))
    body.extend(cam_blocks)
    body.extend(ois_hdr)
    for off, cnt in tone_slices:
        body.extend(struct.pack("<II", off, cnt))
    body.extend(payload)

    total_bytes = 16 + len(body)
    assert header_size + len(payload) == total_bytes
    crc = zlib.crc32(body) & 0xFFFFFFFF

    blob = struct.pack("<IIII", HCAM_MAGIC, HCAM_VERSION, total_bytes, crc) + bytes(body)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)
    summary["total_bytes"] = total_bytes
    summary["crc32"] = f"0x{crc:08x}"
    summary["sha256"] = hashlib.sha256(blob).hexdigest()
    print(json.dumps(summary, indent=2))


def append_cam_tbl(kernel: bytes, tbl: bytes):
    def require(ok, msg):
        if not ok:
            raise ValueError(msg)

    require(len(tbl) >= 1144 and len(tbl) <= 2 * 1024 * 1024, f"Invalid __CAM_TBL length: {len(tbl)}")
    magic, ver, total_bytes, crc = struct.unpack_from("<IIII", tbl, 0)
    require(magic == HCAM_MAGIC and ver == HCAM_VERSION, f"Invalid HCAM header: magic=0x{magic:x} ver={ver}")
    require(total_bytes == len(tbl), f"HCAM length mismatch: {total_bytes} != {len(tbl)}")
    actual_crc = zlib.crc32(tbl[16:]) & 0xFFFFFFFF
    require(actual_crc == crc, f"HCAM CRC32 mismatch: 0x{actual_crc:08x} != 0x{crc:08x}")

    require(len(kernel) >= 32, "Truncated kernel")
    kmagic, cpu, subtype, kind, count, size, _, _ = struct.unpack_from("<8I", kernel)
    require((kmagic, cpu) == (0xFEEDFACF, 0x100000C) and subtype in (0, 2) and kind in (2, 12),
            "Expected ARM64 executable or fileset")
    require(0 < count < 512 and size <= len(kernel) - 32, "Invalid Mach-O commands")
    require(b"HOUJI-CAM: __CAM_TBL mapped read-only" in kernel,
            "Kernel does not contain Houji Camera __CAM_TBL segment loader")

    end = 32 + size
    require(end + 72 <= len(kernel) and not any(kernel[end:end + 72]),
            "No zero header space for __CAM_TBL segment")
    at = 32
    segments = []
    first_data = len(kernel)
    for _ in range(count):
        require(at + 8 <= end, "Truncated load command")
        command, length = struct.unpack_from("<II", kernel, at)
        require(length >= 8 and not length % 8 and length <= end - at, "Invalid load command")
        if command == 0x1D:
            raise ValueError("Signed kernel must not be modified")
        if command == 0x19:
            require(length >= 72, "Truncated segment")
            _, _, name, va, vm, off, amount, maximum, initial, sections, flags = struct.unpack_from(
                "<II16sQQQQiiII", kernel, at)
            require(name.rstrip(b"\0") != b"__CAM_TBL", "__CAM_TBL segment already present")
            require(length == 72 + 80 * sections, "Invalid section table")
            require(off <= len(kernel) and amount <= len(kernel) - off, "Segment file bounds")
            if vm:
                require(amount <= vm and va <= 2**64 - vm, "Segment virtual bounds")
                for start, stop in segments:
                    require(va >= stop or va + vm <= start, "Overlapping kernel segments")
                segments.append((va, va + vm))
                if off:
                    first_data = min(first_data, off)
            for i in range(sections):
                sec = at + 72 + i * 80
                secsize = struct.unpack_from("<Q", kernel, sec + 40)[0]
                secoff = struct.unpack_from("<I", kernel, sec + 48)[0]
                if secsize and secoff:
                    first_data = min(first_data, secoff)
        at += length
    require(at == end and segments and end + 72 <= first_data, "Header padding overlaps a section")
    align = lambda n: (n + 0x3FFF) & ~0x3FFF
    va, offset, vm = align(max(stop for _, stop in segments)), align(len(kernel)), align(len(tbl))
    require(va + vm < 2**64 and va + vm - (min(x for x, _ in segments) & ~0x1FFFFFF) <= 0x20000000 - 0x200000,
            "Tables exceed the bounded loader image window")

    output = bytearray(kernel)
    output[end:end + 72] = struct.pack(
        "<II16sQQQQiiII", 0x19, 72, b"__CAM_TBL", va, vm, offset, len(tbl), 1, 1, 0, 0
    )
    struct.pack_into("<II", output, 16, count + 1, size + 72)
    output.extend(bytes(offset - len(output)))
    output.extend(tbl)
    return bytes(output), {
        "segment": "__CAM_TBL",
        "virtual_address": hex(va),
        "virtual_bytes": vm,
        "file_offset": offset,
        "bytes": len(tbl),
        "crc32": f"0x{crc:08x}",
        "sha256": hashlib.sha256(tbl).hexdigest(),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    sub = p.add_subparsers(dest="cmd", required=True)

    pc = sub.add_parser("compile", help="Compile local vendor tables into HCAM binary")
    pc.add_argument("--vendor-dir", type=Path, required=True)
    pc.add_argument("--out", type=Path, required=True)

    pe = sub.add_parser("embed", help="Embed HCAM binary as __CAM_TBL Mach-O segment")
    pe.add_argument("--kernel", type=Path, required=True)
    pe.add_argument("--tables", type=Path, required=True)
    pe.add_argument("--out", type=Path, required=True)

    a = p.parse_args()
    if a.cmd == "compile":
        compile_tables(a.vendor_dir, a.out)
    else:
        if a.out.exists():
            a.out.unlink()
        kernel = a.kernel.read_bytes()
        tbl = a.tables.read_bytes()
        output, info = append_cam_tbl(kernel, tbl)
        a.out.parent.mkdir(parents=True, exist_ok=True)
        a.out.write_bytes(output)
        meta = {
            "input_sha256": hashlib.sha256(kernel).hexdigest(),
            "output_sha256": hashlib.sha256(output).hexdigest(),
            "bytes": len(output),
            "camera_tables": info,
        }
        a.out.with_suffix(".cam.json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
        print(json.dumps(meta, indent=2))


if __name__ == "__main__":
    main()
