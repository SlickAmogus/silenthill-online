#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Bake seasonal theme props (GLB) into the game's theme pack.

    python -I tools/theme_bake.py <folder of .glb files> <out.shtheme>

The pack is what pc_port/src/pc_theme.c reads: every model flattened to one
indexed mesh in game axes and units (x, y down, z; 256 = 1 m) with one texture
atlas, drawn as ordinary PSX triangles. Textures that tile are repeated in the
atlas, because a PSX texture page cannot wrap.

Standard library only: the input files come from outside the project.
"""
import json
import math
import struct
import sys
import zlib
import os

# name -> (light height m, reach m, r, g, b). A prop listed here lights its surroundings.
LIGHTS = {
    'christmas_tree_decorated': (1.3, 7.0, 1.00, 0.72, 0.42),
    'christmas_tree_small': (0.5, 3.0, 1.00, 0.72, 0.42),
    'street_lamp_wreath': (3.6, 9.0, 1.00, 0.85, 0.60),
    'string_lights_4m': (-0.2, 4.0, 1.00, 0.70, 0.45),
    'candles_trio': (0.25, 2.5, 1.00, 0.60, 0.30),
    'candle_red': (0.28, 2.0, 1.00, 0.60, 0.30),
    'fireplace_garland': (0.6, 5.0, 1.00, 0.55, 0.25),
}

# Not baked: whole buildings and ground tiles have no place in the game's maps.
SKIP = ('PSX_Christmas_Winter_Town_ALL', 'cabin_snowy', 'shop_bakery', 'shop_general', 'shop_toy',
        'town_house_narrow', 'town_roof_snowy_4m', 'town_wall_brick_4m', 'town_wall_window_4m',
        'tile_frozen_pond_4m', 'tile_icy_road_4m', 'tile_snow_4m', 'tile_snow_path_4m',
        'floor_wood_4m', 'wall_wallpaper_4m')

COMP = {5126: ('f', 4), 5123: ('H', 2), 5125: ('I', 4), 5121: ('B', 1), 5122: ('h', 2), 5120: ('b', 1)}
NUM = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4, 'MAT4': 16}
MAX_REPEAT = 4
GUTTER = 2
NATIVE = 256  # the atlas spans one 256x256 texture page whatever its pixel size


# ---- PNG ---------------------------------------------------------------

def png_decode(data):
    """8-bit RGB / RGBA / palette / grey PNG, not interlaced -> (w, h, RGBA bytes)."""
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError('not a PNG')
    pos = 8
    idat = b''
    plte = trns = None
    w = h = depth = ctype = None
    while pos < len(data):
        n, tag = struct.unpack_from('>I4s', data, pos)
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if tag == b'IHDR':
            w, h, depth, ctype, _, _, lace = struct.unpack('>IIBBBBB', body)
            if lace:
                raise ValueError('interlaced PNG')
        elif tag == b'PLTE':
            plte = body
        elif tag == b'tRNS':
            trns = body
        elif tag == b'IDAT':
            idat += body
        elif tag == b'IEND':
            break
    chans = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[ctype]
    if depth != 8 and not (ctype == 3 and depth in (1, 2, 4)):
        raise ValueError('unsupported PNG depth %d' % depth)
    raw = zlib.decompress(idat)
    bpp = max(1, chans * depth // 8)
    stride = (w * chans * depth + 7) // 8
    out = bytearray(w * h * 4)
    prev = bytearray(stride)
    p = 0
    for y in range(h):
        f = raw[p]
        line = bytearray(raw[p + 1:p + 1 + stride])
        p += 1 + stride
        if f == 1:
            for i in range(bpp, stride):
                line[i] = (line[i] + line[i - bpp]) & 255
        elif f == 2:
            for i in range(stride):
                line[i] = (line[i] + prev[i]) & 255
        elif f == 3:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                line[i] = (line[i] + ((a + prev[i]) >> 1)) & 255
        elif f == 4:
            for i in range(stride):
                a = line[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                pr = a if (pa <= pb and pa <= pc) else (b if pb <= pc else c)
                line[i] = (line[i] + pr) & 255
        prev = line
        for x in range(w):
            o = (y * w + x) * 4
            if ctype == 6:
                out[o:o + 4] = line[x * 4:x * 4 + 4]
            elif ctype == 2:
                out[o:o + 3] = line[x * 3:x * 3 + 3]
                out[o + 3] = 255
            elif ctype == 3:
                if depth == 8:
                    i = line[x]
                else:
                    i = (line[(x * depth) >> 3] >> (8 - depth - ((x * depth) & 7))) & ((1 << depth) - 1)
                out[o:o + 3] = plte[i * 3:i * 3 + 3]
                out[o + 3] = trns[i] if (trns is not None and i < len(trns)) else 255
            elif ctype == 0:
                out[o] = out[o + 1] = out[o + 2] = line[x]
                out[o + 3] = 255
            else:
                out[o] = out[o + 1] = out[o + 2] = line[x * 2]
                out[o + 3] = line[x * 2 + 1]
    return w, h, bytes(out)


def png_encode(w, h, rgba):
    def chunk(tag, body):
        return struct.pack('>I', len(body)) + tag + body + struct.pack('>I', zlib.crc32(tag + body) & 0xFFFFFFFF)
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        raw += rgba[y * w * 4:(y + 1) * w * 4]
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(bytes(raw), 9)) + chunk(b'IEND', b''))


# ---- glTF --------------------------------------------------------------

def glb_load(fn):
    b = open(fn, 'rb').read()
    if b[:4] != b'glTF':
        raise ValueError('not a GLB')
    jl = struct.unpack_from('<I', b, 12)[0]
    return json.loads(b[20:20 + jl]), b[20 + jl + 8:]


def accessor(j, bin0, i):
    a = j['accessors'][i]
    bv = j['bufferViews'][a['bufferView']]
    n = NUM[a['type']]
    f, sz = COMP[a['componentType']]
    off = bv.get('byteOffset', 0) + a.get('byteOffset', 0)
    st = bv.get('byteStride', 0) or sz * n
    return [struct.unpack_from('<' + f * n, bin0, off + k * st) for k in range(a['count'])]


def mat_mul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def node_matrix(n):
    if 'matrix' in n:
        m = n['matrix']
        return [[m[c * 4 + r] for c in range(4)] for r in range(4)]
    t = n.get('translation', [0, 0, 0])
    q = n.get('rotation', [0, 0, 0, 1])
    s = n.get('scale', [1, 1, 1])
    x, y, z, w = q
    r = [[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
         [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
         [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]]
    return [[r[0][0] * s[0], r[0][1] * s[1], r[0][2] * s[2], t[0]],
            [r[1][0] * s[0], r[1][1] * s[1], r[1][2] * s[2], t[1]],
            [r[2][0] * s[0], r[2][1] * s[1], r[2][2] * s[2], t[2]],
            [0, 0, 0, 1]]


def walk(j, idx, parent, out):
    n = j['nodes'][idx]
    m = mat_mul(parent, node_matrix(n))
    if 'mesh' in n:
        out.append((n['mesh'], m))
    for c in n.get('children', []):
        walk(j, c, m, out)


IDENT = [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]


def bake(fn):
    j, bin0 = glb_load(fn)
    inst = []
    scene = j['scenes'][j.get('scene', 0)]
    for root in scene['nodes']:
        walk(j, root, IDENT, inst)

    images = {}

    def image(texIdx):
        src = j['textures'][texIdx]['source']
        if src not in images:
            bv = j['bufferViews'][j['images'][src]['bufferView']]
            o = bv.get('byteOffset', 0)
            images[src] = png_decode(bin0[o:o + bv['byteLength']])
        return src

    verts = []   # (x, y, z, shade) game units
    groups = {}  # image -> list of (i0, i1, i2, [(u,v)*3], emissive)
    light = (0.35, 0.85, 0.40)
    ll = math.sqrt(sum(c * c for c in light))
    light = tuple(c / ll for c in light)

    for meshIdx, m in inst:
        for p in j['meshes'][meshIdx]['primitives']:
            if p.get('mode', 4) != 4:
                continue
            pos = accessor(j, bin0, p['attributes']['POSITION'])
            nrm = accessor(j, bin0, p['attributes']['NORMAL']) if 'NORMAL' in p['attributes'] else None
            uvs = accessor(j, bin0, p['attributes']['TEXCOORD_0']) if 'TEXCOORD_0' in p['attributes'] else None
            idx = [t[0] for t in accessor(j, bin0, p['indices'])] if 'indices' in p else list(range(len(pos)))
            mat = j['materials'][p['material']] if 'material' in p else {}
            tex = mat.get('pbrMetallicRoughness', {}).get('baseColorTexture', {}).get('index')
            if tex is None or uvs is None:
                continue
            img = image(tex)
            emis = any(c > 0.5 for c in mat.get('emissiveFactor', [0, 0, 0]))
            base = len(verts)
            for k, v in enumerate(pos):
                x = m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2] + m[0][3]
                y = m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2] + m[1][3]
                z = m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2] + m[2][3]
                sh = 1.0
                if nrm is not None:
                    n = nrm[k]
                    nx = m[0][0] * n[0] + m[0][1] * n[1] + m[0][2] * n[2]
                    ny = m[1][0] * n[0] + m[1][1] * n[1] + m[1][2] * n[2]
                    nz = m[2][0] * n[0] + m[2][1] * n[1] + m[2][2] * n[2]
                    nl = math.sqrt(nx * nx + ny * ny + nz * nz) or 1.0
                    d = (nx * light[0] + ny * light[1] + nz * light[2]) / nl
                    sh = 0.62 + 0.38 * max(0.0, d)
                # glTF is y up; the game is y down. Turning about x keeps the model unmirrored.
                verts.append((x * 256.0, -y * 256.0, -z * 256.0, sh))
            for t in range(0, len(idx) - 2, 3):
                a, b, c = idx[t], idx[t + 1], idx[t + 2]
                groups.setdefault(img, []).append((base + a, base + b, base + c, [uvs[a], uvs[b], uvs[c]], emis))

    # Per texture: shift each triangle's UVs by whole tiles to start in [0,1), and
    # repeat the texture as often as the widest triangle needs.
    cells = []
    for img, tris in groups.items():
        w, h, _ = images[img]
        ru = rv = 1
        fixed = []
        for (a, b, c, uv, emis) in tris:
            fu = math.floor(min(t[0] for t in uv) + 1e-6)
            fv = math.floor(min(t[1] for t in uv) + 1e-6)
            uv2 = [(t[0] - fu, t[1] - fv) for t in uv]
            ru = max(ru, min(MAX_REPEAT, math.ceil(max(t[0] for t in uv2) - 1e-6)))
            rv = max(rv, min(MAX_REPEAT, math.ceil(max(t[1] for t in uv2) - 1e-6)))
            fixed.append((a, b, c, uv2, emis))
        cells.append({'img': img, 'tris': fixed, 'ru': max(1, ru), 'rv': max(1, rv),
                      'w': w * max(1, ru) + 2 * GUTTER, 'h': h * max(1, rv) + 2 * GUTTER})

    # Shelf packing into the smallest power-of-two square that holds everything.
    size = 64
    while True:
        x = y = shelf = 0
        ok = True
        for c in sorted(cells, key=lambda c: -c['h']):
            if c['w'] > size:
                ok = False
                break
            if x + c['w'] > size:
                x = 0
                y += shelf
                shelf = 0
            if y + c['h'] > size:
                ok = False
                break
            c['x'], c['y'] = x, y
            x += c['w']
            shelf = max(shelf, c['h'])
        if ok:
            break
        size *= 2
        if size > 2048:
            raise ValueError('atlas too large')

    atlas = bytearray(size * size * 4)
    for c in cells:
        w, h, px = images[c['img']]
        for yy in range(c['h']):
            sy = (yy - GUTTER) % h
            for xx in range(c['w']):
                sx = (xx - GUTTER) % w
                o = ((c['y'] + yy) * size + c['x'] + xx) * 4
                s = (sy * w + sx) * 4
                atlas[o:o + 4] = px[s:s + 4]

    scale = NATIVE / float(size)
    triRecs = []
    for c in cells:
        w, h, _ = images[c['img']]
        for (a, b, cc, uv, emis) in c['tris']:
            rec = [a, b, cc]
            for (u, v) in uv:
                u = min(max(u, 0.0), float(c['ru']))
                v = min(max(v, 0.0), float(c['rv']))
                pu = (c['x'] + GUTTER + u * w) * scale
                pv = (c['y'] + GUTTER + v * h) * scale
                rec += [min(255, max(0, int(round(pu)))), min(255, max(0, int(round(pv))))]
            rec.append(1 if emis else 0)
            triRecs.append(rec)

    return verts, triRecs, size, bytes(atlas)


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    src, dst = sys.argv[1], sys.argv[2]
    names = sorted(f[:-4] for f in os.listdir(src) if f.lower().endswith('.glb') and f[:-4] not in SKIP)
    props = []
    for name in names:
        verts, tris, size, atlas = bake(os.path.join(src, name + '.glb'))
        if len(verts) > 65535 or not tris:
            print('skip', name)
            continue
        png = png_encode(size, size, atlas)
        radius = max(math.hypot(v[0], v[2]) for v in verts)
        top = min(v[1] for v in verts)
        props.append((name, verts, tris, png, radius, top))
        print('%-28s %4d verts %4d tris  atlas %4d  png %6d' % (name, len(verts), len(tris), size, len(png)))

    ENTRY = 80
    head = struct.pack('<4sII', b'SHTH', 1, len(props))
    off = len(head) + ENTRY * len(props)
    table = b''
    blob = b''
    for (name, verts, tris, png, radius, top) in props:
        vb = b''.join(struct.pack('<hhhBB', int(round(v[0])), int(round(v[1])), int(round(v[2])),
                                  min(255, int(round(v[3] * 128.0))), 0) for v in verts)
        tb = b''.join(struct.pack('<HHH6BBB', t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8], t[9], 0) for t in tris)
        lt = LIGHTS.get(name, (0.0, 0.0, 0.0, 0.0, 0.0))
        e = struct.pack('<32sIIIIIIhhfffff', name.encode('ascii'), off + len(blob), len(verts),
                        off + len(blob) + len(vb), len(tris), off + len(blob) + len(vb) + len(tb), len(png),
                        int(min(32767, round(radius))), int(max(-32768, round(top))),
                        lt[0], lt[1], lt[2], lt[3], lt[4])
        assert len(e) == ENTRY, len(e)
        table += e
        blob += vb + tb + png
        pad = (-len(blob)) % 4
        blob += b'\0' * pad
    with open(dst, 'wb') as f:
        f.write(head + table + blob)
    print('%d props, %d bytes -> %s' % (len(props), len(head) + len(table) + len(blob), dst))
    return 0


if __name__ == '__main__':
    sys.exit(main())
