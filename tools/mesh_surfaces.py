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


def texture_index(folder):
    result = defaultdict(set)
    if folder:
        for row in (folder/'names.txt').read_text(encoding='utf-8-sig', errors='replace').splitlines():
            file, _, name = row.partition('\t')
            path = folder / Path(file).name
            if name and path.is_file():
                result[Path(name).stem.lower().removesuffix('~a')].add(path)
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


# Maximum relief as a fraction of the local edge and the section span.
_DEPTH = {'land':(.072,.012), 'building':(.038,.004), 'wood':(.054,.012),
          'aircraft':(.014,.0009), 'airship':(.026,.0025), 'hull':(.026,.003),
          'mechanical':(.022,.003), 'foliage':(.022,.006), 'soft':(.012,.0015)}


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


def finish(result, vertices, seq, kind, texture, scale, quality, rock=False):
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
    if not len(f) or not np.isfinite(p).all() or not np.isfinite(n).all():
        return result, 'invalid'
    span = np.ptp(p, axis=0).max()
    if span < 1.e-6: return result, 'degenerate'
    field = guide(texture) if texture and scale and kind in _DEPTH else None
    if field is not None:
        uv = np.empty((len(p),2),dtype=float)
        uv[:base] = vertices[:,4].copy().view('<i2').reshape(-1,2)
        # Match Terrain::Bind's signed integer interpolation at every generation.
        for i,(a,b) in enumerate(parents,base):
            uv[i] = np.trunc((uv[a]+uv[b])*.5)
    used = added = 0
    curved = kind in ('aircraft','airship','hull','glass','soft')
    passes = 2 if quality == 2 and not rock and len(f) < 4000 else 1
    for step in range(passes):
        # Restrict displacement to manifold interior edges. A split UV,
        # hard boundary or independent attachment keeps its original outline.
        edges,ids,counts = np.unique(np.sort(f[:,[[0,1],[1,2],[2,0]]].reshape(-1,2),axis=1),
                                     axis=0, return_inverse=True, return_counts=True)
        ids = ids.ravel()
        a,b = edges.T
        d = p[b]-p[a]
        length = np.linalg.norm(d,axis=1)
        normal = unit(n[a]+n[b])
        fn = unit(face_normals(p,f))
        adj = np.zeros_like(normal)
        np.add.at(adj,ids,np.repeat(fn,3,axis=0))
        eligible = (counts==2) & (length>span*.0001) & ((n[a]*n[b]).sum(1)>.18)
        eligible &= (adj*adj).sum(1)>3.15
        if not eligible.any(): break
        # Hermite curvature along the edge preserves smooth fuselages and
        # hulls without rounding off a sharp trailing edge.
        bend = ((d*n[b]).sum(1)[:,None]*n[b]-(d*n[a]).sum(1)[:,None]*n[a])*.125
        cap = np.minimum(length*(.069 if curved else .036),span*(.009 if curved else .004))
        bend *= np.minimum(1,cap/np.maximum(np.linalg.norm(bend,axis=1),1.e-12))[:,None]
        if rock: bend *= .15
        height = np.zeros(len(edges))
        if field is not None:
            mid = np.trunc((uv[a]+uv[b])*.5)
            foot = np.linalg.norm((uv[b]-uv[a])*scale*field.shape[1::-1],axis=1)
            center = sample(field,mid*scale)
            side = sample(field,uv*scale)
            signal = center[:,0] - (side[a,0]+side[b,0])*.5
            mask = center[:,1]*np.minimum(side[a,1],side[b,1])
            # Reject subtexel noise and edges spanning repeated tiles.
            mask *= np.clip(foot/3,0,1)*np.clip(2-foot/128,0,1)
            edge_depth,section_depth = _DEPTH[kind]
            height = np.tanh(signal*1.65)*mask*np.minimum(length*edge_depth,span*section_depth)
            if kind == 'land':
                height *= .34+.66*(1-np.abs(normal[:,1]))
            if kind == 'building':
                height = np.minimum(height,0) + .35*np.maximum(height,0)
        delta = bend + normal*height[:,None]
        score = np.linalg.norm(delta,axis=1)
        candidates = np.flatnonzero(eligible & (score>span*1.e-6))
        fraction = (.065,.17,.32)[quality] * (.45 if step else 1)
        if rock: fraction *= .36
        limit = min(int(np.ceil(len(edges)*fraction)),65535-len(p),(1048576-f.size)//6)
        if limit <= 0 or not len(candidates): break
        if len(candidates)>limit:
            candidates = candidates[np.argsort(-score[candidates],kind='stable')[:limit]]
        chosen = np.zeros(len(edges),bool)
        chosen[candidates] = True
        old = len(p)
        pp,nn,ff,links = split_selected(p,n,f,edges,ids,chosen)
        shift = np.zeros_like(pp)
        shift[old:] = delta[chosen]
        # Compare at storage precision so tiny strip joins cannot cancel a whole pass.
        prior = face_normals(pp.astype('<f4').astype(float),ff)
        area = (prior*prior).sum(1)
        for trial in range(10):
            now = face_normals((pp+shift).astype('<f4').astype(float),ff)
            dot = (now*prior).sum(1)
            bad = (area>1.e-20) & ((dot<.55*area) | (dot<.85*np.sqrt(area*(now*now).sum(1))))
            if not bad.any(): break
            shift[np.unique(ff[bad])] *= .5 if trial<5 else 0
        else: break
        if not shift.any(): break
        # Rotate shading with the changed faces, preserving split normals.
        diff = (unit(now)-unit(prior))*np.sign((prior*nn[ff].mean(1)).sum(1))[:,None]
        change = np.zeros_like(nn)
        np.add.at(change,ff.ravel(),np.repeat(diff,3,axis=0))
        denom = np.maximum(1,np.bincount(ff.ravel(),minlength=len(pp)))
        n = unit(nn+change/denom[:,None])
        p,f = pp+shift,ff
        parents = np.vstack((parents,links))
        if field is not None:
            uv = np.vstack((uv,mid[chosen]))
            used += np.count_nonzero(np.abs(height[chosen])>span*1.e-6)
        added += len(links)
    if not added: return result, 'shape' if result else 'unchanged'
    xyz = np.column_stack((p.astype('<f4').view('<u4'),pack(n)))
    blob = (struct.pack('<4sIII',b'RSM1',base,len(p),f.size)+xyz.tobytes()+
            parents.astype('<u2').tobytes()+f.astype('<u2').tobytes())
    return (before,p,n,f,blob), 'texture' if used else 'shape'
