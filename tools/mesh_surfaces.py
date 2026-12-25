"""Local, material-aware refinement of indexed Xbox model sections."""
from collections import defaultdict
from functools import lru_cache
from pathlib import Path
import re
import struct

import numpy as np
from PIL import Image, ImageFilter

# A section can end in an alpha layer or several damage overlays. The first
# length-prefixed texture in that chain owns the first short2 coordinate set.
_TEXTURE = re.compile(rb'[\w. !~-]+\.(?:tga|dds)\0', re.I)


def assignment(raw, vertices, fallback):
    offset = vertices.ctypes.data - np.frombuffer(raw, 'u1').ctypes.data
    end = offset - 2
    names = {}
    for m in _TEXTURE.finditer(raw, max(0, end-2048), end):
        if m.start() >= 4 and struct.unpack_from('<I', raw, m.start()-4)[0] == len(m[0]):
            names[m.end()] = (m.start()-4, m[0][:-5].decode('ascii').lower().removesuffix('~a'))
    diffuse = None
    while end in names:
        end, diffuse = names[end]
    scale, = struct.unpack_from('<f', raw, offset + vertices.nbytes)
    return diffuse or fallback, scale if diffuse and 0 < scale < 20 else 0.


_KEY = re.compile(r'(?<![0-9a-f])([0-9a-f]{16})(?![0-9a-f])', re.I)


def replacements(folder):
    """The game's own replacement images by texture key, as it picks them: one you added (any folder of
    textures/replacement but _local and _materials) over a processed one (_local)"""
    root = folder.parent/'replacement'
    found = {}
    if root.is_dir():
        for path in sorted(root.rglob('*')):
            if path.suffix.lower() not in ('.png', '.dds') or not path.is_file(): continue
            top = path.relative_to(root).parts[0].lower()
            if top == '_materials': continue
            m = _KEY.search(path.stem)
            if not m: continue
            rank = 1 if top == '_local' else 2
            key = m[1].lower()
            if rank > found.get(key, (0, None))[0]: found[key] = (rank, path)
    return {k: v[1] for k, v in found.items()}


def texture_index(folder):
    """Texture name -> the image the relief reads (height_field): the game's replacement for it when there is one
    (replacements), else the original dumped from the game"""
    result = defaultdict(set)
    if folder:
        better = replacements(folder)
        for row in (folder/'names.txt').read_text(encoding='utf-8-sig', errors='replace').splitlines():
            file, _, name = row.partition('\t')
            path = folder / Path(file).name
            if name and path.is_file():
                m = _KEY.search(path.stem)
                result[Path(name).stem.lower().removesuffix('~a')].add(better.get(m[1].lower(), path) if m else path)
    return {k: next(iter(v)) for k,v in result.items() if len(v) == 1}


def profile(name, mat):
    text = name + ' ' + mat
    if re.search(r'prop_disc|_blur|glow|lightcone|smoke|flare|_logo|decal|grime|_dmg|damage_|neon|_sgn_', mat):
        return 'overlay'
    if re.search('canopy|glass', mat): return 'glass'
    if re.search('palm|_tree|sage|cactus|bush|leaf|vines', name): return 'foliage'
    if re.search('gasbag|blimp|balloon|zeppelin|zep_|pandora', name): return 'airship'
    if re.search('airplane|fuse?lage|fusalage|autogyro|^pf_|^ai_|biplane', name): return 'aircraft'
    if re.search('boat|tug|ship|barge|hull|carrier', name): return 'hull'
    if re.search('gun_barrel|aagun_', text): return 'mechanical'
    if re.search('crate|wood|barrel|plank|shack|timber', text): return 'wood'
    if re.search('mountain|terrain|sand|desert|dune|hill|mesa|rock|cliff|volcano|valcano|island|rubble|stalag', name):
        return 'land'
    if re.search('gasbag|blimp|balloon|zeppelin|zep_|pandora', text): return 'airship'
    if re.search(r'wing|landgear|propeller', text):
        return 'aircraft'
    if re.search('pilot|char_|cloth|canvas|flag|parachute|animal|seagull|chicken|whale', text): return 'soft'
    if re.search('bld|bridge|tower|warehouse|hangar|station|temple|wall|brick|stone|adobe|roof|facade|_win', text):
        return 'building'
    return 'mechanical'


