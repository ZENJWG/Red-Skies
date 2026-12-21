"""Red Skies RG normal, B perceptual roughness, A metallic.

Rules only by default (NumPy and Pillow, no downloads). With AI (skies_ai, tier 1-3) PBRify supplies the normals and
the roughness detail, CLIP the material of textures whose names say little, Marigold (tier 2+) per-pixel metal, and
Ultra (tier 3) SigLIP 2 voting with CLIP plus CLIPSeg regions, so an atlas gets a material per region.

Also a stand-alone tool for any folder of textures (loose PNG/DDS images keyed like the texture pack):
    python skies_materials.py <images> <output> [--names names.txt] [--ai 0|1|2|3]
"""
import re
from pathlib import Path
import numpy as np
from PIL import Image, ImageFilter

# (kind, pattern, base roughness, normal strength, firm). Checked in order against the original texture name: specific
# exclusions precede broad words. A firm rule decides alone; the others (generic vehicle words, and no rule at all)
# may be overruled by the image (CLIP) when AI materials are on. Names checked against the game's 1043 textures
# (textures/dumps/names.txt): 'rock' is not 'rocket', 'wood' not 'hollywood', 'tree' not 'street'.
RULES = [
    # The front end's one 3D model, the title screen's waving banner (ui_flag.x): printed cloth, not 2D menu art.
    # Rough, with a faint weave only, so the printed cards and logo are not embossed.
    ('organic', r'^ui_flag_back$', .88, .035, True),
    # interface, effects, flipbooks (name!frame), lights and glows: nothing to light
    ('skip', r'^ui_|hud|menu|font|lightning|tracer|muzzle|cloud|sky|smoke|glow|flare|_lm$|lightmap|particle|explosion'
             r'|mask|pickup|powerup|water|fireball|!\d|^default|_frame\b|^blast|burst|spark|splash|shockwave|ripple'
             r'|flame|fire|flash|lava|corona|strobe|beacon|lightcone|headlight|lightbulb|projectionlight|faneffect|neon'
             r'|wake|duststorm|tornado|searching_wait|esrb|_color$|^bullet|debris|^boost$|extrusion', 1., 0., True),
    # overlays of dirt and damage: no relief of their own
    ('grime', r'grime|^damage_|^airplane_dmg|holedmg', .88, .04, True),
    ('print', r'decal|logo|pin_up|sign|sgn|poster|paper|stripe|_text|_map$|magazine|billboard|texturesheet'
              r'|crossbones|_eye$', .62, 0., True),
    ('glass', r'glass|canopy|(?<!no)window|_win\d|^chn?_win|windscreen|bottle', .21, 0., True),
    ('organic', r'cloth|fabric|flag(?!pole)|rope|gasbag|rubber|tire|tyre|canvas|leaf|leaves|bush|(?<!s)tree|palm'
                r'|vines|char_|pilot|paratroop|parachute|skin|feather|seagull|chicken|mammel|basket|ballon|hose',
     .84, .11, True),
    ('wood', r'(?<!holly)wood|crate|plank|bark|shack|timber|railroad_ties', .71, .17, True),
    ('alloy', r'brass|copper|bronze|gold|_cop\d|_brz\d|^shell_\d|flakshell', .33, .08, True),
    ('rock', r'mesa|cliff|valcano|volcano|rubble|rock(?!et)|stone|terrain|sand|grass|dirt|shore|landform'
             r'|railroad_berm|turq|statue|^mp_head|dino|_stn\d', .85, .26, True),
    # running gear is bare metal whatever carries it (a freight car's wheels)
    ('bare', r'wheel|landgear|undercarriage', .38, .11, True),
    # painted metal sheds, roofs, trains and structures (before masonry: 'metalroof', 'trainroof')
    ('paint', r'train_engine|traincolor|trainroof|traindoors|trainpassdoors|freight|tankmetal|metalroof|bld_met'
              r'|aagun_(plate|pannel|tank)|hanger_|hangar_|girder|tressel|bridgedeck|fuel_?tank|mine_c(art|rane)'
              r'|reclaimer|cargobay|plating|_plate\d|crane', .53, .12, True),
    ('masonry', r'concrete|cement|brick|_brk\d|adobe|temple|pillar|bld|wall|asphalt|_asp\d*$|street|plaster|roof'
                r'|tile|_con_?\d|_fac|_fc\d|chim|_pool|stairs|ghostown|_war(\d|$)', .78, .17, True),
    ('rust', r'rust|corrod', .83, .16, True),
    ('bare', r'grate|catwalkpipe|^az_rail$|rr_tracks|landgear|undercarriage|steel|chrome|alum|iron|baremetal'
             r'|metal_bare|exhaust|engine|piston|barrel|gear|rivets?|cable|wire|chain|pulley|bolt|wheel|vent'
             r'|cannon|hardpoint|detenator|minigun|spinner|_cage', .38, .11, True),
    # aircraft, airships and cars: their liveries are paint
    ('paint', r'^pf_|_pf$|_ai$|_mp_|^prop|propeller|bipe|bandito|brigand|fury|gyro|vampire|heron|kingfisher|piranha'
              r'|devastator|hellhound|gauntlet|copplane|^ace\d|^zep|zeppelin|blimp|gondol|gondala|navajo|zydeco'
              r'|skull_|^cop_|^amb_|caprice|econo|luxconv|sporty|autocab|global_(cars|boats)|fusel|wing|_fins?$'
              r'|_fin_|nosecone|_nose$|_tail$|_ribs', .49, .10, True),
    # generic words: paint unless the image (CLIP) is sure it is bare metal, rust or brass
    ('paint', r'paint|hull|truck|boat|ship|tug|carrier|metal|turret|gun|tank|train|platform|beams|base', .49, .10,
     False),
]

