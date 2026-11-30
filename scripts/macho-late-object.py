#!/usr/bin/env python3
"""Edit a relocatable Mach-O object without depending on llvm-objcopy.

The Houji HID archive needs its C++ static initializer section removed and the
initializer symbol made external, because the kernel does not run user-space
static constructors. Linux LLVM builds do not support --remove-section for
Mach-O, so this small parser performs the two edits directly.
"""
from __future__ import annotations

import argparse
import struct
from pathlib import Path


MH_MAGIC_64 = 0xFEEDFACF
MH_OBJECT = 1
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
N_EXT = 0x01


def _name(raw: bytes) -> str:
    return raw.split(b'\0', 1)[0].decode('ascii', 'strict')


def _put_name(raw: bytes, value: str) -> bytes:
    encoded = value.encode('ascii')
    if len(encoded) >= 16:
        raise ValueError(f'Mach-O name is too long: {value!r}')
    return encoded + b'\0' * (16 - len(encoded))


def rewrite(data: bytes, remove_sections: list[str], globalize: list[str]) -> tuple[bytes, list[str], list[str]]:
    image = bytearray(data)
    if len(image) < 32:
        raise ValueError('truncated Mach-O header')
    magic, _cpu, _sub, filetype, ncmds, _sizeofcmds, _flags, _reserved = struct.unpack_from('<IiiIIIII', image, 0)
    if magic != MH_MAGIC_64 or filetype != MH_OBJECT:
        raise ValueError('expected a 64-bit MH_OBJECT')

    section_headers: list[tuple[int, str, str]] = []
    symtab = None
    cursor = 32
    for _ in range(ncmds):
        command, length = struct.unpack_from('<II', image, cursor)
        if length < 8 or cursor + length > len(image):
            raise ValueError('invalid Mach-O load command')
        if command == LC_SEGMENT_64:
            nsects = struct.unpack_from('<I', image, cursor + 64)[0]
            for index in range(nsects):
                section = cursor + 72 + index * 80
                section_headers.append((section, _name(image[section + 16:section + 32]),
                                        _name(image[section:section + 16])))
        elif command == LC_SYMTAB:
            symtab = struct.unpack_from('<IIII', image, cursor + 8)
        cursor += length
    if symtab is None:
        raise ValueError('Mach-O object has no LC_SYMTAB')

    removed = []
    wanted = set(remove_sections)
    for section, segment, name in section_headers:
        key = f'{segment},{name}'
        if key not in wanted:
            continue
        image[section:section + 16] = _put_name(b'', '__dead_init')
        struct.pack_into('<QQ', image, section + 32, 0, 0)  # addr, size
        struct.pack_into('<IIIII', image, section + 48, 0, 0, 0, 0, 0)  # offset, align, reloff, nreloc, flags
        struct.pack_into('<III', image, section + 68, 0, 0, 0)  # reserved1..3
        removed.append(key)

    symoff, nsyms, stroff, strsize = symtab
    names = []
    for index in range(nsyms):
        entry = symoff + index * 16
        if entry + 16 > len(image):
            raise ValueError('symbol table exceeds file length')
        string_index, kind, _section, _desc, _value = struct.unpack_from('<IBBHQ', image, entry)
        end = image.find(b'\0', stroff + string_index, stroff + strsize)
        if string_index >= strsize or end < 0:
            raise ValueError('invalid symbol string index')
        name = bytes(image[stroff + string_index:end]).decode('ascii', 'replace')
        if name in globalize:
            image[entry + 4] = kind | N_EXT
            names.append(name)
    missing = set(globalize) - set(names)
    if missing:
        raise ValueError('symbols not found: ' + ', '.join(sorted(missing)))
    return bytes(image), removed, names


def self_test() -> None:
    # One segment with a mod-init section, one symbol, and a string table.
    cmdsize = 72 + 80
    symtab_size = 24
    header = struct.pack('<IiiIIIII', MH_MAGIC_64, 0x0100000C, 0, MH_OBJECT, 2, cmdsize + symtab_size, 0, 0)
    segment = bytearray(72)
    struct.pack_into('<II16sQQQQiiII', segment, 0, LC_SEGMENT_64, cmdsize, b'__DATA\0' + b'\0' * 9,
                     0, 80, 0x300, 80, 3, 3, 1, 0)
    section = bytearray(80)
    struct.pack_into('<16s16sQQIIIIIIII', section, 0, b'__mod_init_func\0', b'__DATA\0' + b'\0' * 9,
                     0, 8, 0x300, 3, 0x300, 0, 4, 0, 0, 0)
    string = b'\0__GLOBAL__sub_I_HoujiNativeTouch.cpp\0'
    symoff = 32 + cmdsize + symtab_size
    stroff = symoff + 16
    symtab = struct.pack('<IIIIII', LC_SYMTAB, symtab_size, symoff, 1, stroff, len(string))
    nlist = struct.pack('<IBBHQ', 1, 0x0E, 1, 0, 0)
    image = header + bytes(segment) + bytes(section) + symtab + nlist + string
    result, removed, names = rewrite(image, ['__DATA,__mod_init_func'], ['__GLOBAL__sub_I_HoujiNativeTouch.cpp'])
    assert removed == ['__DATA,__mod_init_func']
    assert names == ['__GLOBAL__sub_I_HoujiNativeTouch.cpp']
    assert _name(result[0x68:0x78]) == '__dead_init'
    assert struct.unpack_from('<Q', result, 0x88)[0] == 0
    assert result[symoff + 4] & N_EXT
    print('macho-late-object self-test: OK')


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('input', nargs='?', type=Path)
    parser.add_argument('output', nargs='?', type=Path)
    parser.add_argument('--remove-section', action='append', default=[])
    parser.add_argument('--globalize-symbol', action='append', default=[])
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return 0
    if not args.input or not args.output:
        parser.error('input and output are required')
    result, removed, names = rewrite(args.input.read_bytes(), args.remove_section, args.globalize_symbol)
    args.output.write_bytes(result)
    print(f'removed={removed} globalized={names} output={args.output}')
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
