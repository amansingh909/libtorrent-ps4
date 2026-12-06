#!/usr/bin/env python3
"""Check that a PS4 .oelf actually loads all of the ELF's initialized data.

create-fself sizes the file-backed part of the data segment from the `.data`
output section alone. Anything the linker left in separate `.data.*` output
sections lands past that and is zero-filled at load time, so initialized
globals silently read as 0 on the console (this is how Boost.Asio's hash_map
divided by zero). Fails if any initialized data section falls outside the
oelf's file-backed data.

Usage: check-oelf-data.py <elf> <oelf>
"""
import struct
import sys

PT_LOAD = 1
PT_SCE_RELRO = 0x61000010  # create-fself moves .data.rel.ro here; it's file-backed too
SHT_PROGBITS = 1
SHF_WRITE = 0x1
SHF_ALLOC = 0x2


def file_backed_ranges(data):
    phoff, = struct.unpack_from('<Q', data, 0x20)
    phentsize, phnum = struct.unpack_from('<HH', data, 0x36)
    ranges = []
    for i in range(phnum):
        p_type, _, _, vaddr, _, filesz, _, _ = struct.unpack_from('<IIQQQQQQ', data, phoff + i * phentsize)
        if p_type in (PT_LOAD, PT_SCE_RELRO) and filesz:
            ranges.append((vaddr, vaddr + filesz))
    return ranges


def initialized_data_sections(data):
    shoff, = struct.unpack_from('<Q', data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3a)
    headers = [struct.unpack_from('<IIQQQQIIQQ', data, shoff + i * shentsize) for i in range(shnum)]
    strtab_off = headers[shstrndx][4]
    for name_off, sh_type, flags, addr, _, size, *_ in headers:
        name = data[strtab_off + name_off:data.index(b'\0', strtab_off + name_off)].decode()
        if sh_type == SHT_PROGBITS and flags & SHF_ALLOC and flags & SHF_WRITE and size and name.startswith('.data'):
            yield name, addr, addr + size


def main():
    elf = open(sys.argv[1], 'rb').read()
    oelf = open(sys.argv[2], 'rb').read()
    loaded = file_backed_ranges(oelf)
    missing = [(n, a, e) for n, a, e in initialized_data_sections(elf)
               if not any(lo <= a and e <= hi for lo, hi in loaded)]
    for name, start, end in missing:
        print(f'NOT LOADED: {name} {start:#x}..{end:#x}')
    if missing:
        print(f'FAIL: {len(missing)} initialized data sections would be zero on the PS4')
        return 1
    print('ok: all initialized .data sections are file-backed in the oelf')
    return 0


if __name__ == '__main__':
    sys.exit(main())