# a kind's base roughness and normal strength when the image chose it
KINDS = {'paint': (.49, .10), 'bare': (.38, .11), 'alloy': (.33, .08), 'rust': (.83, .16), 'wood': (.71, .17),
         'rock': (.85, .26), 'masonry': (.78, .17), 'glass': (.21, 0.), 'organic': (.84, .11), 'print': (.62, 0.),
         'grime': (.88, .04), 'unknown': (.64, .12), 'skip': (1., 0.)}


def names(path):
    result = {}
    if path.is_file():
        for line in path.read_text(encoding='utf-8-sig', errors='replace').splitlines():
            key, _, name = line.partition('\t')
            if name:
                result[Path(key).stem.lower()] = Path(name).stem.lower()
    return result


def rule(name):
    """(kind, base roughness, normal strength, firm) from the texture's name"""
    lower = name.lower()
    for kind, pattern, base, gain, firm in RULES:
        if re.search(pattern, lower):
            return kind, base, gain, firm
    return 'unknown', .64, .12, False


def classify(name):
    return rule(name)[:3]


def decide(name, probs=None):
    """(kind, base, gain, source): the name's rule, unless it is not firm and the image (CLIP probabilities) is sure.
    Effects, print and glass from the image alone need more certainty: wrongly taken, a surface loses its relief or
    its map. Metal from the image alone needs more too: grey carved stone looks like steel to CLIP. A generic vehicle
    word only turns into another metal."""
    kind, base, gain, firm = rule(name)
    if firm or not probs:
        return kind, base, gain, 'name'
    best = max(probs, key=probs.get)
    p = probs[best]
    if kind == 'paint':
        if best in ('bare', 'alloy', 'rust') and p >= .5:
            return (best, *KINDS[best], 'clip')
        return kind, base, gain, 'name'
    if p >= (.7 if best in ('skip', 'print', 'glass') else .8 if best in ('bare', 'alloy') else .4):
        return (best, *KINDS[best], 'clip')
    return kind, base, gain, 'name'


def smooth(x, low, high):
    t = np.clip((x-low)/(high-low), 0, 1)
    return t*t*(3-2*t)


def _features(image):
    """per-pixel measures of the colour texture the material rules read, computed once per image"""
    rgb = np.asarray(image.convert('RGB'), dtype=np.float32) / 255
    y = rgb @ np.array([.299, .587, .114], dtype=np.float32)
    chroma = np.ptp(rgb, axis=2)

    def blur(x, radius):
        gray = Image.fromarray(np.uint8(np.clip(x*255+.5, 0, 255)))
        return np.asarray(gray.filter(ImageFilter.GaussianBlur(radius)), dtype=np.float32)/255

    f = {'y': y}
    # Local contrast, rather than baked shadows, drives micro-roughness.
    f['detail'] = y - blur(y, 2)
    f['grain'] = smooth(blur(np.abs(f['detail']), 3), .01, .095)
    f['neutral'] = 1 - smooth(chroma, .035, .19)
    f['oxide'] = smooth(rgb[..., 0]-rgb[..., 2], .05, .24) * (1-smooth(y, .45, .75))
    f['visible'] = smooth(y, .035, .16) * (1-smooth(y, .87, .99))
    return f


