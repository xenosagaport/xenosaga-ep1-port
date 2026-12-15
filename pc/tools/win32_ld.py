#!/usr/bin/env python3
"""Linker script and section fix-up for the Windows build.

    win32_ld.py script out.ld          (i686-w64-mingw32-ld has to be in PATH)
    win32_ld.py fix game.exe

script: the linker's own default script with the PS2 address windows as
sections of the program (why: pc/src/pc_win32.c). A PE image is one piece
without holes (Windows refuses one that has any, Wine does not), so the space
between them is filled with sections of its own:

    0x000F0000  headers (the image base)
    0x000F1000  .gaph
    0x00100000  .eeram   EE RAM
    0x02000000  .gap0
    0x08040000  .text ... the program, about where Linux puts it
                .gap1
    0x10000000  .hwreg   hardware registers, VU memory, GS registers

It also places the ELF sections of the game's objects (.rodata, the overlays'
pc_ovNN_data / pc_ovNN_bss, the language registry pc_lstr) and defines the
symbols GNU ld would on Linux (__start_*, __stop_*, __executable_start, etext, _end).

fix: checks the layout, and sets the access rights ld has no syntax for: the
gaps become inaccessible, so a stray pointer faults as on Linux.
"""
import re
import struct
import subprocess
import sys

IMAGE_BASE = 0xF0000
OVERLAYS = ['ov01', 'ov02', 'ov10', 'ov11', 'ov12']


def script(out):
    s = subprocess.run(['i686-w64-mingw32-ld', '--verbose'], check=True, capture_output=True, text=True).stdout
    s = s.split('=' * 50)[1]

    def sub(a, b, count=1):
        nonlocal s
        if s.count(a) < 1:
            sys.exit(f'win32_ld: the default linker script has no "{a}"')
        s = s.replace(a, b, count)

    m = re.search(r'  \.text  __image_base__ [^\n]*\n  \{\n', s)
    if not m:
        sys.exit('win32_ld: the default linker script has no .text as expected')
    s = s[:m.start()] + '''  .gaph 0x000F1000 (NOLOAD) : { . = 0x0000F000; }
  .eeram 0x00100000 (NOLOAD) : { _pc_eeram = .; . = 0x01F00000; }
  .gap0 0x02000000 (NOLOAD) : { . = 0x06040000; }
  .text 0x08040000 :
  {
    ___executable_start = .;
''' + s[m.end():]
    sub('    PROVIDE (etext = .);\n', '    _etext = .;\n')
    sub('    PROVIDE (_etext = .);\n', '')
    ov = ''
    for u in OVERLAYS:
        for kind, attr in (('data', ''), ('bss', '(NOLOAD) ')):
            ov += (f'  .{u}{kind[0]} BLOCK(__section_alignment__) {attr}: {{ ___start_pc_{u}_{kind} = .; '
                   f'*(pc_{u}_{kind}) ___stop_pc_{u}_{kind} = .; }}\n')
    lstr = '    *(pc_lstr_buf)\n    . = ALIGN(16);\n    ___start_pc_lstr = .;\n    *(pc_lstr)\n    ___stop_pc_lstr = .;\n'
    sub('    __data_end__ = . ;\n', lstr + '    __data_end__ = . ;\n')
    sub('  .rdata BLOCK(__section_alignment__) :', ov + '  .rdata BLOCK(__section_alignment__) :')
    sub('    *(.rdata)\n', '    *(.rdata)\n    *(.rodata .rodata.*)\n')
    # after the last loaded section, before the debug information
    m = re.search(r'\n  /\* Stabs debugging sections|\n  \.stab ', s)
    if not m:
        sys.exit('win32_ld: the default linker script has no debugging sections')
    s = s[:m.start()] + '''
  __end = .;
  __pc_gap1 = ALIGN(0x1000);
  .gap1 __pc_gap1 (NOLOAD) : { . += 0x10000000 - __pc_gap1; }
  .hwreg 0x10000000 (NOLOAD) : { . = 0x02002000; }
''' + s[m.start():]
    open(out, 'w').write(s)


def sections(d):
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    n, opt = struct.unpack_from('<H', d, pe + 6)[0], struct.unpack_from('<H', d, pe + 20)[0]
    base = struct.unpack_from('<I', d, pe + 24 + 28)[0]
    for k in range(n):
        at = pe + 24 + opt + 40 * k
        yield at, d[at:at + 8].rstrip(b'\0').decode(), *struct.unpack_from('<II', d, at + 8), base


def fix(exe):
    d = bytearray(open(exe, 'rb').read())
    want = {'.eeram': (0x00100000, 0x01F00000), '.hwreg': (0x10000000, 0x02002000)}
    end = 0x1000                            # sections have to follow each other without a hole
    for at, name, size, rva, base in sections(d):
        if base != IMAGE_BASE:
            sys.exit(f'win32_ld: image base {base:#x}')
        if name in want and want.pop(name) != (base + rva, size):
            sys.exit(f'win32_ld: {name} at {base + rva:#x}, size {size:#x}')
        if base + rva >= 0x12002000:                                    # debug information, stripped later
            break
        if rva != end:
            sys.exit(f'win32_ld: {name} starts at {base + rva:#x}, the one before ends at {base + end:#x}')
        end = (rva + size + 0xfff) & ~0xfff
        if name in ('.gaph', '.gap0', '.gap1'):
            struct.pack_into('<I', d, at + 36, 0x00000080)              # uninitialized, no access
        elif name in ('.eeram', '.hwreg') or re.match(r'\.ov\d\db$', name):
            struct.pack_into('<I', d, at + 36, 0xC0000080)              # uninitialized, read and write
    if want:
        sys.exit(f'win32_ld: missing {", ".join(want)}')
    open(exe, 'wb').write(d)


if __name__ == '__main__':
    {'script': script, 'fix': fix}[sys.argv[1]](sys.argv[2])
