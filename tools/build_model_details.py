"""Build an indexed pack of refined model sections from Red Skies assets."""
import argparse
from collections import Counter
import csv
from pathlib import Path
import re
import struct
import zipfile

import numpy as np

from build_rock_pack import (ROOT, ROCKS, MATERIALS, clean_faces, generate, draw_key, face_normals, models, skip_model,
                             obj_text, pack, parallel_map, sections, split_selected, triangles, unit, unpack)


def bundles(root):
    for path in sorted(root.glob('*.bin')):
        yield path.name, path.read_bytes()
    with zipfile.ZipFile(root / 'airplanes.zip') as z:
        for member in z.namelist():
            if member.lower().endswith('.bin'):
                yield 'airplanes.zip/' + member, z.read(member)


def category(name):
    for label, pattern in [
        ('Aircraft', '^pf_|^ai_|airplane|fuselage|fusalage|autogyro|biplane'),
        ('Airships', 'zep|blimp|pandora'),
        ('Characters', 'char_|paratrooper|seagull|whale|chicken|pilot'),
        ('Vehicles', 'train|truck|car_|tug|boat|ship|freight|cab_'),
        ('Vegetation', '_tree|palm|sage|cactus|bush|grass|leaf'),
        ('Architecture', 'bld|hang|tower|bridge|temple|station|depot|ruin|pier|dock|pillar|warehouse|stairs|shack'),
    ]:
        if re.search(pattern, name):
            return label
    return 'Props and scenery'


