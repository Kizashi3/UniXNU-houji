#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cleanroom Type0 Bluetooth capability adapter patcher for iOS 18.6.2 (22G100) bluetoothd.

Reads a locally supplied stock iOS 18.6.2 (22G100) arm64e /usr/sbin/bluetoothd binary,
verifies its exact SHA-256, UUID, USERLAND24 chained fixups, and every patched
instruction word (fail-closed), routes vendor initialization through standard Type0
(zero Broadcom VSCs), fixes H4 pre-stop teardown and BLE random address ordering,
wires the HoujiBtType0.dylib capability publisher for BT 5.0/5.4 extended scan and
extended advertising, and optionally emits the matching private C layout header.

Derived in cleanroom form from QcaBluetooth's Type0 architecture; no Apple binary
or proprietary firmware is stored in this repository.
"""

import argparse
import hashlib
import json
import struct
import uuid
from pathlib import Path

ORIGINAL_SHA256 = "646fb2538d86acbf8cf00e97e5093ecf39a55443d2984934a851edfcd675cc55"
ORIGINAL_UUID = "66A04CDE-599C-318C-AE20-804E2538F386"
ORIGINAL_UUID_BYTES = (
    0x66, 0xA0, 0x4C, 0xDE, 0x59, 0x9C, 0x31, 0x8C,
    0xAE, 0x20, 0x80, 0x4E, 0x25, 0x38, 0xF3, 0x86,
)

BASE = 0x100000000
CAVE = 0x1009D3840
CAVE_END = 0x1009D4000

DESCRIPTORS = 0x100A3C578
DESCRIPTOR_COUNT = 0x111
SUPPORT_TABLE = 0x100A5F498
SUPPORT_BYTES = 64
LE_FEATURES = 0x100A5F424

CONTROLLER_THUNK = 0x100352210
CONTROLLER_INIT = 0x1003515DC
UNKNOWN_PRODUCT_CHECK = 0x1003AB840

HOST_BUFFER_STATUS = 0x1001D9630
HOST_FLOW_UNSUPPORTED = 0x1001D9668
ERRONEOUS_STATUS = 0x1001D9724

ADDRESS_REFRESH = 0x100268058
ADDRESS_REFRESH_TARGET = 0x1002670D4
ADV_ADDRESS_CACHED = 0x10024D688
ADDRESS_FALLBACK = 0x1002683D4
ADDRESS_FINISH = 0x10026825C
ADDRESS_RETURN = 0x100268270
COMMAND_SUBMIT = 0x100031FB8
SET_RANDOM_ADDRESS = 0xA5

REGISTER = 0x100239610
REGISTERED_CHIP = 0x100A3DFDC
REGISTERED_CONTEXT = 0x100A4A7C0

VENDOR_INIT = 0x1002394B8
VENDOR_INIT_SITE = 0x1002394D8
VENDOR_INIT_EPILOGUE = 0x1002395E8
VENDOR_CHIP = 0x100A49D60
VENDOR_OPS = 0x100A49E70
VENDOR_OPS_BYTES = 0x948
VENDOR_HOOKS = (0x100A49690, 0x100A496B8, 0x100A49340, 0x100A4A7B8)

# (entry, patch_site, epilogue, expected_sub_word)
CALLBACKS = (
    (0x10023980C, 0x100239830, 0x100239918, 0x51000509),  # sub w9, w8, #1
    (0x100239934, 0x100239958, 0x1002399FC, 0x51000509),  # sub w9, w8, #1
    (0x100239A18, 0x100239A3C, 0x100239AAC, 0x51000508),  # sub w8, w8, #1
)

OPTIONAL_STEP = 0x1001D89D4
CHAIN_NEXT = 0x1002997D0
CHAIN_CONTEXT = 0x100A492D8

MODEL_GETTER = 0x100007FD4
MODEL_VTABLE = 0x1009E6DB0
MODEL_CAPABILITIES = dict(
    ext_adv=0x7C0,
    periodic_adv=0x7C8,
    periodic_sync=0x7D0,
    past_sender=0x7D8,
    past_recipient=0x7E0,
    ext_scan=0x848,
    enhanced_connection=0x850,
    spec_adv=0x860,
    coded_phy=0x900,
    phy_2m=0x910,
    adv_sets=0xD50,
)

H4_PRESTOP = 0x1001B29F4
TRANSPORT = 0x100A3C4E8
H4_TABLE = 0x100A3BD40

NATIVE_STATE = 0x100A63F80
NATIVE_STATE_BYTES = 128
NATIVE_DYLIB = b"/usr/lib/HoujiBtType0.dylib"

LE_FEATURES_CB = (0, 0x1001D8F44, 0x1001D9040, 0x1001D9050, 1, 0xD10143FF)

ADV_START = 0x10067E260
ADV_START_DISPLACED = 0xD101C3FF  # sub sp, sp, #0x70
ADV_MODE = 0x88
ADV_CAPACITY = 5  # 0x10024affc: 7-byte records, memset_s bound 35 (0x23)

CAP_OFFSETS = {
    name: 16 + index
    for index, name in enumerate(MODEL_CAPABILITIES)
    if name != "adv_sets"
}
CAP_OFFSETS["adv_sets"] = 28

NATIVE_BINDINGS = dict(
    STATE=NATIVE_STATE,
    STATE_BYTES=NATIVE_STATE_BYTES,
    DESCRIPTORS=DESCRIPTORS,
    DESCRIPTOR_COUNT=DESCRIPTOR_COUNT,
    SUPPORT_TABLE=SUPPORT_TABLE,
    SUPPORT_BYTES=SUPPORT_BYTES,
    LE_FEATURES=LE_FEATURES,
    SUBMIT=COMMAND_SUBMIT,
    ADVANCE=0x1001D607C,
    CHAIN_FAIL=0x100299854,
    CHAIN_CONTEXT=CHAIN_CONTEXT,
    INIT_SUBMIT_FLAG=0x100A5F47C,
    MODEL=MODEL_GETTER,
    SET_EXT_ADV=0x10024B7F8,
    SET_SPEC_ADV=0x10024B7EC,
    SET_ADV_HANDLES=0x10024B814,
    SET_ENH_CONNECTION=0x10025C8CC,
    SET_EXT_SCAN=0x1002706E4,
    SET_EXT_SCAN_HCI=0x10027068C,
    SET_CODED_SCAN=0x1002707CC,
    SET_PERIODIC_ADV=0x10024CE04,
    SET_PERIODIC_SYNC=0x100150AC8,
    CACHE_EXT_ADV=0x100A57068,
    CACHE_EXT_SCAN=0x100A57058,
    CACHE_SPEC_ADV=0x100A571D0,
    CACHE_ENH_CONNECTION=0x100A571E0,
    CACHE_PERIODIC_ADV=0x100A57078,
    CACHE_PERIODIC_SYNC=0x100A57088,
    CACHE_PAST_SEND=0x100A57098,
    CACHE_PAST_RECV=0x100A570A8,
    CACHE_CODED_PHY=0x100A57188,
    CACHE_PHY_2M=0x100A3E518,
    LEGACY_STEP=0x10088E496,
    ALL_STEP=0x10088E496,
    MODEL_MULTIPLE_ADV=0xA0,
    ADV_MODE=ADV_MODE,
    ADV_CAPACITY=ADV_CAPACITY,
    ID_ADV_SETS=0xD1,
)

BZERO = 0x1007CC360
PACIBSP = 0xD503237F
RET = 0xD65F03C0
NOP = 0xD503201F


def relative(pc: int, target: int, bits: int) -> int:
    delta = target - pc
    if delta % 4 or not -(1 << (bits + 1)) <= delta < (1 << (bits + 1)):
        raise ValueError(f"branch outside aligned range: {pc:#x} -> {target:#x}")
    return (delta // 4) & ((1 << bits) - 1)


def branch(pc: int, target: int, link: bool = False) -> int:
    return (0x94000000 if link else 0x14000000) | relative(pc, target, 26)


def cbnz(pc: int, reg: int, target: int) -> int:
    return 0x35000000 | (relative(pc, target, 19) << 5) | reg


def adrp(pc: int, reg: int, target: int) -> int:
    pages = ((target & ~4095) - (pc & ~4095)) >> 12
    if not -(1 << 20) <= pages < (1 << 20):
        raise ValueError(f"ADRP outside range: {pc:#x} -> {target:#x}")
    pages &= (1 << 21) - 1
    return 0x90000000 | ((pages & 3) << 29) | ((pages >> 2) << 5) | reg


def add(reg: int, source: int, value: int) -> int:
    if not 0 <= value < 4096:
        raise ValueError(f"ADD immediate outside range: {value}")
    return 0x91000000 | (value << 10) | (source << 5) | reg


def memory(op: int, reg: int, base: int, offset: int, scale: int) -> int:
    if offset % scale or not 0 <= offset // scale < 4096:
        raise ValueError(f"load/store offset outside range: {offset} (scale {scale})")
    return op | ((offset // scale) << 10) | (base << 5) | reg


def mov_w(reg: int, value: int) -> int:
    if not 0 <= value <= 65535:
        raise ValueError(f"MOV immediate outside range: {value}")
    return 0x52800000 | (value << 5) | reg


class MachOImage:
    def __init__(self, path: Path):
        raw = Path(path).read_bytes()
        if raw[:4] != b"\xcf\xfa\xed\xfe":
            raise ValueError("requires a thin 64-bit little-endian Mach-O")
        _, self.cpu, self.subtype, _, ncmds, sizeofcmds, _, _ = struct.unpack_from("<8I", raw)
        self.segments = []
        self.sections = []
        self.uuid = None
        self.load_commands_end = 32 + sizeofcmds
        symtab = None
        indirect = None
        at = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", raw, at)
            if size < 8 or at + size > len(raw):
                raise ValueError("invalid load command")
            if cmd == 0x19:  # LC_SEGMENT_64
                name, va, vs, off, fs, _, _, nsects, _ = struct.unpack_from("<16sQQQQIIII", raw, at + 8)
                self.segments.append((name.rstrip(b"\0").decode(), va, vs, off, fs))
                for i in range(nsects):
                    sname, seg, addr, nbytes, offset = struct.unpack_from("<16s16sQQI", raw, at + 72 + i * 80)
                    flags, r1, r2 = struct.unpack_from("<III", raw, at + 72 + i * 80 + 64)
                    self.sections.append(
                        dict(
                            name=sname.rstrip(b"\0").decode(),
                            segment=seg.rstrip(b"\0").decode(),
                            address=addr,
                            size=nbytes,
                            offset=offset,
                            flags=flags,
                            reserved1=r1,
                            reserved2=r2,
                        )
                    )
            elif cmd == 0x1B:  # LC_UUID
                self.uuid = str(uuid.UUID(bytes=raw[at + 8 : at + 24])).upper()
            elif cmd == 0x2:  # LC_SYMTAB
                symtab = struct.unpack_from("<4I", raw, at + 8)
            elif cmd == 0xB:  # LC_DYSYMTAB
                indirect = struct.unpack_from("<II", raw, at + 56)
            at += size
        self.base = next(va for name, va, _, _, _ in self.segments if name == "__TEXT")
        self.stubs = {}
        if symtab and indirect:
            symoff, nsyms, stroff, strsize = symtab
            inoff, incount = indirect
            for sec in self.sections:
                if (sec["flags"] & 0xFF) != 8 or not sec["reserved2"]:
                    continue
                for i in range(sec["size"] // sec["reserved2"]):
                    idx = sec["reserved1"] + i
                    if idx >= incount:
                        raise ValueError("indirect symbol index outside table")
                    sym_idx = struct.unpack_from("<I", raw, inoff + idx * 4)[0]
                    if sym_idx & 0xC0000000:
                        continue
                    if sym_idx >= nsyms:
                        raise ValueError("symbol index outside table")
                    strx = struct.unpack_from("<I", raw, symoff + sym_idx * 16)[0]
                    if strx >= strsize:
                        raise ValueError("symbol string outside table")
                    end = raw.index(0, stroff + strx, stroff + strsize)
                    self.stubs[raw[stroff + strx : end].decode()] = sec["address"] + i * sec["reserved2"]
        self.original = raw
        self.data = bytearray(raw)

    def offset(self, address: int) -> int:
        for _, va, _, off, fs in self.segments:
            if va <= address < va + fs:
                return off + address - va
        raise ValueError(f"unbacked virtual address: {address:#x}")

    def word(self, address: int) -> int:
        return struct.unpack_from("<I", self.data, self.offset(address))[0]


class HoujiBt22G100Patcher(MachOImage):
    def __init__(self, path: Path):
        super().__init__(path)
        actual_sha = hashlib.sha256(self.original).hexdigest()
        if actual_sha != ORIGINAL_SHA256:
            raise ValueError(
                f"bluetoothd SHA-256 mismatch: got {actual_sha}, expected {ORIGINAL_SHA256} (iOS 18.6.2 22G100)"
            )
        if self.uuid != ORIGINAL_UUID or self.subtype != 0x80000002:
            raise ValueError(f"bluetoothd UUID ({self.uuid}) or arm64e subtype ({self.subtype:#x}) differs")
        self.cursor = CAVE
        self.patches = []
        self.entries = {}
        self.fixups = self._chained_fixups()

        start, end = self.offset(CAVE), self.offset(CAVE_END - 1) + 1
        if any(self.data[start:end]):
            raise ValueError("executable cave tail is occupied")
        for sec in self.sections:
            if max(CAVE, sec["address"]) < min(CAVE_END, sec["address"] + sec["size"]):
                raise ValueError(f"executable cave overlaps section {sec['segment']},{sec['name']}")
        text = next(s for s in self.segments if s[0] == "__TEXT")
        if CAVE_END > text[1] + text[4]:
            raise ValueError("executable cave is not file-backed __TEXT")
        if self.stubs.get("_bzero") != BZERO:
            raise ValueError(f"_bzero stub differs: {self.stubs.get('_bzero')}")

    def _chained_fixups(self) -> dict[int, int]:
        at = 32
        payload = None
        ncmds = struct.unpack_from("<I", self.data, 16)[0]
        for _ in range(ncmds):
            cmd, size = struct.unpack_from("<II", self.data, at)
            if cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
                payload, length = struct.unpack_from("<II", self.data, at + 8)
                if payload + length > len(self.data):
                    raise ValueError("chained fixups extend beyond image")
            at += size
        if payload is None:
            raise ValueError("image has no LC_DYLD_CHAINED_FIXUPS")
        version, starts_off = struct.unpack_from("<II", self.data, payload)
        if version != 0:
            raise ValueError(f"unsupported chained fixups version {version}")
        starts = payload + starts_off
        seg_count = struct.unpack_from("<I", self.data, starts)[0]
        if seg_count != len(self.segments):
            raise ValueError("chained fixup segment count differs")
        result = {}
        for idx, seg in enumerate(self.segments):
            delta = struct.unpack_from("<I", self.data, starts + 4 + idx * 4)[0]
            if not delta:
                continue
            hdr = starts + delta
            size, page_size, form, seg_off, _, page_count = struct.unpack_from("<IHHQIH", self.data, hdr)
            if form != 12 or page_size != 16384 or size < 22 + page_count * 2:
                raise ValueError(f"unexpected chained fixup format form={form} page_size={page_size}")
            if self.base + seg_off != seg[1]:
                raise ValueError("chained fixup segment address differs")
            for page in range(page_count):
                first = struct.unpack_from("<H", self.data, hdr + 22 + page * 2)[0]
                if first == 0xFFFF:
                    continue
                if (first & 0x8000) or first >= page_size:
                    raise ValueError("unsupported multi-start chained fixup page")
                page_va = self.base + seg_off + page * page_size
                va = page_va + first
                while True:
                    if va in result or va + 8 > page_va + page_size:
                        raise ValueError("chained fixup chain crosses page boundary")
                    raw = struct.unpack_from("<Q", self.data, self.offset(va))[0]
                    result[va] = raw
                    step = (raw >> 51) & 0x7FF
                    if not step:
                        break
                    va += step * 8
        return result

    def capability_slots(self) -> dict[str, dict]:
        result = {}
        for name, slot in MODEL_CAPABILITIES.items():
            va = MODEL_VTABLE + slot
            raw = self.fixups.get(va)
            if raw is None or (raw >> 62) != 2 or ((raw >> 49) & 3) != 0:
                raise ValueError(f"{name} @ {va:#x} is not an authenticated IA USERLAND24 rebase")
            result[name] = dict(
                slot=hex(slot),
                address=hex(va),
                target=hex(self.base + (raw & 0xFFFFFFFF)),
                diversity=hex((raw >> 32) & 0xFFFF),
                address_diversity=bool((raw >> 48) & 1),
            )
        return result

    def put(self, va: int, words: list[int], expected: list[int] | None = None) -> None:
        if expected is not None:
            actual = [self.word(va + 4 * n) for n in range(len(expected))]
            if actual != expected:
                raise ValueError(
                    f"instruction mismatch at {va:#x}: actual={[hex(w) for w in actual]} "
                    f"expected={[hex(w) for w in expected]}"
                )
        for n, w in enumerate(words):
            struct.pack_into("<I", self.data, self.offset(va + 4 * n), w)
        if expected is not None:
            self.patches.append(
                dict(
                    address=hex(va),
                    original=[hex(w) for w in expected],
                    patched=[hex(w) for w in words],
                )
            )

    def emit(self, name: str, words: list) -> int:
        start = self.cursor
        if start + 4 * len(words) > CAVE_END:
            raise ValueError(f"trampoline cave exhausted while emitting {name}")
        encoded = [w(start + 4 * n) if callable(w) else w for n, w in enumerate(words)]
        self.put(start, encoded)
        self.cursor += 4 * len(words)
        self.entries[name] = hex(start)
        return start

    def address_words(self, reg: int, address: int) -> list:
        return [lambda pc: adrp(pc, reg, address), add(reg, reg, address & 4095)]

    def descriptor(self, opcode: int) -> tuple[int, int]:
        matches = []
        for idx in range(DESCRIPTOR_COUNT):
            va = DESCRIPTORS + idx * 24
            op, bits = struct.unpack_from("<HH", self.data, self.offset(va) + 2)
            if op == opcode:
                matches.append((idx, bits))
        if len(matches) != 1:
            raise ValueError(f"opcode {opcode:#x} has no unique descriptor (matches={matches})")
        return matches[0]

    def vendor_routing(self):
        # 1. Force every product factory branch through chip_type = 0 (standard H4 Type0).
        entry = self.emit(
            "controller_type",
            [mov_w(1, 0), lambda pc: branch(pc, CONTROLLER_INIT)],
        )
        self.put(
            CONTROLLER_THUNK,
            [branch(CONTROLLER_THUNK, entry)],
            [branch(CONTROLLER_THUNK, CONTROLLER_INIT)],
        )

        # 2. Allow unrecognized product identity to fall through into the final constructor.
        self.put(UNKNOWN_PRODUCT_CHECK, [NOP], [0x340002A0])

        # 3. Host flow control & erroneous data reporting rejections are non-fatal.
        self.put(HOST_BUFFER_STATUS, [0xAA1F03E0], [0xAA1303E0])
        self.put(HOST_FLOW_UNSUPPORTED, [NOP], [0x540001C1])
        self.put(ERRONEOUS_STATUS, [0xAA1F03E0], [0xAA1303E0])

        # 4. Queue 0x2005 LE_Set_Random_Address ahead of per-set refresh so WCN7850 never
        #    rejects an interleaved extended scan enable with 0x12 Invalid Parameters.
        start = self.cursor
        skip = start + 8 * 4
        entry = self.emit(
            "address_first",
            [
                lambda pc: branch(pc, ADDRESS_REFRESH_TARGET, True),
                0x39400268,  # ldrb w8, [x19]
                lambda pc: 0x34000008 | (relative(pc, skip, 19) << 5),  # cbz w8, skip
                0x91000668,  # add x8, x19, #1
                0xF90003E8,  # str x8, [sp]
                0xAA1F03E1,  # mov x1, xzr
                mov_w(0, SET_RANDOM_ADDRESS),
                lambda pc: branch(pc, COMMAND_SUBMIT, True),
                lambda pc: branch(pc, ADDRESS_REFRESH + 4),
            ],
        )
        self.put(
            ADDRESS_REFRESH,
            [branch(ADDRESS_REFRESH, entry)],
            [branch(ADDRESS_REFRESH, ADDRESS_REFRESH_TARGET, True)],
        )

        # 5. Always send 0x2035 LE_Set_Advertising_Set_Random_Address (don't skip cached addr
        #    after a failed earlier 0x42 Unknown Advertising Identifier).
        self.put(ADV_ADDRESS_CACHED, [NOP], [0x54000320])

        # 6. Clear the address-refresh busy flag cleanly on the fallback return path.
        self.put(
            ADDRESS_FALLBACK,
            [branch(ADDRESS_FALLBACK, ADDRESS_FINISH)],
            [branch(ADDRESS_FALLBACK, ADDRESS_RETURN)],
        )

        # 7. Accept chip_type == 0 in chip registration (preserve 1..6000 for other types).
        start = self.cursor
        entry = self.emit(
            "registration",
            [
                lambda pc: cbnz(pc, 0, start + 8),
                lambda pc: branch(pc, REGISTER + 16),
                0x51000409,
                lambda pc: branch(pc, REGISTER + 4),
            ],
        )
        self.put(REGISTER, [branch(REGISTER, entry)], [0x51000409])

        # 8. In VENDOR_INIT (void), zero vendor ops table and all 4 vendor hooks for chip_type == 0,
        #    then return cleanly via VENDOR_INIT_EPILOGUE (0x1002395e8).
        start = self.cursor
        words = (
            [None]
            + self.address_words(0, VENDOR_OPS)
            + [mov_w(1, VENDOR_OPS_BYTES), lambda pc: branch(pc, BZERO, True)]
        )
        for hook in VENDOR_HOOKS:
            words.extend(
                [
                    lambda pc, a=hook: adrp(pc, 8, a),
                    memory(0xF9000000, 31, 8, hook & 4095, 8),
                ]
            )
        words.append(lambda pc: branch(pc, VENDOR_INIT_EPILOGUE))
        original_path = start + 4 * len(words)
        words[0] = lambda pc: cbnz(pc, 0, original_path)
        words.extend([0x51000408, lambda pc: branch(pc, VENDOR_INIT_SITE + 4)])
        entry = self.emit("vendor_init", words)
        self.put(VENDOR_INIT_SITE, [branch(VENDOR_INIT_SITE, entry)], [0x51000408])

        # 9. Allow all 3 vendor callback registrars to succeed as no-ops for chip_type == 0.
        for idx, (_, site, epilogue, sub_word) in enumerate(CALLBACKS):
            start = self.cursor
            entry = self.emit(
                f"callbacks_{idx}",
                [
                    lambda pc, t=start + 8: cbnz(pc, 8, t),
                    lambda pc, t=epilogue: branch(pc, t),
                    sub_word,
                    lambda pc, t=site + 4: branch(pc, t),
                ],
            )
            self.put(site, [branch(site, entry)], [sub_word])

        # 10. Skip optional 0x0c5b (Write_Default_Erroneous_Data_Reporting) cleanly when the
        #     controller's 0x1002 supported commands bitmap leaves octet 18 bit 3 unset.
        cid, bits = self.descriptor(0x0C5B)
        if (cid, bits) != (0x7C, 0x1208):
            raise ValueError(f"0x0c5b descriptor differs: cid={cid:#x} bits={bits:#x}")
        byte_idx, mask = bits >> 8, bits & 0xFF
        if byte_idx >= SUPPORT_BYTES or mask != 8:
            raise ValueError("0x0c5b support bit differs")
        sup_addr = SUPPORT_TABLE + byte_idx
        start = self.cursor
        entry = self.emit(
            "optional_0c5b",
            [
                lambda pc: adrp(pc, 16, sup_addr),
                memory(0x39400000, 16, 16, sup_addr & 4095, 1),
                lambda pc: 0x36180010 | (relative(pc, start + 20, 14) << 5),  # tbz w16, #3, skip
                0xD100C3FF,  # sub sp, sp, #0x30
                lambda pc: branch(pc, OPTIONAL_STEP + 8),
                lambda pc: adrp(pc, 8, CHAIN_CONTEXT),
                memory(0xF9400000, 0, 8, CHAIN_CONTEXT & 4095, 8),
                0xD50323FF,  # autibsp
                lambda pc: branch(pc, CHAIN_NEXT),
            ],
        )
        site = OPTIONAL_STEP + 4
        if self.word(OPTIONAL_STEP) != PACIBSP:
            raise ValueError("OPTIONAL_STEP prologue differs")
        self.put(site, [branch(site, entry)], [0xD100C3FF])
        return self

    def h4_shutdown(self):
        # Stock pre-stop dereferences +0x60 on H4 (type 1), which is NULL in H4_TABLE.
        if self.word(H4_TABLE) != 1 or struct.unpack_from("<Q", self.data, self.offset(H4_TABLE) + 0x60)[0] != 0:
            raise ValueError("H4_TABLE header or empty +0x60 slot differs")
        expected = [
            adrp(H4_PRESTOP, 8, TRANSPORT),
            memory(0xF9400000, 8, 8, TRANSPORT & 4095, 8),
            memory(0xB9400000, 9, 8, 0, 4),
        ]
        if [self.word(H4_PRESTOP + i * 4) for i in range(3)] != expected:
            raise ValueError("H4_PRESTOP transport lookup differs")
        start = self.cursor
        entry = self.emit(
            "h4_prestop",
            [
                lambda pc: adrp(pc, 8, TRANSPORT),
                expected[1],
                expected[2],
                0x7100053F,  # cmp w9, #1
                lambda pc: 0x54000001 | (relative(pc, start + 24, 19) << 5),  # b.ne continue
                RET,
                lambda pc: branch(pc, H4_PRESTOP + 12),
            ],
        )
        self.put(H4_PRESTOP, [branch(H4_PRESTOP, entry)], expected[:1])
        return self

    def capability_adapter(self):
        # Verify NATIVE_STATE lies inside __DATA zero-fill tail outside any section.
        data_seg = next(s for s in self.segments if s[0] == "__DATA")
        if not (data_seg[1] <= NATIVE_STATE and NATIVE_STATE + NATIVE_STATE_BYTES <= data_seg[1] + data_seg[2]):
            raise ValueError("NATIVE_STATE outside writable __DATA")
        for sec in self.sections:
            if max(NATIVE_STATE, sec["address"]) < min(
                NATIVE_STATE + NATIVE_STATE_BYTES, sec["address"] + sec["size"]
            ):
                raise ValueError(f"NATIVE_STATE overlaps section {sec['segment']},{sec['name']}")

        self.capability_slots()  # validate all 11 authenticated IA USERLAND24 rebases
        for name, slot in MODEL_CAPABILITIES.items():
            addr = NATIVE_STATE + CAP_OFFSETS[name]
            op, scale = (0xB9400000, 4) if name == "adv_sets" else (0x39400000, 1)
            getter = self.emit(
                "get_" + name,
                [
                    0xD503245F,  # bti c
                    lambda pc, a=addr: adrp(pc, 8, a),
                    memory(op, 0, 8, addr & 4095, scale),
                    RET,
                ],
            )
            raw = self.fixups[MODEL_VTABLE + slot]
            new_raw = (raw & 0xFFFFFFFF00000000) | (getter - self.base)
            self.put(
                MODEL_VTABLE + slot,
                [new_raw & 0xFFFFFFFF, new_raw >> 32],
                [raw & 0xFFFFFFFF, raw >> 32],
            )

        # Publisher trampoline calling state()->publish via blraaz x16.
        publisher = self.emit(
            "publish",
            [
                PACIBSP,
                0xA9BF7BFD,  # stp x29, x30, [sp, #-16]!
                0x910003FD,  # mov x29, sp
                lambda pc: adrp(pc, 16, NATIVE_STATE),
                memory(0xF9400000, 16, 16, NATIVE_STATE & 4095, 8),
                0xD63F0A1F,  # blraaz x16
                0xA8C17BFD,  # ldp x29, x30, [sp], #16
                0xD65F0FFF,  # retab
            ],
        )

        # Hook initCmdReadLeLocalSupportedFeaturesCB to publish capabilities before advancing.
        kind, cb_entry, tail, epilogue, param_reg, displaced = LE_FEATURES_CB
        if self.word(cb_entry) != PACIBSP or self.word(cb_entry + 4) != displaced:
            raise ValueError("LE_FEATURES callback prologue differs")
        capture = self.emit(
            f"features_{kind}",
            [
                lambda pc: adrp(pc, 8, NATIVE_STATE),
                memory(0xB9000000, 0, 8, (NATIVE_STATE & 4095) + 64, 4),
                mov_w(9, kind),
                memory(0xB9000000, 9, 8, (NATIVE_STATE & 4095) + 68, 4),
                memory(0xF9000000, param_reg, 8, (NATIVE_STATE & 4095) + 72, 8),
                displaced,
                lambda pc: branch(pc, cb_entry + 8),
            ],
        )
        self.put(cb_entry + 4, [branch(cb_entry + 4, capture)], [displaced])
        step_name = NATIVE_BINDINGS["LEGACY_STEP"]
        expected_tail = [
            adrp(tail, 1, step_name),
            add(1, 1, step_name & 4095),
            mov_w(0, 0),
            branch(tail + 12, NATIVE_BINDINGS["ADVANCE"], True),
        ]
        self.put(
            tail,
            [branch(tail, publisher, True), branch(tail + 4, epilogue), NOP, NOP],
            expected_tail,
        )

        # Hook broadcaster start to update advertising mode (+0x88) after capability probe.
        if self.word(ADV_START) != PACIBSP or self.word(ADV_START + 4) != ADV_START_DISPLACED:
            raise ValueError("ADV_START prologue differs")
        prepare = self.emit(
            "prepare_advertising",
            [
                0xA9BF7BE0,  # stp x0, x30, [sp, #-16]!
                lambda pc: adrp(pc, 16, NATIVE_STATE),
                memory(0xF9400000, 16, 16, (NATIVE_STATE & 4095) + 8, 8),
                0xD63F0A1F,  # blraaz x16
                0xA8C17BE0,  # ldp x0, x30, [sp], #16
                ADV_START_DISPLACED,
                lambda pc: branch(pc, ADV_START + 8),
            ],
        )
        self.put(ADV_START + 4, [branch(ADV_START + 4, prepare)], [ADV_START_DISPLACED])

        # Append LC_LOAD_DYLIB for /usr/lib/HoujiBtType0.dylib in header zero-padding.
        at = self.load_commands_end
        cmd_size = (24 + len(NATIVE_DYLIB) + 1 + 7) & ~7
        first_section = min(s["offset"] for s in self.sections if s["segment"] == "__TEXT")
        if at + cmd_size > first_section or any(self.data[at : at + cmd_size]):
            raise ValueError("no free load-command padding for LC_LOAD_DYLIB")
        lc = struct.pack("<6I", 0xC, cmd_size, 24, 2, 0x10000, 0x10000) + NATIVE_DYLIB
        words = list(struct.unpack("<" + "I" * (cmd_size // 4), lc.ljust(cmd_size, b"\0")))
        self.put(self.base + at, words, [0] * len(words))
        ncmds, sizeofcmds = struct.unpack_from("<II", self.data, 16)
        self.put(self.base + 16, [ncmds + 1, sizeofcmds + cmd_size], [ncmds, sizeofcmds])

        # Verify 0x203b descriptor matches ID_ADV_SETS.
        adv_cid, _ = self.descriptor(0x203B)
        if adv_cid != NATIVE_BINDINGS["ID_ADV_SETS"]:
            raise ValueError(f"0x203b cid mismatch: {adv_cid:#x}")

        self.entries["capability_state"] = hex(NATIVE_STATE)
        self.entries["library"] = NATIVE_DYLIB.decode()
        return self

    def report(self) -> dict:
        return dict(
            target="iOS-18.6.2-22G100",
            input_sha256=ORIGINAL_SHA256,
            input_uuid=self.uuid,
            output_sha256=hashlib.sha256(self.data).hexdigest(),
            cave_start=hex(CAVE),
            cave_end=hex(self.cursor),
            cave_used_bytes=self.cursor - CAVE,
            cave_total_bytes=CAVE_END - CAVE,
            entries=self.entries,
            patch_count=len(self.patches),
            capability_slots=self.capability_slots(),
        )


def layout_header() -> str:
    uuid_init = ", ".join(f"0x{b:02x}" for b in ORIGINAL_UUID_BYTES)
    lines = [
        "/* Generated by scripts/patch-22G100-bluetoothd.py; external Apple binary stays local. */",
        "#ifndef HOUJI_BT_22G100_LAYOUT_H",
        "#define HOUJI_BT_22G100_LAYOUT_H",
        "#include <stdint.h>",
        "#include <stddef.h>",
        f"#define QBT_NATIVE_UUID {{ {uuid_init} }}",
    ]
    for name, val in NATIVE_BINDINGS.items():
        lines.append(f"#define QBT_{name} 0x{val:x}ULL")
    lines += [
        "struct qbt_native_state {",
        "    void (*publish)(void);",
        "    void (*prepare)(void *);",
    ]
    for name in MODEL_CAPABILITIES:
        if name != "adv_sets":
            lines.append(f"    uint8_t {name};")
    lines += [
        "    uint8_t reserved[2];",
        "    uint32_t adv_sets;",
        "    uint8_t reserved_tail[32];",
        "    uint32_t status, kind;",
        "    uintptr_t parameters;",
        "};",
    ]
    for name, off in CAP_OFFSETS.items():
        lines.append(f'_Static_assert(offsetof(struct qbt_native_state, {name}) == {off}, "{name} ABI");')
    lines += [
        '_Static_assert(offsetof(struct qbt_native_state, status) == 64, "status ABI");',
        '_Static_assert(offsetof(struct qbt_native_state, parameters) == 72, "parameters ABI");',
        "#endif",
        "",
    ]
    return "\n".join(lines)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--input", type=Path, help="Local stock 22G100 bluetoothd binary")
    ap.add_argument("--output", type=Path, help="Output path for patched bluetoothd binary")
    ap.add_argument("--emit-header", type=Path, help="Output path for generated C layout header")
    ap.add_argument("--report", type=Path, help="Optional JSON audit report path")
    args = ap.parse_args()

    if args.emit_header:
        args.emit_header.parent.mkdir(parents=True, exist_ok=True)
        args.emit_header.write_text(layout_header())

    if args.input:
        patcher = HoujiBt22G100Patcher(args.input)
        patcher.vendor_routing().h4_shutdown().capability_adapter()
        rep = patcher.report()
        if args.output:
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_bytes(patcher.data)
            args.output.chmod(0o755)
        if args.report:
            args.report.parent.mkdir(parents=True, exist_ok=True)
            args.report.write_text(json.dumps(rep, indent=2) + "\n")
        print(json.dumps(rep, indent=2))
    elif not args.emit_header:
        ap.error("provide --input and/or --emit-header")


if __name__ == "__main__":
    main()
