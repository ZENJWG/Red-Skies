"""Build the terrain pack from the local game's model bundles. Requires NumPy."""
import argparse
import csv
import os
from pathlib import Path
import re
import struct
import zipfile
import zlib

import numpy as np


ROOT = Path(__file__).resolve().parents[1]
MODELS = re.compile(rb'\x01\0\0\0(.)\0\0\0([\x20-\x7e]*\.[xX](?:\|[\x20-\x7e]*)?)\0', re.S)
ROCKS = re.compile(r'^(sh_(rock|island|volcano|lavadome)|az_(block_mesa|mesa|pillar|d_rock|sm_arch|lg_arch)'
                   r'|mp_(rock|d_rock|cliffruin|stalagmite|g_cliffruin|g_lavadome|sm_arch|lg_arch))')
MATERIALS = {'sh_valcano', 'sh_detail_objects', 'az_mesawall', 'az_mesatops', 'az_detail_objects',
             'mp_detail_objects', 'mp_cliff_a', 'mp_terrain'}


def skip_model(name):
    return re.search(r'camera\d+\.x|^default|emptymodel|^ui_(?!flag\.x)|_sky(?:morning|storm|_twilight)|_redsky|_surf_|_lava\.|lightcone|fireball|emitter|cloud|_blurred', name) is not None


def models(data, rocks_only=True):
    for record in MODELS.finditer(data):
        name = record[2].decode('ascii').partition('|')[0].lower()
        if (rocks_only and not ROCKS.match(name)) or len(record[2]) + 1 != record[1][0]:
            continue
        start = record.end() + 4
        if data[start+36:start+47] != b'Model_Root\0':
            continue
        size, = struct.unpack_from('<I', data, start - 4)
        if start + size <= len(data):
            yield name, data[start:start+size]


def sections(data, rocks_only=True, untextured=False):
    # A 32-byte model stream follows the final texture name. The first index array
    # is a list. The renderer uses the optimized strip after the FFFF separator.
    pattern = rb'[\w\-!~. ]+\.(?:tga|dds)\0'
    if untextured:
        pattern = rb'[\x01\x04]\0{7}'
    for texture in re.finditer(pattern, data, re.I):
        mat = 'untextured' if untextured else texture[0][:-5].decode('ascii').lower().removesuffix('~a')
        p = texture.end()
        if (rocks_only and mat not in MATERIALS) or p+2 > len(data):
            continue
        nv, = struct.unpack_from('<H', data, p)
        q = p + 2 + nv*32 + 17
        if nv < 3 or q+2 > len(data):
            continue
        if data[q-1] == 1:
            # Optional secondary tangent stream used by aircraft and other models.
            if q+2 > len(data) or struct.unpack_from('<H', data, q)[0] != nv:
                continue
            q += 2 + 48*nv
            if q+2 > len(data):
                continue
        ni, = struct.unpack_from('<H', data, q)
        end = q + 2 + ni*2
        if end+4 > len(data) or data[end:end+2] not in (b'\xff\xff', b'\0\0'):
            continue
        count, = struct.unpack_from('<H', data, end+2)
        if count < 3 or end+4+2*count > len(data):
            continue
        strip = np.frombuffer(data, '<u2', count, end+4).astype(np.int32)
        if strip.max() >= nv or (rocks_only and len(np.unique(strip)) != nv):
            continue
        stream = np.frombuffer(data, '<u4', nv*8, p+2).reshape(nv, 8)
        yield mat, stream, strip


_draw_keys = {}


def draw_key(stream, strip):
    # Same hash as meshpack::Original::Identify. Registers v0-v5 contain XYZ,
    # packed normal and four short2 pairs. Per-instance UV data stays out of the key.
    # The same section recurs across bundles: each is hashed once.
    signature = (stream[:, :4].tobytes(), np.asarray(strip).tobytes(), len(stream))
    key = _draw_keys.get(signature)
    if key:
        return key
    values = [63, 1, len(strip), len(stream), 6, 32, 0, 42 + (12 << 16), 32, 4]
    for offset in (16, 20, 24, 28):
        values += (38 + (offset << 16), 32, 2)
    rows = stream[:, :4].tolist()
    seen = set()
    for i in np.asarray(strip).tolist():
        values.append(i)
        if i not in seen:
            values += rows[i]
            seen.add(i)
    h, prime, mask = 14695981039346656037, 1099511628211, 0xffffffffffffffff
    for x in values:
        h = ((h ^ x) * prime) & mask
    key = _draw_keys[signature] = f'{len(strip)}_{h:016x}'
    return key


