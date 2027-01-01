#!/usr/bin/env python3
"""64-bit build: make x32 code's 32-bit absolute relocations link in an ELF64 program.

    x32reloc.py OBJ...      (ELF64 relocatable objects, rewritten in place)

The game objects are compiled for the x32 ABI and converted to ELF64
(pc/configure.py --x86-64). x32 code addresses memory with 32-bit registers
(addr32), so an address may be written as `sym + addend` with a negative
addend that only makes sense modulo 2^32: the game walks the scratchpad at
0x70000000 with a register and reaches a table elsewhere through the
displacement `g_aGsTag - 0x6ffffff0`. An x32 link accepts that (addresses wrap
at 4 GB); an ELF64 link checks R_X86_64_32 for an unsigned 32-bit value and
refuses it. The bytes the two relocation types write are the same (the low
32 bits of sym + addend), so every R_X86_64_32 with a negative addend becomes
R_X86_64_32S: with the program below 2 GB (symbols < 2^31) and x32 addends
(signed 32-bit), sym + addend then always fits the signed range, and with a
non-negative addend it always fits the unsigned one.
"""
import struct
import sys

R_X86_64_32 = 10
R_X86_64_32S = 11
SHT_RELA = 4
SHT_INIT_FINI = (14, 15, 16)     # .init_array, .fini_array, .preinit_array


def fix(path):
    with open(path, 'rb') as fh:
        b = bytearray(fh.read())
    if b[:4] != b'\x7fELF' or b[4] != 2 or b[5] != 1:
        sys.exit(f'{path}: not a little-endian ELF64 object')
    shoff, = struct.unpack_from('<Q', b, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', b, 0x3a)
    changed = 0
    for i in range(shnum):
        sh = shoff + i * shentsize
        sh_type, = struct.unpack_from('<I', b, sh + 4)
        if sh_type in SHT_INIT_FINI:
            # x32 entries are 4 bytes, ELF64 start-up code reads 8: a garbage address
            sys.exit(f'{path}: a game file has a constructor/destructor; move it to pc/src')
        if sh_type != SHT_RELA:
            continue
        off, size, _link, _info, _align, entsize = struct.unpack_from('<QQIIQQ', b, sh + 0x18)
        for r in range(off, off + size, entsize or 24):
            info, addend = struct.unpack_from('<Qq', b, r + 8)
            if (info & 0xffffffff) == R_X86_64_32 and addend < 0:
                struct.pack_into('<Q', b, r + 8, (info & ~0xffffffff) | R_X86_64_32S)
                changed += 1
    if changed:
        with open(path, 'wb') as fh:
            fh.write(b)
    return changed


def main():
    for p in sys.argv[1:]:
        fix(p)


if __name__ == '__main__':
    main()
