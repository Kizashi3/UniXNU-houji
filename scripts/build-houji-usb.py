#!/usr/bin/env python3
"""Build Xiaomi 14 (houji, SM8650) iOS 18.6.2 (22G100 arm64e) USB DWC3 archive.

Binds:
  1. drivers/HoujiUsb/HoujiUsbDwc3.cpp -> real 22G100 AppleUSBXDCI
     (273 PAC-verified vtable slots from scripts/data/usb-xdci-22G100.json, bti c; b .original stubs).
  2. drivers/HoujiUsb/HoujiUsbProbe.cpp -> deferred kext loader & hardware probe thread.

Output:
  build/houji-usb/libHoujiUsb.a
  build/houji-usb/build-report.json
"""
import hashlib
import json
import os
from pathlib import Path
import struct
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import ARCH, TRIPLE, check_object  # noqa: E402

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or ROOT.parent / 'device')
OUT = ROOT / 'build/houji-usb'
OUT.mkdir(parents=True, exist_ok=True)


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(msg)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from('<5I', data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, 'arm64/arm64e Mach-O object')
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from('<2I', data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                sections.append({
                    'name': data[at:at + 16].rstrip(b'\0').decode(),
                    'va': va,
                    'size': length,
                    'fileoff': fileoff,
                    'command_offset': at,
                })
            segments.append({'sections': sections})
        offset += size
    return {'commands': commands, 'segments': segments}


def object_symbols(data):
    st = next(p for c, p, _ in macho(data)['commands'] if c == 2)
    sy, count, strings, _ = struct.unpack_from('<4I', data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from('<IBBHQ', data, sy + i * 16)
        found.append((data[strings + ix:data.index(b'\0', strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)['segments']:
        for sec in segment['sections']:
            if sec['va'] <= va < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', data, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', data, ro + i * 8)
                    if (bits >> 27) & 1 and ((bits >> 25) & 3) == 3 and (bits >> 28) == 11:
                        entries[sec['va'] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def compile_cpp(record, src, dst, extra=()):
    args = record['arguments']
    cmd = [args[0]]
    i = 1
    while i < len(args):
        value = args[i]
        if value == record['file']:
            cmd.append(str(src))
        elif value == '-o':
            cmd += ['-o', str(dst)]
            i += 1
        elif value in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif value in ('-MD', '-MMD', '-MP'):
            pass
        elif value == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif value.startswith('-O') and any(e.startswith('-O') for e in extra):
            pass
        elif not value.startswith('-W'):
            cmd.append(value)
        i += 1
    cmd += [
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
        '-Wno-sign-compare', '-Wno-sign-conversion', '-Wno-missing-field-initializers',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unknown-warning-option',
        '-Wno-overloaded-virtual', '-Wno-implicit-fallthrough',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        *extra,
    ]
    res = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (OUT / f'{Path(dst).stem}.log').write_text(res.stdout)
    if res.returncode:
        raise SystemExit(f'{Path(src).name} compile failed:\n' + res.stdout[-3500:])
    check_object(Path(dst).read_bytes(), Path(src).name)


def main():
    require(ARCH == 'arm64e', f'Expected arm64e kernel target, got {ARCH}')
    record = json.loads(
        (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json')
        .read_text().strip().rstrip(',')
    )
    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    _oc = shutil.which('llvm-objcopy')
    llvm = Path(_oc).parent if _oc else Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'

    abi_path = DEVICE / 'scripts/data/usb-xdci-22G100.json'
    abi = json.loads(abi_path.read_text())
    base_slots = int(abi.get('base_slots', 168))
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    pure_target = int(abi['pure_target'], 16)
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}
    ivars = abi['ivar_offsets']
    macros = abi['macros']
    methods = abi['methods']

    # 1. Generate OriginalUsbXdciABI.h for 22G100 AppleUSBXDCI (273 slots, 0x2440 bytes)
    macro_lines = []
    for slot_str, macro_name in sorted(macros.items(), key=lambda kv: int(kv[0])):
        m = methods[slot_str]
        macro_lines.append(f'#define {macro_name} {m["name"]}\n')

    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated from {abi_path.name} for iOS 18.6.2 (22G100 arm64e).
#pragma once
#include <IOKit/IOService.h>
#include <stdint.h>

static constexpr unsigned kXdciMapOffset           = {ivars['map']};
static constexpr unsigned kXdciVaOffset            = {ivars['va']};
static constexpr unsigned kXdciPeriodicUsageOffset = {ivars['periodic_usage']};
static constexpr unsigned kXdciParametersOffset    = {ivars['parameters']};

{''.join(macro_lines)}
class AppleUSBXDCI : public IOService {{
    OSDeclareAbstractStructors(AppleUSBXDCI)
    unsigned char originalPrivate[{abi['instance_size']} - sizeof(IOService)];
public:
    using IOService::callPlatformFunction;
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    IOReturn setProperties(OSObject *) override;
    bool willTerminate(IOService *, IOOptionBits) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
'''
    for i in range(base_slots, len(slots)):
        m = methods[str(i)]
        ret = m['returns']
        params = m['parameters']
        name = m['name']
        if i in pure:
            header += f'    virtual {ret} {name}({params}) = 0;\n'
        else:
            header += f'    virtual {ret} {name}({params});\n'
    header += f'''}};
static_assert(sizeof(AppleUSBXDCI) == {abi['instance_size']}, "22G100 AppleUSBXDCI instance size");
'''
    (OUT / 'OriginalUsbXdciABI.h').write_text(header)

    # 2. Compile HoujiUsbDwc3.cpp and audit every PAC-signed slot of QcomDwc3Xdci vtable
    usb_dir = DEVICE / 'drivers/HoujiUsb'
    batt_dir = DEVICE / 'drivers/NativeUfs/battery'
    dwc3_obj = OUT / 'HoujiUsbDwc3.o'
    compile_cpp(record, usb_dir / 'HoujiUsbDwc3.cpp', dwc3_obj,
                extra=('-Oz', '-I', str(OUT), '-I', str(usb_dir), '-I', str(batt_dir)))

    raw = dwc3_obj.read_bytes()
    syms = object_symbols(raw)
    compiled = object_vtable(raw, syms, '__ZTV12QcomDwc3Xdci', len(slots))
    require(all(compiled), f'Exact {len(slots)}-entry QcomDwc3Xdci vtable')
    for i, (name, word) in enumerate(compiled):
        got_div = (word >> 32) & 0xffff
        require(
            (word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (got_div == slots[i][1]),
            f'AppleUSBXDCI slot {i} ({name}) diversity mismatch: got {got_div:#x}, expected {slots[i][1]:#x}',
        )

    bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
    owned, native = [], []
    for i, (name, _) in enumerate(compiled):
        if name.startswith(('__ZN12QcomDwc3Xdci', '__ZNK12QcomDwc3Xdci')):
            owned.append(i)
        elif '12AppleUSBXDCI' in name:
            require(i not in pure, f'Unresolved pure slot {i} ({name})')
            require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide,
                    f'Address mismatch on {name}')
            bindings[name] = slots[i][0] + slide
        else:
            require(i < base_slots, f'Slot {i} ({name}) unexpectedly inherited above IOService')
            native.append(i)
    require(pure <= set(owned), f'Pure slots not all owned: missing {sorted(pure - set(owned))}')

    # Bind explicit super-calls into AppleUSBXDCI (e.g. AppleUSBXDCI::start, AppleUSBXDCI::XDCI_CONTROLLER_RESET)
    reset_name = methods['268']['name']
    SUPER_SLOTS = {
        '__ZN12AppleUSBXDCI5startEP9IOService': 86,
        f'__ZN12AppleUSBXDCI{len(reset_name)}{reset_name}Ev': 268,
    }
    undefined = {n for n, _, k in syms if k == 1 and '12AppleUSBXDCI' in n}
    for name in sorted(undefined - set(bindings)):
        if name in SUPER_SLOTS:
            bindings[name] = slots[SUPER_SLOTS[name]][0] + slide
    require(undefined <= set(bindings), 'Unbound AppleUSBXDCI imports: ' + ', '.join(sorted(undefined - set(bindings))))

    # 3. Emit bti c + b stubs and absolute address symbols
    DATA = {'__ZN12AppleUSBXDCI10gMetaClassE', '__ZTV12AppleUSBXDCI'}
    text, addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in DATA:
            addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / 'usb-original-bindings.S').write_text(text)
    (OUT / 'usb-original-addresses.S').write_text(addresses)
    for stem in ('usb-original-bindings', 'usb-original-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c',
             OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])

    # Strip __mod_init_func so QcomDwc3Nub/QcomDwc3Xdci register only after AppleUSBXDCI kext loads
    dwc3_late = OUT / 'HoujiUsbDwc3.late.o'
    run([llvm / 'llvm-objcopy',
         '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_HoujiUsbDwc3.cpp',
         dwc3_obj, dwc3_late])

    # 4. Compile HoujiUsbProbe.cpp + HoujiUsbRemote.c (BSD kpi_socket server) and archive libHoujiUsb.a
    probe_obj = OUT / 'HoujiUsbProbe.o'
    compile_cpp(record, usb_dir / 'HoujiUsbProbe.cpp', probe_obj, extra=('-Oz', '-I', str(usb_dir)))

    c_record = json.loads(
        (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/bsd_init.o.json')
        .read_text().strip().rstrip(',')
    )
    remote_obj = OUT / 'HoujiUsbRemote.o'
    compile_cpp(c_record, usb_dir / 'HoujiUsbRemote.c', remote_obj,
                extra=('-Oz', '-Wno-deprecated-declarations', '-I', str(usb_dir)))

    archive = OUT / 'libHoujiUsb.a'
    archive.unlink(missing_ok=True)
    objs = [dwc3_late, OUT / 'usb-original-bindings.o', OUT / 'usb-original-addresses.o', probe_obj, remote_obj]
    run(['xcrun', 'ar', 'rcs', archive, *objs])

    sources = [usb_dir / 'HoujiUsbDwc3.cpp', usb_dir / 'HoujiUsbProbe.cpp', usb_dir / 'HoujiUsbRemote.c',
               usb_dir / 'QcomEusb2Phy.h', usb_dir / 'QcomQmpUsb3.h', abi_path]
    (OUT / 'build-report.json').write_text(json.dumps({
        'source_sha256': {str(p.resolve()): sha(p) for p in sources},
        'generated_abi_sha256': sha(OUT / 'OriginalUsbXdciABI.h'),
        'kernelcache_sha256': abi['kernelcache_sha256'],
        'archive_sha256': sha(archive),
        'xdci_slots': len(slots),
        'xdci_owned_slots': owned,
        'xdci_pure_slots': sorted(pure),
        'xdci_bindings': len(bindings),
    }, indent=2) + '\n')
    print(f'HOUJI USB: {len(owned)} owned XDCI slots ({len(pure)} pure), {len(bindings)} bindings -> {archive.name}')


if __name__ == '__main__':
    main()
