"""Build an indexed pack of refined model sections from Red Skies assets."""
import argparse
from collections import Counter
import csv
from pathlib import Path
import re
import struct
import zipfile

import numpy as np

from build_rock_pack import (ROOT, ROCKS, MATERIALS, clean_faces, generate, draw_key, face_normals, models,
                             obj_text, pack, sections, split_selected, triangles, unit, unpack)


def bundles(root):
    for path in sorted(root.glob('*.bin')):
        yield path.name, path.read_bytes()
    with zipfile.ZipFile(root / 'airplanes.zip') as z:
        for member in z.namelist():
            if member.lower().endswith('.bin'):
                yield 'airplanes.zip/' + member, z.read(member)


def category(name):
    for label, pattern in [
        ('Aircraft', 'airplane|fuselage|fusalage|autogyro'),
        ('Airships', 'zep|blimp|pandora'),
        ('Characters', 'char_|paratrooper|seagull|whale|chicken|pilot'),
        ('Vehicles', 'train|truck|car_|tug|boat|ship|freight|cab_'),
        ('Vegetation', 'tree|palm|sage|cactus|bush|grass|leaf'),
        ('Architecture', 'bld|hang|tower|bridge|temple|station|depot|ruin|pier|dock|pillar|warehouse|stairs|shack'),
    ]:
        if re.search(pattern, name):
            return label
    return 'Props and scenery'