def _channels(kind, base, gain, f, ai):
    """(normal x, normal y, roughness, metal) of the whole image taken as one material kind"""
    y, detail, grain, neutral, oxide, visible = (f[k] for k in ('y', 'detail', 'grain', 'neutral', 'oxide', 'visible'))
    metal = np.zeros_like(y)
    if kind == 'alloy':
        metal = .91 * visible
    elif kind == 'bare':
        metal = .94 * visible * neutral * (1-oxide)
    elif kind == 'paint':
        # Paint is dielectric. Only narrow, bright, neutral chips expose metal.
        metal = .78 * neutral * visible * smooth(detail, .08, .23) * grain
    if ai is not None and 'metal' in ai:
        # Marigold's per-pixel metal: decides mixed atlases and coloured metal, kept from overruling the kind
        m = ai['metal']
        if kind in ('bare', 'alloy'):
            metal = np.maximum(metal, .94 * smooth(m, .4, .75) * visible)
        elif kind == 'paint':
            metal = np.maximum(metal, .8 * smooth(m, .6, .9) * neutral * visible * smooth(y, .35, .7))
        elif kind == 'rust':
            metal = .5 * smooth(m, .5, .85) * (1-oxide) * visible
        elif kind == 'unknown':
            # nothing says what it is: only strong, grey-toned, not dark metal (Marigold also calls glossy and
            # black paint metal)
            metal = .9 * smooth(m, .65, .9) * neutral * visible * smooth(y, .3, .6)

    if ai is not None:
        # PBRify's roughness carries what the surface is made of pixel by pixel (scratches, worn edges, grout);
        # around the kind's base so the class stays in charge of the overall finish
        pr = ai['rough']
        rough = base + .55*(pr - pr.mean()) + .06*(grain-.35) - .18*metal
        if 'mrough' in ai:
            w = .5 if kind == 'unknown' else .25
            rough = (1-w)*rough + w*ai['mrough']
    else:
        rough = base + .16*(grain-.35) - .18*metal
    if kind in ('paint', 'bare'):
        rough += .22*oxide
    rough = np.clip(rough, .12 if kind != 'glass' else .06, .98)

    if gain <= 0:
        nx = ny = np.zeros_like(y)
    elif ai is not None:
        # PBRify's normals, scaled toward the kind's strength while keeping some of the model's own sense of how
        # deep this texture's relief is
        n = ai['normal']
        nx, ny = n[..., 0], n[..., 1]
        rms = float(np.sqrt(np.mean(nx*nx + ny*ny)))
        target = gain * float(np.clip((rms/.12)**.5, .6, 1.6))
        k = target / max(rms, 1e-3)
        nx, ny = nx*k, ny*k
        length = np.sqrt(nx*nx + ny*ny)
        over = np.maximum(length/.9, 1)
        nx, ny = nx/over, ny/over
    else:
        dx = np.roll(y, -1, 1) - np.roll(y, 1, 1)
        dy = np.roll(y, -1, 0) - np.roll(y, 1, 0)
        strength = min(3., gain / max(.025, np.sqrt(np.mean(dx*dx+dy*dy))))
        z = strength / np.sqrt(1 + strength**2 * (dx*dx + dy*dy))
        nx, ny = -dx*z, dy*z
    return nx, ny, rough, metal


# a vehicle sheet (named paint or bare) may hold these other materials in its own regions: canopy glass, bare engine
# parts and tyres. Terrain or masonry inside an aircraft sheet is a misreading, and so (checked on the game's sheets)
# were brass and rust (yellow and red liveries) and print (a logo on a plane is paint; as print it lost its relief)
SHEET_KINDS = {'paint', 'bare', 'glass', 'organic'}