def unit(a):
    return a / np.maximum(1.e-14, np.linalg.norm(a, axis=1, keepdims=True))


def unpack(u):
    return unit(np.stack([((u << 21).view('i4') >> 21) / 1023, ((u << 10).view('i4') >> 21) / 1023,
                          (u.view('i4') >> 22) / 511], axis=1))


def pack(n):
    x, y, z = np.rint(n * [1023, 1023, 511]).astype('<i4').T
    return ((x & 2047) | ((y & 2047) << 11) | ((z & 1023) << 22)).view('<u4')


def triangles(strip):
    f = np.lib.stride_tricks.sliding_window_view(strip, 3).copy()
    f[1::2] = f[1::2, ::-1]
    a, b, c = f.T
    return f[(a != b) & (b != c) & (a != c)]


def face_normals(p, f):
    a, b, c = f.T
    return np.cross(p[b] - p[a], p[c] - p[a])


def clean_faces(p, f):
    # Some strip joins use distinct indices at the same position. Discard
    # those and repeated physical triangles before splitting their edges.
    _, inverse = np.unique(p, axis=0, return_inverse=True)
    ids = inverse.ravel()[f]
    _, first = np.unique(np.sort(ids, axis=1), axis=0, return_index=True)
    f = f[np.sort(first)]
    return f[np.linalg.norm(face_normals(p, f), axis=1) > 1.e-10]


