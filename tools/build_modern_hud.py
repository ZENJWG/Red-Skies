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

    def plane(self, x, y, k, color):
        points = [(0,-8),(1,-6),(1,-3),(7,0),(7,2),(1,1),(.75,5),(3,6),
                  (3,7),(-3,7),(-3,6),(-.75,5),(-1,1),(-7,2),(-7,0),(-1,-3),(-1,-6)]
        self.poly([n for a,b in points for n in (x+k*a,y+k*b)],color)

    def spanner(self, x, y, k):
        self.line((x-5*k,y-5*k,x+5*k,y+5*k),WHITE,2.8*k)
        for sign in [-1,1]:
            a,b = x+sign*5*k,y+sign*5*k
            self.disc(a,b,2.9*k,WHITE)
            self.line((a,b,a+sign*3*k,b+sign*3*k),(0,0,0,0),2.4*k)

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
    if n.endswith('base') or n=='map_pandora':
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
        c.poly([x+k*v for v in (0,-8,8,6,0,2,-8,6)],WHITE)
    elif n=='map_rob':
        c.letter('$',(5,3,11,13),WHITE)
    elif n=='icon_circle':
        c.disc(16,16,11,WHITE)
    elif n=='icon_info':
        c.box((9,10,23,20),WHITE,3)
        c.poly((12,19,12,23,17,19),WHITE)
        for x in (12.5,16,19.5):
            c.disc(x,15,1,INK)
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


def render(n,src):
    if n.startswith('map_bg'):
        return chart(src)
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


def main():
    PACK.mkdir(exist_ok=True,parents=True)
    names = dict(line.split('\t',1) for line in (DUMPS/'names.txt').read_text().splitlines() if '\t' in line)
    count = 0
    for p in sorted((DUMPS/'hud').glob('*.png')):
        if '_LIN_A4R4G4B4' in p.name:
            continue  # generated strings are reconstructed by hudText
        n = Path(names[p.name]).stem.lower().removeprefix('hud_')
        if n in MARKERS:
            continue  # existing analytic shaders
        with Image.open(p) as src:
            use_palette(palette(src))
            art = render(n,src)
            assert art.width*src.height == art.height*src.width and art.getbbox(), n
            art.save(PACK/p.name)
            count += 1
    print(f'{count} static HUD sprites and charts')
    build_fonts(ROOT/'assets/fonts.zip', PACK/'fonts.zip')


if __name__ == '__main__':
    main()