def material_regions(name, ai):
    """{kind: weight HxW} for the materials of this texture's regions (Ultra: CLIPSeg regions checked by SigLIP 2),
    or None when it is one material. Only where the name allows: a texture named for one thing (brick, rock, glass,
    a sign) stays whole; an unnamed atlas or a vehicle sheet is split"""
    regions = ai.get('regions') if ai else None
    if not regions:
        return None
    kind, base, gain, firm = rule(name)
    whole, _, _, _ = decide(name, ai.get('probs'))
    if whole in ('skip', 'print', 'glass', 'grime') or (firm and kind not in ('paint', 'bare')):
        return None
    allowed = SHEET_KINDS if kind in ('paint', 'bare') else set(KINDS) - {'skip'}
    merged = {}
    for k, w in regions.items():
        target = k if k in allowed else whole  # '?': a region the classifier did not confirm
        merged[target] = merged[target] + w if target in merged else w
    if len(merged) < 2:
        return None
    # a texture named for one material is mostly that: when the other regions cover more of it than the name's own
    # (a freight car's wheels taken as paint, a zeppelin hull as bare metal), the regions are the misreading
    if firm:
        total = sum(float(w.sum()) for w in merged.values())
        if (float(merged[whole].sum()) if whole in merged else 0.) < .5 * total:
            return None
    return merged


def estimate(image, name, ai=None):
    """HxWx4 float32: R/G normal (OpenGL), B roughness, A metallic. ai: skies_ai.MaterialAI.analyse() of the same
    image, or None for rules only. With regions (Ultra) each material's channels are made over the whole image and
    blended by its region's soft weight."""
    f = _features(image)
    regions = material_regions(name, ai)
    if regions is None:
        kind, base, gain, _ = decide(name, ai.get('probs') if ai else None)
        nx, ny, rough, metal = _channels(kind, base, gain, f, ai)
    else:
        nx = ny = rough = metal = 0
        total = sum(regions.values())
        for k, w in regions.items():
            w = w / np.maximum(total, 1e-6)
            cx, cy, cr, cm = _channels(k, *KINDS[k], f, ai)
            nx, ny, rough, metal = nx + w*cx, ny + w*cy, rough + w*cr, metal + w*cm
    # An opaque material PNG's alpha is metal, never diffuse opacity: cut-out texels carry none.
    if 'A' in image.getbands():
        metal = metal * np.asarray(image.getchannel('A'), dtype=np.float32)/255
    return np.stack((.5+.5*nx, .5+.5*ny, rough, metal), axis=-1).astype(np.float32)


KEY = re.compile(r'(?<![a-f0-9])[a-f0-9]{16}(?![a-f0-9])', re.I)


def replacement_images(root, mode):
    if mode == 'vanilla':
        return {}
    images = {}
    for path in root.rglob('*'):
        if path.suffix.lower() not in ('.dds', '.png') or not path.is_file():
            continue
        parts = [x.lower() for x in path.relative_to(root).parts[:-1]]
        if '_maps' in parts or '_materials' in parts or path.stem.lower().endswith(('_rs','_ps','_hs','_src')):
            continue
        local = '_local' in parts
        if local and mode != 'processed':
            continue
        match = KEY.search(path.stem)
        if match:
            key = match[0].lower()
            priority = 2*int(local) + int(path.suffix.lower() == '.dds')
            if key not in images or images[key][0] < priority:
                images[key] = (priority, path)
    return {k: v[1] for k, v in images.items()}


def load_ai(tier, progress):
    """skies_ai.MaterialAI for tier 1-2, or None (tier 0, or AI unavailable: the build goes on with the rules and
    says so)"""
    if not tier:
        return None
    try:
        import skies_ai
        return skies_ai.MaterialAI(tier, progress)
    except Exception as error:  # noqa: BLE001
        import traceback
        traceback.print_exc()
        print(f'AI materials unavailable ({type(error).__name__}: {error}); using the rules only', flush=True)
        progress('AI materials unavailable - building with rules only (see refine.log)')
        return None


