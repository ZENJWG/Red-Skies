#!/usr/bin/env python3
"""Reuse existing refined RSM bodies for verified native LOD source draws.

Reads the user's own disc or extracted assets. Writes only a local alias table,
not replacement meshes. Conservative: never equate two co-drawn sections just
because the name, texture or triangle count is similar.
"""
import argparse
from collections import defaultdict
import csv
import io
from pathlib import Path
import re
import struct
import zipfile
import numpy as np
from build_rock_pack import models, skip_model, sections, draw_key, triangles, ROOT
from mesh_surfaces import assignment, excluded_model
from extract_xiso import find_partition, walk

LOD = re.compile(r'[_-]lod[_-]?(\d+)(?=\.x$)', re.I)


def family(name):
    m = LOD.search(name)
    return (LOD.sub('', name), int(m[1]) if m else 0)


def bundle_data(assets, iso):
    if iso:
        with iso.open('rb') as f:
            base = find_partition(f)
            f.seek(base + 0x10000 + 0x14)
            sector, size = struct.unpack('<II', f.read(8))
            entries = []
            walk(f, base, sector, size, '', entries)
            for name, off, size in entries:
                if off is None or not (name.lower().endswith('.bin') or Path(name).name.lower() == 'airplanes.zip'):
                    continue
                f.seek(off)
                data = f.read(size)
                if len(data) != size:
                    raise ValueError(f'Short disc read: {name}')
                if name.lower().endswith('.zip'):
                    with zipfile.ZipFile(io.BytesIO(data)) as z:
                        for member in z.namelist():
                            if member.lower().endswith('.bin'):
                                yield name + '/' + member, z.read(member)
                else:
                    yield name, data
    else:
        for path in sorted(assets.rglob('*')):
            if not path.is_file():
                continue
            if path.suffix.lower() == '.bin':
                yield str(path.relative_to(assets)), path.read_bytes()
            elif path.name.lower() == 'airplanes.zip':
                with zipfile.ZipFile(path) as z:
                    for member in z.namelist():
                        if member.lower().endswith('.bin'):
                            yield str(path.relative_to(assets)) + '/' + member, z.read(member)


def pack_index(root):
    result = {}
    rsp = root / 'ModelDetails/ModelDetails.rsp'
    if rsp.exists():
        data = rsp.read_bytes()
        tag, n = struct.unpack_from('<4sI', data)
        if tag != b'RSP1' or n > 65536 or len(data) < 8+20*n:
            raise ValueError(f'Bad RSP: {rsp}')
        for key, count, off, size in struct.iter_unpack('<QIII', data[8:8+20*n]):
            if off < 8+20*n or size < 16 or off+size > len(data):
                raise ValueError('Invalid RSP entry')
            tag, base, nv, ni = struct.unpack_from('<4sIII', data, off)
            if tag != b'RSM1' or size != 16+16*nv+4*(nv-base)+2*ni or not (3<=base<=nv<=65535):
                raise ValueError('Invalid RSM entry')
            result[f'{count}_{key:016x}'] = base
    for path in sorted(root.rglob('*.rsm')):
        with path.open('rb') as f:
            tag, base, nv, ni = struct.unpack('<4sIII', f.read(16))
        if tag != b'RSM1' or not (3<=base<=nv<=65535) or path.stat().st_size != 16+16*nv+4*(nv-base)+2*ni:
            raise ValueError(f'Invalid RSM: {path}')
        result[path.stem.lower()] = base
    for path in root.rglob('*.obj'):
        result.pop(path.stem.lower(), None)  # hand edits take priority
    return result


def collect(bundles):
    entries = {}
    groups = defaultdict(set)
    # A record id is one model occurrence in a bundle, not a whole model family.
    # Co-occurring sections may be separate pieces; never auto-alias them.
    serial = 0
    for bundle, raw in bundles:
        for name, body in models(raw, rocks_only=False):
            serial += 1
            if skip_model(name):
                continue
            for mat, v, seq in sections(body, rocks_only=False, untextured=name in ('landingstrip.x','debris_glass.x')):
                mat, _ = assignment(body, v, mat)
                # Same range normalization as the existing pack generator.
                start, end = int(seq.min()), int(seq.max())
                v, seq = v[start:end+1], seq-start
                key = draw_key(v,seq)
                if key not in entries:
                    entries[key] = {'v':v.copy(),'tri':len(triangles(seq)), 'names':set(), 'mats':set(), 'records':set()}
                e=entries[key]
                if excluded_model(name,mat): e['excluded']=True
                e['names'].add(name); e['mats'].add(mat); e['records'].add(serial)
                groups[family(name)[0],mat].add(key)
    return entries, groups


