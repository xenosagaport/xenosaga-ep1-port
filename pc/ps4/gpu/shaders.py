#!/usr/bin/env python3
"""GCN machine code for the OpenGL renderer's shaders: gcn_shaders.h, gcn_shaders.bin.

    python3 pc/ps4/gpu/shaders.py DIR...

DIR: what grab.c saved from the PC build, one directory for each XENO_PC_GL_SCALE
(s<n>.vert/.frag/.comp, links): run the Linux 64-bit build with LD_PRELOAD=grab.so GRAB=dir
XENO_PC_RENDERER=gl XENO_PC_GL_SCALE=n XENO_PC_NO_TEXTURES=1 to a saved game's field. Needs glslangValidator, spirv-dis and a Mesa build
with radv-export.patch and the amdgpu drm-shim (MESA_BUILD, default ~/ps4-dev/mesa-build);
its RADV compiles for Bonaire, the PC chip of the PS4's GCN generation.

The console build only needs the two files made here; they are committed.
A program is found by the hash of its GLSL, so a changed shader shows up at
the start ("no GCN code for ..."): run this again then.
"""
import concurrent.futures
import os
import re
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
MESA = os.environ.get('MESA_BUILD') or os.path.expanduser('~/ps4-dev/mesa-build')
ADDR_HI = 0x10                      # gpu.c: descriptors live at 0x10'xxxxxxxx
UBO = 15                            # binding of the plain uniforms
TEX = 16                            # texture unit 0 (OpenGL numbers textures and buffers separately)
# GlVert (pc_gs_gl.inc): location:VkFormat:offset
VERT = '56,0:103:0,1:98:8,2:109:16,3:100:44,4:106:32,5:103:48,6:98:12'


EARLY = "    return;\n  }\n#endif\n  float k = 0.0;"


def one_exit(x):
    """The draw shader without its return in the middle: shadPS4 exports the wrong registers
    (pink) for the code after such an early exit. The console itself is fine with both."""
    if 'if (SS(S_FETCH) != 0) {' not in x:
        return x
    assert x.count(EARLY) == 1, 'the draw shader changed: one_exit() no longer fits'
    x = x.replace(EARLY, "  }\n#endif\n#ifndef LEAN\n  if (SS(S_FETCH) == 0)\n#endif\n  {\n  float k = 0.0;")
    return x[:x.rindex('}')] + "}\n}\n"


def fnv(data, h=0xcbf29ce484222325):
    for c in data:
        h = ((h ^ c) * 0x100000001b3) & 0xffffffffffffffff
    return h


VARY = ['v_col', 'v_colf', 'v_fog', 'v_stq', 'v_uv', 'v_zm', 'v_sid']      # passed from the vertex to the pixel shader


def spv_info(path):
    """bindings {n: type}, plain uniforms {name: (offset, words)}, number of vertex inputs"""
    t = subprocess.run(['spirv-dis', '--raw-id', '--no-color', path], capture_output=True, text=True, check=True).stdout
    bind = dict(re.findall(r'OpDecorate (%\d+) Binding (\d+)', t))
    bb = set(re.findall(r'OpDecorate (%\d+) BufferBlock', t))
    ptr = {a: b for a, b in re.findall(r'(%\d+) = OpTypePointer \w+ (%\d+)', t)}
    ty = dict(re.findall(r'(%\d+) = OpType(\w+ ?[^\n]*)', t))
    const = dict(re.findall(r'(%\d+) = OpConstant %\d+ (\d+)', t))
    loc = set(re.findall(r'OpDecorate (%\d+) Location', t))
    res, uni, nin = {}, {}, 0
    for v, pt, sc in re.findall(r'(%\d+) = OpVariable (%\d+) (\w+)', t):
        if sc == 'Input' and v in loc:
            nin += 1
        if v not in bind:
            continue
        n = int(bind[v])
        res[n] = 't' if sc == 'UniformConstant' else 's' if sc == 'StorageBuffer' or ptr[pt] in bb else 'u'
        if res[n] == 't' and ty[ptr[pt]].startswith('Array'):
            res[n] = 't' + const[ty[ptr[pt]].split()[2]]
        if res[n] == 'u':
            s = ptr[pt]
            for i, m in enumerate(ty[s].split()[1:]):
                name = re.search(rf'OpMemberName {s} {i} "(\w+)"', t).group(1)
                off = int(re.search(rf'OpMemberDecorate {s} {i} Offset (\d+)', t).group(1))
                words, e = 1, m
                stride = 4
                if ty[e].startswith('Array'):
                    words = int(const[ty[e].split()[2]])
                    stride = int(re.search(rf'OpDecorate {e} ArrayStride (\d+)', t).group(1))
                    e = ty[e].split()[1]
                elif ty[e].startswith('Vector'):
                    words = int(ty[e].split()[2])
                uni[name] = (off, words, stride)
    return res, uni, nin


def read_regs(path):
    return {k: int(v) for k, v in (l.split() for l in open(path))}


