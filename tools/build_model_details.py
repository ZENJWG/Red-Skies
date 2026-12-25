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
    # Curved subdivision: every smooth, curved interior edge gets a midpoint on the curve its two end normals
    # describe (the cubic Hermite midpoint, which follows a circular arc closely), level after level, until the
    # facets are finer than the quality's tolerance. Creases, open edges, UV seams whose sides disagree and corners
    # whose normals were averaged over a box (vertex normals far from their faces') stay straight, so outlines,
    # attachments and buildings keep their shape while rounded parts lose their facets.
    npc_tol = max(np.ptp(p, axis=0).max()*2.e-6, 1.e-8)
    span = max(np.ptp(p, axis=0).max(), 1.e-6)
    # Faceted curves: many of the game's rounded parts (tanks, pipes, columns, domes, wheels, cowlings) are shaded
    # flat, every face its own normal, so their normals carry no curvature. Where faces meet at a shallow angle the
    # surface is a curve cut into facets; there each corner takes the normal of the faces round it within that
    # angle (auto smooth), which both shades it round and lets the subdivision below bulge it to the curve. Steeper
    # angles are corners and stay sharp. Normals the game already smoothed are kept as they are.
    if quality:
        points = np.rint(p/npc_tol)  # (welded within a tolerance: seams that wrap round differ in the last bits)
        _, weld0 = np.unique(points, axis=0, return_inverse=True)
        weld0 = weld0.ravel()
        fnr = face_normals(p, f)
        fu = unit(fnr)
        own = np.ones(len(p))
        np.minimum.at(own, f.ravel(), (n[f]*fu[:, None, :]).sum(2).ravel())
        flat = own > .995
        if flat.sum() > .5*len(p):
            limit = np.cos(np.radians(50. if kind in ('Aircraft', 'Airships', 'Vehicles') else 40.))
            # the faces round each welded point
            corner_face = np.repeat(np.arange(len(f)), 3)
            corner_vert = f.ravel()
            order = np.argsort(weld0[corner_vert], kind='stable')
            cw = weld0[corner_vert][order]
            bounds = np.flatnonzero(np.r_[True, cw[1:] != cw[:-1], True])
            # each face's angle at each of its corners: normals weighted by it do not lean toward the side of a
            # quad that was cut into more triangles
            ang = np.zeros(f.shape)
            for k in range(3):
                e1 = unit(p[f[:, (k+1) % 3]]-p[f[:, k]])
                e2 = unit(p[f[:, (k+2) % 3]]-p[f[:, k]])
                ang[:, k] = np.arccos(np.clip((e1*e2).sum(1), -1, 1))
            ang = ang.ravel()
            smooth_n = n.copy()
            for s0, s1 in zip(bounds[:-1], bounds[1:]):
                faces = corner_face[order[s0:s1]]
                verts = corner_vert[order[s0:s1]]
                if len(faces) < 2:
                    continue
                cos = fu[faces] @ fu[faces].T
                near = cos > limit
                acc = near.astype(float) @ (fu[faces]*ang[order[s0:s1]][:, None])  # each corner's smoothing group
                for v_ in np.unique(verts):
                    if flat[v_]:
                        mine = verts == v_
                        smooth_n[v_] = unit(acc[mine].sum(0, keepdims=True))[0]
            moved = np.flatnonzero((smooth_n*n).sum(1) < .9995)
            if len(moved):
                n = smooth_n
    levels = (2, 3, 4)[quality]
    sag = (.0016, .0023, .0007)[quality]
    tri_cap = min(before*(5, 12, 28)[quality], 120000)
    if kind == 'Characters':
        levels = min(levels, 2)
    added_parents = curved_patches(p, n, f, npc, npc_tol, span, levels, sag, tri_cap, rounded)
    if added_parents is not None:
        p, n, f, added = added_parents
        parents.extend(added)
    elif quality and kind != 'Characters' and not parents:
        bevelled = bevel_edges(p, n, f, npc_tol, span, (0, .006, .01)[quality])
        if bevelled is not None:
            p, n, f, added = bevelled
            parents.extend(added)
    # A small highlight roll at hard corners without rounding off building outlines.
    points = np.rint(p/npc_tol) if npc else p
    _, weld = np.unique(points, axis=0, return_inverse=True)
    weld = weld.ravel()
    pairs = f[:, [[0, 1], [1, 2], [2, 0]]]
    edges, ids = np.unique(np.sort(pairs.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
    length = np.linalg.norm(p[edges[:, 1]]-p[edges[:, 0]], axis=1)
    avg = np.zeros((weld.max()+1, 3))
    np.add.at(avg, weld, n)
    avg = unit(avg)[weld]
    facing = (avg*n).sum(1)
    amount = np.where((facing > .3) & (facing < .994), .135, 0.)
    if kind == 'Characters':
        amount *= .4
    normals = unit(n + amount[:, None]*avg)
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


def curved_patches(p, n, f, npc, tol, span, levels, sag, tri_cap, rounded=None):
    """Curved PN triangles (Vlachos, Peters, Boyd and Mitchell, "Curved PN Triangles", I3D 2001): each triangle of
    the section becomes the cubic patch its corners' positions and normals describe, and its subdivisions are
    placed on it. Patches meet along a shared edge exactly (its curve depends on that edge's ends alone). An edge
    that is a crease, open, a UV seam whose sides disagree, rounded already or between normals averaged over a box
    corner stays straight, so outlines, attachments and boxes keep their shape. Each level splits only the edges whose point on the patch
    stands off the edge's midpoint by more than sag of the section's span, so a gentle curve keeps its triangles and
    a tight one gets what it needs, within the vertex and triangle budget. Returns p, n, f and the new vertices' parents, or None."""
    base = len(p)
    points = np.rint(p/tol)
    _, weld = np.unique(points, axis=0, return_inverse=True)
    weld = weld.ravel()
    # corner normals: a welded point's copies share one where they agree (so the copies' patches meet exactly)
    gsum = np.zeros((weld.max()+1, 3))
    np.add.at(gsum, weld, n)
    gavg = unit(gsum)
    gmin = np.ones(weld.max()+1)
    np.minimum.at(gmin, weld, (n*gavg[weld]).sum(1))
    cn = np.where((gmin[weld] > .989)[:, None], gavg[weld], n)
    fu = unit(face_normals(p, f))
    vcos = np.ones(len(p))
    np.minimum.at(vcos, f.ravel(), (cn[f]*fu[:, None, :]).sum(2).ravel())
    wcos = np.ones(weld.max()+1)
    np.minimum.at(wcos, weld, vcos)
    # each original edge: curved or straight
    pairs = f[:, [[0, 1], [1, 2], [2, 0]]]
    edges, ids = np.unique(np.sort(pairs.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
    ids = ids.ravel()
    physical, group = np.unique(np.sort(weld[edges], axis=1), axis=0, return_inverse=True)
    group = group.ravel()
    counts = np.bincount(group[ids], minlength=len(physical))
    a, b = edges.T
    sides_ok = np.ones(len(physical), bool)
    np.logical_and.at(sides_ok, group, (gmin[weld[a]] > .989) & (gmin[weld[b]] > .989))
    curved_edge = (sides_ok[group] & (counts[group] == 2) & ((cn[a]*cn[b]).sum(1) > .45) &
                   (wcos[weld[a]] > .72) & (wcos[weld[b]] > .72))
    if rounded is not None and len(rounded) == len(p):
        curved_edge &= ~(rounded[a] & rounded[b])
    straight = ~curved_edge[ids].reshape(-1, 3)  # per face: edges 01, 12, 20
    if straight.all():
        return None
    # control points per face (P1, P2, P3 its corners)
    P = p[f]
    N = cn[f]
    def ctrl(i, j, e):
        w = ((P[:, j]-P[:, i])*N[:, i]).sum(1)
        w = np.where(straight[:, e], 0., w)
        return (2*P[:, i]+P[:, j]-w[:, None]*N[:, i])/3
    b210, b120 = ctrl(0, 1, 0), ctrl(1, 0, 0)
    b021, b012 = ctrl(1, 2, 1), ctrl(2, 1, 1)
    b102, b201 = ctrl(2, 0, 2), ctrl(0, 2, 2)
    E = (b210+b120+b021+b012+b102+b201)/6
    V = P.mean(1)
    b111 = E+(E-V)/2
    curved_face = ~straight.all(1)
    def patch(t, bc):
        w, u, v = bc[:, 0:1], bc[:, 1:2], bc[:, 2:3]
        return (P[t, 0]*w**3 + P[t, 1]*u**3 + P[t, 2]*v**3 + 3*b210[t]*w*w*u + 3*b120[t]*w*u*u +
                3*b201[t]*w*w*v + 3*b021[t]*u*u*v + 3*b102[t]*w*v*v + 3*b012[t]*u*v*v + 6*b111[t]*w*u*v)
    def bary(t, q):
        A, B, C = P[t, 0], P[t, 1], P[t, 2]
        v0, v1, v2 = B-A, C-A, q-A
        d00, d01, d11 = (v0*v0).sum(1), (v0*v1).sum(1), (v1*v1).sum(1)
        d20, d21 = (v2*v0).sum(1), (v2*v1).sum(1)
        den = np.maximum(d00*d11-d01*d01, 1.e-30)
        u = (d11*d20-d01*d21)/den
        v = (d00*d21-d01*d20)/den
        return np.column_stack((1-u-v, u, v)).clip(0, 1)
    lin = p.copy()
    face_of = np.arange(len(f))  # each face's original triangle
    nn = cn.copy()
    out_p, out_f, parents = p.copy(), f.copy(), []
    for level in range(levels):
        e2 = out_f[:, [[0, 1], [1, 2], [2, 0]]]
        ed, ei = np.unique(np.sort(e2.reshape(-1, 2), axis=1), axis=0, return_inverse=True)
        ei = ei.ravel()
        cand = np.zeros(len(ed), bool)
        cand[ei.reshape(-1, 3)[curved_face[face_of]].ravel()] = True
        # the face each edge's new vertex is placed by: one that holds it
        holder = np.full(len(ed), -1)
        holder[ei] = np.repeat(np.arange(len(out_f)), 3)
        csel = np.flatnonzero(cand)
        ct = face_of[holder[csel]]
        cmid = (lin[ed[csel, 0]]+lin[ed[csel, 1]])*.5
        cbc = bary(ct, cmid)
        cpos = patch(ct, cbc)
        cstand = np.linalg.norm(cpos-(out_p[ed[csel, 0]]+out_p[ed[csel, 1]])*.5, axis=1)
        # only where the facet stands off the curve: a flat or gently curved run keeps its triangles
        take = np.zeros(len(ed), bool)
        take[csel[cstand > sag*span]] = True
        # the same physical edge split on every copy (a split UV keeps both sides together)
        wl = np.rint(lin/tol)
        _, lw = np.unique(wl, axis=0, return_inverse=True)
        lw = lw.ravel()
        ph, pg = np.unique(np.sort(lw[ed], axis=1), axis=0, return_inverse=True)
        pg = pg.ravel()
        tk = np.zeros(len(ph), bool)
        np.logical_or.at(tk, pg, take)
        take = tk[pg]
        if not take.any() or len(out_p)+take.sum() > 65000 or len(out_f)+int(take[ei].sum()) > tri_cap:
            break
        sel = np.flatnonzero(take)
        t = face_of[holder[sel]]
        mid_lin = (lin[ed[sel, 0]]+lin[ed[sel, 1]])*.5
        bc = bary(t, mid_lin)
        pos = patch(t, bc)
        nrm = unit((N[t]*bc[:, :, None]).sum(1))
        start = len(out_p)
        sp, snn, sf, added = split_selected(out_p, nn, out_f, ed, ei, take)
        # (split_selected keeps its faces' order per source face: the new faces' original triangles)
        src = np.repeat(np.arange(len(out_f)), 1 + take[ei].reshape(-1, 3).sum(1))
        if len(src) != len(sf):
            break
        sp[start:] = pos
        snn[start:] = nrm
        # a level that folds a face over is not taken
        lin_new = np.vstack((lin, mid_lin))
        flat_n = face_normals(lin_new, sf)
        now_n = face_normals(sp, sf)
        if ((flat_n*now_n).sum(1) < 0).any():
            break
        out_p, nn, out_f, lin = sp, snn, sf, lin_new
        face_of = face_of[src]
        parents.extend(map(tuple, added))
    if not parents:
        return None
    # the original vertices keep their own normals where their copies disagreed (hard seams)
    nn[:base] = np.where((gmin[weld] > .989)[:, None], cn, n)
    return out_p, nn, out_f, parents


def bevel_edges(p, n, f, tol, span, width):
    """Bevelled edges: a boxy section's sharp convex edges (two faces of the section meeting at 40 to 150 degrees)
    are cut back into a narrow chamfer, shaded round across it, so a building, crate or girder catches a thin
    highlight along its corners as real ones do instead of ending in a mathematically sharp line. Each triangle
    touching such an edge is cut into 13: a strip along each edge, a corner piece at each corner, its middle; the
    new points lie at dyadic fractions along its edges (chains of midpoints, so the runtime's two-parent averaging
    gives them their texture coordinates exactly). Points on a bevelled edge move into the solid by half the
    bevel's width along the faces' bisector. Open edges, concave corners and smooth edges are left as they are, so
    attachments and modular pieces still meet. Returns p, n, f and the new vertices' parents, or None."""
    if len(f) > 3000 or width <= 0:
        return None
    base = len(p)
    _, weld = np.unique(np.rint(p/tol), axis=0, return_inverse=True)
    weld = weld.ravel()
    fn = face_normals(p, f)
    fu = unit(fn)
    pairs = np.sort(weld[f[:, [[0, 1], [1, 2], [2, 0]]]].reshape(-1, 2), axis=1)
    phys, pid = np.unique(pairs, axis=0, return_inverse=True)
    pid = pid.ravel()
    count = np.bincount(pid, minlength=len(phys))
    owner = np.repeat(np.arange(len(f)), 3)
    # the two faces of each physical edge
    first = np.full(len(phys), -1)
    second = np.full(len(phys), -1)
    for e_, fc in zip(pid, owner):
        if first[e_] < 0:
            first[e_] = fc
        elif second[e_] < 0 and fc != first[e_]:
            second[e_] = fc
    hard = np.zeros(len(phys), bool)
    ok = (count == 2) & (second >= 0)
    i = np.flatnonzero(ok)
    c = (fu[first[i]]*fu[second[i]]).sum(1)
    # convex: the second face's far corner lies under the first face's plane
    far = p[f[second[i]]].mean(1)
    below = ((far-p[f[first[i], 0]])*fu[first[i]]).sum(1) < -1.e-6*span
    hard[i] = (c < np.cos(np.radians(40.))) & (c > np.cos(np.radians(150.))) & below
    if not hard.any():
        return None
    w = max(width*span, 1.e-6)
    face_hard = hard[pid].reshape(-1, 3)
    todo = np.flatnonzero(face_hard.any(1))
    if len(p) + 30*len(todo) > 65000:
        return None
    pts = [p[i_] for i_ in range(base)]
    parents = []
    chain = {}
    def mid(a_, b_):
        key = (min(a_, b_), max(a_, b_))
        if key in chain:
            return chain[key]
        parents.append((a_, b_))
        pts.append((pts[a_]+pts[b_])*.5)
        chain[key] = base+len(parents)-1
        return chain[key]
    def toward(a_, b_, k):
        # the point 1/2^k of the way from a_ to b_ (and every point between, a chain of midpoints)
        x = b_
        for _ in range(k):
            x = mid(a_, x)
        return x
    def steps(a_, b_):
        length = np.linalg.norm(p[a_]-p[b_])
        return int(np.clip(np.round(np.log2(max(length, 1.e-9)/w)), 2, 7))
    new_faces = []
    keep = np.ones(len(f), bool)
    for t in todo:
        A, B, C = f[t]
        k_ab, k_bc, k_ca = steps(A, B), steps(B, C), steps(C, A)
        Pab, Pba = toward(A, B, k_ab), toward(B, A, k_ab)
        Pbc, Pcb = toward(B, C, k_bc), toward(C, B, k_bc)
        Pca, Pac = toward(C, A, k_ca), toward(A, C, k_ca)
        Ia = mid(toward(A, B, k_ab-1), toward(A, C, k_ca-1))
        Ib = mid(toward(B, C, k_bc-1), toward(B, A, k_ab-1))
        Ic = mid(toward(C, A, k_ca-1), toward(C, B, k_bc-1))
        new_faces += [(Ia, Ib, Ic),
                      (Pab, Pba, Ib), (Pab, Ib, Ia),
                      (Pbc, Pcb, Ic), (Pbc, Ic, Ib),
                      (Pca, Pac, Ia), (Pca, Ia, Ic),
                      (A, Pab, Ia), (A, Ia, Pac),
                      (B, Pbc, Ib), (B, Ib, Pba),
                      (C, Pca, Ic), (C, Ic, Pcb)]
        keep[t] = False
    P = np.array(pts)
    F = np.vstack((f[keep], np.array(new_faces, dtype=f.dtype))) if new_faces else f
    # every vertex on a bevelled edge (original or a chain point along it) moves into the solid
    wv = np.rint(P/tol)
    _, wall = np.unique(wv, axis=0, return_inverse=True)
    wall = wall.ravel()
    hv = phys[hard]
    hn = [(fu[first[e_]], fu[second[e_]]) for e_ in np.flatnonzero(hard)]
    # the bevelled edges as segments in space: a point on one takes both faces' normals
    pos_by_weld = {}
    for idx in range(len(P)):
        pos_by_weld.setdefault(wall[idx], idx)
    wpos = np.array([P[pos_by_weld[k]] for k in range(wall.max()+1)])
    ends = []
    for (u_, v_), (n1, n2) in zip(hv, hn):
        a_ = p[np.flatnonzero(weld == u_)[0]]
        b_ = p[np.flatnonzero(weld == v_)[0]]
        ends.append((a_, b_, n1, n2))
    disp = np.zeros((wall.max()+1, 3))
    norms = [[] for _ in range(wall.max()+1)]
    for a_, b_, n1, n2 in ends:
        d = b_-a_
        L2 = max(d @ d, 1.e-20)
        tt = np.clip(((wpos-a_) @ d)/L2, 0, 1)
        close = np.linalg.norm(wpos-(a_+tt[:, None]*d), axis=1) < 4*tol
        for g in np.flatnonzero(close):
            for nn_ in (n1, n2):
                if not any(np.dot(nn_, m) > .999 for m in norms[g]):
                    norms[g].append(nn_)
    for g, ns in enumerate(norms):
        if ns:
            disp[g] = -(w*.5/np.sqrt(2.))*np.sum(ns, axis=0)
    moved = np.array([bool(norms[g]) for g in range(wall.max()+1)])
    # where a thin triangle would fold over, its points stay where they were (the rest of the bevel is kept)
    lin = P.copy()
    flat_fn = face_normals(lin, F)
    for attempt in range(6):
        trial = lin + disp[wall]
        bad = (flat_fn*face_normals(trial, F)).sum(1) <= 0
        if not bad.any():
            break
        groups = np.unique(wall[F[bad].ravel()])
        disp[groups] = 0
        moved[groups] = False
    P = lin + disp[wall]
    N = np.vstack((n, np.zeros((len(P)-base, 3))))
    # new points: their face's normal (the parents' average, both on one face); on the bevel: round across it
    for idx in range(base, len(P)):
        a_, b_ = parents[idx-base]
        N[idx] = unit((N[a_]+N[b_])[None])[0]
    for idx in range(len(P)):
        if moved[wall[idx]]:
            N[idx] = unit(np.sum(norms[wall[idx]], axis=0)[None])[0]
    if ((flat_fn*face_normals(P, F)).sum(1) < 0).any() or not moved.any():
        return None
    return P, N, F, parents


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
                # This includes ui_flag.x: the menu animates the native grid.
                if excluded_model(name, diffuse):
                    excluded.add(key)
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