@lru_cache(maxsize=48)
def guide(path):
    # Local contrast, never absolute pigment brightness. Suppress edges
    # dominated by changes of paint colour and transparent atlas padding.
    with Image.open(path) as im:
        im.thumbnail((512,512))
        rgba = im.convert('RGBA')
    rgb = np.asarray(rgba, dtype=np.float32)/255
    light = np.asarray(rgba.convert('L'), dtype=np.float32)/255
    blur = np.asarray(rgba.filter(ImageFilter.GaussianBlur(3)), dtype=np.float32)/255
    diff = rgb[:,:,:3]-blur[:,:,:3]
    chroma = np.ptp(diff, axis=2)
    detail = light - np.asarray(rgba.convert('L').filter(ImageFilter.GaussianBlur(3)), dtype=np.float32)/255
    mask = np.clip((np.minimum(rgb[:,:,3], blur[:,:,3])-.84)*8,0,1)
    return np.stack((np.tanh(detail*7)*np.clip(1-4*chroma,0,1), mask), axis=2)


def sample(field, uv):
    h,w = field.shape[:2]
    xy = (uv % 1) * [w,h] - .5
    i = np.floor(xy).astype(int)
    x,y = i.T
    u,v = (xy-i).T
    return ((1-v[:,None])*((1-u[:,None])*field[y,x] + u[:,None]*field[y,(x+1)%w]) +
            v[:,None]*((1-u[:,None])*field[(y+1)%h,x] + u[:,None]*field[(y+1)%h,(x+1)%w]))


# Match standalone props and the material sections of mixed scenery. A gun
# barrel, a boxcar and a propeller are functional vehicle parts.
_PROP = re.compile(
    r'palm|_tree|sage_|cactus|bush|leaf|vines|grass|whale|seagull|chicken|animal|'
    r'crate|(?<!gun_)barrel|(?<!train_)box|plank|pallet|hydrant|bucket|bench|basket|lamp|'
    r'fuel_?tank|drum|cart_|trash|fence|signpost|_chair|_table|_post_|_pole|_prop_|'
    r'^(?:az|ch|sh|mp)_d_|_sgn_|_neon_|billboard|_statue|shippingcontainer|'
    r'booty_coin|powerup|parachute|flag|_treasure|_tents|_brazier|_dino_|_tooth|'
    r'_(?:trigger|road_block)|^(?:mp_)?target_|^searchlight|^race_gate|^map_')


def excluded_model(name, mat):
    if _PROP.search(name): return True
    if re.search(r'airplane|^ai_|^pf_|fuse?lage|fusalage|zep_|blimp|boat|ship|freighttrain',name):
        return False
    return bool(re.search(r'crate|(?<!gun_)barrel|_box|pallet|_tree|palm|whale|seagull|chicken|'
                          r'fuel_?tank|_table|_chair|detail_o[b]?ject',mat))


