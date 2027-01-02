#!/usr/bin/env python3
"""Build the PS4 homebrew package of Episode I: build-ps4/*.pkg.

    python3 pc/ps4/build.py            (everything, from the repository root or anywhere)
    python3 pc/ps4/build.py --probe    (also XenoProbe, the console test app)

Needs the OpenOrbis toolchain (OO_PS4_TOOLCHAIN, default ~/ps4-dev/OpenOrbis/PS4Toolchain),
clang, lld, dotnet (8 or newer) and what the Linux 64-bit build needs.

The game objects are the ones of the Linux 64-bit build (pc/configure.py
--x86-64: gcc -mx32, converted to ELF64), so that build runs first. Then:

  xeno1.img   game objects + pc/src (clang, PS4 headers, not position
              independent) + libchdr, linked at 0x08000000. What it needs from
              outside (C library, kernel, SDL calls) goes through a generated
              table of stubs, image_imports.S.
  eboot.bin   the loader (pc/ps4/loader), an ordinary OpenOrbis program with
              the other end of that table, loader_imports.S.

No game data goes into the package (the loader asks for the player's disc).
"""
import concurrent.futures
import glob
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
TC = os.environ.get('OO_PS4_TOOLCHAIN') or os.path.expanduser('~/ps4-dev/OpenOrbis/PS4Toolchain')
SDL = os.environ.get('PS4_SDL_HEADERS') or os.path.join(TC, 'include')
B = 'build-ps4'
G = 'build-pc64'                    # the Linux 64-bit build: game objects, generated files
UNITS = ['main', 'ov01', 'ov02', 'ov10', 'ov11', 'ov12']
TARGET = ['--target=x86_64-pc-freebsd12-elf', '-nostdlibinc', '-isysroot', TC]
INC = ['-isystem', f'{TC}/include']
# -mno-avx: pc_fpu.c decodes the SSE instructions that trap
CPU = ['-msse4.1', '-mssse3', '-mno-avx', '-mtune=btver2']
IMAGE_CF = (['clang'] + TARGET + ['-fno-pic', '-mcmodel=small', '-fno-stack-protector', '-femulated-tls', '-std=gnu11', '-O2',
            '-g', '-Wno-everything', '-Werror=implicit-function-declaration', '-Werror=int-conversion',
            '-Werror=incompatible-function-pointer-types', '-Ipc/ps4/include', '-Ipc/include', f'-I{G}/gen', f'-I{B}/hostinc'] + INC +
            ['-include', 'pc/ps4/include/ps4_compat.h', '-DXENO_PC_X64=1', '-DXENO_PS4=1', '-D_GNU_SOURCE'] + CPU)
# the two files that run nearly all the time on threads of their own (3D maths, picture)
AVX = ['-mavx', '-mprefer-vector-width=128']
AVX_FILES = {'pc/src/pc_vu1.c', 'pc/src/pc_gs.c'}
LOADER_CF = (['clang'] + TARGET + ['-fPIC', '-ftls-model=initial-exec', '-funwind-tables', '-std=gnu2x', '-O2', '-g', '-Wall',
             '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-deprecated-non-prototype', '-Wno-microsoft-fixed-enum',
             '-Ipc/ps4/include', f'-I{B}/hostinc'] + INC + ['-D_GNU_SOURCE'] + CPU)
if '--dirty' in sys.argv:                  # test: new memory is full of rubbish (runtime.c, fresh)
    LOADER_CF.append('-DPS4_DIRTY=1')
LINKER_MADE = re.compile(r'^(__executable_start|etext|_etext|edata|end|_end|__init_array_(start|end)|__(start|stop)_\w+)$')
DATA_IMPORTS = {'stdin', 'stdout', 'stderr', 'environ', '__environ'}


def run(cmd, **kw):
    r = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, **kw)
    if r.returncode:
        sys.exit(f'failed: {" ".join(map(str, cmd))[:400]}\n{r.stdout[-6000:]}')
    return r.stdout


def newer(out, deps):
    return not os.path.exists(out) or any(os.path.getmtime(d) > os.path.getmtime(out) for d in deps if os.path.exists(d))


