"""Check a generated RockFormations + ModelDetails installation offline."""
import argparse
from collections import Counter
import csv
from pathlib import Path
import re
import struct

import numpy as np

from build_model_details import ROOT, clean_faces, read_pack


def check_mesh(key, blob, strict):
    magic, base, nv, ni = struct.unpack_from('<4sIII', blob)
    if (magic != b'RSM1' or not 3 <= base <= nv <= 65535 or
            not 3 <= ni <= 1048576 or ni % 3 or len(blob) != 16+16*nv+4*(nv-base)+2*ni):
        raise ValueError(f'{key} invalid header or size')
    p = np.frombuffer(blob, '<f4', nv*4, 16).reshape(-1, 4)[:, :3]
    parents = np.frombuffer(blob, '<u2', 2*(nv-base), 16+16*nv).reshape(-1, 2)
    f = np.frombuffer(blob, '<u2', ni, len(blob)-2*ni).reshape(-1, 3)
    if (np.any(parents >= np.arange(base, nv)[:, None]) or f.max() >= nv or
            not np.isfinite(p).all() or np.abs(p).max() > 1.e8):
        raise ValueError(f'{key} invalid vertex, parent or index')
    if strict and len(clean_faces(p, f)) != len(f):
        raise ValueError(f'{key} repeated or degenerate face')
    return len(f)


def validate(root, reference=None):
    packed = read_pack(root/'ModelDetails/ModelDetails.rsp')
    previous = read_pack(reference) if reference else {}
    seen = {k.split('_')[1] for k in packed}
    if len(seen) != len(packed):
        raise ValueError('Repeated draw hash in model pack')
    loose = {}
    for path in root.rglob('*'):
        if not re.fullmatch(r'\d+_[0-9a-f]{16}\.(obj|rsm)', path.name, re.I):
            continue
        key = path.stem.lower()
        digest = key.split('_')[1]
        if digest in seen:
            raise ValueError(f'Duplicate draw {path}')
        seen.add(digest)
        if path.suffix.lower() == '.rsm':
            loose[key] = path.read_bytes()
    if previous.keys() - (packed.keys() | loose.keys()):
        raise ValueError('Missing replacements from reference pack')
    changed = Counter()
    for folder, blobs in [('RockFormations', loose), ('ModelDetails', packed)]:
        total = edits = 0
        with (root/folder/'models.csv').open(encoding='utf-8-sig', newline='') as file:
            for row in csv.DictReader(file):
                key = row['Draw key']
                blob = blobs.pop(key)
                updated = bool(reference and previous.get(key) != blob)
                count = check_mesh(key, blob, folder == 'RockFormations' or updated)
                if count != int(row['New triangles']):
                    raise ValueError(f'{key} inventory mismatch')
                total += count
                if updated:
                    edits += 1
                    changed.update((row.get('Bundles') or row['Source bundles']).split(' | '))
        if blobs:
            raise ValueError(f'{folder} has unlisted draws')
        print(f'{folder} {total:,} triangles' + (f', {edits} changed draws' if reference else ''))
    print(f'{len(seen):,} distinct draw keys')
    if reference:
        campaign = (ROOT/'src/common/campaign.h').read_text(encoding='utf-8')
        bundles = [name+'.bin' for name in re.findall(r'"(\w+)\.scn"', campaign)]
        bundles.extend(f'mp_{region}1.bin' for region in ('SH','AX','CH','LC','SS'))
        for name in bundles:
            print(name, changed[name])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, default=ROOT/'out/build/release/meshes/replacement')
    parser.add_argument('--reference', type=Path, help='Optional earlier combined RSP to compare')
    args = parser.parse_args()
    validate(args.root, args.reference)