@lru_cache(maxsize=48)
def height_field(path):
    """The texture read as height for the mesh's relief: its brightness band-passed (finer than a texel or two is
    left to the material maps, broader than about a twentieth of the picture is shading, not shape), scaled by its
    own spread so a dull texture and a contrasty one give the same depth, colour changes (paint, markings) and the
    transparent padding of atlases suppressed. Returns (height -1..1, weight 0..1) at up to 512 pixels"""
    with Image.open(path) as im:
        im.thumbnail((512, 512))
        rgba = im.convert('RGBA')
    light = rgba.convert('L')
    fine = np.asarray(light.filter(ImageFilter.GaussianBlur(1.2)), dtype=np.float32)/255
    broad = np.asarray(light.filter(ImageFilter.GaussianBlur(12)), dtype=np.float32)/255
    rgb = np.asarray(rgba, dtype=np.float32)/255
    blur = np.asarray(rgba.filter(ImageFilter.GaussianBlur(3)), dtype=np.float32)/255
    chroma = np.ptp(rgb[:, :, :3]-blur[:, :, :3], axis=2)
    band = (fine-broad)*np.clip(1-3*chroma, 0, 1)
    mask = np.clip((np.minimum(rgb[:, :, 3], blur[:, :, 3])-.84)*8, 0, 1)
    spread = np.percentile(np.abs(band[mask > .5]), 85) if (mask > .5).any() else 0.
    height = np.tanh(band/max(spread*1.4, .012))
    return np.stack((height, mask), axis=2)


# Relief depth per kind: in the texture's own pixels at 512 (one is a texel or two of the game's), and at most this
# fraction of the section's span. Aircraft and glass have none: their pictures are paint, not shape (their panel
# lines are the material maps' work)
_RELIEF = {'land': (1.9, .018), 'building': (.7, .006), 'wood': (1.1, .01), 'foliage': (.9, .008),
           'mechanical': (.4, .003), 'hull': (.4, .003), 'airship': (.3, .002), 'soft': (.3, .002)}


# A section that gains triangles must change its surface by at least this fraction of its span, measured off the
# straight edges it was split from (gain); finer is the material maps' work, and the triangles would be wasted
_GAIN = 1.e-3


def gain(result, vertices):
    """How far the generated surface strays from the vanilla one it was split from (every new point against the
    midpoint of its parents), as a fraction of the section's span"""
    _, p, _, _, blob = result
    base, nv = struct.unpack_from('<II', blob, 4)
    p0 = vertices[:, :3].view('<f4').astype(float)
    span = max(np.ptp(p0, axis=0).max(), 1.e-6)
    parents = np.frombuffer(blob, '<u2', 2*(nv-base), 16+16*nv).reshape(-1, 2)
    lin = np.asarray(p, float).copy()
    lin[:base] = p0
    for i, (a, b) in enumerate(parents, base):
        lin[i] = (lin[a]+lin[b])*.5
    return np.linalg.norm(np.asarray(p, float)-lin, axis=1).max()/span


def worth(result, vertices, seq):
    """The result, or None (vanilla) when it adds triangles without changing the surface visibly (_GAIN)"""
    from build_rock_pack import triangles
    if not result or len(result[3]) <= len(triangles(seq)): return result
    return result if gain(result, vertices) >= _GAIN else None


def finish(result, vertices, seq, kind, texture, scale, quality, rock=False):
    """finish_relief, then dropped back a stage (relief, then shape) while what it adds does not show (worth)"""
    shaped, method = finish_relief(result, vertices, seq, kind, texture, scale, quality, rock)
    if method == 'texture':
        if worth(shaped, vertices, seq): return shaped, method
        shaped, method = result, ('shape' if result else 'unchanged')
    if method == 'shape' and not rock and not worth(result, vertices, seq):
        return None, 'unneeded'
    return shaped, method


