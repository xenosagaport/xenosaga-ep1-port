#!/usr/bin/env python3
"""Puts an HD texture pack (pc/docs/hd-textures.md) into one file, for the PS4.

    python3 -I hd_pak.py <pack.zip or folder> <out.pak> [--max 2048]

--max N: pictures with a side longer than N are halved until they fit (a
4096x4096 menu page is 16 MB to read from a hard disk, and far finer than a
1080p picture shows); they are compressed again (DXT5) with ImageMagick.

The file: see hd_pak_open in pc/src/pc_gs_hdtex.inc.
"""
import argparse
import concurrent.futures
import hashlib
import os
import re
import struct
import subprocess
import sys
import tempfile
import zipfile

H = '([0-9a-fA-F]+)'
NAMES = [(re.compile(x + r'\.dds$', re.I), k) for x, k in (
    (rf'{H}-{H}-r(\d+)x(\d+)-{H}', 'tcwhb'), (rf'{H}-r(\d+)x(\d+)-{H}', 'twhb'), (rf'{H}-{H}-r{H}-{H}', 'tcrb'),
    (rf'{H}-r{H}-{H}', 'trb'), (rf'{H}-{H}-{H}', 'tcb'), (rf'{H}-{H}', 'tb'))]
PSMCT32, PSMT8, PSMT4 = 0, 0x13, 0x14


def s16(v):
    return v - 65536 if v & 32768 else v


def parse(name):
    """texture hash, palette hash, region width, height, bits (hd_parse)"""
    for x, kinds in NAMES:
        m = x.match(name)
        if not m:
            continue
        v = {k: int(g, 10 if k in 'wh' else 16) for k, g in zip(kinds, m.groups())}
        if 'r' in v:
            r = v['r']
            v['w'] = s16(r >> 16 & 0xFFFF) - s16(r & 0xFFFF)
            v['h'] = s16(r >> 48 & 0xFFFF) - s16(r >> 32 & 0xFFFF)
        b = v['b']
        if (b & 63) in (PSMT8, PSMT4) or ((b & 63) == PSMCT32 and not v.get('c')):
            return v['t'], v.get('c', 0), v.get('w', 0) & 0xFFFFFFFF, v.get('h', 0) & 0xFFFFFFFF, b & 0x3FFF
        return None
    return None