def generate(files, source, output, progress, mode='vanilla', ai_tier=0, lookup=None):
    """A <key>_rs.png in output for each eligible texture of files. Images load, the estimates run and PNGs are
    written on CPU threads; with AI the graphics card works on the next texture meanwhile."""
    import csv
    import os
    from concurrent.futures import ThreadPoolExecutor
    images = replacement_images(source.parent / 'replacement', mode) if source is not None else {}
    if lookup is None:
        lookup = names(source / 'names.txt') if source is not None else {}
    jobs = []
    for path in files:
        name = lookup.get(path.stem.lower(), path.stem)
        if rule(name)[0] == 'skip':
            continue
        match = KEY.search(path.stem)
        jobs.append((path, name, images.get(match[0].lower(), path) if match else path))
    ai = load_ai(ai_tier, progress)
    tag = '' if ai is None else ' (AI Ultra)' if ai.tier >= 3 else ' (AI + Marigold)' if ai.marigold is not None else ' (AI)'

    def load(job):
        path, _, chosen = job
        try:
            image = Image.open(chosen)
            image.load()
        except (OSError, ValueError, NotImplementedError):
            if chosen == path:
                raise
            print(f'Unsupported replacement {chosen}, using original')
            image = Image.open(path)
            image.load()
        if min(image.size) < 8:
            return None
        image.thumbnail((2048, 2048), Image.Resampling.LANCZOS)
        return image

    report = []

    def finish(job, image, result):
        path, name, _ = job
        kind, _, _, how = decide(name, result.get('probs') if result else None)
        if kind == 'skip':
            report.append((path.stem, name, kind, how, '', ''))
            return 0
        channels = estimate(image, name, result)
        out = Image.fromarray(np.uint8(np.clip(channels*255+.5, 0, 255)))
        out.save(output / (path.stem + '_rs.png'), compress_level=1)  # the game's Convert makes it BC7 next
        probs = result.get('probs') if result else None
        regions = material_regions(name, result)
        split = ''
        if regions:
            total = sum(float(w.sum()) for w in regions.values())
            split = ' '.join(f'{k}:{100*float(w.sum())/total:.0f}%' for k, w in sorted(regions.items(), key=lambda i: -float(i[1].sum())))
        report.append((path.stem, name, kind, how, f'{max(probs.values()):.2f}' if probs else '', split))
        return 1

    workers = max(2, min(8, (os.cpu_count() or 2) - 1))
    made = 0
    with ThreadPoolExecutor(workers) as pool:
        if ai is None:
            def whole(job):
                image = load(job)
                return 0 if image is None else finish(job, image, None)
            for i, done in enumerate(pool.map(whole, jobs), 1):
                made += done
                if i == 1 or i % 10 == 0:
                    progress(f'Materials {i}/{len(jobs)}')
        else:
            pending = []
            ahead = [pool.submit(load, job) for job in jobs[:4]]
            for i, job in enumerate(jobs):
                image = ahead.pop(0).result()
                if i + 4 < len(jobs):
                    ahead.append(pool.submit(load, jobs[i + 4]))
                progress(f'Materials{tag} {i + 1}/{len(jobs)} - {job[1]}')
                if image is None:
                    continue
                result = ai.analyse(np.asarray(image.convert('RGB')))
                pending.append(pool.submit(finish, job, image, result))
                while len(pending) > 2 * workers:  # bounded memory: a few large maps in flight at most
                    made += pending.pop(0).result()
            for job in pending:
                made += job.result()
    if not made:
        raise ValueError('No eligible surface textures')
    with (output / 'materials_report.csv').open('w', newline='', encoding='utf-8') as f:
        w = csv.writer(f)
        w.writerow(['file', 'name', 'kind', 'decided_by', 'confidence', 'regions'])
        w.writerows(sorted(report))
    print(f'Built {made} local material maps{tag}', flush=True)


def main():
    import argparse
    p = argparse.ArgumentParser(description='Red Skies material maps (<key>_rs.png) for a folder of textures')
    p.add_argument('images', type=Path, help='folder of PNG/DDS textures named with their 16-digit key')
    p.add_argument('output', type=Path)
    p.add_argument('--names', type=Path, help="names.txt mapping files to the game's texture names "
                                             "(textures\\dumps or textures\\local-source)")
    p.add_argument('--ai', type=int, choices=range(4), default=0,
                   help='0 rules, 1 PBRify + CLIP, 2 + Marigold, 3 Ultra: SigLIP 2 + CLIPSeg regions + Marigold')
    a = p.parse_args()
    files = sorted(f for f in a.images.rglob('*') if f.suffix.lower() in ('.png', '.dds') and KEY.search(f.stem)
                   and not f.stem.lower().endswith(('_rs', '_ps', '_hs', '_src')))
    lookup = names(a.names) if a.names else names(a.images / 'names.txt')
    a.output.mkdir(parents=True, exist_ok=True)
    generate(files, None, a.output, lambda m: print(m, flush=True), ai_tier=a.ai, lookup=lookup)


if __name__ == '__main__':
    main()