def one(job):
    d, shaders, mode, icd, tool = job
    stages = [s.rsplit('.', 1)[1] for s in shaders]
    with tempfile.TemporaryDirectory() as w:
        test = os.environ.get('GLSL_TEST')      # a file with code to put at the end of the main drawing program (for finding faults)
        for s in shaders:
            x = open(os.path.join(d, s)).read()
            # GL pairs what the stages pass on by name; glslang would number it in each stage in the order of its use
            x = re.sub(r'((?:flat |noperspective )(?:in|out) \w+ (v_\w+);)', lambda m: f'layout(location = {VARY.index(m[2])}) {m[1]}', x)
            x = one_exit(x)
            if test and 'index = 1' in x:
                i = x.rindex('}')
                x = x[:i] + open(test).read() + x[i:]
            open(f'{w}/{s}', 'w').write(x)
        d = w
        r = subprocess.run(['glslangValidator', '-V', '-R', '--auto-map-locations', '--shift-combined-sampler-binding', str(TEX), '--sdub', 'U', '0', str(UBO),
                            *[os.path.join(d, s) for s in shaders]], cwd=w, capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'{shaders}: {r.stdout[-2000:]}')
        res, uni, nin = {}, {}, 0
        for s in stages:
            a, b, c = spv_info(f'{w}/{s}.spv')
            res.update(a)
            uni.update(b)
            nin = c if s == 'vert' else nin
        env = dict(os.environ, LD_PRELOAD=f'{MESA}/src/amd/drm-shim/libamdgpu_noop_drm_shim.so', AMDGPU_GPU_ID='bonaire',
                   VK_DRIVER_FILES=icd, MESA_SHADER_CACHE_DISABLE='true', RADV_EXPORT=f'{w}/x', RADV_EXPORT_HI=str(ADDR_HI))
        r = subprocess.run([tool, mode, ','.join(f'{n}:{t}' for n, t in sorted(res.items())) or '-', VERT if nin == 7 else '-',
                            *[f'{w}/{s}.spv' for s in stages]], env=env, capture_output=True, text=True)
        if r.returncode:
            sys.exit(f'{shaders}: {r.stdout}{r.stderr[-1000:]}')
        out = {'mode': mode, 'res': res, 'uni': uni, 'nin': nin, 'set': {}, 'st': {}}
        for l in open(f'{w}/x.set') if os.path.exists(f'{w}/x.set') else []:
            b, _, off, _ = map(int, l.split())
            out['set'][b] = off
        for s in ('vs', 'ps', 'cs'):
            if os.path.exists(f'{w}/x.{s}'):
                out['st'][s] = (read_regs(f'{w}/x.{s}'), open(f'{w}/x.{s}.bin', 'rb').read())
        return out


def jobs_of(d, icd, tool):
    links = {}
    for l in open(f'{d}/links'):
        p, s = l.split()
        f = next(f'{n}.{x}' for n in (f's{s}', s) for x in ('vert', 'frag', 'comp') if os.path.exists(f'{d}/{n}.{x}'))
        links.setdefault(p, []).append(f)
    for p, ss in links.items():
        ss.sort(key=lambda f: -ord(f.rsplit('.', 1)[1][0]))         # vert, frag
        src = [open(f'{d}/{s}', 'rb').read() for s in ss]
        h = fnv(src[0])
        for x in src[1:]:
            h = (h * 31 + fnv(x)) & 0xffffffffffffffff
        if ss[0].endswith('.comp'):
            modes = ['comp']
        elif b'index = 1' in src[1]:
            modes = ['color', 'blend']
        else:
            modes = ['depth' if b'#define DEPTH 1' in src[1] else 'color']
        for m in modes:
            yield h, (d, ss, m, icd, tool)