def refine(name, mat, vertices, seq):
    # Stay in local space. The original vertices and every open edge remain in
    # place, so animated attachments and separate material sections still meet.
    p = vertices[:, :3].view('<f4').astype(float)
    n = unpack(vertices[:, 3])
    f = triangles(seq)
    before = len(f)
    if not before or not np.isfinite(p).all() or np.abs(p).max() > 1.e7:
        return
    kind = category(name)
    _, weld = np.unique(p, axis=0, return_inverse=True)
    weld = weld.ravel()
    pairs = f[:, [[0, 1], [1, 2], [2, 0]]]
    edges, ids = np.unique(np.sort(pairs.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
    physical, group = np.unique(np.sort(weld[edges], axis=1), axis=0, return_inverse=True)
    group = group.ravel()
    counts = np.bincount(group[ids.ravel()])
    # Sum corner normals on each side of a UV split. Do not curve across hard seams.
    a, b = edges.T
    order = weld[a] < weld[b]
    left, right = np.where(order, a, b), np.where(order, b, a)
    sides = np.zeros((len(physical), 2, 3))
    np.add.at(sides[:, 0], group, n[left])
    np.add.at(sides[:, 1], group, n[right])
    sides /= np.bincount(group)[:, None, None]
    smooth = (np.linalg.norm(sides, axis=2).min(axis=1) > .978) & (counts == 2)
    delta = p[right]-p[left]
    length = np.linalg.norm(delta, axis=1)
    nl, nr = sides[group, 0], sides[group, 1]
    # Hermite midpoint of the two endpoint tangent planes. Only the highest
    # curvature edges get a new vertex. Straight runs keep their existing faces.
    tangent = ((delta*nr).sum(1)[:, None]*nr - (delta*nl).sum(1)[:, None]*nl) / 8.
    span = max(np.ptp(p, axis=0).max(), 1.e-6)
    bend = np.linalg.norm(tangent, axis=1)
    limit = .11 if kind == 'Characters' else .085
    tangent *= np.minimum(1., np.minimum(limit*length, span*.014)/np.maximum(bend, 1.e-10))[:, None]
    score = np.zeros(len(physical))
    np.maximum.at(score, group, bend * (bend > .009*length) * ((nl*nr).sum(1) > -.1))
    score[~smooth] = 0
    # Broad leaf surfaces get a shallow central fold. No deformation on effects.
    leaves = kind == 'Vegetation'
    if leaves:
        flat = smooth[group] & (bend < .001*length) & (length > span*.09)
        tangent[flat] = nl[flat]*np.minimum(.033*length[flat], .009*span)[:, None]
        np.maximum.at(score, group[flat], .025*length[flat])
    density = .52 if kind in ('Aircraft', 'Characters', 'Vehicles', 'Airships') else .32
    chosen = (score > span*.00018) & (score >= np.quantile(score, 1.-density))
    # A small highlight roll at hard corners without rounding off building outlines.
    avg = np.zeros((weld.max()+1, 3))
    np.add.at(avg, weld, n)
    avg = unit(avg)[weld]
    facing = (avg*n).sum(1)
    amount = np.where((facing > .3) & (facing < .994), .135, 0.)
    if kind == 'Characters':
        amount *= .4
    normals = unit(n + amount[:, None]*avg)
    base = len(p)
    parents = []
    if chosen.any():
        use = chosen[group]
        p, normals, f, added = split_selected(p, normals, f, edges, ids, use)
        parents.extend(added)
        offsets = np.zeros_like(p)
        offsets[base:] = tangent[use]
        original = face_normals(p, f)
        area = (original*original).sum(1)
        for attempt in range(6):
            new = face_normals(p+offsets, f)
            bad = (area > 1.e-20) & ((new*original).sum(1) < .4*area)
            if not bad.any():
                break
            groups = group[use][np.unique(f[bad][f[bad] >= base])-base]
            offsets[base:][np.isin(group[use], groups)] *= .5 if attempt < 4 else 0.
        p += offsets
    # Recess isolated rectangular window and door panels. Generate an inner
    # rim at one eighth of the half-width with three successive UV midpoints.
    if before == 2 and base == 4 and not parents and re.search('window|_win|door|_dor_|panel|shutter|_sgn_|neonsign', mat):
        shared = np.flatnonzero(np.bincount(f.ravel(), minlength=4) == 2)
        fn = unit(face_normals(p, f))
        if len(shared) == 2 and fn[0] @ fn[1] > .999 and np.min(n@fn[0]) > .85:
            center = p[shared].mean(0)
            width = np.min(length)
            if np.linalg.norm(p.mean(0)-center) < .01*width and width > span*.12:
                parents.append(shared)
                inset = []
                for i in range(4):
                    last = 4
                    for _ in range(3):
                        parents.append((last, i))
                        last = base+len(parents)-1
                    inset.append(last)
                inner = np.array(inset)
                rim = np.repeat(center[None], len(parents), axis=0)
                rim[inner-base] = .875*p + .125*center - .032*width*fn[0]
                p = np.vstack((p, rim))
                ring = []
                for x, y in pairs.reshape(-1, 2):
                    if x in shared and y in shared:
                        continue
                    ring.extend([(x, y, inner[y]), (x, inner[y], inner[x])])
                f = np.vstack((inner[f], ring))
                normals = np.vstack((normals, np.tile(fn[0], (len(parents), 1))))
                normals[:4] = unit(normals[:4] + .25*unit(p[:4]-center))
    if not parents and not amount.any():
        # Independent flat cards (girders, boards, trim and foliage) have no
        # shared hard corner. Roll the lighting out toward their perimeter.
        if re.search('prop_disc|glass|glow|_blur|lightcone|smoke|_flare', mat):
            return
        use_count = np.bincount(ids.ravel(), minlength=len(edges))
        perimeter = edges[use_count == 1]
        if not len(perimeter):
            return
        outward = np.zeros_like(p)
        for i, j in (perimeter.T, perimeter[:, ::-1].T):
            np.add.at(outward, i, unit(p[i]-p[j]))
        outward -= (outward*n).sum(1)[:, None]*n
        amount = .24 if leaves else .11
        normals = unit(n + amount * unit(outward))
        if not np.any(np.abs(normals-n) > .002):
            return
    if len(p) > 65535 or f.size > 1048576:
        return
    xyz_normal = np.column_stack((p.astype('<f4').view('<u4'), pack(normals)))
    blob = (struct.pack('<4sIII', b'RSM1', base, len(p), f.size) + xyz_normal.tobytes() +
            np.asarray(parents, dtype='<u2').tobytes() + f.astype('<u2').tobytes())
    return before, p, normals, f, blob


def window_trim(v, seq):
    # A window draw may contain several unrelated panels. Only pair a diagonal
    # shared by two coplanar triangles forming a rectangular vertical pane.
    p = v[:, :3].view('<f4').astype(float)
    n = unpack(v[:, 3])
    f = triangles(seq)
    before = len(f)
    f = clean_faces(p, f)
    if not len(f):
        return
    fn = unit(face_normals(p, f))
    diagonals = {}
    parents, points, norms, faces = [], list(p), list(n), []
    used = set()
    for i, tri in enumerate(f):
        a, b, c = np.roll(tri, -np.argmax(np.linalg.norm(p[tri]-p[np.roll(tri,-1)], axis=1)))
        j, d = diagonals.setdefault((min(a,b), max(a,b)), (i,c))
        if j == i or j in used or d == c or abs(fn[i,1]) > .12 or fn[i] @ fn[j] < .9999:
            continue
        corners = np.array([a,d,b,c])
        center = (p[a]+p[b])*.5
        side = p[corners]-p[np.roll(corners,1)]
        width = np.linalg.norm(side, axis=1).min()
        if (width < .5 or np.linalg.norm(p[c]+p[d]-2*center) > .001*width or
                abs(side[0] @ side[1]) > .01*width**2 or np.min(n[corners]@fn[i]) < .9):
            continue
        used.update((i,j))
        # The glass stays flush with the original wall to avoid exposing a
        # backing surface. Lift a narrow double-beveled surround in front.
        normal = fn[i]
        depth = min(.021*width, .38)
        mid = len(points)
        points.append(center)
        norms.append(normal)
        parents.append((a,b))
        inner, lip = [], []
        for k in corners:
            prev = mid
            for step in range(1,6):
                parents.append((prev,k))
                prev = len(points)
                pos = p[k]+(center-p[k])*2.**-step
                if step == 4:
                    lip.append(prev)
                    pos += normal*depth
                if step == 3:
                    inner.append(prev)
                points.append(pos)
                norms.append(normal)
        # Start inside the pane so adjacent panels keep their seam normals.
        outer = [k+1 for k in lip]
        radial = unit(p[corners]-center)
        for k in range(4):
            norms[outer[k]] = normal + .56*radial[k]
            norms[inner[k]] = normal - .39*radial[k]
        for left,right in ((corners,outer),(outer,lip),(lip,inner)):
            for k in range(4):
                a0,b0 = left[k-1],left[k]
                a1,b1 = right[k-1],right[k]
                faces.extend(((a0,b0,b1),(a0,b1,a1)))
        faces.extend(((inner[0],inner[2],inner[3]),(inner[2],inner[0],inner[1])))
    if not used:
        return
    faces.extend(t for i,t in enumerate(f) if i not in used)
    p, n, faces = np.array(points), unit(np.array(norms)), np.array(faces)
    faces = clean_faces(p.astype('<f4'), faces)
    if len(p) > 65535 or faces.size > 1048576:
        raise ValueError('Window exceeds index budget')
    xyz = np.column_stack((p.astype('<f4').view('<u4'), pack(n)))
    data = (struct.pack('<4sIII', b'RSM1', len(v), len(p), faces.size) + xyz.tobytes() +
            np.asarray(parents, dtype='<u2').tobytes() + faces.astype('<u2').tobytes())
    return before, p, n, faces, data


def scenery(name, mat, v, seq):
    if name.startswith(('chz_bld_', 'ch_end_')) and mat.startswith('chn_win'):
        return window_trim(v, seq)
    if mat == 'mp_cliff_a' and name.startswith(('mp_g', 'all_lc_')):
        # Shallow relief on tunnel walls preserves the narrow flight path.
        return generate(name, v, seq, cave='stalagmite' not in name)
    if name.startswith(('mp_rubble_', 'az_gravelpile')) and mat.startswith(('mp_stones','az_adobe_rubble')):
        return generate(name, v, seq)


def read_pack(path):
    data = path.read_bytes()
    tag, count = struct.unpack_from('<4sI', data)
    if tag != b'RSP1' or count > 65536:
        raise ValueError(f'Invalid model index in {path}')
    entries = {}
    for i in range(count):
        key, size, start, length = struct.unpack_from('<QIII', data, 8+20*i)
        k = f'{size}_{key:016x}'
        blob = data[start:start+length]
        if k in entries or len(blob) != length or blob[:4] != b'RSM1':
            raise ValueError(f'Invalid or repeated entry {k}')
        entries[k] = blob
    return entries


def decode(blob, v, seq):
    _,base,nv,ni = struct.unpack_from('<4sIII', blob)
    if base != len(v) or len(blob) != 16+16*nv+4*(nv-base)+2*ni:
        raise ValueError('Incompatible model replacement')
    packed = np.frombuffer(blob, '<u4', 4*nv, 16).reshape(-1,4)
    f = np.frombuffer(blob, '<u2', ni, len(blob)-2*ni).reshape(-1,3)
    return len(triangles(seq)), packed[:,:3].view('<f4'), unpack(packed[:,3]), f, blob


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--assets', type=Path, default=ROOT/'assets')
    parser.add_argument('--output', type=Path, default=ROOT/'out/build/release/meshes/replacement/ModelDetails')
    parser.add_argument('--objects', type=Path)
    parser.add_argument('--preserve', type=Path, help='Retain unrelated indexed replacements from this RSP')
    args = parser.parse_args()
    prior = read_pack(args.preserve) if args.preserve else {}
    terrain = set()
    entries = {}
    names = set()
    cache = {}
    for path, data in bundles(args.assets):
        for name, raw in models(data, rocks_only=False):
            names.add(name)
            if re.search(r'camera\d+\.x|^default|emptymodel|^ui_|_sky(?:morning|storm|_twilight)|_redsky|_surf_|_lava\.|lightcone|fireball|emitter|cloud|_blurred', name):
                continue
            untextured = name in ('landingstrip.x', 'debris_glass.x')
            for mat, v, seq in sections(raw, rocks_only=False, untextured=untextured):
                lo, hi = seq.min(), seq.max()
                v = v[lo:hi+1]
                seq = seq-lo
                signature = (v[:, :4].tobytes(), seq.tobytes())
                key = cache.get(signature)
                if not key:
                    key = draw_key(v, seq)
                    cache[signature] = key
                    entries.setdefault(key, (mat, v.copy(), seq, set(), set()))
                if ROCKS.match(name) and mat in MATERIALS and len(np.unique(seq)) == len(v):
                    terrain.add(key)
                entries[key][3].add(name)
                entries[key][4].add(path)
    if prior.keys() - entries.keys():
        raise ValueError('Preserved pack contains keys outside these assets')
    if not entries:
        raise SystemExit('No supported geometry found')
    args.output.mkdir(parents=True, exist_ok=True)
    rows = []
    totals = Counter()
    payload = bytearray()
    index = []
    modified = set()
    archive = zipfile.ZipFile(args.objects, 'w', zipfile.ZIP_DEFLATED, compresslevel=2) if args.objects else None
    for key, (mat, v, seq, aliases, sources) in sorted(entries.items()):
        if key in terrain:
            modified.update(aliases)
            continue  # An alias like mp_g_arch_c can share a terrain draw.
        name = min(aliases)
        result = scenery(name, mat, v, seq)
        if result:
            totals['scenery'] += 1
        elif key in prior:
            result = decode(prior[key], v, seq)
        else:
            result = refine(name, mat, v, seq)
        if not result:
            continue
        before, p, n, f, blob = result
        index.append((int(key.split('_')[1], 16), len(seq), len(payload), len(blob)))
        payload.extend(blob)
        modified.update(aliases)
        totals['input'] += before
        totals['output'] += len(f)
        totals['geometry' if before != len(f) else 'normals'] += 1
        if archive:
            archive.writestr(f'{category(name)}/{name[:-2]}/{key}.obj', ''.join(obj_text(name[:-2], p, n, f)))
        rows.append((category(name), key, before, len(f), mat, ' | '.join(sorted(aliases)), ' | '.join(sorted(sources))))
    if archive:
        archive.close()
    dest = args.output/'ModelDetails.rsp'
    with dest.with_suffix('.tmp').open('wb') as out:
        out.write(struct.pack('<4sI', b'RSP1', len(index)))
        for key, count, off, size in index:
            out.write(struct.pack('<QIII', key, count, off+8+20*len(index), size))
        out.write(payload)
    dest.with_suffix('.tmp').replace(dest)
    with (args.output/'models.csv').open('w', newline='', encoding='utf-8-sig') as out:
        writer = csv.writer(out)
        writer.writerow(['Category', 'Draw key', 'Original triangles', 'New triangles', 'Material', 'Models', 'Bundles'])
        writer.writerows(sorted(rows))
    print('Covered including terrain:', len(modified | {n for n in names if ROCKS.match(n)}))
    print(len(index), 'indexed sections', totals)
    print('Other model names:', ' '.join(sorted(n for n in names-modified if not ROCKS.match(n))))


if __name__ == '__main__':
    main()