def round_airframe(p, n, f, quality, npc=False):
    # Find complete cross sections perpendicular to the model's local axes.
    # Separate UV islands can have slightly different coordinates at a seam.
    # Fit the same circle to both sides without welding their shader channels.
    base = len(p)
    empty = (p, n, f, [], np.zeros(base, bool))
    # NPC airframes have coarser, slightly eccentric rings and more split UVs.
    minimum = 6 if npc else 8
    if not quality or base < minimum:
        return empty
    tol = max(np.ptp(p, axis=0).max()*2.e-6, 1.e-8)
    axis = np.full(base, -1)
    coarse = np.zeros(base,bool)
    center = np.zeros_like(p)
    for k in (2, 0, 1):
        xy = [(k+1)%3, (k+2)%3]
        order = np.argsort(p[:,k])
        planes = np.split(order, np.flatnonzero(np.diff(p[order,k]) > tol)+1)
        if npc:
            # Twin engines can share one axial coordinate. Try each isolated
            # cluster separately after attempting the intact cross section.
            for ids in tuple(planes):
                if len(ids)<2*minimum: continue
                for dim in xy:
                    sorted_ids = ids[np.argsort(p[ids,dim])]
                    values = p[sorted_ids,dim]
                    gaps = np.diff(values)
                    cut = int(np.argmax(gaps))+1
                    if gaps[cut-1] > .45*np.ptp(values) and minimum <= cut <= len(ids)-minimum:
                        planes.extend((sorted_ids[:cut],sorted_ids[cut:]))
                        break
        for ids in planes:
            if len(ids) < minimum or (axis[ids]>=0).any(): continue
            q = p[ids][:,xy]
            origin = q.mean(0)
            q = q-origin
            ab = np.column_stack((2*q, np.ones(len(q))))
            fit,_,rank,_ = np.linalg.lstsq(ab, (q*q).sum(1), rcond=None)
            if rank != 3: continue
            q -= fit[:2]
            radius = np.linalg.norm(q,axis=1)
            if radius.min() < 50*tol or np.ptp(radius) > max(4*tol,.045*radius.mean() if npc else 0): continue
            angles = np.sort(np.arctan2(q[:,1],q[:,0]))
            gaps = np.diff(angles,append=angles[0]+2*np.pi)
            count = (gaps>.003).sum()
            if gaps.max() > (1.07 if npc else .80) or count<minimum: continue
            # Reject flat disks and unrelated coplanar details.
            radial = (unit(q)*n[ids][:,xy]).sum(1)
            if np.median(radial) < .45: continue
            if npc and np.median((unit(q)*unit(n[ids][:,xy])).sum(1))<.94: continue
            axis[ids] = k
            coarse[ids] = npc and count<16
            center[np.ix_(ids,xy)] = origin+fit[:2]
    if not (axis>=0).any(): return empty
    parents = []
    for level in range(quality+int(coarse.any())):
        edges, inv = np.unique(np.sort(f[:,[[0,1],[1,2],[2,0]]].reshape(-1,2),axis=1),
                               axis=0,return_inverse=True)
        a,b = edges.T
        # Include the tip of a spinner if it lies on the axis of its ring.
        for u,v in ((a,b),(b,a)):
            src = (axis[u]>=0) & (axis[v]<0)
            i,j = u[src],v[src]
            d = p[j]-center[i]
            d[np.arange(len(i)),axis[i]] = 0
            tip = (np.linalg.norm(d,axis=1)<tol) & (np.abs(n[j,axis[i]])>.995)
            tip &= np.abs(p[i,axis[i]]-p[j,axis[i]]) > tol
            axis[j[tip]],center[j[tip]] = axis[i[tip]],center[i[tip]]
        take = (axis[a]>=0) & (axis[a]==axis[b]) & (np.linalg.norm(center[a]-center[b],axis=1)<4*tol)
        take &= (n[a]*n[b]).sum(1)>.35
        if level == quality:
            # One more circumferential split on sparse rings only.
            take &= coarse[a] & coarse[b]
        ii = np.flatnonzero(take)
        i,j = a[ii],b[ii]
        axial = np.eye(3)[axis[i]]
        def profile_at(v):
            z = (p[v]*axial).sum(1)
            ray = p[v]-center[v]-z[:,None]*axial
            return unit(ray), np.column_stack((np.linalg.norm(ray,axis=1),z))
        left,x = profile_at(i)
        right,y = profile_at(j)
        left[x[:,0]<tol] = right[x[:,0]<tol]
        right[y[:,0]<tol] = left[y[:,0]<tol]
        # Bisect the azimuth exactly. Interpolate the longitudinal profile
        # in radius/axis space so conical and rounded parts meet cleanly.
        ray = unit(left+right)
        def projected(v,r):
            return unit(np.column_stack(((n[v]*r).sum(1),(n[v]*axial).sum(1))))
        nl,nr = projected(i,left),projected(j,right)
        bend = (((y-x)*nr).sum(1)[:,None]*nr-((y-x)*nl).sum(1)[:,None]*nl)/8
        bend[np.abs(x[:,1]-y[:,1])<4*tol] = 0
        target = (x+y)*.5+bend
        mid = (center[i]+center[j])*.5 + ray*target[:,0,None]+axial*target[:,1,None]
        length = np.linalg.norm(p[i]-p[j],axis=1)
        cosine = (left*right).sum(1)
        valid = (cosine>(.47 if npc else .68)) & (length>tol)
        if level == quality:
            valid &= cosine<.99999
        valid &= np.linalg.norm(mid-(p[i]+p[j])*.5,axis=1)<.18*length
        take[ii] = valid
        if not take.any() or len(p)+take.sum()>65535 or f.size*4>1048576: break
        pp,nn,ff,links = split_selected(p,n,f,edges,inv.ravel(),take)
        old = face_normals(pp,ff)
        # Keep a thin cap or strut from blocking every other ring in the model.
        linear = pp[len(p):].copy()
        pp[len(p):] = mid[valid]
        for trial in range(5):
            now = face_normals(pp.astype('<f4').astype(float),ff)
            bad = (old*now).sum(1)<.4*(old*old).sum(1)
            if not bad.any(): break
            rejected = np.unique(ff[bad])
            rejected = rejected[rejected>=len(p)]
            pp[rejected] = linear[rejected-len(p)]
        else: break
        parents.extend(links)
        coarse = np.r_[coarse,coarse[i[valid]] & coarse[j[valid]]]
        axis = np.r_[axis,axis[i[valid]]]
        center = np.vstack((center,(center[i[valid]]+center[j[valid]])*.5))
        p,n,f = pp,nn,ff
    return (p,n,f,parents,axis>=0) if parents else empty