def finish_relief(result, vertices, seq, kind, texture, scale, quality, rock=False):
    """Relief from the section's texture: its band-passed brightness (height_field) raises and sinks the surface by
    up to a texel or two of the texture's own size on the model. The surface is split only where the relief between
    an edge's ends cannot be shown without it (the height along the edge strays from the straight line between its
    ends by more than a third of the depth), level by level while the texture still has detail finer than the
    edges; then every interior vertex moves along its normal (copies at a seam together, so it cannot open), open
    borders stay pinned so sections and attachments still meet, and the shading turns with the faces."""
    from build_rock_pack import triangles, unit, pack, unpack, split_selected, face_normals
    if kind == 'overlay': return result, 'protected'
    base = len(vertices)
    if result:
        before,p,n,f,blob = result
        parents = np.frombuffer(blob, '<u2', (len(p)-base)*2, 16+16*len(p)).reshape(-1,2)
    else:
        p = vertices[:,:3].view('<f4').astype(float)
        n = unpack(vertices[:,3])
        f = triangles(seq)
        before = len(f)
        parents = np.empty((0,2), dtype='<u2')
    # the game's own junk sections (vertices out at 1e21) stay as they are
    if not len(f) or not np.isfinite(p).all() or not np.isfinite(n).all() or np.abs(p).max() > 1.e7:
        return result, 'invalid'
    span = np.ptp(p, axis=0).max()
    if span < 1.e-6: return result, 'degenerate'
    shaped = 'shape' if result else 'unchanged'
    depth_px, depth_span = _RELIEF.get(kind, (0., 0.))
    if rock: depth_px, depth_span = depth_px*.45, depth_span*.45  # the rock pack's own sculpting comes first
    if not (texture and scale and depth_px):
        return result, shaped
    field = height_field(texture)
    size = np.array(field.shape[1::-1], float)
    uv = np.empty((len(p),2),dtype=float)
    uv[:base] = vertices[:,4].copy().view('<i2').reshape(-1,2)
    # Match Terrain::Bind's signed integer interpolation at every generation.
    for i,(a,b) in enumerate(parents,base):
        uv[i] = np.trunc((uv[a]+uv[b])*.5)
    tol = max(span*2.e-6, 1.e-8)
    def welded(points):
        _, w = np.unique(np.rint(points/tol), axis=0, return_inverse=True)
        return w.ravel()
    def heights(q):
        s = sample(field, q*scale)
        return s[:, 0]*s[:, 1]
    def applied(h, nrm):
        # the height as the displacement below uses it
        if kind == 'building': h = np.minimum(h, 0) + .35*np.maximum(h, 0)
        if kind == 'land': h = h*(.4 + .6*np.sqrt(np.maximum(0, 1-unit(nrm)[:, 1]**2)))
        return h
    # the depth: the texture's pixel on the model (the median over its edges), times the kind's
    e0 = np.sort(f[:, [[0, 1], [1, 2], [2, 0]]].reshape(-1, 2), axis=1)
    e0 = np.unique(e0, axis=0)
    world = np.linalg.norm(p[e0[:, 1]]-p[e0[:, 0]], axis=1)
    pixels = np.linalg.norm((uv[e0[:, 1]]-uv[e0[:, 0]])*scale*size, axis=1)
    ok = (pixels > .5) & (pixels < 2048) & (world > span*1.e-5)
    if not ok.any():
        return result, shaped
    texel = np.median(world[ok]/pixels[ok])
    depth = min(depth_px*texel, depth_span*span)
    if depth < span*2.e-5:
        return result, shaped
    levels = (2, 2, 3)[quality]
    tri_cap = min(len(f)*(2, 3, 4)[quality], len(f)+60000)
    added = 0
    for step in range(levels):
        w = welded(p)
        edges,ids,counts = np.unique(np.sort(f[:,[[0,1],[1,2],[2,0]]].reshape(-1,2),axis=1),
                                     axis=0, return_inverse=True, return_counts=True)
        ids = ids.ravel()
        a,b = edges.T
        phys, pg = np.unique(np.sort(w[edges], axis=1), axis=0, return_inverse=True)
        pg = pg.ravel()
        pc = np.zeros(len(phys), int)
        np.add.at(pc, pg[ids], 1)
        length = np.linalg.norm(p[b]-p[a], axis=1)
        foot = np.linalg.norm((uv[b]-uv[a])*scale*size, axis=1)
        # interior, smooth across, long enough in the texture to hold more detail, not spanning repeated tiles
        eligible = (pc[pg] == 2) & ((n[a]*n[b]).sum(1) > .18) & (length > span*1.e-4) & (foot > 2.5) & (foot < 400)
        if not eligible.any(): break
        ha, hb = applied(heights(uv[a]), n[a]), applied(heights(uv[b]), n[b])
        err = np.zeros(len(edges))
        for t_ in (.25, .5, .75):
            ht = applied(heights(uv[a]*(1-t_)+uv[b]*t_), n[a]*(1-t_)+n[b]*t_)
            err = np.maximum(err, np.abs(ht-(ha*(1-t_)+hb*t_)))
        need = eligible & (err*depth > max(depth*.34, span*_GAIN))
        # the same physical edge on every copy (a seam's sides split together)
        tk = np.zeros(len(phys), bool)
        np.logical_or.at(tk, pg, need)
        need = tk[pg] & (pc[pg] == 2)
        room = tri_cap - len(f)
        cand = np.flatnonzero(need)
        if not len(cand) or room <= 0 or len(p)+len(cand) > 65000: break
        if 2*len(cand) > room:
            # the strongest first, whole physical edges
            score = np.zeros(len(phys))
            np.maximum.at(score, pg, err*need)
            keep = np.argsort(-score)[:max(1, room//4)]
            sel = np.zeros(len(phys), bool)
            sel[keep] = True
            need &= sel[pg]
        pp,nn,ff,links = split_selected(p,n,f,edges,ids,need)
        uv = np.vstack((uv, np.trunc((uv[links[:, 0]]+uv[links[:, 1]])*.5)))
        p, n, f = pp, nn, ff
        parents = np.vstack((parents, links))
        added += len(links)
    # the displacement: one height and one direction per welded point
    w = welded(p)
    groups = w.max()+1
    hsum = np.zeros(groups)
    np.add.at(hsum, w, heights(uv))
    hcnt = np.bincount(w, minlength=groups)
    hv = hsum/np.maximum(hcnt, 1)
    nsum = np.zeros((groups, 3))
    np.add.at(nsum, w, n)
    dirn = unit(nsum)
    # buildings: mortar and joints sink more than faces rise; land: cliffs more than flat tops
    hv = applied(hv, dirn)
    wf = w[f]
    pe, pcnt = np.unique(np.sort(np.concatenate([wf[:, [0, 1]], wf[:, [1, 2]], wf[:, [2, 0]]]), axis=1),
                         axis=0, return_counts=True)
    pinned = np.zeros(groups, bool)
    pinned[pe[pcnt != 2].ravel()] = True
    hv[pinned] = 0
    gshift = dirn*(hv*depth)[:, None]
    prior = face_normals(p.astype('<f4').astype(float), f)
    area = (prior*prior).sum(1)
    for trial in range(10):
        now = face_normals((p+gshift[w]).astype('<f4').astype(float), f)
        dot = (now*prior).sum(1)
        bad = (area>1.e-20) & ((dot<.55*area) | (dot<.85*np.sqrt(area*(now*now).sum(1))))
        if not bad.any(): break
        gshift[np.unique(wf[bad])] *= .5 if trial<5 else 0
    shift = gshift[w]
    if not np.abs(shift).max(initial=0) > span*1.e-6:
        return result, shaped
    # Rotate shading with the changed faces, preserving split normals.
    diff = (unit(now)-unit(prior))*np.sign((prior*n[f].mean(1)).sum(1))[:,None]
    change = np.zeros_like(n)
    np.add.at(change,f.ravel(),np.repeat(diff,3,axis=0))
    denom = np.maximum(1,np.bincount(f.ravel(),minlength=len(p)))
    n = unit(n+change/denom[:,None])
    p = p+shift
    xyz = np.column_stack((p.astype('<f4').view('<u4'),pack(n)))
    blob = (struct.pack('<4sIII',b'RSM1',base,len(p),f.size)+xyz.tobytes()+
            parents.astype('<u2').tobytes()+f.astype('<u2').tobytes())
    return (before,p,n,f,blob), 'texture'