def compile_all(jobs):
    """jobs: (object, source, flags); skips objects newer than all they were made from (clang's .d files)."""
    def one(j):
        out, src, cf = j
        dep = out + '.d'
        deps = open(dep).read().replace('\\\n', ' ').split()[1:] if os.path.exists(dep) else None
        if deps is None or newer(out, deps + [src, 'pc/ps4/build.py']):
            os.makedirs(os.path.dirname(out), exist_ok=True)
            r = subprocess.run(cf + ['-MD', '-MF', dep, '-c', src, '-o', out], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            if r.stdout.strip():
                print(r.stdout.strip()[:3000])
            return 1 if r.returncode == 0 else -1
        return 0
    with concurrent.futures.ThreadPoolExecutor(max(2, (os.cpu_count() or 4) * 2 // 3)) as ex:
        done = list(ex.map(one, jobs))
    if -1 in done:
        sys.exit(f'{done.count(-1)} files did not compile')
    return sum(done)


def symbols(path, undefined):
    out = run(['nm', '-P', '-u' if undefined else '-g', path])
    return {l.split()[0] for l in out.splitlines() if l.strip() and l.split()[1] not in ('w' if undefined else 'Uw')}


def write_if_changed(path, text):
    if not os.path.exists(path) or open(path).read() != text:
        open(path, 'w').write(text)


def fnv(names):
    h = 0xcbf29ce484222325
    for c in '\n'.join(names).encode():
        h = ((h ^ c) * 0x100000001b3) & 0xffffffffffffffff
    return h


def imports(names, rt_syms):
    """The image's stubs and the loader's table, in the same order."""
    funcs = [n for n in names if n not in DATA_IMPORTS]
    data = [n for n in names if n in DATA_IMPORTS]
    order = funcs + data
    img = ['/* generated by pc/ps4/build.py */', '    .text']
    for i, n in enumerate(funcs):
        img += [f'    .globl {n}', f'    .type {n},@function', f'{n}: jmp *ps4_import_slots+{8 * i}(%rip)']
    img += ['    .data', '    .p2align 3', '    .globl ps4_import_slots', 'ps4_import_slots:', f'    .zero {8 * len(funcs)}']
    for n in data:          # FILE *stderr and the like: the slot is the variable
        img += [f'    .globl {n}', f'{n}: .quad 0']
    img += ['    .globl ps4_import_count, ps4_import_funcs, ps4_import_hash', f'ps4_import_hash: .quad {fnv(order):#x}',
            f'ps4_import_count: .long {len(order)}', f'ps4_import_funcs: .long {len(funcs)}', '    .section .note.GNU-stack,"",@progbits', '']
    ldr = ['/* generated by pc/ps4/build.py */', '    .section .data.rel.ro,"aw",@progbits', '    .p2align 3',
           '    .globl ps4_imports, ps4_imports_count, ps4_imports_hash', 'ps4_imports:']
    for n in order:
        ldr.append(f'    .quad {"ps4_" + n if "ps4_" + n in rt_syms else n}' + (' # variable' if n in data else ''))
    ldr += [f'ps4_imports_hash: .quad {fnv(order):#x}', f'ps4_imports_count: .long {len(order)}', '']
    return '\n'.join(img), '\n'.join(ldr), funcs, data


def pkgtool():
    """OpenOrbis' PkgTool.Core on the system's .NET (its own .NET 3 wants OpenSSL 1)."""
    d = f'{B}/pkgtool'
    dll = f'{d}/PkgTool.Core.dll'
    if not os.path.exists(dll):
        os.makedirs(d, exist_ok=True)
        env = dict(os.environ, DOTNET_BUNDLE_EXTRACT_BASE_DIR=os.path.abspath(f'{d}/unpack'),
                   DOTNET_SYSTEM_GLOBALIZATION_INVARIANT='1')
        subprocess.run([f'{TC}/bin/linux/PkgTool.Core'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for n in ('PkgTool.Core.dll', 'LibOrbisPkg.Core.dll'):
            shutil.copy(glob.glob(f'{d}/unpack/**/{n}', recursive=True)[0], d)
        shutil.rmtree(f'{d}/unpack')
        open(f'{d}/PkgTool.Core.runtimeconfig.json', 'w').write(
            '{"runtimeOptions":{"tfm":"net8.0","framework":{"name":"Microsoft.NETCore.App","version":"8.0.0"},'
            '"rollForward":"Major","configProperties":{"System.Globalization.Invariant":true}}}')
    return ['dotnet', dll]


def icon(path, lines):
    from PIL import Image, ImageDraw, ImageFont
    im = Image.new('RGB', (512, 512), (14, 18, 40))
    d = ImageDraw.Draw(im)
    f = next((p for p in ('/usr/share/fonts/TTF/DejaVuSans-Bold.ttf', '/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf')
              if os.path.exists(p)), None)
    d.rectangle((20, 20, 491, 491), outline=(110, 160, 255), width=5)
    for i, (t, size) in enumerate(lines):
        d.text((256, 190 + i * 110), t, font=ImageFont.truetype(f, size) if f else None, anchor='mm', fill=(232, 236, 255))
    im.save(path)


def package(name, title_id, content, title, eboot, files, icon_lines):
    """build-ps4/<name>/ with the package's tree -> build-ps4/<name>.pkg"""
    d = f'{B}/{name}'
    shutil.rmtree(d, ignore_errors=True)
    for s in ('sce_sys/about', 'sce_module'):
        os.makedirs(f'{d}/{s}')
    sample = f'{TC}/samples/hello_world'
    shutil.copy(eboot, f'{d}/eboot.bin')
    shutil.copy(f'{sample}/sce_sys/about/right.sprx', f'{d}/sce_sys/about/')
    for m in ('libc.prx', 'libSceFios2.prx'):
        shutil.copy(f'{sample}/sce_module/{m}', f'{d}/sce_module/')
    for f in files:
        shutil.copy(f, d)
    icon(f'{d}/sce_sys/icon0.png', icon_lines)
    cid = f'IV0000-{title_id}_00-{content}'
    assert len(cid) == 36, cid
    tool = pkgtool()
    sfo = f'{d}/sce_sys/param.sfo'
    run(tool + ['sfo_new', sfo])
    # ATTRIBUTE 0x800000: made for the PS4 Pro too, which otherwise runs it with no more than a PS4's graphics power
    for key, typ, size, val in (('APP_TYPE', 'Integer', 4, 1), ('APP_VER', 'Utf8', 8, '01.00'), ('ATTRIBUTE', 'Integer', 4, 0x800000),
                                ('CATEGORY', 'Utf8', 4, 'gd'), ('CONTENT_ID', 'Utf8', 48, cid),
                                ('DOWNLOAD_DATA_SIZE', 'Integer', 4, 0), ('SYSTEM_VER', 'Integer', 4, 0),
                                ('TITLE', 'Utf8', 128, title), ('TITLE_ID', 'Utf8', 12, title_id), ('VERSION', 'Utf8', 8, '01.00')):
        run(tool + ['sfo_setentry', sfo, key, '--type', typ, '--maxsize', str(size), '--value', str(val)])
    tree = [os.path.relpath(os.path.join(r, f), d) for r, _, fs in os.walk(d) for f in fs]
    cwd = os.path.join(ROOT, d)
    for cmd in ([f'{TC}/bin/linux/create-gp4', '-out', 'pkg.gp4', f'--content-id={cid}', '--files', ' '.join(sorted(tree))],
                ['dotnet', os.path.join(ROOT, tool[1]), 'pkg_build', 'pkg.gp4', '..']):
        r = subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if r.returncode:
            sys.exit(f'failed: {cmd[:3]}\n{r.stdout[-3000:]}')
    os.remove(f'{d}/pkg.gp4')
    out = f'{B}/{name}.pkg'
    os.replace(f'{B}/{cid}.pkg', out)
    check = run(tool + ['pkg_validate', out])
    if any(l.strip() and '[OK]' not in l for l in check.splitlines()):
        sys.exit('the package does not validate:\n' + check)
    print(f'{out}: {os.path.getsize(out) / 1e6:.1f} MB, valid')


def fself(elf, eboot):
    run([f'{TC}/bin/linux/create-fself', f'-in={elf}', f'-out={elf}.oelf', '--eboot', eboot, '--paid', '0x3800000000000011'],
        env=dict(os.environ, OO_PS4_TOOLCHAIN=TC))


# alloc.c: the C library's heap and files, one thread at a time
WRAP = ['malloc', 'calloc', 'realloc', 'free', 'fopen', 'fclose', 'fflush', 'vfprintf', 'fputc', 'fputs', 'puts', 'fwrite',
        'fprintf', 'vprintf', 'printf']


def link_loader(out, objs, wrap=True):
    if wrap:
        compile_all([(f'{B}/ldr/alloc.o', 'pc/ps4/loader/alloc.c', LOADER_CF)])
        # named here so that the archive's simpler second malloc (lite_malloc) is not pulled in as well
        with open(f'{B}/ldr/malloc.o', 'wb') as f:
            subprocess.run(['llvm-ar', 'p', f'{TC}/lib/libc.a', 'malloc.lo'], stdout=f, check=True)
        objs = objs + [f'{B}/ldr/alloc.o', f'{B}/ldr/malloc.o'] + [f'--wrap={n}' for n in WRAP]
    run(['ld.lld', '-m', 'elf_x86_64', '-pie', '--script', f'{TC}/link.x', '--eh-frame-hdr', f'-L{TC}/lib', *objs, '-o', out,
         '-lc', '-lkernel', '-lSceVideoOut', '-lSceUserService', '-lScePad', '-lSceAudioOut', '-lSceGnmDriver', f'{TC}/lib/crt1.o'])


def main():
    os.chdir(ROOT)
    if not os.path.exists(f'{TC}/link.x'):
        sys.exit(f'OpenOrbis toolchain not found at {TC} (set OO_PS4_TOOLCHAIN)')
    os.makedirs(B, exist_ok=True)
    os.makedirs(f'{B}/hostinc', exist_ok=True)          # xxHash is header-only: borrow just that header
    shutil.copy2('/usr/include/xxhash.h', f'{B}/hostinc/')
    for h in ('GL/glcorearb.h', 'KHR/khrplatform.h'):   # (names and constants only: loader/gl.c is the OpenGL)
        os.makedirs(f'{B}/hostinc/{os.path.dirname(h)}', exist_ok=True)
        shutil.copy2(f'/usr/include/{h}', f'{B}/hostinc/{h}')
    # 1. the game objects and generated sources (shared with the Linux 64-bit build)
    if newer(f'{G}/build.ninja', ['pc/configure.py'] + [d for u in UNITS for d in (f'src/{u}',)]):
        run([sys.executable, 'pc/configure.py', '--x86-64'])
    ovl = [f'{G}/ovl/{u}.o' for u in UNITS] + [f'{G}/ovl/ovl_thunks.o']
    game = ovl + [f'{G}/iop_audio.o']
    run(['ninja', '-f', f'{G}/build.ninja', *game, f'{G}/gen/vu1_aot.inc'])
    # 2. the image
    jobs = [(f'{B}/img/{os.path.splitext(os.path.basename(s))[0]}.o', s, IMAGE_CF + (AVX if s in AVX_FILES else [])) for s in sorted(glob.glob('pc/src/*.c'))]
    # (ps2_data.c reads the data it lacks from the player's disc, so it needs the PS4's headers)
    jobs += [(f'{B}/img/ps2_data.o', f'{G}/ovl/ps2_data.c', IMAGE_CF), (f'{B}/img/libchdr.o', 'pc/third_party/libchdr/unity.c', IMAGE_CF),
             (f'{B}/img/ps4_start.o', 'pc/ps4/image/start.c', IMAGE_CF), (f'{B}/img/ps4_context.o', 'pc/ps4/image/context.S', IMAGE_CF),
             (f'{B}/img/ps4_mem.o', 'pc/ps4/loader/mem.c', IMAGE_CF + ['-fno-builtin'])]
    ldr = [(f'{B}/ldr/{n}.o', f'pc/ps4/loader/{n}.c', LOADER_CF) for n in ('boot_util', 'runtime', 'sdl', 'gl', 'pick', 'setup', 'main')] + \
          [(f'{B}/ldr/{n}.o', f'pc/ps4/loader/{n}.S', LOADER_CF) for n in ('fault',)] + \
          [(f'{B}/ldr/mem.o', 'pc/ps4/loader/mem.c', LOADER_CF + ['-fno-builtin'])]
    jobs += [(o, s, cf + [f'-I{SDL}'] if 'SDL2' not in SDL else cf) for o, s, cf in ldr]
    n = compile_all(jobs)
    print(f'compiled {n} files')
    img_objs = [j[0] for j in jobs if '/img/' in j[0]]
    ldr_objs = [j[0] for j in ldr]
    und = set().union(*(symbols(o, True) for o in game + img_objs))
    dfn = set().union(*(symbols(o, False) for o in game + img_objs))
    script = {m.group(1) for m in re.finditer(r'^(\w+) = ', open(f'{G}/ovl/abs_syms.ld').read(), re.M)}
    names = sorted(x for x in und - dfn - script if not LINKER_MADE.match(x)
                   and x not in ('__real_main', '__wrap_main') and not x.startswith('ps4_import_'))
    rt = set().union(*(symbols(o, False) for o in ldr_objs))
    img_s, ldr_s, funcs, data = imports(names, rt)
    write_if_changed(f'{B}/image_imports.S', img_s)
    write_if_changed(f'{B}/loader_imports.S', ldr_s)
    print(f'imports: {len(funcs)} functions ({sum("ps4_" + x in rt for x in funcs)} replaced), {len(data)} variables')
    compile_all([(f'{B}/img/imports.o', f'{B}/image_imports.S', IMAGE_CF), (f'{B}/ldr/imports.o', f'{B}/loader_imports.S', LOADER_CF)])
    run(['ld.lld', '-m', 'elf_x86_64', '-static', '--no-pie', '--image-base=0x08000000', '-z', 'max-page-size=0x4000',
         '-z', 'nostart-stop-gc', '--wrap=main', '-e', 'ps4_image_start', '-o', f'{B}/xeno1.elf', *game, *img_objs,
         f'{B}/img/imports.o', f'{G}/ovl/abs_syms.ld'])
    run(['llvm-strip', '--strip-all', '-o', f'{B}/xeno1.img', f'{B}/xeno1.elf'])
    # 3. the loader
    link_loader(f'{B}/loader.elf', ldr_objs + [f'{B}/ldr/imports.o'])
    kind = dict(l.split()[:2] for l in run(['nm', '-P', f'{B}/loader.elf']).splitlines())
    bad = [x for x in funcs if kind.get('ps4_' + x if 'ps4_' + x in rt else x, 'U') not in 'TtWwUi']
    if bad:
        sys.exit('imported as functions, but they are variables: ' + ' '.join(bad))
    fself(f'{B}/loader.elf', f'{B}/eboot.bin')
    # 4. the package
    package('Xenosaga1-PS4', 'XENO00001', 'XENOSAGAEP1PORT0', 'Xenosaga Episode I', f'{B}/eboot.bin', [f'{B}/xeno1.img', 'pc/ps4/gpu/gcn_shaders.bin'],
            [('XENOSAGA', 76), ('Episode I', 52)])
    if '--tty' in sys.argv:             # for runs in an emulator from build-ps4/Xenosaga1-PS4/ (not in the package)
        open(f'{B}/Xenosaga1-PS4/log-to-tty', 'w').close()
    if '--probe' in sys.argv:
        compile_all([(f'{B}/ldr/probe.o', 'pc/ps4/probe/probe.c', LOADER_CF)])
        link_loader(f'{B}/probe.elf', [f'{B}/ldr/probe.o', f'{B}/ldr/boot_util.o'])
        fself(f'{B}/probe.elf', f'{B}/probe.bin')
        package('XenoProbe', 'XENP00001', 'XENOPROBE0000000', 'XenoProbe', f'{B}/probe.bin', [], [('Xeno', 90), ('Probe', 90)])
        compile_all([(f'{B}/ldr/viewlog.o', 'pc/ps4/probe/viewlog.c', LOADER_CF)])
        link_loader(f'{B}/viewlog.elf', [f'{B}/ldr/viewlog.o', f'{B}/ldr/boot_util.o'])
        fself(f'{B}/viewlog.elf', f'{B}/viewlog.bin')
        package('XenoLog', 'XENL00001', 'XENOLOG000000000', 'XenoLog', f'{B}/viewlog.bin', [], [('Xeno', 90), ('Log', 90)])
    if '--heaptest' in sys.argv:        # for an emulator: with and without alloc.c
        compile_all([(f'{B}/ldr/heaptest.o', 'pc/ps4/probe/heaptest.c', LOADER_CF)])
        for n in (0, 1):
            link_loader(f'{B}/heap{n}.elf', [f'{B}/ldr/heaptest.o', f'{B}/ldr/boot_util.o'], n == 1)
            fself(f'{B}/heap{n}.elf', f'{B}/heap{n}.bin')
            package(f'HeapTest{n}', 'XENT00001', 'XENOHEAP00000000', 'HeapTest', f'{B}/heap{n}.bin', [], [('Heap', 90), ('Test', 90)])


if __name__ == '__main__':
    main()