def refine(name, mat, vertices, seq, quality=2):
    # Stay in local space. The original vertices and every open edge remain in
    # place, so animated attachments and separate material sections still meet.
    p = vertices[:, :3].view('<f4').astype(float)
    n = unpack(vertices[:, 3])
    f = triangles(seq)
    before = len(f)
    if not before or not np.isfinite(p).all() or np.abs(p).max() > 1.e7:
        return
    kind = category(name)
    base = len(p)
    parents = []
    rounded = None
    npc = name.startswith(('airplaneai_', 'airplaneamb_', 'ai_'))
    if quality and (kind in ('Aircraft','Airships') or re.search('boat|tug|ship|barge|hull|carrier',name)):
        p,n,f,parents,rounded = round_airframe(p,n,f,quality,npc)
    # Match nearly coincident NPC seam copies for curvature only. Keep
    # their positions and UV indices independent for animation and paint.
    points = np.rint(p/max(np.ptp(p,axis=0).max()*2.e-6,1.e-8)) if npc else p
    _, weld = np.unique(points, axis=0, return_inverse=True)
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
    limit = .11 if npc or kind == 'Characters' else .085
    tangent *= np.minimum(1., np.minimum(limit*length, span*.014)/np.maximum(bend, 1.e-10))[:, None]
    score = np.zeros(len(physical))
    np.maximum.at(score, group, bend * (bend > .009*length) * ((nl*nr).sum(1) > -.1))
    if parents:
        smooth[group[rounded[a] & rounded[b]]] = False
    score[~smooth] = 0
    density = .52 if kind in ('Aircraft', 'Characters', 'Vehicles', 'Airships') else .32
    density *= ((.35, .8, 1.25) if npc else (.25, .60, 1.))[quality]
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
    start = len(p)
    if chosen.any():
        use = chosen[group]
        p, normals, f, added = split_selected(p, normals, f, edges, ids, use)
        parents.extend(added)
        offsets = np.zeros_like(p)
        offsets[start:] = tangent[use]
        original = face_normals(p, f)
        area = (original*original).sum(1)
        for attempt in range(6):
            new = face_normals(p+offsets, f)
            bad = (area > 1.e-20) & ((new*original).sum(1) < .4*area)
            if not bad.any():
                break
            groups = group[use][np.unique(f[bad][f[bad] >= start])-start]
            offsets[start:][np.isin(group[use], groups)] *= .5 if attempt < 4 else 0.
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
        if re.search('prop_disc|glow|_blur|lightcone|smoke|_flare', mat):
            return
        use_count = np.bincount(ids.ravel(), minlength=len(edges))
        perimeter = edges[use_count == 1]
        if not len(perimeter):
            perimeter = edges
        outward = np.zeros_like(p)
        for i, j in (perimeter.T, perimeter[:, ::-1].T):
            np.add.at(outward, i, unit(p[i]-p[j]))
        outward -= (outward*n).sum(1)[:, None]*n
        amount = .11
        normals = unit(n + amount * unit(outward))
        if not np.any(np.abs(normals-n) > .002):
            return
    if len(p) > 65535 or f.size > 1048576:
        return
    xyz_normal = np.column_stack((p.astype('<f4').view('<u4'), pack(normals)))
    blob = (struct.pack('<4sIII', b'RSM1', base, len(p), f.size) + xyz_normal.tobytes() +
            np.asarray(parents, dtype='<u2').tobytes() + f.astype('<u2').tobytes())
    return before, p, normals, f, blob


def window_trim(v, seq, quality=2):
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
        depth = min((.009,.016,.021)[quality]*width, .38)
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