def positions(e):
    return e['v'][:,:3].view('<f4').astype(float)


def shape_guard(low, high, explicit):
    a,b=positions(low),positions(high)
    if not np.isfinite(a).all() or not np.isfinite(b).all(): return False
    span=float(np.linalg.norm(np.ptp(b,axis=0)))
    if span < 1e-5 or high['tri'] <= low['tri']: return False
    # A strict bound test rejects sub-parts, different scales and offsets.
    error=max(np.max(np.abs(a.min(0)-b.min(0))),np.max(np.abs(a.max(0)-b.max(0))))
    if error > span*(.05 if explicit else .01): return False
    # Without an explicit LOD name, require a near-exact subset of high-detail
    # source points; a similar silhouette or triangle count is not sufficient.
    if not explicit:
        tolerance=max(1e-6, span*2e-5)
        for begin in range(0,len(a),64):
            q=a[begin:begin+64]
            if np.max(np.min(np.sum((q[:,None,:]-b[None,:,:])**2,axis=2),axis=1)) > tolerance*tolerance:
                return False
    return True


def candidates(entries, groups, available):
    choices=defaultdict(set)
    for (name,mat), keys in groups.items():
        if len(keys)<2: continue
        for lowkey in keys:
            low=entries[lowkey]
            if low.get('excluded'): continue
            if len(low['mats'])!=1 or {family(n)[0] for n in low['names']}!={name}: continue
            for highkey in keys:
                if lowkey==highkey or highkey not in available: continue
                high=entries[highkey]
                if high.get('excluded'): continue
                if available[highkey]!=len(high['v']) or len(high['mats'])!=1 or {family(n)[0] for n in high['names']}!={name}: continue
                if low['records'] & high['records']: continue
                if high['tri'] < low['tri']*1.25: continue
                lowlevels={family(n)[1] for n in low['names']}
                highlevels={family(n)[1] for n in high['names']}
                explicit=min(lowlevels)>max(highlevels)
                # Only compare explicitly named LODs, or mutually exclusive
                # versions with the same model name and near-exact point subset.
                if not explicit and low['names']!=high['names']: continue
                if shape_guard(low,high,explicit): choices[lowkey].add(highkey)
    # Never choose a larger part arbitrarily from several possible targets.
    result={}
    for lo,hi in choices.items():
        # When the names explicitly encode LOD tiers, prefer the highest
        # existing tier (lowest number), never a random intermediate LOD.
        levels={k:max(family(n)[1] for n in entries[k]['names']) for k in hi}
        best={k for k in hi if levels[k]==min(levels.values())}
        if len(best)==1: result[lo]=next(iter(best))
    # Resolve transitive aliases to the terminal full-detail draw, then check
    # original source against that final target again. Reject ambiguous chains.
    for lo in list(result):
        hi=result[lo]; seen={lo}
        while hi in result and hi not in seen:
            seen.add(hi); hi=result[hi]
        if hi in seen or not shape_guard(entries[lo],entries[hi],True): result.pop(lo)
        else: result[lo]=hi
    return result, choices


def anchor_map(low, high):
    """Exact shared vertices first; otherwise blend three nearest low points.

    The high-detail original channels remain the baseline. We interpolate only
    live changes from the low mesh, not its lower-detail baked texture UVs.
    """
    a,b=positions(low),positions(high)
    out=np.zeros((len(b),6),dtype='<u2')
    # At coincident seams use the source packed normal and channel values to
    # choose the nearest matching attribute record before interpolation.
    for begin in range(0,len(b),64):
        q=b[begin:begin+64]
        ds=np.sum((q[:,None,:]-a[None,:,:])**2,axis=2)
        for row,d in enumerate(ds):
            i=begin+row
            exact=np.flatnonzero(d<=1e-12)
            if len(exact):
                eq=np.all(low['v'][exact,3:]==high['v'][i,3:],axis=1)
                normal=low['v'][exact,3]==high['v'][i,3]
                j=int(exact[np.argmax(eq)]) if eq.any() else int(exact[np.argmax(normal)]) if normal.any() else int(exact[0])
                out[i]=[j,j,j,65535,0,0]
            else:
                ix=np.argpartition(d,2)[:3];ix=ix[np.argsort(d[ix],kind='stable')]
                w=1/np.maximum(d[ix],1e-20); w=w/w.sum()*65535
                wi=np.floor(w).astype(int);wi[np.argmax(w-wi)]+=65535-wi.sum()
                out[i,:3]=ix;out[i,3:]=wi
    return out


