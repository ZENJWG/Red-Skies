"""Red Skies RG normal, B perceptual roughness, A metallic. No model downloads."""
import re
from pathlib import Path
import numpy as np
from PIL import Image, ImageFilter

# Specific exclusions precede broad words like gun, rock and wing.
RULES = [
    # The front end's one 3D model, the title screen's waving banner (ui_flag.x): printed cloth, not 2D menu art.
    # Rough, with a faint weave only, so the printed cards and logo are not embossed.
    ('organic', r'^ui_flag_back$', .88, .035),
    ('skip', r'^ui_|hud|menu|font|lightning|tracer|muzzle|cloud|sky|smoke|glow|flare|_lm$|lightmap|particle|explosion|_mask|pickup|water|fireball', 1., 0.),
    ('print', r'decal|logo|pin_up|sign|poster|paper|stripe|_text|_map$', .62, 0.),
    ('glass', r'glass|canopy|window|_win\d|windscreen', .21, 0.),
    ('organic', r'cloth|fabric|flag|rope|gasbag|rubber|tire|tyre|canvas|leaf|leaves|bush|tree|palm|vines|char_|pilot|paratroop|skin', .84, .11),
    ('wood', r'wood|crate|plank|bark|shack|timber|railroad_ties', .71, .17),
    ('rock', r'mesa|cliff|valcano|volcano|rubble|rock|stone|terrain|sand|grass|dirt|shore|landform|railroad_berm', .85, .26),
    ('masonry', r'concrete|brick|adobe|temple|pillar|bld|wall|asphalt|street|plaster|roof|tile', .78, .17),
    ('rust', r'rust|corrod', .83, .16),
    ('alloy', r'brass|copper|bronze|gold_', .33, .08),
    ('paint', r'train_engine|tankmetal|metalroof|aagun_(plate|pannel|tank)|hanger_|hangar_', .53, .12),
    ('bare', r'grate|catwalkpipe|^az_rail$|landgear|steel|chrome|alum|iron|baremetal|metal_bare|exhaust|engine|piston|barrel|gear|rivets?', .38, .11),
    ('paint', r'(^pf_|_pf$|_ai$|_mp_|bipe|bandito|brigand|fury|autogyro|vampire|heron|kingfisher|piranha|zeppelin|pandora|fusel|wing|propeller|paint|hull|truck|boat|ship|metal|turret|gun)', .49, .10),
]


def names(path):
    result = {}
    if path.is_file():
        for line in path.read_text(encoding='utf-8-sig', errors='replace').splitlines():
            key, _, name = line.partition('\t')
            if name:
                result[Path(key).stem.lower()] = Path(name).stem.lower()
    return result


def classify(name):
    for kind, pattern, base, gain in RULES:
        if re.search(pattern, name.lower()):
            return kind, base, gain
    return 'unknown', .64, .12


def smooth(x, low, high):
    t = np.clip((x-low)/(high-low), 0, 1)
    return t*t*(3-2*t)


def estimate(image, name):
    kind, base, gain = classify(name)
    rgb = np.asarray(image.convert('RGB'), dtype=np.float32) / 255
    y = rgb @ np.array([.299, .587, .114], dtype=np.float32)
    chroma = np.ptp(rgb, axis=2)
    def blur(x, radius):
        gray = Image.fromarray(np.uint8(np.clip(x*255+.5, 0, 255)))
        return np.asarray(gray.filter(ImageFilter.GaussianBlur(radius)), dtype=np.float32)/255

    # Local contrast, rather than baked shadows, drives micro-roughness.
    detail = y - blur(y, 2)
    grain = smooth(blur(np.abs(detail), 3), .01, .095)
    neutral = 1 - smooth(chroma, .035, .19)
    oxide = smooth(rgb[..., 0]-rgb[..., 2], .05, .24) * (1-smooth(y, .45, .75))
    metal = np.zeros_like(y)
    if kind in ('bare', 'alloy', 'paint'):
        visible = smooth(y, .035, .16) * (1-smooth(y, .87, .99))
        if kind == 'alloy':
            metal = .91 * visible
        elif kind == 'bare':
            metal = .94 * visible * neutral * (1-oxide)
        else:
            # Paint is dielectric. Only narrow, bright, neutral chips expose metal.
            metal = .78 * neutral * visible * smooth(detail, .08, .23) * grain
    rough = base + .16*(grain-.35) - .18*metal
    if kind in ('paint', 'bare'):
        rough += .22*oxide
    rough = np.clip(rough, .12, .98)
    # An opaque material PNG's alpha is metal, never diffuse opacity.
    if 'A' in image.getbands():
        metal *= np.asarray(image.getchannel('A'), dtype=np.float32)/255
    dx = np.roll(y, -1, 1) - np.roll(y, 1, 1)
    dy = np.roll(y, -1, 0) - np.roll(y, 1, 0)
    strength = min(3., gain / max(.025, np.sqrt(np.mean(dx*dx+dy*dy))))
    z = .5*strength / np.sqrt(1 + strength**2 * (dx*dx + dy*dy))
    return np.stack((.5-dx*z, .5+dy*z, rough, metal), axis=-1)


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


def generate(files, source, output, progress, mode='vanilla'):
    images = replacement_images(source.parent / 'replacement', mode)
    lookup = names(source / 'names.txt')
    made = 0
    for i, path in enumerate(files, 1):
        name = lookup.get(path.stem.lower(), path.stem)
        if classify(name)[0] == 'skip':
            continue
        if i == 1 or i % 10 == 0:
            progress(f'Materials {i}/{len(files)} - {name}')
        match = KEY.search(path.stem)
        chosen = images.get(match[0].lower(), path) if match else path
        try:
            image = Image.open(chosen)
            image.load()
        except (OSError, ValueError, NotImplementedError):
            if chosen == path:
                raise
            print(f'Unsupported replacement {chosen}, using original')
            image = Image.open(path)
        with image:
            if min(image.size) < 8:
                continue
            image.thumbnail((2048, 2048), Image.Resampling.LANCZOS)
            channels = estimate(image, name)
            Image.fromarray(np.uint8(channels*255+.5)).save(output / (path.stem + '_rs.png'))
            made += 1
    if not made:
        raise ValueError('No eligible surface textures')
    print(f'Built {made} local material maps')