def loop_subdivide(vertices, seq, levels):
    """Loop subdivision of a whole section: each edge split at its smooth point (3/8 of each end, 1/8 of the two
    opposite corners; the midpoint on an open edge), each old vertex moved toward its neighbours, each triangle made
    four. Every new vertex's parents are its edge's ends, so the runtime takes its UVs as their midpoint."""
    base = len(vertices)
    p = vertices[:, :3].view('<f4').astype(float)
    n = unpack(vertices[:, 3])
    f = triangles(seq)
    before = len(f)
    parents = []
    for _ in range(levels):
        pairs = np.sort(f[:, [[0, 1], [1, 2], [2, 0]]].reshape(-1, 2), axis=1)
        edges, ids = np.unique(pairs, axis=0, return_inverse=True)
        ids = ids.reshape(-1, 3)
        opposite = f[:, [2, 0, 1]].ravel()  # the corner across each of a face's edges
        count = np.bincount(ids.ravel(), minlength=len(edges))
        far = np.zeros((len(edges), 3))
        np.add.at(far, ids.ravel(), p[opposite])
        a, b = edges.T
        inner = count == 2
        mid = np.where(inner[:, None], 0.375 * (p[a] + p[b]) + 0.125 * far, 0.5 * (p[a] + p[b]))
        # old vertices: Loop's weights inside, the open boundary's 3/4 + 1/8 + 1/8 along it
        nv = len(p)
        ring = np.zeros((nv, 3))
        valence = np.zeros(nv)
        np.add.at(ring, a, p[b]); np.add.at(ring, b, p[a])
        np.add.at(valence, a, 1); np.add.at(valence, b, 1)
        edge_ring = np.zeros((nv, 3))
        open_count = np.zeros(nv)
        oa, ob = a[~inner], b[~inner]
        np.add.at(edge_ring, oa, p[ob]); np.add.at(edge_ring, ob, p[oa])
        np.add.at(open_count, oa, 1); np.add.at(open_count, ob, 1)
        k = np.maximum(valence, 1)
        beta = np.where(k > 3, 3 / (8 * k), 3 / 16)
        moved = (1 - k * beta)[:, None] * p + beta[:, None] * ring
        boundary = open_count == 2
        moved[boundary] = 0.75 * p[boundary] + 0.125 * edge_ring[boundary]
        corner = (open_count > 0) & ~boundary  # a corner of the open edge stays
        moved[corner] = p[corner]
        p = np.vstack([moved, mid])
        n = unit(np.vstack([n, n[a] + n[b]]))
        parents.extend(zip((a).tolist(), (b).tolist()))
        e = ids + nv
        x, y, z = f.T
        ab, bc, ca = e.T
        f = np.vstack([np.column_stack((x, ab, ca)), np.column_stack((ab, y, bc)),
                       np.column_stack((ca, bc, z)), np.column_stack((ab, bc, ca))])
    if len(p) > 65535 or f.size > 1048576:
        raise ValueError('Subdivision exceeds index budget')
    xyz = np.column_stack((p.astype('<f4').view('<u4'), pack(n)))
    data = (struct.pack('<4sIII', b'RSM1', base, len(p), f.size) + xyz.tobytes() +
            np.asarray(parents, dtype='<u2').tobytes() + f.astype('<u2').tobytes())
    return before, p, n, f, data


# the front end's backdrop (the title screen's banner of cards: a 51x51 grid with one normal for all of it, so the
# game shades it flat). Its waves are smoothed: ray traced shadows and occlusion follow a cloth, not 50 flat strips
BACKDROPS = ('ui_flag.x',)


def scenery(name, mat, v, seq, quality=2):
    if name.startswith(('chz_bld_', 'ch_end_')) and mat.startswith('chn_win'):
        return window_trim(v, seq)
    if mat == 'mp_cliff_a' and name.startswith(('mp_g', 'all_lc_')):
        # Shallow relief on tunnel walls preserves the narrow flight path.
        return generate(name, v, seq, quality=quality, cave='stalagmite' not in name)
    if name.startswith(('mp_rubble_', 'az_gravelpile')) and mat.startswith(('mp_stones','az_adobe_rubble')):
        return generate(name, v, seq, quality=quality)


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