def ps_inputs(vs, ps):
    """SPI_PS_INPUT_CNTL_n, as radv_emit_ps_inputs"""
    assert not ps['other_shaded'] and not ps['has_pcoord']
    out = []
    for i in range(32):
        if ps['input_mask'] >> i & 1:
            o = vs[f'param{i}']
            if o == 255:
                out.append(0x20)
            elif o >= 64:
                out.append(0x20 | (o - 64) << 8)
            else:
                out.append(o | (0 if ps['float32_shaded_mask'] >> len(out) & 1 else 1 << 10))
    assert len(out) == ps['num_inputs']
    return out


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    dirs = [f'{HERE}/glsl'] + sys.argv[1:]
    with tempfile.TemporaryDirectory() as t:
        icd, tool = f'{t}/icd.json', f'{t}/pipeline'
        open(icd, 'w').write('{"ICD":{"api_version":"1.4.0","library_path":"%s/src/amd/vulkan/libvulkan_radeon.so"},'
                             '"file_format_version":"1.0.1"}' % MESA)
        subprocess.run(['gcc', '-O1', '-o', tool, f'{HERE}/pipeline.c', '-lvulkan'], check=True)
        js = {}
        for d in dirs:
            for h, j in jobs_of(d, icd, tool):
                js.setdefault((h, j[2]), j)
        with concurrent.futures.ThreadPoolExecutor(max(4, (os.cpu_count() or 8) * 3 // 4)) as ex:
            res = list(ex.map(one, js.values()))
    code, lines, seen = bytearray(), [], {}
    for (h, mode), r in zip(js, res):
        st = r['st']

        def put(s):
            x0, b = st[s]
            if b not in seen:
                while len(code) % 256:
                    code.append(0)
                seen[b] = len(code)
                # as PS4 compilers do (emulators need it): the first instruction, s_mov_b32 vcc_hi, tells where
                # the label with the length and hash is, in units of 8 bytes less one; the label follows the code
                x = b + b'\0' * (-len(b) % 8)
                x = struct.pack('<II', 0xBEEB03FF, (len(x) + 8) // 8 - 1) + x
                x += struct.pack('<7sBIIQI', b'OrbShdr', 0, x0['exec_size'] + 8 << 8, 0, fnv(b), 0)
                code.extend(x)
                code.extend(b'\0' * 256)                    # the chip reads ahead
            return seen[b]

        def sg(x, n):
            return x.get(n, -1)
        name = js[h, mode][1][-1].rsplit('.', 1)[0]
        f = [f'.hash = {h:#x}u, .name = "{name}"', f'.mode = GCN_{mode.upper()}', f'.nin = {r["nin"]}']
        size = max([o + (96 * int(r['res'][b][1:] or 1) if r['res'][b][0] == 't' else 16) for b, o in r['set'].items()], default=0)
        f.append(f'.set_size = {size}')
        f.append('.res = { ' + ', '.join(f'{{ {b}, \'{t[0]}\', {r["set"][b]}, {t[1:] or 1} }}' for b, t in sorted(r['res'].items())) + ' }')
        f.append('.uni = { ' + ', '.join(f'{{ "{n}", {o}, {c}, {s} }}' for n, (o, c, s) in r['uni'].items()) + ' }')
        f.append(f'.uni_size = {max([o + c * s for o, c, s in r["uni"].values()], default=0)}')
        for s, (x, b) in st.items():
            assert not x['scratch'] and x['sgpr_scratch'] == 0 and sg(x, 'sgpr_push') < 0 and sg(x, 'sgpr_indirect_sets') < 0, (s, x)
            f.append(f'.{s} = {{ {put(s)}, {x["code_size"] + 8}, {x["rsrc1"]:#x}, {x["rsrc2"]:#x}, {sg(x, "sgpr_set0")} }}')
        if 'cs' in st:
            x = st['cs'][0]
            assert x.get('sgpr_grid_count', 2) == 2, x          # a pointer to the group counts
            f.append(f'.cs_grid = {sg(x, "sgpr_grid")}, .cs_threads = {{ {x["threads_x"]}, {x["threads_y"]}, {x["threads_z"]} }}, '
                     f'.cs_limits = {x["resource_limits"]:#x}')
        else:
            v, p = st['vs'][0], st['ps'][0]
            assert not v['needs_draw_id'] and not v['is_ngg'] and sg(p, 'sgpr_ps_state') < 0
            f.append(f'.vs_vb = {sg(v, "sgpr_vb")}, .vs_base = {sg(v, "sgpr_base_vertex")}, .vs_base_count = {v.get("sgpr_base_vertex_count", 0)}')
            f.append(', '.join(f'.{n} = {v[n]:#x}' for n in ('spi_vs_out_config', 'spi_shader_pos_format', 'pa_cl_vs_out_cntl', 'vgt_reuse_off')))
            f.append(', '.join(f'.{n} = {p[n]:#x}' for n in ('db_shader_control', 'spi_ps_input_ena', 'spi_ps_input_addr', 'spi_ps_in_control',
                                                            'spi_shader_z_format', 'spi_shader_col_format', 'cb_shader_mask')))
            i = ps_inputs(v, p)
            f.append(f'.ninputs = {len(i)}, .inputs = {{ ' + ', '.join(f'{x:#x}' for x in i) + ' }')
        lines.append('    { /* ' + ' + '.join(js[h, mode][1]) + ' */\n        ' + ',\n        '.join(f) + ' },')
    open(f'{HERE}/gcn_shaders.bin', 'wb').write(code)
    open(f'{HERE}/gcn_shaders.h', 'w').write('/* generated by pc/ps4/gpu/shaders.py */\n'
                                             f'#define GCN_ADDR_HI {ADDR_HI:#x}u\n#define GCN_CODE_SIZE {len(code)}\n'
                                             f'#define GCN_VERT {", ".join(v.split(":")[-1] for v in VERT.split(","))}\n'
                                             'static const GcnProg gcn_progs[] = {\n' + '\n'.join(lines) + '\n};\n')
    print(f'{len(lines)} programs, {len(code)} bytes of code')


main()
