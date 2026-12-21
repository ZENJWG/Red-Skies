"""Build the Red Skies HUD pack from this checkout's own dumps. Requires Pillow and NumPy."""
from math import cos, sin, radians
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

from hud_fonts import build_fonts, glyph

ROOT = Path(__file__).resolve().parents[1]
TEXTURES = ROOT / 'out/build/release/textures'
DUMPS = TEXTURES / 'dumps'
PACK = TEXTURES / 'replacement/modern_hud'
# Colour roles. Every sprite takes them from its own original (palette() below), so the redrawn HUD keeps the
# game's colours: ivory rims, dark keylines, grey metal, its green/blue/red badges. These are only the fallback.
INK, STEEL, ICE, GOLD, WHITE = '#141210', '#5a5a58', '#c8c2b0', '#e9dfc4', '#f4f1ea'
GREEN, BLUE, RED = '#2cc44a', '#2f4fe0', '#e0302c'
FILL, MINOR, DEEP = '#3a4654ee', '#c8c2b0', '#2a2a28'
MARKERS = {'tracking_brackets_friendly', 'tracking_brackets', 'tracking_cross',
           'pointer_solid', 'pointer_outline', 'reticule_enemy', 'reticule_friendly'}
DEFAULTS = dict(INK=INK, STEEL=STEEL, ICE=ICE, GOLD=GOLD, WHITE=WHITE, GREEN=GREEN, BLUE=BLUE, RED=RED,
                FILL=FILL, MINOR=MINOR, DEEP=DEEP)


def _hex(c, alpha=None):
    s = '#' + ''.join(f'{round(255*min(1, max(0, v))):02x}' for v in c)
    return s if alpha is None else s + f'{round(255*min(1, max(0, alpha))):02x}'


