#!/usr/bin/env python3
"""Build Xiaomi 14 (houji) iOS 18.6.2 (22G100 arm64e) Display + HID archive.

Binds:
  1. UniXNU/drivers/GopFramebuffer/NativeLegacyDisplay.cpp -> real 22G100 IOMobileFramebufferLegacy
     (368 PAC-verified slots from scripts/data/legacy-display-22G100.json, bti c; b .original stubs).
  2. UniXNU/drivers/GopFramebuffer/NativeGOPPresenter.cpp -> zero-copy GPU handoff presenter.
  3. drivers/HoujiDisplayHid/HoujiNativeTouch.cpp -> real 22G100 IOHIDDevice
     (207 PAC-verified slots from scripts/data/hid-device-22G100.json + public IOHIDFamily headers).
  4. drivers/HoujiDisplayHid/{HoujiDisplayProbe,HoujiTouchSpi,HoujiPanelPower,HoujiPmicButtons}.cpp.

Output:
  build/native-legacy-display/libNativeLegacyDisplay.late.a
  build/native-legacy-display/build-report.json
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
from kernel_target import ARCH, TRIPLE, check_object  # noqa: E402

DEVICE = Path(os.environ.get('UNIXNU_DEVICE') or ROOT.parent / 'device')
UNIXNU = Path(os.path.realpath(ROOT / 'components.toml')).parent
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(msg)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def discriminator(name):
    """Apple Clang ptrauth_string_discriminator: SipHash-2-4 with fixed key, mod 0xffff + 1."""
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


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
                sections.append({'name': data[at:at + 16].rstrip(b'\0').decode(), 'va': va, 'size': length,
                                 'fileoff': fileoff, 'command_offset': at})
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
                        entries[sec['va'] + offset] = (found[bits & 0xffffff][0],
                                                       struct.unpack_from('<Q', data, sec['fileoff'] + offset)[0])
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def compile_cpp(record, src, dst, extra=(), prepend=()):
    args = record['arguments']
    cmd = [args[0], *prepend]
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

    # 1. IOMobileFramebufferLegacy (22G100 arm64e)
    abi_path = DEVICE / 'scripts/data/legacy-display-22G100.json'
    abi = json.loads(abi_path.read_text())
    base_slots = abi.get('base_slots', 168)
    slide = int(abi['collection_slide'], 16)
    slots = [(int(t, 16), int(d, 16)) for t, d in abi['slots']]
    D, R = abi['display'], abi['request']
    pure_target = int(abi['pure_target'], 16) if 'pure_target' in abi else slots[214][0]
    pure = {i for i, (t, _) in enumerate(slots) if t == pure_target}

    PROTOTYPES = {
        'isMainDisplay': 'bool isMainDisplay()',
        'getDotPitch': 'IOReturn getDotPitch(uint32_t *)',
        'supportedFrameInfo': 'IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0',
        'getDisplayDimensions': 'void getDisplayDimensions(uint32_t *,uint32_t *)',
        'startHardware': 'bool startHardware()',
        'kickSwapQueue': 'void kickSwapQueue()',
        'completeCurrentSwap': 'void completeCurrentSwap()',
        'validateSwap': 'bool validateSwap(const OriginalLegacySwapRequest *)',
        'getRefreshAttributes': 'bool getRefreshAttributes(uint64_t *,bool)',
        'collectCompletionReports': 'IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0',
        'applyStateRequest': 'int applyStateRequest(OriginalLegacyStateRequest *,bool)',
        'cancelSwapsAfterTimeout': 'bool cancelSwapsAfterTimeout()',
        'create_default_fb_surface': 'void create_default_fb_surface()',
    }
    by_slot = {slot: name for name, slot in abi['methods'].items()}
    renames = []
    for base, (name, suffix) in abi['names'].items():
        mangled = f'_ZN25IOMobileFramebufferLegacy{len(name)}{name}{suffix}'
        slot = abi['methods'].get(base) or int(base[len('opaque'):])
        require(discriminator(mangled) == slots[slot][1], f'Reviewed name {name} has diversity of slot {slot}')
        renames.append(f'#define {base} {name}\n')
    leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])

    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Generated from {abi_path.name} for iOS 18.6.2 (22G100 arm64e).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CANCEL_SWAPS 1
static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 static const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) {{
  const OriginalLegacySwapRequest *next=nullptr;
  if(request)memcpy(&next,reinterpret_cast<const unsigned char *>(request)+{R['next']},sizeof(next));
  return next;
 }}
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
    for i in range(base_slots, len(slots)):
        if i in by_slot:
            header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
        elif i in pure:
            header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
        else:
            header += f' virtual __attribute__((deprecated("Unclassified ABI"))) void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"22G100 instance size");\n'
    (OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

    gop_src_dir = UNIXNU / 'drivers/GopFramebuffer'
    gop_dir = OUT / 'gopframebuffer'
    shutil.rmtree(gop_dir, ignore_errors=True)
    shutil.copytree(gop_src_dir, gop_dir, ignore=shutil.ignore_patterns('.git'))
    gop_patch_dir = DEVICE / 'patches/drivers/GopFramebuffer'
    if gop_patch_dir.is_dir():
        for pf in sorted(gop_patch_dir.glob('*.patch')):
            rev = subprocess.run(['patch', '-d', str(gop_dir), '-p1', '-R', '--dry-run', '--silent', '--force', '-i', str(pf)],
                                 stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if rev.returncode == 0:
                continue
            print(f'Applying GopFramebuffer patch: {pf.name}')
            run(['patch', '-d', str(gop_dir), '-p1', '--forward', '-i', str(pf)])
    legacy_src = gop_dir / 'NativeLegacyDisplay.cpp'
    legacy_obj = OUT / 'NativeLegacyDisplay.o'
    compile_cpp(record, legacy_src, legacy_obj,
                extra=('-I', str(OUT), '-I', str(gop_dir), '-Oz'))

    raw = legacy_obj.read_bytes()
    syms = object_symbols(raw)
    compiled = object_vtable(raw, syms, '__ZTV19NativeLegacyDisplay', len(slots))
    require(all(compiled), f'Exact {len(slots)}-entry NativeLegacyDisplay vtable')
    for i, (name, word) in enumerate(compiled):
        require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == slots[i][1]),
                f'Display slot {i} ({name}) diversity mismatch: expected {slots[i][1]:#x}')

    family = range(*(int(x, 16) for x in abi['family_text'])) if 'family_text' in abi else range(0)
    bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
    owned, native = [], []
    for i, (name, _) in enumerate(compiled):
        if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
            owned.append(i)
        elif '25IOMobileFramebufferLegacy' in name:
            require(i not in pure, f'Unresolved abstract slot {i}')
            require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, f'Address mismatch on {name}')
            bindings[name] = slots[i][0] + slide
        else:
            require(i < base_slots and slots[i][0] not in family, f'Slot {i} ({name}) inherited from IOService')
            native.append(i)
    require(pure <= set(owned), 'All pure display slots implemented')
    undefined = {n for n, _, k in syms if k == 1 and 'IOMobileFramebufferLegacy' in n}
    DISPLAY_SUPER_SLOTS = {
        '__ZN25IOMobileFramebufferLegacy4freeEv': 14,
        '__ZN25IOMobileFramebufferLegacy13setPropertiesEP8OSObject': 44,
        '__ZN25IOMobileFramebufferLegacy5startEP9IOService': 86,
        '__ZN25IOMobileFramebufferLegacy4stopEP9IOService': 87,
        '__ZN25IOMobileFramebufferLegacy13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient': 140,
        '__ZN25IOMobileFramebufferLegacy13setPowerStateEmP9IOService': 155,
    }
    for name in sorted(undefined - set(bindings)):
        if name in DISPLAY_SUPER_SLOTS:
            bindings[name] = slots[DISPLAY_SUPER_SLOTS[name]][0] + slide
    require(undefined <= set(bindings), 'Unbound legacy display imports: ' + ', '.join(sorted(undefined - set(bindings))))

    DATA = {'__ZN25IOMobileFramebufferLegacy10gMetaClassE', '__ZTV25IOMobileFramebufferLegacy'}
    text, addresses = '.text\n.p2align 2\n', ''
    for name, va in sorted(bindings.items()):
        if name in DATA:
            addresses += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            addresses += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / 'original-bindings.S').write_text(text)
    (OUT / 'original-addresses.S').write_text(addresses)
    for stem in ('original-bindings', 'original-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
    legacy_late = OUT / 'NativeLegacyDisplay.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', legacy_obj, legacy_late])

    # 2. NativeGOPPresenter + Support + DisplayProbe
    gop_obj = OUT / 'NativeGOPPresenter.o'
    gop_late = OUT / 'NativeGOPPresenter.late.o'
    compile_cpp(record, gop_dir / 'NativeGOPPresenter.cpp', gop_obj, extra=('-I', str(gop_dir), '-Oz'))
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_NativeGOPPresenter.cpp', gop_obj, gop_late])

    support = OUT / 'LegacyDisplaySupport22G100.cpp'
    support.write_text('''// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+4095)&~uint64_t(4095);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("houji-fb: default surface factory failed\\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("houji-fb: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\\n",
           surface,status,valid,width,height,(unsigned long long)stride,(unsigned long long)bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    return memory?memory->getLength():0;
}
''')
    compile_cpp(record, support, OUT / 'LegacyDisplaySupport22G100.o', extra=('-Oz',))

    hdir = DEVICE / 'drivers/HoujiDisplayHid'
    compile_cpp(record, hdir / 'HoujiDisplayProbe.cpp', OUT / 'HoujiDisplayProbe.o', extra=('-I', str(hdir), '-Oz'))
    compile_cpp(record, hdir / 'HoujiTouchSpi.cpp', OUT / 'HoujiTouchSpi.o', extra=('-I', str(hdir), '-Oz'))
    compile_cpp(record, hdir / 'HoujiPanelPower.cpp', OUT / 'HoujiPanelPower.o', extra=('-I', str(hdir), '-Oz'))
    compile_cpp(record, hdir / 'HoujiPmicButtons.cpp', OUT / 'HoujiPmicButtons.o', extra=('-I', str(hdir), '-Oz'))
    compile_cpp(record, hdir / 'HoujiDpu10Backend.cpp', OUT / 'HoujiDpu10Backend.o', extra=('-I', str(hdir), '-I', str(gop_dir), '-Oz'))

    # 3. HoujiNativeTouch -> real 22G100 IOHIDDevice (207 PAC-verified slots)
    hid_abi_path = DEVICE / 'scripts/data/hid-device-22G100.json'
    hid_abi = json.loads(hid_abi_path.read_text())
    hid_slots = [(int(t, 16), int(d, 16)) for t, d in hid_abi['slots']]
    hid_pure = {i for i, (t, _) in enumerate(hid_slots) if t == pure_target}

    # Generate self-contained 22G100 IOHIDDevice header (exact 18 IOService overrides + 39 PAC-verified virtuals = 207 slots).
    hid_inc = OUT / 'hid-headers/include'
    hid_hdr_dir = hid_inc / 'IOKit/hid'
    hid_hdr_dir.mkdir(parents=True, exist_ok=True)
    (hid_hdr_dir / 'IOHIDDevice.h').write_text('''// Generated from audited 22G100 IOHIDDevice ABI (207 PAC-verified vtable slots).
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <stdint.h>

enum IOHIDReportType {
    kIOHIDReportTypeInput = 0,
    kIOHIDReportTypeOutput,
    kIOHIDReportTypeFeature,
    kIOHIDReportTypeCount
};
typedef UInt32 IOHIDElementCookie;
struct IOHIDCompletion;
class IOHIDElementPrivate;
class IOHIDEventQueue;
class OSAction;

class IOHIDDevice : public IOService {
    OSDeclareAbstractStructors(IOHIDDevice)
    unsigned char devicePrivate[0xd0 - sizeof(IOService)];
public:
    using IOService::setProperty;
    IOReturn Dispatch(IORPC) override;
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    bool setProperty(const OSSymbol *, OSObject *) override;
    bool willTerminate(IOService *, IOOptionBits) override;
    IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) override;
    IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool handleOpen(IOService *, IOOptionBits, void *) override;
    void handleClose(IOService *, IOOptionBits) override;
    bool handleIsOpen(const IOService *) const override;
    bool matchPropertyTable(OSDictionary *, SInt32 *) override;
    IOReturn message(UInt32, IOService *, void *) override;
    IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;

    virtual bool handleStart(IOService *provider);
    virtual void handleStop(IOService *provider);
    virtual bool publishProperties(IOService *provider);
    virtual OSString *newTransportString() const;
    virtual OSString *newManufacturerString() const;
    virtual OSString *newProductString() const;
    virtual OSNumber *newVendorIDNumber() const;
    virtual OSNumber *newProductIDNumber() const;
    virtual OSNumber *newVersionNumber() const;
    virtual OSNumber *newSerialNumber() const;
    virtual OSNumber *newPrimaryUsageNumber() const;
    virtual OSNumber *newPrimaryUsagePageNumber() const;
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const = 0;
    virtual IOReturn handleReport(IOMemoryDescriptor *report, IOHIDReportType reportType = kIOHIDReportTypeInput, IOOptionBits options = 0);
    virtual IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options);
    virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options = 0);
    virtual IOMemoryDescriptor *getMemoryWithCurrentElementValues() const;
    virtual bool registerElement(IOHIDElementPrivate *element, IOHIDElementCookie *cookie);
    virtual IOReturn startEventDelivery(IOHIDEventQueue *queue, IOHIDElementCookie cookie, IOOptionBits options = 0);
    virtual IOReturn stopEventDelivery(IOHIDEventQueue *queue, IOHIDElementCookie cookie = 0);
    virtual IOReturn checkEventDelivery(IOHIDEventQueue *queue, IOHIDElementCookie cookie, bool *isActive);
    virtual IOReturn updateElementValues(IOHIDElementCookie *cookies, UInt32 cookieCount = 1);
    virtual IOReturn postElementValues(IOHIDElementCookie *cookies, UInt32 cookieCount = 1);
    virtual OSString *newSerialNumberString() const;
    virtual OSNumber *newLocationIDNumber() const;
    virtual IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion = 0);
    virtual IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion = 0);
    virtual OSNumber *newVendorIDSourceNumber() const;
    virtual OSNumber *newCountryCodeNumber() const;
    virtual IOReturn handleReportWithTime(uint64_t timeStamp, IOMemoryDescriptor *report, IOHIDReportType reportType = kIOHIDReportTypeInput, IOOptionBits options = 0);
    virtual OSNumber *newReportIntervalNumber() const;
    virtual IOReturn handleReportWithTimeAsync(uint64_t timeStamp, IOMemoryDescriptor *report, IOHIDReportType reportType, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion);
    virtual OSArray *newDeviceUsagePairs();
    virtual bool createInterface(IOOptionBits options = 0);
    virtual void destroyInterface(IOOptionBits options = 0);
    virtual bool conformsTo(UInt32 usagePage, UInt32 usage);
    virtual void completeReport(OSAction *action, IOReturn status, uint32_t actualByteCount);
    virtual IOReturn updateElementValues(IOHIDElementCookie *cookies, UInt32 cookieCount, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion = 0, IOBufferMemoryDescriptor *elementData = 0);
    virtual IOReturn postElementValues(IOHIDElementCookie *cookies, UInt32 cookieCount, IOOptionBits options, UInt32 completionTimeout, IOHIDCompletion *completion = 0);
};
static_assert(sizeof(IOHIDDevice) == 0xd0, "22G100 IOHIDDevice instance size");
''')
    als_abi = json.loads((DEVICE / 'scripts/data/hid-als-22G100.json').read_text())
    als_slide = int(als_abi['collection_slide'], 16)
    als_slots = [(int(t, 16), int(d, 16)) for t, d in als_abi['slots']]
    (hid_inc / 'IOKit/hid/AppleEmbeddedHIDEventService.h').write_text(r'''// Generated from hid-als-22G100.json for iOS 18.6.2 (22G100 arm64e).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>

class IOHIDEvent : public OSObject {
public:
    static IOHIDEvent *ambientLightSensorEvent(UInt64 timeStamp, UInt32 level, UInt32 channel0 = 0, UInt32 channel1 = 0, UInt32 channel2 = 0, UInt32 channel3 = 0, IOOptionBits options = 0);
    static IOHIDEvent *proximityEvent(UInt64 timeStamp, UInt32 mask, UInt32 level = 0, IOOptionBits options = 0);
};
struct IOGBounds;
class OSAction;
typedef UInt32 IOHIDEventType;
typedef UInt32 IOHIDOrientationType;
typedef UInt32 IOHIDPlacementType;
typedef UInt32 IOHIDMotionType;
typedef UInt32 IOHIDMotionPath;
typedef UInt32 IOHIDProximityDetectionMask;
typedef UInt32 IOHIDPowerType;
typedef UInt32 IOHIDPowerSubType;
typedef UInt32 IOHIDBiometricEventType;
typedef uint8_t IOHIDEventColorSpace;
typedef double IOHIDDouble;
typedef UInt32 DigitizerTransducerType;
typedef UInt32 UnicodeEncodingType;

class IOHIDEventService : public IOService {
    OSDeclareAbstractStructors(IOHIDEventService)
    unsigned char _hidSvcPad[0xc0 - sizeof(IOService)];
public:
    typedef void (*Action)(OSObject *target, OSObject *sender, void *context, OSObject *event, IOOptionBits options);

    virtual void free(void) override;
    virtual bool handleOpen(IOService *client, IOOptionBits options, void *argument) override;
    virtual void handleClose(IOService *client, IOOptionBits options) override;
    virtual bool handleIsOpen(const IOService *client) const override;
    virtual bool init(OSDictionary *properties = 0) override;
    virtual bool start(IOService *provider) override;
    virtual void stop(IOService *provider) override;
    virtual bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;
    virtual IOReturn setProperties(OSObject *properties) override;
    virtual IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
    virtual void close(IOService *forClient, IOOptionBits options = 0) override;
    virtual IOReturn message(UInt32 type, IOService *provider, void *argument) override;

    virtual bool handleStart(IOService *provider);
    virtual void handleStop(IOService *provider);
    virtual OSString *getTransport();
    virtual UInt32 getLocationID();
    virtual UInt32 getVendorID();
    virtual UInt32 getVendorIDSource();
    virtual UInt32 getProductID();
    virtual UInt32 getVersion();
    virtual UInt32 getCountryCode();
    virtual OSString *getManufacturer();
    virtual OSString *getProduct();
    virtual OSString *getSerialNumber();
    virtual OSArray *getReportElements();
    virtual IOReturn setElementValue(UInt32 usagePage, UInt32 usage, UInt32 value);
    virtual UInt32 getElementValue(UInt32 usagePage, UInt32 usage);
    virtual void dispatchKeyboardEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 value, IOOptionBits options = 0);
    virtual void dispatchRelativePointerEvent(AbsoluteTime timeStamp, SInt32 dx, SInt32 dy, UInt32 buttonState, IOOptionBits options = 0);
    virtual void dispatchAbsolutePointerEvent(AbsoluteTime timeStamp, SInt32 x, SInt32 y, IOGBounds *bounds, UInt32 buttonState, bool inRange, SInt32 tipPressure, SInt32 tipPressureMin, SInt32 tipPressureMax, IOOptionBits options = 0);
    virtual void dispatchScrollWheelEvent(AbsoluteTime timeStamp, SInt32 deltaAxis1, SInt32 deltaAxis2, SInt32 deltaAxis3, IOOptionBits options = 0);
    virtual void dispatchTabletPointerEvent(AbsoluteTime timeStamp, UInt32 transducerID, SInt32 x, SInt32 y, SInt32 z, IOGBounds *bounds, UInt32 buttonState, SInt32 tipPressure, SInt32 tipPressureMin, SInt32 tipPressureMax, SInt32 barrelPressure, SInt32 barrelPressureMin, SInt32 barrelPressureMax, SInt32 tiltX, SInt32 tiltY, UInt32 twist, IOOptionBits options = 0);
    virtual void dispatchTabletProximityEvent(AbsoluteTime timeStamp, UInt32 transducerID, bool inRange, bool invert, UInt32 vendorTransducerUniqueID = 0, UInt32 vendorTransducerSerialNumber = 0, IOOptionBits options = 0);
    virtual IOReturn setSystemProperties(OSDictionary *properties);
    virtual OSArray *getDeviceUsagePairs();
    virtual UInt32 getReportInterval();
    virtual void dispatchMultiAxisPointerEvent(AbsoluteTime timeStamp, UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z, IOFixed rX = 0, IOFixed rY = 0, IOFixed rZ = 0, IOOptionBits options = 0);
    virtual void dispatchDigitizerEvent(AbsoluteTime timeStamp, UInt32 transducerID, DigitizerTransducerType type, bool inRange, UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z = 0, IOFixed tipPressure = 0, IOFixed auxPressure = 0, IOFixed twist = 0, IOOptionBits options = 0);
    virtual void dispatchDigitizerEventWithTiltOrientation(AbsoluteTime timeStamp, UInt32 ID, DigitizerTransducerType type, bool inRange, UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z = 0, IOFixed tipPressure = 0, IOFixed auxPressure = 0, IOFixed twist = 0, IOFixed tiltX = 0, IOFixed tiltY = 0, IOOptionBits options = 0);
    virtual void dispatchDigitizerEventWithPolarOrientation(AbsoluteTime timeStamp, UInt32 transducerID, DigitizerTransducerType type, bool inRange, UInt32 buttonState, IOFixed x, IOFixed y, IOFixed z = 0, IOFixed tipPressure = 0, IOFixed tanPressure = 0, IOFixed twist = 0, IOFixed altitude = 0, IOFixed azimuth = 0, IOOptionBits options = 0);
    virtual void dispatchUnicodeEvent(AbsoluteTime timeStamp, UInt8 *payload, UInt32 length, UnicodeEncodingType encoding = 0, SInt32 quality = 0, IOOptionBits options = 0);
    virtual bool open(IOService *client, IOOptionBits options, void *context, Action action);
    virtual void dispatchEvent(IOHIDEvent *event, IOOptionBits options = 0);
    virtual UInt32 getPrimaryUsagePage();
    virtual UInt32 getPrimaryUsage();
    virtual IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching = 0, IOOptionBits options = 0);
    virtual void dispatchStandardGameControllerEvent(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL, IOFixed shoulderR, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEvent(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2, IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz, IOOptionBits options = 0);
    virtual void dispatchBiometricEvent(AbsoluteTime timeStamp, IOFixed level, IOHIDBiometricEventType eventType, IOOptionBits options = 0);
    virtual IOHIDEvent *copyEventForClient(OSObject *copySpec, IOOptionBits options, void *clientContext);
    virtual OSObject *copyPropertyForClient(const char *aKey, void *clientContext) const;
    virtual IOReturn setPropertiesForClient(OSObject *properties, void *clientContext);
    virtual bool openForClient(IOService *client, IOOptionBits options, OSDictionary *property, void **clientContext);
    virtual void closeForClient(IOService *client, void *context, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEventWithThumbstickButtons(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2, IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz, IOFixed thumbstickButtonL, IOFixed thumbstickButtonR, IOOptionBits options = 0);
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *matching);
    virtual void dispatchScrollWheelEventWithFixed(AbsoluteTime timeStamp, IOFixed deltaAxis1, IOFixed deltaAxis2, IOFixed deltaAxis3, IOOptionBits options = 0);
    virtual void dispatchKeyboardEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 value, UInt8 pressCount, UInt8 longPress, UInt8 clickCount, IOOptionBits options = 0);
    virtual void completeCopyEvent(OSAction *action, IOHIDEvent *event, uint64_t context);
    virtual void completeSetProperties(OSAction *action, IOReturn status, uint64_t context);
    virtual void completeSetLED(OSAction *action, IOReturn status, uint64_t context);
    virtual void dispatchExtendedGameControllerEventWithOptionalButtons(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2, IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz, IOFixed thumbstickButtonL, IOFixed thumbstickButtonR, IOFixed optionalButton1, IOFixed optionalButton2, IOFixed optionalButton3, IOFixed optionalButton4, IOOptionBits options = 0);
    virtual void dispatchExtendedGameControllerEventWithOptionalBottomButtons(AbsoluteTime timeStamp, IOFixed dpadUp, IOFixed dpadDown, IOFixed dpadLeft, IOFixed dpadRight, IOFixed faceX, IOFixed faceY, IOFixed faceA, IOFixed faceB, IOFixed shoulderL1, IOFixed shoulderR1, IOFixed shoulderL2, IOFixed shoulderR2, IOFixed joystickX, IOFixed joystickY, IOFixed joystickZ, IOFixed joystickRz, boolean_t thumbstickButtonLeft, boolean_t thumbstickButtonRight, IOFixed buttonL4, IOFixed buttonR4, IOFixed buttonM1, IOFixed buttonM2, IOFixed buttonM3, IOFixed buttonM4, IOOptionBits options = 0);
};

class AppleEmbeddedHIDEventService : public IOHIDEventService {
    OSDeclareAbstractStructors(AppleEmbeddedHIDEventService)
    unsigned char _embPad[0xc8 - sizeof(IOHIDEventService)];
public:
    virtual bool handleStart(IOService *provider) override;
    virtual void dispatchAccelerometerEvent(AbsoluteTime timestamp, IOFixed x, IOFixed y, IOFixed z, IOHIDMotionType type = 0, IOHIDMotionPath subType = 0, UInt32 sequence = 0, IOOptionBits options = 0);
    virtual void dispatchGyroEvent(AbsoluteTime timestamp, IOFixed x, IOFixed y, IOFixed z, IOHIDMotionType type = 0, IOHIDMotionPath subType = 0, UInt32 sequence = 0, IOOptionBits options = 0);
    virtual void dispatchCompassEvent(AbsoluteTime timestamp, IOFixed x, IOFixed y, IOFixed z, IOHIDMotionType type = 0, IOHIDMotionPath subType = 0, UInt32 sequence = 0, IOOptionBits options = 0);
    virtual void dispatchProximityEvent(AbsoluteTime timestamp, IOHIDProximityDetectionMask mask, UInt32 level = 0, IOOptionBits options = 0);
    virtual void dispatchAmbientLightSensorEvent(AbsoluteTime timestamp, UInt32 level, UInt32 channel0 = 0, UInt32 channel1 = 0, UInt32 channel2 = 0, UInt32 channel3 = 0, IOOptionBits options = 0);
    virtual void dispatchTemperatureEvent(AbsoluteTime timestamp, IOFixed temperature, IOOptionBits options = 0);
    virtual void dispatchPowerEvent(AbsoluteTime timestamp, int64_t measurement, IOHIDPowerType powerType, IOHIDPowerSubType powerSubType = 0, IOOptionBits options = 0);
    virtual void dispatchVendorDefinedEvent(AbsoluteTime timeStamp, UInt32 usagePage, UInt32 usage, UInt32 version, UInt8 *data, UInt32 length, IOOptionBits options = 0);
    virtual void dispatchBiometricEvent(AbsoluteTime timeStamp, IOFixed level, IOHIDBiometricEventType eventType, IOOptionBits options = 0) override;
    virtual void dispatchAtmosphericPressureEvent(AbsoluteTime timeStamp, IOFixed level, UInt32 sequence = 0, IOOptionBits options = 0);
    virtual IOHIDOrientationType getOrientation();
    virtual IOHIDPlacementType getPlacement();
    virtual UInt32 getReportInterval() override;
    virtual void dispatchAmbientLightSensorEvent(AbsoluteTime timestamp, UInt32 level, IOHIDEventColorSpace colorSpace, IOHIDDouble colorComponent0, IOHIDDouble colorComponent1, IOHIDDouble colorComponent2, IOOptionBits options);
};
static_assert(sizeof(AppleEmbeddedHIDEventService) == 0xc8, "22G100 AppleEmbeddedHIDEventService instance size");
''')

    touch_obj = OUT / 'HoujiNativeTouch.o'
    compile_cpp(record, hdir / 'HoujiNativeTouch.cpp', touch_obj,
                prepend=('-I', str(hid_inc)),
                extra=('-Oz', '-I', str(hdir)))
    sensors_obj = OUT / 'HoujiNativeSensors.o'
    compile_cpp(record, hdir / 'HoujiNativeSensors.cpp', sensors_obj,
                prepend=('-I', str(hid_inc)),
                extra=('-Oz', '-I', str(hdir)))

    hid_raw = touch_obj.read_bytes()
    hid_found = object_symbols(hid_raw)
    hid_bindings = {n: int(v, 16) + slide for n, v in hid_abi['bindings'].items()}
    by_div = {}
    for i, (_, d) in enumerate(hid_slots):
        by_div.setdefault(d, []).append(i)
    slot_of = {}
    for raw_b, found_s, vt_name in (
        (hid_raw, hid_found, '__ZTV16HoujiNativeTouch'),
        (sensors_obj.read_bytes(), object_symbols(sensors_obj.read_bytes()), '__ZTV18HoujiNativeSensors'),
    ):
        hid_entries = object_vtable(raw_b, found_s, vt_name, len(hid_slots))
        require(all(hid_entries), f'{vt_name}: expected {len(hid_slots)} IOHIDDevice vtable entries')
        for i, (name, word) in enumerate(hid_entries):
            require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == hid_slots[i][1]),
                    f'{vt_name} slot {i} ({name}) diversity mismatch: expected {hid_slots[i][1]:#x}')
            if '11IOHIDDevice' in name:
                require(slot_of.setdefault(name, i) == i, f'{name}: one slot')
                require(i not in hid_pure, f'{name}: abstract slot {i}')
                hid_bindings[name] = hid_slots[i][0] + slide
    HID_SUPER_SLOTS = {
        '__ZN11IOHIDDevice8DispatchE5IORPC': 12,
        '__ZN11IOHIDDevice4freeEv': 14,
        '__ZN11IOHIDDevice4initEP12OSDictionary': 21,
        '__ZN11IOHIDDevice11setPropertyEPK8OSSymbolP8OSObject': 23,
        '__ZN11IOHIDDevice13willTerminateEP9IOServicej': 76,
        '__ZN11IOHIDDevice15configureReportEP19IOReportChannelListjPvS2_': 81,
        '__ZN11IOHIDDevice12updateReportEP19IOReportChannelListjPvS2_': 82,
        '__ZN11IOHIDDevice5startEP9IOService': 86,
        '__ZN11IOHIDDevice4stopEP9IOService': 87,
        '__ZN11IOHIDDevice10handleOpenEP9IOServicejPv': 91,
        '__ZN11IOHIDDevice11handleCloseEP9IOServicej': 92,
        '__ZNK11IOHIDDevice12handleIsOpenEPK9IOService': 93,
        '__ZN11IOHIDDevice18matchPropertyTableEP12OSDictionaryPi': 101,
        '__ZN11IOHIDDevice7messageEjP9IOServicePv': 132,
        '__ZN11IOHIDDevice13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient': 140,
    }
    all_hid_found = [*hid_found, *object_symbols(sensors_obj.read_bytes())]
    for name in sorted({n for n, _, k in all_hid_found if k == 1 and '11IOHIDDevice' in n} - set(hid_bindings)):
        if name in slot_of:
            slot = slot_of[name]
        elif name in HID_SUPER_SLOTS:
            slot = HID_SUPER_SLOTS[name]
        else:
            matches = by_div.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: unique original IOHIDDevice slot')
            slot = matches[0]
        require(slot not in hid_pure, f'{name}: abstract slot')
        hid_bindings[name] = hid_slots[slot][0] + slide

    # Also verify __ZTV14HoujiNativeAls & __ZTV15HoujiNativeProx (231-slot AppleEmbeddedHIDEventService subclasses) & bind imports.
    sensors_raw = sensors_obj.read_bytes()
    sensors_syms = object_symbols(sensors_raw)
    als_slot_of = {}
    als_by_div = {}
    for i, (_, d) in enumerate(als_slots):
        als_by_div.setdefault(d, []).append(i)
    for n, v in als_abi['bindings'].items():
        hid_bindings[n] = int(v, 16) + als_slide
    for vt_name in ('__ZTV14HoujiNativeAls', '__ZTV15HoujiNativeProx'):
        emb_entries = object_vtable(sensors_raw, sensors_syms, vt_name, len(als_slots))
        require(all(emb_entries), f'{vt_name}: expected {len(als_slots)} AppleEmbeddedHIDEventService vtable entries')
        for i, (name, word) in enumerate(emb_entries):
            require((word >> 63) and ((word >> 48) & 1) and (((word >> 49) & 3) == 0) and (((word >> 32) & 0xffff) == als_slots[i][1]),
                    f'{vt_name} slot {i} ({name}) diversity mismatch: expected {als_slots[i][1]:#x}')
            if '17IOHIDEventService' in name or '28AppleEmbeddedHIDEventService' in name:
                require(als_slot_of.setdefault(name, i) == i, f'{name}: one slot')
                hid_bindings[name] = als_slots[i][0] + als_slide
    ALS_SUPER_SLOTS = {
        '__ZN17IOHIDEventService4freeEv': 14,
        '__ZN17IOHIDEventService4initEP12OSDictionary': 21,
        '__ZN17IOHIDEventService13setPropertiesEP8OSObject': 44,
        '__ZN17IOHIDEventService5startEP9IOService': 86,
        '__ZN17IOHIDEventService4stopEP9IOService': 87,
        '__ZN17IOHIDEventService10handleOpenEP9IOServicejPv': 91,
        '__ZN17IOHIDEventService11handleCloseEP9IOServicej': 92,
        '__ZNK17IOHIDEventService12handleIsOpenEPK9IOService': 93,
        '__ZN17IOHIDEventService18matchPropertyTableEP12OSDictionaryPi': 101,
        '__ZN17IOHIDEventService7messageEjP9IOServicePv': 132,
        '__ZN17IOHIDEventService13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient': 140,
        '__ZN17IOHIDEventService5closeEP9IOServicej': 88,
        '__ZN28AppleEmbeddedHIDEventService11handleStartEP9IOService': 168,
        '__ZN17IOHIDEventService10handleStopEP9IOService': 169,
        '__ZN17IOHIDEventService13dispatchEventEP10IOHIDEventj': 198,
        '__ZN17IOHIDEventService9copyEventEjP10IOHIDEventj': 201,
        '__ZN28AppleEmbeddedHIDEventService22dispatchProximityEventEyjjj': 222,
        '__ZN28AppleEmbeddedHIDEventService31dispatchAmbientLightSensorEventEyjjjjjj': 223,
    }
    for name in sorted({n for n, _, k in sensors_syms if k == 1 and ('17IOHIDEventService' in n or '28AppleEmbeddedHIDEventService' in n or '10IOHIDEvent' in n)} - set(hid_bindings)):
        if name in als_slot_of:
            slot = als_slot_of[name]
        elif name in ALS_SUPER_SLOTS:
            slot = ALS_SUPER_SLOTS[name]
        else:
            matches = als_by_div.get(discriminator(name[1:]), [])
            require(len(matches) == 1, f'{name}: unique original AppleEmbeddedHIDEventService slot')
            slot = matches[0]
        hid_bindings[name] = als_slots[slot][0] + als_slide

    HID_DATA = {
        '__ZN11IOHIDDevice10gMetaClassE', '__ZTV11IOHIDDevice',
        '__ZN28AppleEmbeddedHIDEventService10gMetaClassE', '__ZTV28AppleEmbeddedHIDEventService',
    }
    hid_text, hid_addrs = '.text\n.p2align 2\n', ''
    for name, va in sorted(hid_bindings.items()):
        if name in HID_DATA:
            hid_addrs += f'.globl {name}\n.set {name}, {va:#x}\n'
        else:
            hid_addrs += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
            hid_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / 'hid-bindings.S').write_text(hid_text)
    (OUT / 'hid-addresses.S').write_text(hid_addrs)
    for stem in ('hid-bindings', 'hid-addresses'):
        run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', OUT / (stem + '.S'), '-o', OUT / (stem + '.o')])
    touch_late = OUT / 'HoujiNativeTouch.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_HoujiNativeTouch.cpp', touch_obj, touch_late])
    sensors_late = OUT / 'HoujiNativeSensors.late.o'
    run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_HoujiNativeSensors.cpp', sensors_obj, sensors_late])

    # 4. Archive libNativeLegacyDisplay.late.a & write build-report.json
    archive = OUT / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    edge_asm = hdir / 'houji-edge-latch-22g100.S'
    edge_obj = OUT / 'houji-edge-latch-22g100.o'
    run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', edge_asm, '-o', edge_obj])
    objs = [
        legacy_late, OUT / 'original-bindings.o', OUT / 'original-addresses.o',
        gop_late, OUT / 'LegacyDisplaySupport22G100.o', OUT / 'HoujiDisplayProbe.o',
        touch_late, sensors_late, OUT / 'hid-bindings.o', OUT / 'hid-addresses.o',
        OUT / 'HoujiTouchSpi.o', OUT / 'HoujiPanelPower.o', OUT / 'HoujiPmicButtons.o',
        OUT / 'HoujiDpu10Backend.o',
        edge_obj,
    ]
    run(['xcrun', 'ar', 'rcs', archive, *objs])

    sources = [
        gop_dir / 'NativeLegacyDisplay.cpp', gop_dir / 'NativeGOPPresenter.cpp',
        abi_path, hid_abi_path,
        hdir / 'HoujiDisplayProbe.cpp', hdir / 'HoujiNativeTouch.cpp', hdir / 'HoujiNativeSensors.cpp',
        hdir / 'HoujiTouchSpi.cpp', hdir / 'HoujiPanelPower.cpp', hdir / 'HoujiPmicButtons.cpp',
        hdir / 'HoujiDpu10Backend.cpp',
    ]
    (OUT / 'build-report.json').write_text(json.dumps({
        'source_sha256': {str(p.resolve()): sha(p) for p in sources},
        'generated_abi_sha256': sha(OUT / 'OriginalLegacyFramebufferABI.h'),
        'kernelcache_sha256': abi['kernelcache_sha256'],
        'archive_sha256': sha(archive),
        'display_slots': len(slots),
        'display_bindings': len(bindings),
        'hid_slots': len(hid_slots),
        'hid_bindings': len(hid_bindings),
    }, indent=2) + '\n')
    print(f'HOUJI DISPLAY+HID: {len(owned)} owned display slots, {len(bindings)} display bindings, {len(hid_bindings)} HID bindings -> {archive.name}')


if __name__ == '__main__':
    main()