def write_table(path, pairs, entries):
    body=bytearray(struct.pack('<4sI',b'RLA2',len(pairs)))
    for low,high in sorted(pairs.items()):
        a,b=entries[low]['v'],entries[high]['v']
        if not (3<=len(a)<=65535 and 3<=len(b)<=65535) or high in pairs:
            raise ValueError(f'Invalid alias {low} -> {high}')
        count,key=low.split('_'); _,target=high.split('_')
        body.extend(struct.pack('<QQIII',int(key,16),int(target,16),int(count),len(a),len(b)))
        body.extend(a[:,4:].astype('<u4').tobytes());body.extend(b[:,4:].astype('<u4').tobytes())
        body.extend(anchor_map(entries[low],entries[high]).tobytes())
    if len(body)>64<<20 or len(pairs)>65536: raise ValueError('Alias table exceeds runtime limits')
    path.parent.mkdir(parents=True,exist_ok=True)
    temp=path.with_suffix('.tmp');temp.write_bytes(body);temp.replace(path)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--assets',type=Path,default=ROOT/'assets')
    p.add_argument('--iso',type=Path,help='Read model bundles directly from your local Xbox disc image')
    p.add_argument('--replacement',type=Path,default=ROOT/'out/build/release/meshes/replacement')
    p.add_argument('--pairs',type=Path,help='Optional reviewed CSV with Source,Target draw keys; no guessing from names')
    args=p.parse_args()
    available=pack_index(args.replacement)
    if not available: raise SystemExit('No existing RSM/RSP meshes found; use --replacement to point to your installed pack.')
    entries,groups=collect(bundle_data(args.assets,args.iso))
    if not entries: raise SystemExit('No local model streams found; supply --iso or --assets.')
    pairs,choices=candidates(entries,groups,available)
    if args.pairs:
        with args.pairs.open(newline='',encoding='utf-8-sig') as f:
            for row in csv.DictReader(f):
                lo,hi=row['Source'].lower(),row['Target'].lower()
                if lo not in entries or hi not in entries or entries[lo].get('excluded') or entries[hi].get('excluded') or hi not in available or available[hi]!=len(entries[hi]['v']) or entries[lo]['mats']!=entries[hi]['mats'] or not shape_guard(entries[lo],entries[hi],True):
                    raise ValueError(f'Unsafe or missing reviewed pair: {lo} -> {hi}')
                pairs[lo]=hi
    # Report before publication: inspect ambiguous candidates rather than silently
    # converting unrelated co-drawn pieces into copies of a single mesh.
    report=args.replacement/'NativeLodAliases.csv'
    with report.open('w',newline='',encoding='utf-8') as f:
        w=csv.writer(f);w.writerow(['Source','Target','Status','Models','Material'])
        for lo,hi in sorted(pairs.items()):w.writerow([lo,hi,'Mapped',' | '.join(sorted(entries[lo]['names'])),' | '.join(sorted(entries[lo]['mats']))])
        for lo,hi in sorted(choices.items()):
            if lo not in pairs:w.writerow([lo,' | '.join(sorted(hi)),'Ambiguous - skipped',' | '.join(sorted(entries[lo]['names'])),' | '.join(sorted(entries[lo]['mats']))])
    inventory=args.replacement/'NativeLodInventory.csv'
    with inventory.open('w',newline='',encoding='utf-8') as f:
        w=csv.writer(f);w.writerow(['Draw key','Original triangles','Existing replacement','Models','Material'])
        for k,e in sorted(entries.items()): w.writerow([k,e['tri'],'Yes' if k in available else 'No',' | '.join(sorted(e['names'])),' | '.join(sorted(e['mats']))])
    write_table(args.replacement/'NativeLodAliases.rla',pairs,entries)
    print(f'{len(entries)} original draw keys, {len(available)} existing replacement keys, {len(pairs)} native aliases; {sum(len(v)>1 for v in choices.values())} ambiguous candidates.')
    print(f'Report: {report}. No RSM or RSP bodies changed.')
    if not pairs: print('No verified native LOD pairs found. No native geometry will be redirected; use the inventory to identify missing pairs.')

if __name__=='__main__': main()