def palette(source):
    """The original sprite's colour roles: alpha-weighted k-means over its visible pixels, then darkest -> INK,
    lightest -> WHITE, mid-dark -> STEEL, the most area -> FILL (with its own opacity), the strongest hue ->
    GOLD accents and the badge colours. Monochrome art keeps monochrome accents."""
    a = np.asarray(source.convert('RGBA'), dtype=np.float32).reshape(-1, 4) / 255
    a = a[a[:, 3] > .1]
    if len(a) > 24000:
        a = a[::len(a)//24000 + 1]
    if len(a) < 4:
        return dict(DEFAULTS)
    rgb, w = a[:, :3], a[:, 3]
    k = min(6, len(rgb))
    luma = rgb @ np.float32([.299, .587, .114])
    centres = rgb[np.argsort(luma)[np.linspace(0, len(rgb)-1, k).astype(int)]].copy()
    for _ in range(12):
        lab = np.argmin(((rgb[:, None] - centres[None])**2).sum(2), 1)
        for j in range(k):
            m = lab == j
            if m.any():
                centres[j] = (rgb[m]*w[m, None]).sum(0) / w[m].sum()
    weight = np.bincount(lab, w, k) / w.sum()
    alpha = np.array([np.median(w[lab == j]) if (lab == j).any() else 1 for j in range(k)])
    big = [j for j in range(k) if weight[j] >= .03] or list(range(k))
    L = centres @ np.float32([.299, .587, .114])
    C = np.ptp(centres, axis=1)
    ink = min(big, key=lambda j: L[j])
    white = max(big, key=lambda j: L[j])
    fill = max(big, key=lambda j: weight[j])
    lo, hi = L[ink], L[white]
    rest = [j for j in big if j not in (ink, white)]
    steel = centres[min(rest, key=lambda j: abs(L[j] - (lo + .35*(hi-lo))))] if rest else \
        .65*centres[ink] + .35*centres[white]
    hues = [j for j in big if C[j] > .15]
    accent = max(hues, key=lambda j: C[j]*weight[j]**.5) if hues else None
    gold = centres[accent] if accent is not None and L[accent] > .3 else .85*centres[white] + .15*steel
    ice = .4*steel + .6*centres[white]
    p = dict(INK=_hex(centres[ink]), STEEL=_hex(steel), ICE=_hex(ice), GOLD=_hex(gold), WHITE=_hex(centres[white]),
             FILL=_hex(centres[fill], alpha[fill]), MINOR=_hex(.3*steel + .7*centres[white]),
             DEEP=_hex(.7*centres[ink] + .3*steel))
    # badges and blips: their own hue in all three slots (a red enemy base stays red, a blue crate blue)
    badge = _hex(centres[accent]) if accent is not None else None
    for role in ('GREEN', 'BLUE', 'RED'):
        p[role] = badge or DEFAULTS[role]
    return p


def use_palette(p):
    globals().update(p)


def fade(color, t, alpha):
    # a hex colour lifted toward white by t, as an RGBA tuple
    c = [int(color[i:i+2], 16) for i in (1, 3, 5)]
    return (*(round(v + (255-v)*t) for v in c), alpha)


def chart(source):
    # Preserve geography and mission boundaries at their exact UVs and the chart's own colours; only sharpen the
    # upscale and add soft contour lighting and a faint grid in the chart's tones.
    rgb = np.asarray(source.convert('RGB').resize((1024, 1024), Image.Resampling.BICUBIC)
                     .filter(ImageFilter.GaussianBlur(1.15)), dtype=np.float32) / 255
    level = rgb @ np.float32([.299, .587, .114])
    dy, dx = np.gradient(level)
    shade = np.clip((dx + dy)*1.5, -.1, .1)
    y, x = np.indices(level.shape)
    grid = ((x % 64 < 1) | (y % 64 < 1)) * .025 + ((x % 256 < 2) | (y % 256 < 2)) * .025
    color = rgb + (shade + grid*(1 - 2*(level > .6)))[:, :, None]
    return Image.fromarray(np.clip(color*255, 0, 255).astype('uint8')).convert('RGBA')


class Canvas:
    def __init__(self, size):
        self.scale = min(32, 4096//max(size))
        self.im = Image.new('RGBA', tuple(i*self.scale for i in size))
        self.d = ImageDraw.Draw(self.im)

    def xy(self, coords):
        return [round(v*self.scale) for v in coords]

    def box(self, rect, fill, rad=0, edge=None, width=.5):
        self.d.rounded_rectangle(self.xy(rect), round(rad*self.scale), fill, edge, round(width*self.scale))

    def disc(self, x, y, r, fill, edge=None, width=.5):
        self.d.ellipse(self.xy((x-r,y-r,x+r,y+r)), fill, edge, round(width*self.scale))

    def arc(self, x, y, r, a, b, color, width):
        self.d.arc(self.xy((x-r,y-r,x+r,y+r)), a,b,color,round(width*self.scale))

    def line(self, coords, color, width):
        self.d.line(self.xy(coords),color,round(width*self.scale),joint='curve')

    def poly(self, coords, color):
        self.d.polygon(self.xy(coords),color)

    def letter(self, char, rect, color):
        x,y,u,v = self.xy(rect)
        m = glyph(char, (u-x,v-y), 'segoeuib.ttf')
        self.im.paste(color, (x,y,u,v), m)

    def layer(self, draw):
        # drawn on a layer of its own and laid over: its cut-outs (a spanner's jaws, a window) only cut itself,
        # never the badge under it
        top = Canvas.__new__(Canvas)
        top.scale = self.scale
        top.im = Image.new('RGBA', self.im.size)
        top.d = ImageDraw.Draw(top.im)
        draw(top)
        self.im = Image.alpha_composite(self.im, top.im)
        self.d = ImageDraw.Draw(self.im)

    def plane(self, x, y, k, color):
        # the game's own icon: a 1930s fighter from above, nose up: a long straight wing with rounded tips, the
        # fuselage, the propeller across its nose, the tailplane, and the cockpit's window in the wing's middle
        def draw(c):
            c.box((x-9*k, y-3.6*k, x+9*k, y+.4*k), color, 1.6*k)
            c.box((x-1.25*k, y-7.6*k, x+1.25*k, y+7*k), color, 1*k)
            c.box((x-3.2*k, y-8.6*k, x+3.2*k, y-7.6*k), color, .5*k)
            c.box((x-4.4*k, y+5*k, x+4.4*k, y+7.2*k), color, .9*k)
            c.box((x-.75*k, y-2.6*k, x+.75*k, y-.9*k), (0, 0, 0, 0))
        self.layer(draw)

    def spanner(self, x, y, k):
        def draw(c):
            c.line((x-5*k,y-5*k,x+5*k,y+5*k),WHITE,2.8*k)
            for sign in [-1,1]:
                a,b = x+sign*5*k,y+sign*5*k
                c.disc(a,b,2.9*k,WHITE)
                c.line((a,b,a+sign*3*k,b+sign*3*k),(0,0,0,0),2.4*k)
        self.layer(draw)

    def flag(self, x, y, k, color):
        # the race's flag: a pole leaning right, its flag flying from its top
        def draw(c):
            c.line((x-6*k, y+8*k, x-1*k, y-8*k), color, 1.6*k)
            c.poly([x-1.4*k, y-7.2*k, x+3.6*k, y-4.6*k, x+7.4*k, y+.6*k, x+4.2*k, y+3*k, x-3*k, y-1.6*k], color)
        self.layer(draw)

    def finish(self):
        return self.im.resize(tuple(v//2 for v in self.im.size),Image.Resampling.LANCZOS)


def instrument(c, name):
    radar = name == 'map_frame'
    if name == 'dial_bkg':
        c.disc(64,64,40,INK)
    elif radar:
        c.disc(64,64,41,FILL)
        c.poly((64,64,36,35,48,27,64,23,80,27,92,35),ICE+'2d')
        for r in [13,26,39]:
            c.disc(64,64,r,None,ICE+'87',.46)
        c.plane(64,64,.77,INK)
        c.plane(64,64,.59,GOLD)
    else:
        c.disc(64,64,42,None,INK,16)
        c.disc(64,64,27,INK,STEEL,1)
        c.disc(64,64,25.5,None,ICE,.48)
        if name != 'dial_mp_frame':
            c.box((22,61,106,67),INK,2,STEEL,.6)
            c.box((39,65,89,67),GOLD,.8)
            c.arc(64,64,25,0,180,DEEP+'80' if name=='dial_frame' else DEEP,24.9)
        else:
            for a in (0,180):
                c.arc(64,64,44,a-9,a+9,(0,0,0,0),20)
    if name != 'dial_bkg':
        c.disc(64,64,42,None,INK,3.4)
        for a in range(0,360,90):
            c.arc(64,64,41,a+3,a+87,STEEL,1.4)
            c.arc(64,64,41,a+3,a+23,ICE,1)
            c.arc(64,64,43,a-2,a+2,GOLD,4)
    count = 32 if name == 'dial_bkg' else 60
    for i in range(count):
        a = radians(i*360/count)
        major = i % (4 if count==32 else 5) == 0
        if not radar and count==60 and abs(sin(a)) < .15:
            continue
        r = 38
        end = r-(7 if count==32 else 4) if major else r-1.7
        c.line((64+r*cos(a),64+r*sin(a),64+end*cos(a),64+end*sin(a)),
               GOLD if major else MINOR,1.22 if major else .63)


def symbol(c, n):
    if n.startswith('white_'):
        c.box((2,0,16,16),FILL[:7],1.6,STEEL,.6)
        c.letter(n[-1],(5,2,13,14),INK)
        return
    if n in ('score','icon_rob'):
        c.letter('$',(4,1,13,15) if n=='score' else (11,8,22,24),WHITE)
        return
    if n in ('map_blip','map_obj_blip','map_activity','map_enemy','map_objective'):
        color = dict(map_activity=BLUE,map_enemy=RED,map_objective=GREEN).get(n,WHITE)
        if n=='map_obj_blip':
            c.disc(8.5,7.5,5.5,None,color,1.9)
        else:
            c.poly((8.5,3.6,12.4,7.5,8.5,11.4,4.6,7.5),color)
            c.disc(8.5,7.5,1.25,WHITE)
        return
    small = n.startswith(('map_', 'radar_'))
    badge = n in ('icon_crate','icon_info','icon_sheriff')
    if small or badge:
        color = BLUE if badge or n in ('map_rob','map_race','radar_neutralbase') else GREEN
        if n=='radar_enemybase':
            color = RED
        x,r = (8,7) if small else (16,11)
        c.disc(x,x,r,INK,color,1.5)
        c.disc(x,x,r-1.5,color+'b0')
    k = .6 if small else 1
    x = 8 if small else 16
    if n == 'icon_base':
        # the game's: the house drawn in outline, its door solid
        c.line([16+v for v in (-6,-1,-6,9,6,9,6,-1,9,-1,0,-9,-9,-1,-6,-1)], WHITE, 1.6)
        c.box((13.5,17,18.5,22.5),WHITE)
    elif n.endswith('base') or n=='map_pandora':
        c.poly([x+k*v for v in (-8,-1,0,-8,8,-1,6,-1,6,7,-6,7,-6,-1)],WHITE)
        c.box((x-2*k,x,x+2*k,x+7*k),INK)
    elif n.endswith('plane'):
        c.plane(x,x,k,WHITE)
    elif n.endswith('repair'):
        c.spanner(x,x,k)
    elif n.endswith('aagun'):
        for j in (0,4):
            c.line((x+(j-5)*k,x,x+(j+3)*k,x-7*k),WHITE,2*k)
        c.box((x-7*k,x-k,x+3*k,x+6*k),WHITE,k)
    elif n.endswith('race'):
        c.flag(x,x,k,WHITE)
    elif n=='map_rob':
        c.letter('$',(5,3,11,13),WHITE)
    elif n=='icon_circle':
        c.disc(16,16,11,WHITE)
    elif n=='icon_info':
        # the game's: a plain speech bubble, its tail below the middle
        c.d.ellipse(c.xy((8,8.5,24,19.5)),WHITE)
        c.poly((14,18.5,18.4,18.5,15,23.5),WHITE)
    elif n=='icon_sheriff':
        c.poly([16+(8 if i%2==0 else 4.8)*f(radians(30*i))
                for i in range(12) for f in (cos,sin)],WHITE)
        c.disc(16,16,3,INK,GOLD,.9)
    elif n=='icon_crate':
        c.poly((16,8,23,12,23,20,16,24,9,20,9,12),WHITE)
        c.line((9,12,16,16,23,12),INK,1)
        c.line((16,16,16,24),INK,1)
    else:
        raise ValueError(n)


def ammo(c,n):
    def shell(x,y,k,rocket=False):
        def shape(points,color):
            c.poly([v*k+(x if i%2==0 else y) for i,v in enumerate(points)],color)
        shape((-8,0,-4,-3,5,-3,5,3,-4,3),WHITE)
        c.box((x+2*k,y-3*k,x+4*k,y+3*k),GOLD)
        if rocket:
            shape((2,-2,6,-5,6,5,2,2),GOLD)
        else:
            c.box((x+6*k,y-3*k,x+7*k,y+3*k),GOLD)

    if n=='none':
        c.disc(16,16,7,None,WHITE,2)
        c.line((11,11,21,21),WHITE,2)
    elif n=='shotgun':
        for x in (11,16,21):
            c.box((x-1.7,10,x+1.7,21),WHITE,.6)
            c.box((x-2,20,x+2,23),GOLD,.4)
    elif n=='tesla':
        c.poly((15,8,24,8,18,14,22,14,12,26,15,18,11,18),GOLD)
    elif n=='detonator':
        c.disc(16,19,5,WHITE)
        c.line((16,15,16,12,19,10,17,7),GOLD,2)
        c.disc(15,18,2,INK)
    elif n=='concussion':
        for r in (5,9,13):
            c.arc(15,16,r,36,324,WHITE,1.3)
        c.poly((15,16,24,11,30,16,24,21),GOLD)
    elif n=='airtorpedo':
        for sign in (-1,1):
            c.line((9,16-7*sign,23,16+7*sign),WHITE,2)
            c.disc(21,16+5*sign,2.3,GOLD)
    elif n=='machinegun':
        for x in (12,21):
            for y in (12.5,19):
                shell(x,y,.51)
    elif n=='gatling':
        for y in (11,15.5,20):
            shell(16,y,.72)
        c.box((11,9,13,22),STEEL)
    elif n=='cannon':
        shell(14,11,.86)
        shell(18,21,.86)
    elif n=='armorpierce':
        shell(19,16,.9)
        c.line((13,8,9,16,13,24),GOLD,2)
    elif n=='rocket':
        shell(16,16,1,True)
    elif n=='rocketcluster':
        for x,y in ((19,10),(12,16),(19,22)):
            shell(x,y,.62,True)
    elif n=='chainrocket':
        for x,y in ((12,11),(21,16),(13,22)):
            shell(x,y,.54,True)
        c.line((13,12,18,16,13,21),GOLD,1)
    else:
        raise ValueError(n)
    edge = c.im.getchannel('A').filter(ImageFilter.MaxFilter(3))
    # Dark keyline under bright ordnance on clouds.
    outline = Image.new('RGBA',c.im.size,INK)
    expanded = Image.new('L',c.im.size)
    for a in range(0,360,30):
        shifted = Image.new('L',c.im.size)
        shifted.paste(edge,c.xy((.85*cos(radians(a)),.85*sin(radians(a)))))
        expanded.paste(255,(0,0,*c.im.size),shifted)
    outline.putalpha(expanded)
    c.im = Image.alpha_composite(outline,c.im)


def _local(a, op):
    # 3x3 neighbourhood min or max of a 2-D array, edges clamped
    p = np.pad(a, 1, mode='edge')
    h, w = a.shape
    return op(np.stack([p[y:y+h, x:x+w] for y in range(3) for x in range(3)]), axis=0)


def _resize(a, size, method):
    return np.asarray(Image.fromarray(a.astype(np.float32), 'F').resize(size, method), dtype=np.float32)


def _smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0, 1)
    return t*t*(3 - 2*t)


def _blur(a, sigma):
    # a Gaussian (three box passes) of a 2-D array, edges clamped
    if sigma <= 0:
        return a
    r = max(1, int(round(sigma * 0.85)))
    for axis in (0, 1):
        for _ in range(3):
            p = np.pad(a, [(r+1, r)] if a.ndim == 1 else [(r+1, r) if i == axis else (0, 0) for i in range(2)],
                       mode='edge')
            c = np.cumsum(p, axis=axis, dtype=np.float64)
            hi = np.take(c, np.arange(2*r+1, c.shape[axis]), axis=axis)
            lo = np.take(c, np.arange(0, c.shape[axis]-2*r-1), axis=axis)
            a = ((hi - lo) / (2*r+1)).astype(np.float32)
    return a


def trace(src):
    """The original redrawn at up to 2048 px from its own pixels: every colour and every level of transparency
    exactly the game's (translucent dial faces stay translucent, brass stays brass). Its texels are reconstructed
    smooth (no blocks, no compression speckle, no jagged steps along curves), then only its silhouette's edges, from
    one alpha level to the next, are redrawn crisp (~1.5 px); the colour inside keeps its own shading, divided by
    the same smooth alpha so no dark or light fringe shows at the edges."""
    a = np.asarray(src.convert('RGBA'), dtype=np.float32) / 255
    a[..., :3] *= a[..., 3:4]  # premultiplied
    h, w = a.shape[:2]
    s = max(1, min(16, 2048 // max(w, h)))
    size = (w*s, h*s)
    soft = .55 * s  # the reconstruction's smoothing, in output pixels: a little over half a source texel
    up = np.stack([_blur(_resize(a[..., c], size, Image.Resampling.BICUBIC), soft) for c in range(4)], -1)
    up = np.clip(up, 0, 1)
    alpha = up[..., 3]
    # the silhouette: each edge between two alpha levels (its 3x3 neighbourhood's least and most) redrawn at
    # its half way line; a level reached by a whole area (a 40% glass face) stays that level
    lo = _blur(_resize(_local(a[..., 3], np.min), size, Image.Resampling.BILINEAR), soft)
    hi = _blur(_resize(_local(a[..., 3], np.max), size, Image.Resampling.BILINEAR), soft)
    r = np.maximum(hi - lo, 0)
    t = np.clip((alpha - lo) / np.maximum(r, 1e-4), 0, 1)
    half = .75 / s
    sharp = lo + r*_smoothstep(.5 - half, .5 + half, t)
    edge = _smoothstep(.08, .3, r)
    out_a = np.clip(alpha + (sharp - alpha)*edge, 0, 1)
    rgb = np.where(alpha[..., None] > 1/512, up[..., :3] / np.maximum(alpha[..., None], 1e-6), 0)
    # a gentle unsharp mask for the shading's own detail (rivets, ticks), never past the colours around it
    detail = rgb - np.stack([_blur(rgb[..., c], 1.2*s) for c in range(3)], -1)
    rgb = np.clip(rgb + .35*detail, 0, 1)
    out = np.concatenate([rgb, out_a[..., None]], -1)
    out[..., :3] *= out_a[..., None] > 0
    return Image.fromarray(np.uint8(np.round(out*255)), 'RGBA')


def _scale2x(lab):
    # Scale2x (EPX) on a label image: corners follow matching neighbours, so diagonals step by half a texel and
    # one texel lines stay whole
    p = np.pad(lab, 1, mode='edge')
    P = p[1:-1, 1:-1]
    A, B, C, D = p[:-2, 1:-1], p[1:-1, 2:], p[1:-1, :-2], p[2:, 1:-1]
    e0 = np.where((C == A) & (C != D) & (A != B), A, P)
    e1 = np.where((A == B) & (A != C) & (B != D), B, P)
    e2 = np.where((D == C) & (D != B) & (C != A), C, P)
    e3 = np.where((B == D) & (B != A) & (D != C), D, P)
    h, w = lab.shape
    out = np.empty((h*2, w*2), lab.dtype)
    out[0::2, 0::2], out[0::2, 1::2], out[1::2, 0::2], out[1::2, 1::2] = e0, e1, e2, e3
    return out


def pixel_trace(src, size=1024):
    """Pixel art (the ammo symbols: grey shapes in one texel black outlines) redrawn smooth from its own texels:
    each texel snapped to the sprite's few colours (the compression's speckle gone), enlarged by Scale2x four times
    (diagonals smoothed, outlines kept whole), then rendered at the target size with antialiased edges. Shapes and
    colours exactly the original's."""
    a = np.asarray(src.convert('RGBA'), dtype=np.float32) / 255
    h, w = a.shape[:2]
    vis = a[..., 3] > .5
    cols = a[..., :3][vis]
    # its palette: k-means over the visible texels (at most 6 colours), transparent as label 0
    k = min(6, max(1, len(np.unique(np.round(cols*16), axis=0))))
    luma = cols @ np.float32([.299, .587, .114])
    cent = cols[np.argsort(luma)[np.linspace(0, len(cols)-1, k).astype(int)]].copy()
    for _ in range(15):
        lab = np.argmin(((cols[:, None] - cent[None])**2).sum(2), 1)
        for j in range(k):
            if (lab == j).any():
                cent[j] = cols[lab == j].mean(0)
    # merge near duplicates
    labels = np.zeros((h, w), np.int32)
    labels[vis] = lab + 1
    # one Scale2x: diagonals step by half a texel; then each colour's area drawn as its own smooth shape (its
    # mask, softened a third of a texel), every pixel taking the colour whose shape is strongest there: corners
    # rounded a little, one texel outlines and the gaps between parts kept whole. Drawn at twice the size and
    # filtered down, so every edge is antialiased
    big = _scale2x(labels)
    bh, bw = big.shape
    k2 = 2 * size // max(w, h)
    sz2 = (w * k2, h * k2)
    best = np.full((sz2[1], sz2[0]), -1.0, np.float32)
    pick = np.zeros((sz2[1], sz2[0]), np.int32)
    for j in range(k + 1):
        m = np.kron((big == j).astype(np.float32), np.ones((sz2[1] // bh, sz2[0] // bw), np.float32))
        m = _blur(m, .33 * sz2[0] / bw)
        better = m > best
        best = np.where(better, m, best)
        pick = np.where(better, j, pick)
    palette = np.concatenate([np.zeros((1, 4), np.float32), np.concatenate([cent, np.ones((k, 1), np.float32)], 1)])
    rgba = palette[pick]
    rgba[..., :3] *= rgba[..., 3:4]
    small = (sz2[0] // 2, sz2[1] // 2)
    out = np.stack([_resize(rgba[..., c], small, Image.Resampling.BOX) for c in range(4)], -1)
    al = out[..., 3]
    rgb = np.where(al[..., None] > 1/512, out[..., :3] / np.maximum(al[..., None], 1e-6), 0)
    res = np.concatenate([np.clip(rgb, 0, 1), al[..., None]], -1)
    return Image.fromarray(np.uint8(np.round(res*255)), 'RGBA')


# Instruments, frames, masks, bars and panels: traced from the originals (their colours, translucency and
# artwork); the icons, badges and ammo symbols, which are flat single colour glyphs, are redrawn as vectors.
TRACED = ('dial_', 'map_frame', 'map_mask', 'meters_', 'topbar', 'bottombar', 'pausemenu_frame', 'separator',
          'threat_indicator', 'zoom_overlay')


def rockets(n, src):
    """The rocket ammo symbols drawn exactly as the game's, from their texels: each rocket nose first (left), a round
    nose, the warhead's joint, a body, and the fins near its tail as one plate across it, grey in a black outline
    one texel wide; three in a cluster, or three on a chain from one point. Their own grey and black"""
    p = palette(src)
    fill, ink = p['WHITE'], p['INK']
    c = Canvas(src.size)

    def rocket(cx, cy, k, ang):
        ca, sa = cos(radians(ang)), sin(radians(ang))

        def pts(local):
            return [v for x, y in local for v in (cx + k*(x*ca - y*sa), cy + k*(x*sa + y*ca))]

        def body(i):
            h = 2.5 - i
            arc = [(-9 + 2.5 + h*cos(radians(a)), h*sin(radians(a))) for a in range(90, 271, 10)]
            return arc + [(9 - i, -h), (9 - i, h)]

        def fins(i):
            return [(1 + i, -3.6 + i*.6), (2.2 + i*.4, -4.9 + i), (5.6 - i, -4.9 + i), (5.6 - i, 4.9 - i),
                    (2.2 + i*.4, 4.9 - i), (1 + i, 3.6 - i*.6)]

        ip = 1 / k  # one texel inside, in the rocket's own units
        c.poly(pts(body(0)), ink)
        c.poly(pts(fins(0)), ink)
        c.poly(pts(body(ip)), fill)
        c.poly(pts(fins(ip)), fill)
        c.line(pts([(-2.5, -1.6), (-2.5, 1.6)]), ink, 1)

    if n == 'ammo_rocket':
        rocket(18, 16.5, 1, 0)
    elif n == 'ammo_rocketcluster':
        rocket(19, 10.5, .74, 0)
        rocket(15, 15.5, .74, 0)
        rocket(21, 20.5, .74, 0)
    else:
        c.line((16, 16, 13, 12, 16, 16, 22.5, 12, 16, 16, 14, 21.5), ink, 1)
        rocket(13.5, 12.5, .62, 45)
        rocket(22.5, 12.5, .62, 90)
        rocket(14.5, 21.5, .62, 0)
    return c.finish()


def render(n,src):
    if n.startswith('map_bg'):
        return chart(src)
    if n.startswith(TRACED):
        return trace(src)
    if n in ('ammo_rocket', 'ammo_rocketcluster', 'ammo_chainrocket'):
        return rockets(n, src)
    if n.startswith('ammo_'):
        return pixel_trace(src)
    if n=='zoom_overlay':
        y,x = np.mgrid[-1:1:2048j,-1:1:2048j]
        t = np.clip((np.hypot(x*4/3,y)-.44)/.31,0,1)
        return Image.fromarray(np.uint8(255-126*t*t*(3-2*t))).convert('RGBA')
    c = Canvas(src.size)
    if n in ('dial_frame','dial_frame_aa','dial_mp_frame','dial_bkg','map_frame'):
        instrument(c,n)
    elif n.startswith('dial_halfcircle'):
        bottom = '2' in n
        mask = n.endswith('mask')
        radius = 38 if bottom else 39
        if mask:
            radius = 38
        c.arc(64,64,radius,0 if bottom else 180,180 if bottom else 360,
              '#3a4043' if mask else '#ffffff',11 if mask else radius)
        if mask:
            c.box((0,56,128,72),(0,0,0,0))
    elif n=='map_mask':
        c.disc(128,128,39,'#ffffff')
    elif n=='meters_boss_healthmask':
        c.box((10,9,118,23),'#ffffff')
    elif n=='meters_boss_frame':
        c.box((8,6,120,26),None,2,INK,3)
        c.box((8,6,120,26),None,2,ICE,.9)
        for x in range(19,118,9):
            c.line((x,19,x,24),GOLD,.9)
    elif n in ('topbar','bottombar'):
        c.box((0,0,16,84),INK)
        c.box((0,79,16,83),STEEL)
        c.box((0,80,16,81),ICE)
        if n=='bottombar':
            c.im = c.im.transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    elif n=='pausemenu_frame':
        c.box((0,0,456,104),FILL,10,STEEL,2)
        c.box((5,5,451,99),None,7,ICE,1)
        c.box((18,0,104,3),GOLD,1)
        c.box((352,101,438,104),ICE,1)
    elif n=='separator':
        c.box((0,0,4,4),INK)
    elif n=='threat_indicator':
        for i in range(40):
            c.poly((1+i,128,42,3+3*i,42,253-3*i),fade(RED,i/60,245-6*i))
        c.line((41,4,2,128,41,252),fade(RED,.25,255),1.4)
    elif n.startswith('ammo_'):
        ammo(c,n[5:])
    else:
        symbol(c,n)
    return c.finish()


def status(message):
    # the launcher's status line (refine.status beside RedSkies.exe) and refine.log
    print(message, flush=True)
    try:
        Path('refine.tmp').write_text(message)
        Path('refine.tmp').replace('refine.status')
    except OSError:
        pass


def game_fonts(game, work):
    """The game's own fonts.zip: from its extracted files, or read out of its disc image."""
    game = Path(game)
    if game.is_dir():
        for p in game.rglob('*'):
            if p.name.lower() == 'fonts.zip' and p.is_file():
                return p
        return None
    import extract_xiso
    with open(game, 'rb') as f:
        base = extract_xiso.find_partition(f)
        f.seek(base + 0x10000 + 0x14)
        import struct
        root_sector, root_size = struct.unpack('<II', f.read(8))
        entries = []
        extract_xiso.walk(f, base, root_sector, root_size, '', entries)
        for rel, off, size in entries:
            if off is not None and Path(rel).name.lower() == 'fonts.zip':
                f.seek(off)
                out = work / 'fonts.zip'
                out.write_bytes(f.read(size))
                return out
    return None


def main():
    import argparse
    import subprocess
    import tempfile
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--game', help="the player's game (its folder or disc image): its textures and fonts are read "
                                   "from it on this PC")
    ap.add_argument('--source', help='textures already dumped (PNG files and names.txt)')
    ap.add_argument('--out', help='where the HUD art goes (default textures/replacement/modern_hud)')
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        if args.game:
            # in the release: run beside RedSkies.exe, which extracts the game's textures with their names
            status('Extracting the HUD textures from your game')
            subprocess.run([Path.cwd() / 'RedSkies.exe', '--prepare', '--dump-local-textures',
                            '--game=' + str(Path(args.game).resolve())], check=True)
            source = Path(args.source) if args.source else Path('textures/local-source')
            pack = Path(args.out) if args.out else Path('textures/replacement/modern_hud')
            fonts = game_fonts(args.game, work)
        else:
            # in the source tree: the developer's own dumps
            source = Path(args.source) if args.source else DUMPS
            pack = Path(args.out) if args.out else PACK
            fonts = ROOT / 'assets/fonts.zip'
        pack.mkdir(exist_ok=True, parents=True)
        names = {}
        for listing in source.rglob('names.txt'):
            for line in listing.read_text(encoding='utf8', errors='replace').splitlines():
                if '\t' in line:
                    f, n = line.split('\t', 1)
                    names[f] = n
        files = {p.name: p for p in source.rglob('*.png')}
        hud = sorted(f for f, n in names.items() if n.lower().startswith('hud_') and f in files)
        if not hud:
            raise SystemExit(f'No HUD textures in {source}')
        count = 0
        for i, f in enumerate(hud):
            if '_LIN_A4R4G4B4' in f:
                continue  # generated strings are reconstructed by hudText
            n = Path(names[f]).stem.lower().removeprefix('hud_')
            if n in MARKERS:
                continue  # existing analytic shaders
            status(f'Drawing the HUD art: {i + 1} of {len(hud)} ({n})')
            with Image.open(files[f]) as src:
                use_palette(palette(src))
                art = render(n, src)
                assert art.width*src.height == art.height*src.width and art.getbbox(), n
                art.save(pack / f)
                count += 1
        print(f'{count} static HUD sprites and charts')
        if fonts and Path(fonts).is_file():
            status("Redrawing the game's fonts")
            build_fonts(fonts, pack / 'fonts.zip')
        else:
            print("the game's fonts.zip not found: the fonts stay the game's")
        status(f'HUD art ready: {count} sprites')


if __name__ == '__main__':
    main()