def dxt5(data, w, h):
    """RGBA8 array of a DXT5 picture"""
    import numpy as np
    b = np.frombuffer(data, np.uint8, (w + 3) // 4 * ((h + 3) // 4) * 16).reshape(-1, 16).astype(np.int32)
    a0, a1 = b[:, 0], b[:, 1]
    pal = np.zeros((len(b), 8), np.int32)
    pal[:, 0], pal[:, 1] = a0, a1
    big = a0 > a1
    for i in range(1, 7):
        pal[:, i + 1] = np.where(big, ((7 - i) * a0 + i * a1) // 7, ((5 - i) * a0 + i * a1) // 5 if i < 5 else 0 if i == 5 else 255)
    bits = sum(b[:, 2 + i].astype(np.int64) << 8 * i for i in range(6))
    alpha = np.take_along_axis(pal, np.stack([(bits >> 3 * i & 7) for i in range(16)], 1), 1)
    c = [b[:, 8] | b[:, 9] << 8, b[:, 10] | b[:, 11] << 8]
    col = np.zeros((len(b), 4, 3), np.int32)
    for i in (0, 1):
        r, g, l = c[i] >> 11, c[i] >> 5 & 63, c[i] & 31
        col[:, i] = np.stack([r << 3 | r >> 2, g << 2 | g >> 4, l << 3 | l >> 2], 1)
    col[:, 2] = (2 * col[:, 0] + col[:, 1]) // 3
    col[:, 3] = (col[:, 0] + 2 * col[:, 1]) // 3
    sel = b[:, 12] | b[:, 13] << 8 | b[:, 14] << 16 | b[:, 15].astype(np.int64) << 24
    sel = np.stack([(sel >> 2 * i & 3) for i in range(16)], 1)
    out = np.empty((len(b), 16, 4), np.uint8)
    out[..., :3] = np.take_along_axis(col, sel[..., None], 1)
    out[..., 3] = alpha
    return out.reshape((h + 3) // 4, (w + 3) // 4, 4, 4, 4).swapaxes(1, 2).reshape((h + 3) // 4 * 4, (w + 3) // 4 * 4, 4)[:h, :w]


def halve(px):
    """colours count by their alpha: what is invisible does not bleed into the edges"""
    import numpy as np
    p = px[:px.shape[0] & ~1, :px.shape[1] & ~1].astype(np.float32)
    q = np.stack([p[0::2, 0::2], p[1::2, 0::2], p[0::2, 1::2], p[1::2, 1::2]])
    w = q[..., 3:] + 1 / 64
    rgb = (q[..., :3] * w).sum(0) / w.sum(0)
    return np.concatenate([rgb, q[..., 3:].mean(0)], 2)


def shrink(data, most):
    w, h = struct.unpack_from('<I', data, 16)[0], struct.unpack_from('<I', data, 12)[0]
    if max(w, h) <= most or data[84:88] != b'DXT5' or struct.unpack_from('<I', data, 28)[0] > 1:
        return data
    px = dxt5(data[128:], w, h)
    while max(w, h) > most:
        px = halve(px)
        h, w = px.shape[:2]
    px = (px + 0.5).clip(0, 255).astype('uint8')
    with tempfile.TemporaryDirectory() as t:
        r = subprocess.run(['magick', '-limit', 'thread', '1', '-size', f'{w}x{h}', '-depth', '8', 'rgba:-', '-define', 'dds:compression=dxt5', '-define',
                            'dds:mipmaps=0', '-define', 'dds:cluster-fit=true', f'{t}/o.dds'], input=px.tobytes(), capture_output=True)
        out = open(f'{t}/o.dds', 'rb').read() if r.returncode == 0 else b''
    if out[84:88] != b'DXT5' or len(out) < 128 + w * h:
        sys.exit(f'ImageMagick made no DXT5 picture: {r.stderr.decode()[-300:]}')
    hdr = bytearray(data[:128])
    struct.pack_into('<II', hdr, 12, h, w)
    struct.pack_into('<I', hdr, 20, w * h)
    return bytes(hdr) + out[128:128 + w * h]


ZIPS = {}


def read(job):
    src, name, most = job
    if os.path.isdir(src):
        data = open(os.path.join(src, name), 'rb').read()
    else:
        z = ZIPS.setdefault(src, None) or ZIPS.__setitem__(src, zipfile.ZipFile(src)) or ZIPS[src]
        data = z.read(name)
    return shrink(data, most) if most else data


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pack')
    ap.add_argument('out')
    ap.add_argument('--max', type=int, default=0)
    a = ap.parse_args()
    if os.path.isdir(a.pack):
        names = [os.path.relpath(os.path.join(d, f), a.pack) for d, _, fs in os.walk(a.pack) for f in fs]
    else:
        names = [i.filename for i in zipfile.ZipFile(a.pack).infolist() if not i.is_dir()]
    todo, keys = [], {}
    for n in sorted(names, key=lambda n: ('/pc-port/' not in '/' + n, n)):
        k = parse(os.path.basename(n))
        if k is None:
            continue
        if k in keys:
            print(f'twice: {n} and {keys[k]}; the latter is used')
            continue
        keys[k] = n
        todo.append((k, n))
    at = (16 + 48 * len(todo) + 4095) & ~4095
    table, seen, saved = [], {}, 0
    with open(a.out + '.part', 'wb') as f, concurrent.futures.ProcessPoolExecutor(max(1, (os.cpu_count() or 2) * 2 // 3)) as ex:
        f.seek(at)
        for i, ((k, n), d) in enumerate(zip(todo, ex.map(read, [(a.pack, n, a.max) for _, n in todo], chunksize=4))):
            h = hashlib.sha256(d).digest()
            if h in seen:
                saved += len(d)
            else:
                seen[h] = at
                f.write(d)
                f.write(b'\0' * (-len(d) % 512))
                at += (len(d) + 511) & ~511
            p = '/' + n
            table.append(struct.pack('<QQIIIIQII', *k, ('/pc-port/' in p) | ('/soft-shadow/' in p) << 1, seen[h], len(d), 0))
            if i % 2000 == 0:
                print(f'{i} of {len(todo)}', flush=True)
        f.seek(0)
        f.write(struct.pack('<8sII', b'XENOHDP1', len(todo), 0) + b''.join(table))
    os.replace(a.out + '.part', a.out)
    print(f'{len(todo)} pictures, {at / 1e9:.2f} GB ({saved / 1e6:.0f} MB stored once instead of several times)')


if __name__ == '__main__':
    main()