def split(p, n, f, fraction):
    # Retain material and UV seams. Store parent indices so that every placement
    # can sample its own lightmap and detail textures after subdivision.
    pairs = np.stack([f[:, [0, 1]], f[:, [1, 2]], f[:, [2, 0]]], axis=1)
    edges, ids = np.unique(np.sort(pairs.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
    # Score physical edges once, including their copies at UV seams. Prioritize
    # long edges, abrupt changes in slope and vertical rock faces.
    _, weld = np.unique(p.round(4), axis=0, return_inverse=True)
    _, group = np.unique(np.sort(weld.ravel()[edges], axis=1), axis=0, return_inverse=True)
    group = group.ravel()
    a, b = edges.T
    length = np.linalg.norm(p[a]-p[b], axis=1)
    turn = np.linalg.norm(n[a]-n[b], axis=1)
    steep = 1.-np.abs(n[a, 1]+n[b, 1])*.5
    score = np.zeros(group.max()+1)
    np.maximum.at(score, group, length*(.32 + steep + 1.45*turn))
    chosen = score[group] >= np.quantile(score, 1.-fraction)
    return split_selected(p, n, f, edges, ids, chosen)


def split_selected(p, n, f, edges, ids, chosen):
    mid = np.full(len(edges), -1, dtype=int)
    edges = edges[chosen]
    mid[chosen] = len(p) + np.arange(len(edges))
    faces = []
    for verts, cuts in zip(f, mid[ids.reshape(-1, 3)]):
        count = int((cuts >= 0).sum())
        if count == 0:
            faces.append(verts)
            continue
        # Rotate so a single cut is AB, or the only uncut edge is CA.
        k = int(cuts.argmax()) if count == 1 else (int(cuts.argmin())+1)%3 if count == 2 else 0
        a, b, c = verts[k], verts[(k+1)%3], verts[(k+2)%3]
        ab, bc, ca = cuts[k], cuts[(k+1)%3], cuts[(k+2)%3]
        if count == 1:
            faces.extend(((a, ab, c), (ab, b, c)))
        elif count == 2:
            faces.append((ab, b, bc))
            if np.linalg.norm(p[a]-p[b]) > np.linalg.norm(p[b]-p[c]):
                faces.extend(((a, ab, c), (ab, bc, c)))
            else:
                faces.extend(((a, ab, bc), (a, bc, c)))
        else:
            faces.extend(((a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca)))
    faces = np.asarray(faces)
    return (np.vstack([p, p[edges].mean(axis=1)]), np.vstack([n, unit(n[edges].mean(axis=1))]), faces, edges)


def noise(p, seed):
    # Smooth lattice noise in object space. The same position on two UV islands
    # samples the same field.
    cells = np.floor(p)
    q = p - cells
    q = q*q*(3.-2.*q)
    stride = np.array([1597334677, 3812015801, 2798796415], dtype=np.uint32)
    base = cells.astype('i8').astype('u4') @ stride + np.uint32(seed)
    result = np.zeros(len(p))
    for i in range(8):
        corner = ((i >> np.arange(3)) & 1).astype('u4')
        h = base + (corner @ stride)
        h = (h ^ (h >> 16)) * np.uint32(0x7feb352d)
        h = (h ^ (h >> 15)) * np.uint32(0x846ca68b)
        h ^= h >> 16
        result += (h.astype(float) / 2147483648. - 1.) * np.prod(np.where(corner, q, 1.-q), axis=1)
    return result


def relief(p, name, scale, slopes):
    seed = zlib.crc32(name.encode()) & 0x7fffffff
    q = p / scale
    # Wide ridges, two intersecting families of dipping joints and a finer
    # bedding plane. Rotate the strike per formation, consistently across UVs.
    az = seed * .00017
    c, s = np.cos(az), np.sin(az)
    x, y, z = q.T
    warp = noise(q * .59, seed)
    chip = noise(q * 3.2, seed+1)
    u = x*c + z*s + .16*y + .23*warp
    v = z*c - x*s - .09*y - .32*warp
    h = y + .12*u - .07*v + .085*warp
    wall = np.column_stack((u, h*.36, v))
    ridge = noise(wall*.84, seed+2)
    joint = noise(wall*1.83, seed+3) + .15*ridge
    # Straight fractures have chipped shoulders and vary in spacing and depth.
    a = np.abs(np.sin(3.6*u + 1.4*joint + .11*chip))
    b = np.abs(np.sin(4.9*v + 1.7*ridge + .13*chip))
    cracks = np.maximum(np.maximum(0, 1-3.6*a), .78*np.maximum(0, 1-3*b))
    bed = 6.7*h + 1.15*ridge + .68*noise(q*[.38, 1.8, .38], seed+4)
    shelves = .64*np.tanh(3.7*np.sin(bed)) + .36*np.sin(2.43*bed+.9)
    flutes = .36 - np.abs(ridge)
    blocks = np.minimum(a, b) - .43
    if name.startswith('az_'):
        field = (.53 + .27*warp)*shelves*slopes + .38*joint + .38*blocks - .53*cracks
    elif name.startswith('sh_') and 'small' not in name:
        # Alternate tall buttresses and eroded channels. The exposed headlands
        # have more visible beds than the broad volcanic slopes.
        ledges = .16 if 'island' in name or 'volcano' in name else .37
        field = 1.48*flutes + .47*joint + .44*blocks - .73*cracks + ledges*shelves*slopes
    else:
        field = .62*blocks + .54*joint - .74*cracks + .38*shelves + .56*flutes
    return field + .23*chip + .16*noise(q*5.1, seed+5)


def rock_height(points, normals, name, scale, span, cave):
    """The sculpt's displacement along the normal at points: its depth set by the formation's own scale (its
    original edges), never by how finely it has been split, so the relief is as deep however many triangles carry it"""
    amplitude = np.full(len(points), min(scale*.31, span*.032))
    slopes = np.sqrt(np.maximum(0, 1 - normals[:, 1]**2))
    small = 'small' in name or '_d_rock' in name
    if cave:
        amplitude = np.minimum(amplitude*.43, 3.5)
    elif not small:
        amplitude *= .22 + .78*slopes
        if name.startswith('sh_'):
            amplitude *= np.clip((points[:, 1]-1.5)/9., 0., 1.)
    field = relief(points, name, scale, slopes)
    # A broad, low-frequency break in the outline survives at flight distance.
    macro = noise(points / (scale * 1.91), zlib.crc32(name.encode()))
    return amplitude*np.clip(field + .45*macro, -1., 1.)


def adaptive_split(p, n, f, name, scale, span, cave, levels, tri_cap):
    """Split the edges along which the sculpt's relief strays from a straight line by more than a fifth of its
    depth (sampled at a quarter, half and three quarters), level by level: ridges, joints and ledges get triangles,
    smooth slopes and flat tops keep few. Each physical edge splits on all its copies. Returns p, n, f and the
    parents of each level"""
    parents = []
    depth = min(scale*.31, span*.032)
    for level in range(levels):
        pairs = np.stack([f[:, [0, 1]], f[:, [1, 2]], f[:, [2, 0]]], axis=1)
        edges, ids = np.unique(np.sort(pairs.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
        ids = ids.ravel()
        _, weld = np.unique(p.round(4), axis=0, return_inverse=True)
        weld = weld.ravel()
        _, group = np.unique(np.sort(weld[edges], axis=1), axis=0, return_inverse=True)
        group = group.ravel()
        a, b = edges.T
        length = np.linalg.norm(p[a]-p[b], axis=1)
        da = rock_height(p[a], n[a], name, scale, span, cave)
        db = rock_height(p[b], n[b], name, scale, span, cave)
        err = np.zeros(len(edges))
        for t in (.25, .5, .75):
            q = p[a]*(1-t)+p[b]*t
            m = unit(n[a]*(1-t)+n[b]*t)
            err = np.maximum(err, np.abs(rock_height(q, m, name, scale, span, cave)-(da*(1-t)+db*t)))
        need = (err > max(depth*.2, span*1.2e-3)) & (length > scale*.07)
        score = np.zeros(group.max()+1)
        np.maximum.at(score, group, np.where(need, err, 0.))
        room = tri_cap - len(f)
        if room <= 0 or not (score > 0).any():
            break
        chosen_groups = np.flatnonzero(score > 0)
        if 3*len(chosen_groups) > room:
            chosen_groups = chosen_groups[np.argsort(-score[chosen_groups])[:max(1, room//3)]]
        pick = np.zeros(len(score), bool)
        pick[chosen_groups] = True
        chosen = pick[group]
        if len(p) + chosen.sum() > 65000:
            break
        p, n, f, added = split_selected(p, n, f, edges, ids, chosen)
        parents.append(added)
    return p, n, f, parents


def sculpt(p, n, f, name, scale, cave):
    # Weld only for sculpting. Pin every open border, including transitions to
    # other materials and other sections of the volcano, to avoid visible cracks.
    _, first, weld = np.unique(p.round(4), axis=0, return_index=True, return_inverse=True)
    weld = weld.ravel()
    points = p[first]
    normals = np.zeros_like(points)
    np.add.at(normals, weld, n)
    normals = unit(normals)
    wf = weld[f]
    edges = np.concatenate([wf[:, [0, 1]], wf[:, [1, 2]], wf[:, [2, 0]]])
    edges, counts = np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)
    fixed = np.zeros(len(points), bool)
    fixed[edges[counts != 2]] = True
    a, b = edges.T
    lengths = np.linalg.norm(points[a] - points[b], axis=1)
    span = np.ptp(points, axis=0).max()
    # the depth from the formation's own scale (rock_height): a finely split patch is as deep as a coarse one
    height = rock_height(points, normals, name, scale, span, cave)
    height[fixed] = 0.
    delta = normals * height[:, None]
    # Reduce relief locally on sliver triangles before it can reverse their winding.
    old = face_normals(p, f)
    area2 = np.einsum('ij,ij->i', old, old)
    for attempt in range(64):
        shaped = (p + delta[weld]).astype('<f4').astype(float)
        new = face_normals(shaped, f)
        dot = (old*new).sum(1)
        bad = (area2 > 1.e-12) & ((dot < .27*area2) |
                                  (dot < .49*np.sqrt(area2*(new*new).sum(1))))
        if not bad.any():
            break
        delta[np.unique(wf[bad])] *= .5 if attempt < 8 else 0.
    else:
        raise ValueError(f'Cannot maintain triangle winding in {name}')
    # Perturb the artist's normals by the change in surface orientation. Keep
    # existing hard edges and smooth shading across duplicated texture seams.
    change = np.zeros_like(points)
    weight = np.zeros(len(points))
    good = area2 > 1.e-12
    dn = unit(new[good]) - unit(old[good])
    dn *= np.sign((old[good]*n[f[good]].mean(1)).sum(1))[:, None]
    for column in wf[good].T:
        np.add.at(change, column, dn)
        np.add.at(weight, column, 1.)
    change[fixed] = 0
    return shaped, unit(n + (change / np.maximum(weight[:, None], 1.))[weld])


def outcrops(p, n, f, name, scale, parents):
    # Embed closed, broken stone caps in upward-facing ledges. Each cap uses
    # the host triangle's UVs, including its lightmap, through midpoint parents.
    rng = np.random.default_rng(zlib.crc32(name.encode()))
    face = face_normals(p, f)
    area = np.linalg.norm(face, axis=1)
    up = unit(face)
    centers = p[f].mean(1)
    eligible = (up[:, 1] > .46) & (up[:, 1] < .97) & (area > (.105*scale)**2)
    if name.startswith('sh_'):
        eligible &= centers[:, 1] > 2. + scale*.32
    ids = np.flatnonzero(eligible)
    if not len(ids):
        return p, n, f
    # Favor groups on shoulders rather than a regular scatter across flat tops.
    crowd = noise(centers[ids]/(scale*1.45), zlib.crc32(name.encode()))
    order = np.argsort(crowd + rng.random(len(ids))*.54)[::-1]
    points, norms, faces, uv, placed = [], [], [], [], []
    for i in ids[order[:250]]:
        if len(placed) >= min(72, 2 + len(f)//455):
            break
        center = centers[i]
        radius = min(.28*scale, .96*np.sqrt(area[i])) * rng.uniform(.48, 1.25)
        if any(np.linalg.norm(center-o) < .81*(radius+r) for o,r in placed):
            continue
        placed.append((center, radius))
        a,b,c = f[i]
        base = len(p) + len(points)
        axis = up[i]
        t = p[b]-p[a]
        t /= np.linalg.norm(t)
        side = np.cross(axis, t)
        height = rng.uniform(.33, .89)
        phase = rng.uniform(-.45,.45)
        # Six sides in the triangle's winding order, with an offset crown.
        theta = np.arange(6)*np.pi/3 + phase + rng.uniform(-.17,.17,6)
        ray = np.cos(theta)[:,None]*t + np.sin(theta)[:,None]*side*.77
        for j, (y, width) in enumerate(((-.62,.76),(.10,1.),(.86,.61))):
            ring = ray * (width*rng.uniform(.83,1.12,(6,1)))
            ring += (height*y + rng.uniform(-.08,.08,(6,1)))*axis + .13*y*t
            points.extend(center + radius*ring)
            norms.extend(unit(ray + (-.66,.12,1.27)[j]*axis))
            if j == 0:
                uv.extend([(a,a),(a,b),(b,b),(b,c),(c,c),(c,a)])
            else:
                uv.extend((base+k, base+(k+(1 if j==1 else 2))%6) for k in range(6))
        for k in range(6):
            for j in (base,base+6):
                l, r = j+k, j+(k+1)%6
                faces.extend([(l,r,r+6),(l,r+6,l+6)])
        for k in range(1,5):
            faces.extend([(base,base+k+1,base+k),(base+12,base+12+k,base+13+k)])
    parents.append(np.asarray(uv))
    return np.vstack((p, points)), np.vstack((n, norms)), np.vstack((f, faces))


def generate(name, v, seq, *, cave=False, quality=2):
    p = v[:, :3].view('<f4').astype(float)
    n = unpack(v[:, 3])
    f = triangles(seq)
    before = len(f)
    f = clean_faces(p, f)
    lengths = np.linalg.norm(p[f[:,0]] - p[f[:,1]], axis=1)
    scale = np.median(lengths[lengths > 1.e-5]) * 1.24
    if name == 'sh_volcano_b.x':
        scale = 100.
    # Split only where the relief needs it (adaptive_split): its ridges, joints and ledges, within a budget per
    # quality. Enclosed tunnels get less.
    span = max(np.ptp(p, axis=0).max(), 1.e-6)
    levels = (3, 3, 4)[quality] - (1 if cave else 0)
    tri_cap = min(before*((3, 5, 9) if cave else (8, 6, 14))[quality], before + 50000)
    p, n, f, parents = adaptive_split(p, n, f, name, scale, span, cave, levels, tri_cap)
    p = p.astype('<f4').astype(float)
    f = clean_faces(p, f)
    p, n = sculpt(p, n, f, name, scale, cave)
    if quality > 0 and not cave and re.search(r'^sh_(rock_[a-z]\.|island|volcano|lavadome)|^mp_(rock_[a-z]\.|rubble)|^az_(gravel|pillar)', name):
        p, n, f = outcrops(p, n, f, name, scale, parents)
    f = clean_faces(p.astype('<f4'), f)
    if len(p) > 65535 or len(f)*3 > 1048576:
        raise ValueError(f'Terrain section exceeds index limits in {name}')
    if not np.isfinite(p).all() or not np.isfinite(n).all():
        raise ValueError(f'Invalid vertex in {name}')
    xyz_normal = np.column_stack((p.astype('<f4').view('<u4'), pack(n)))
    blob = (struct.pack('<4sIII', b'RSM1', len(v), len(p), f.size) + xyz_normal.tobytes() +
            (np.vstack(parents) if parents else np.zeros((0, 2))).astype('<u2').tobytes() +
            f.astype('<u2').tobytes())
    return before, p, n, f, blob


def obj_text(name, p, n, f):
    yield f'o {name}\n'
    for x, y, z in p:
        yield f'v {x:.8g} {y:.8g} {z:.8g}\n'
    for x, y, z in n:
        yield f'vn {x:.7g} {y:.7g} {z:.7g}\n'
    for a, b, c in f+1:
        yield f'f {a}//{a} {b}//{b} {c}//{c}\n'


def parallel_map(fn, items, chunksize=2):
    """fn over items in order, across the CPU's cores (one is left for the game and the system). Each section is
    built on its own, its randomness seeded from its name: the results are the same as one at a time.
    REDSKIES_SERIAL=1 builds one at a time."""
    items = list(items)
    workers = min(len(items), max(1, (os.cpu_count() or 1) - 1))
    if workers < 2 or os.environ.get('REDSKIES_SERIAL'):
        yield from map(fn, items)
        return
    from concurrent.futures import ProcessPoolExecutor
    with ProcessPoolExecutor(workers) as pool:
        yield from pool.map(fn, items, chunksize=chunksize)


def rock_job(job):
    from mesh_surfaces import finish
    name, stream, seq, quality, texture, scale = job
    result = generate(name, stream, seq, quality=quality)
    return finish(result, stream, seq, 'land', texture, scale, quality, rock=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--assets', type=Path, default=ROOT / 'assets')
    parser.add_argument('--output', type=Path, default=ROOT / 'out/build/release/meshes/replacement/RockFormations')
    parser.add_argument('--objects', type=Path, help='Optional ZIP of OBJ geometry for inspection in Blender')
    parser.add_argument('--quality', type=int, choices=range(3), default=2)
    parser.add_argument('--textures', type=Path)
    options = parser.parse_args()
    from mesh_surfaces import assignment, finish, texture_index
    textures = texture_index(options.textures)
    mapping = {}
    entries = {}
    for path in sorted(options.assets.glob('*.bin')):
        for name, data in models(path.read_bytes()):
            for mat, stream, strip in sections(data):
                key = draw_key(stream, strip)
                diffuse,scale = assignment(data,stream,mat)
                assignment_key = (diffuse, scale, stream[:,4].tobytes())
                if mapping.setdefault(key,assignment_key) != assignment_key:
                    mapping[key] = None
                if key not in entries:
                    entries[key] = (name, mat, stream, strip, set())
                entries[key][4].add(path.name)
    if not entries:
        raise SystemExit('No supported model sections in the supplied assets folder.')
    options.output.mkdir(parents=True, exist_ok=True)
    rows = []
    archive = None
    if options.objects:
        options.objects.parent.mkdir(parents=True, exist_ok=True)
        archive = zipfile.ZipFile(options.objects, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=3)
    try:
        order = sorted(entries.items(), key=lambda x: x[1][0])
        jobs = []
        for key, (name, mat, stream, seq, sources) in order:
            diffuse,scale,_ = mapping[key] or (mat,0,None)
            jobs.append((name, stream, seq, options.quality, textures.get(diffuse) if scale else None, scale))
        for (key, (name, mat, stream, seq, sources)), job, (result, method) in zip(order, jobs,
                                                                                  parallel_map(rock_job, jobs)):
            diffuse,scale,_ = mapping[key] or (mat,0,None)
            texture = job[4]
            before, p, n, f, blob = result
            folder = options.output / name[:-2]
            folder.mkdir(exist_ok=True)
            dest = folder / (key + '.rsm')
            temp = dest.with_suffix('.rsm.tmp')
            temp.write_bytes(blob)
            temp.replace(dest)
            if archive:
                archive.writestr(f'{name[:-2]}/{key}.obj', ''.join(obj_text(name[:-2], p, n, f)))
            rows.append((name, diffuse, key, before, len(f), ' | '.join(sorted(sources)), method, texture.name if texture else ''))
    finally:
        if archive:
            archive.close()
    with (options.output / 'models.csv').open('w', newline='', encoding='utf-8-sig') as file:
        writer = csv.writer(file)
        writer.writerow(['Model', 'Material', 'Draw key', 'Original triangles', 'New triangles', 'Source bundles', 'Method', 'Texture'])
        writer.writerows(rows)
    print(f'{len(set(r[0] for r in rows))} models, {len(rows)} sections, '
          f'{sum(r[3] for r in rows):,} -> {sum(r[4] for r in rows):,} triangles')


if __name__ == '__main__':
    main()