def detail_job(job):
    """one section's refinement (a worker process): the result, how it was made, and whether it was scenery"""
    from mesh_surfaces import finish
    name, mat, v, seq, kind, texture, scale, quality, prior = job
    if prior is not None:
        return decode(prior, v, seq), 'preserved', False
    if name in BACKDROPS:
        return loop_subdivide(v, seq, 1 if quality == 0 else 2), 'backdrop', False
    result = scenery(name, mat, v, seq, quality)
    made_scenery = bool(result)
    if not result:
        result = refine(name, mat, v, seq, quality)
    result, method = finish(result, v, seq, kind, texture, scale, quality)
    return result, method, made_scenery


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--assets', type=Path, default=ROOT/'assets')
    parser.add_argument('--output', type=Path, default=ROOT/'out/build/release/meshes/replacement/ModelDetails')
    parser.add_argument('--textures', type=Path)
    parser.add_argument('--objects', type=Path)
    parser.add_argument('--preserve', type=Path, help='Retain unrelated indexed replacements from this RSP')
    parser.add_argument('--quality', type=int, choices=range(3), default=2)
    args = parser.parse_args()
    from mesh_surfaces import assignment, finish, profile, texture_index, excluded_model
    textures = texture_index(args.textures)
    mapping = {}
    prior = read_pack(args.preserve) if args.preserve else {}
    terrain = set()
    entries = {}
    names = set()
    cache = {}
    excluded = set()
    for path, data in bundles(args.assets):
        for name, raw in models(data, rocks_only=False):
            names.add(name)
            if skip_model(name):
                continue
            untextured = name in ('landingstrip.x', 'debris_glass.x')
            for mat, v, seq in sections(raw, rocks_only=False, untextured=untextured):
                diffuse, scale = assignment(raw, v, mat)
                lo, hi = seq.min(), seq.max()
                v = v[lo:hi+1]
                seq = seq-lo
                signature = (v[:, :4].tobytes(), seq.tobytes())
                key = cache.get(signature)
                if not key:
                    key = draw_key(v, seq)
                    cache[signature] = key
                    entries.setdefault(key, (diffuse, v.copy(), seq, set(), set()))
                # A draw key is shared across texture variants. Never bind a
                # replacement to any occurrence of an excluded prop.
                if excluded_model(name, diffuse) and name not in BACKDROPS: excluded.add(key)
                assignment_key = (diffuse, scale, v[:,4].tobytes())
                if mapping.setdefault(key, assignment_key) != assignment_key:
                    mapping[key] = None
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
    work, jobs = [], []
    for key, (mat, v, seq, aliases, sources) in sorted(entries.items()):
        if key in terrain:
            modified.update(aliases)
            continue  # An alias like mp_g_arch_c can share a terrain draw.
        if key in excluded:
            totals['original'] += 1
            continue
        name = min(aliases, key=lambda n: (not n.startswith(('airplaneai_', 'airplaneamb_', 'ai_')),n))
        kind = profile(name,mat)
        scale = mapping[key][1] if mapping[key] else 0
        texture = textures.get(mat) if scale else None
        work.append((key, mat, v, seq, aliases, sources, name, kind, texture))
        jobs.append((name, mat, v, seq, kind, texture, scale, args.quality, prior.get(key)))
    # each section refined on its own across the CPU's cores, gathered in the same order as before
    for (key, mat, v, seq, aliases, sources, name, kind, texture), (result, method, made_scenery) in zip(
            work, parallel_map(detail_job, jobs, chunksize=8)):
        if made_scenery:
            totals['scenery'] += 1
        totals[method] += 1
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
        rows.append((kind, key, before, len(f), mat, ' | '.join(sorted(aliases)), ' | '.join(sorted(sources)),
                     method, texture.name if texture else ''))
    if archive:
        archive.close()
    with (args.output/'OriginalModels.csv').open('w',newline='',encoding='utf-8-sig') as out:
        writer = csv.writer(out)
        writer.writerow(['Draw key','Models'])
        for key in sorted(excluded-terrain):
            writer.writerow([key,' | '.join(sorted(entries[key][3]))])
    dest = args.output/'ModelDetails.rsp'
    with dest.with_suffix('.tmp').open('wb') as out:
        out.write(struct.pack('<4sI', b'RSP1', len(index)))
        for key, count, off, size in index:
            out.write(struct.pack('<QIII', key, count, off+8+20*len(index), size))
        out.write(payload)
    dest.with_suffix('.tmp').replace(dest)
    with (args.output/'models.csv').open('w', newline='', encoding='utf-8-sig') as out:
        writer = csv.writer(out)
        writer.writerow(['Category', 'Draw key', 'Original triangles', 'New triangles', 'Material', 'Models', 'Bundles', 'Method', 'Texture'])
        writer.writerows(sorted(rows))
    print('Covered including terrain:', len(modified | {n for n in names if ROCKS.match(n)}))
    print(len(index), 'indexed sections', totals)
    print('Other model names:', ' '.join(sorted(n for n in names-modified if not ROCKS.match(n))))


if __name__ == '__main__':
    main()
