r"""Textures of the Crimson Skies Effekseer effects, made from nothing but noise (python make_textures.py, numpy + Pillow).

Each is written into Texture\ beside this script:

  smoke_flip.png  8x8 flipbook, 128 px a frame: a puff of smoke rolling out and thinning away, a volume of billowing
                  noise lit by a sun overhead (light marched down through the volume: the tops bright, the undersides
                  in the puff's own shadow, a cool sky light filling them), alpha its density seen through
  fire_flip.png   8x8 flipbook: a fireball's glowing gas, its temperature cooling white-yellow > orange > deep red >
                  out (a blackbody ramp), the hot core shrinking into licks of flame; emissive, drawn added over smoke
  spark.png       a spark's streak, white-hot down its middle
  glow.png        a soft glow (flash, embers, the hot heart of a fire)
  ring.png        a shock front's thin bright ring
  ring_distort.png  the same ring as a refraction map (red/green the offset out of the ring, 0.5 none)
  arc_flip.png    1x8 flipbook of electric arcs: forked lightning across each frame

The effects' layout is research-led (layered explosion breakdowns of Battlefront II, Star Citizen, realtimevfx):
smoke and fire as separate flipbooks, the fire emissive over the smoke and coloured by temperature, lighting baked
into the smoke since a sprite is flat.
"""
import os
import numpy as np
from PIL import Image

OUT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "Texture")
rng = np.random.default_rng(1928)


class Noise3:
    """tileable value noise, fractal sums of it"""

    def __init__(self, period, seed):
        self.p = period
        self.g = np.random.default_rng(seed).random((period, period, period), dtype=np.float32)

    def __call__(self, x, y, z):
        p = self.p
        xi, yi, zi = np.floor(x), np.floor(y), np.floor(z)
        fx, fy, fz = x - xi, y - yi, z - zi
        fx, fy, fz = (f * f * (3 - 2 * f) for f in (fx, fy, fz))
        xi, yi, zi = (a.astype(np.int64) % p for a in (xi, yi, zi))
        x1, y1, z1 = (xi + 1) % p, (yi + 1) % p, (zi + 1) % p
        g = self.g
        c00 = g[xi, yi, zi] * (1 - fx) + g[x1, yi, zi] * fx
        c10 = g[xi, y1, zi] * (1 - fx) + g[x1, y1, zi] * fx
        c01 = g[xi, yi, z1] * (1 - fx) + g[x1, yi, z1] * fx
        c11 = g[xi, y1, z1] * (1 - fx) + g[x1, y1, z1] * fx
        c0 = c00 * (1 - fy) + c10 * fy
        c1 = c01 * (1 - fy) + c11 * fy
        return c0 * (1 - fz) + c1 * fz

    def fbm(self, x, y, z, octaves=4, billow=False):
        s, a, n = 0.0, 0.5, 0.0
        for o in range(octaves):
            f = 2.0 ** o
            v = self((0.8 * x - 0.6 * z) * f + o * 17.3, (0.48 * x + 0.8 * y + 0.36 * z) * f + o * 7.1,
                     (-0.36 * x + 0.6 * y + 0.8 * z) * f + o * 3.7)
            x, y, z = 0.6 * x + 0.8 * y, -0.8 * x + 0.6 * y, z  # the next octave turned again
            if billow:
                v = np.abs(v * 2 - 1)  # rounded, cauliflower billows
            s += a * v
            n += a
            a *= 0.5
        return s / n


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0, 1)
    return t * t * (3 - 2 * t)


def save(name, rgba):
    os.makedirs(OUT, exist_ok=True)
    img = Image.fromarray((np.clip(rgba, 0, 1) * 255 + 0.5).astype(np.uint8), "RGBA")
    img.save(os.path.join(OUT, name), optimize=True)
    print("  " + name, img.size)


def sheet(frames, cols, rows):
    h, w = frames[0].shape[:2]
    out = np.zeros((rows * h, cols * w, 4), np.float32)
    for i, f in enumerate(frames):
        r, c = divmod(i, cols)
        out[r * h:(r + 1) * h, c * w:(c + 1) * w] = f
    return out


# the volume a frame is marched through: x right, y up, z into the screen, all -1..1
RES, DEPTH = 128, 72
_ax = (np.arange(RES, dtype=np.float32) + 0.5) / RES * 2 - 1
_az = (np.arange(DEPTH, dtype=np.float32) + 0.5) / DEPTH * 2 - 1
VY, VX, VZ = np.meshgrid(-_ax, _ax, _az, indexing="ij")  # [row, col, depth], row 0 the top
R3 = np.sqrt(VX * VX + VY * VY + VZ * VZ)
DZ = 2.0 / DEPTH
noise_a = Noise3(32, 11)
noise_b = Noise3(32, 23)


class Lobes:
    """a cauliflower of round lobes about the centre (a puff's billows), each rolling outward and swelling with time"""

    def __init__(self, count, seed):
        g = np.random.default_rng(seed)
        d = g.normal(size=(count, 3)).astype(np.float32)
        d /= np.linalg.norm(d, axis=1, keepdims=True)
        self.dir = d
        self.dist = g.uniform(0.05, 0.42, count).astype(np.float32)
        self.size = g.uniform(0.12, 0.3, count).astype(np.float32)
        self.swell = g.uniform(0.8, 1.2, count).astype(np.float32)

    def field(self, scale, spread):
        """signed: >0 inside; smooth union of the lobes (k the blend between them)"""
        k = 0.05
        acc = np.zeros_like(R3)
        for d, dist, size, swell in zip(self.dir, self.dist, self.size, self.swell):
            c = d * dist * spread * scale
            r = size * scale * swell
            v = r - np.sqrt((VX - c[0]) ** 2 + (VY - c[1]) ** 2 + (VZ - c[2]) ** 2)
            acc += np.exp(v / k)
        return k * np.log(np.maximum(acc, 1e-30))


smoke_lobes = Lobes(40, 5)
fire_lobes = Lobes(30, 9)
# nothing reaches a frame's edge (a sprite's square edge would show)
EDGE = smoothstep(0.97, 0.8, np.maximum(np.abs(VX), np.abs(VY)))


def smoke_frame(t):
    """t 0..1 over the puff's life: rolls out, billows, thins and frays into the air"""
    grow = 1 - (1 - t) ** 2.2
    scale = 0.95 + 0.2 * grow
    q = 3.4
    roll = 0.5 * t
    detail = noise_b.fbm(VX * q + 9, VY * q + 9 - roll, VZ * q + 9 + roll, 4)
    fine = noise_a.fbm(VX * q * 2.7 + 3, VY * q * 2.7 + 3 - roll, VZ * q * 2.7 + 3, 3)
    shape = smoke_lobes.field(scale, 1.0 + 0.3 * grow) + 0.16 * (detail - 0.5) + 0.07 * (fine - 0.5)
    dens = smoothstep(0.0, 0.08, shape) * EDGE
    # thinning: the low-density gaps open up first and it goes translucent, holding its size
    erode = 0.06 + 0.42 * t ** 1.5
    dens *= smoothstep(erode, erode + 0.3, detail * 0.7 + fine * 0.3 + np.clip(shape, 0, 0.3))
    dens *= 1.0 - 0.7 * t ** 1.3
    sigma = 26.0
    # the sun high and in front: the light's way in, half down from the top, half in from the face seen
    above = np.cumsum(dens, axis=0) - dens * 0.5
    front = np.cumsum(dens, axis=2) - dens * 0.5
    sun = np.exp(-sigma * (above * (2.0 / RES) * 0.6 + front * DZ * 0.5))
    # the sky's cool fill, stronger on what faces up and outward; a faint bounce under
    out_of = np.clip(1.0 - np.cumsum(dens[:, :, ::-1], axis=2)[:, :, ::-1] * DZ * 3.0, 0, 1)
    sky = 0.5 + 0.2 * np.clip(VY / np.maximum(R3, 1e-3), 0, 1) + 0.15 * out_of
    lit_r = sun * 1.00 + sky * 0.62
    lit_g = sun * 0.97 + sky * 0.68
    lit_b = sun * 0.90 + sky * 0.80
    # front to back through the depth
    a = 1.0 - np.exp(-sigma * dens * DZ)
    trans = np.cumprod(np.concatenate([np.ones_like(a[:, :, :1]), 1 - a[:, :, :-1]], axis=2), axis=2)
    w = trans * a
    alpha = w.sum(axis=2)
    col = np.stack([(w * lit_r).sum(2), (w * lit_g).sum(2), (w * lit_b).sum(2)], -1) / np.maximum(alpha, 1e-4)[..., None]
    col = col / 1.3  # the sunlit faces near white, the shadowed undersides a mid grey
    return np.concatenate([col, alpha[..., None]], -1).astype(np.float32)


def blackbody(temp):
    """0 cold (nothing) .. 1 hottest: deep red, orange, yellow, white-yellow"""
    keys = np.array([0.0, 0.18, 0.38, 0.6, 0.8, 1.0], np.float32)
    cols = np.array([[0.0, 0.0, 0.0], [0.35, 0.03, 0.0], [0.95, 0.22, 0.02], [1.0, 0.52, 0.08],
                     [1.0, 0.8, 0.36], [1.0, 0.96, 0.84]], np.float32)
    out = np.empty(temp.shape + (3,), np.float32)
    for c in range(3):
        out[..., c] = np.interp(temp, keys, cols[:, c])
    return out


def fire_frame(t):
    """t 0..1: a hot core blooms, cools from the outside in and breaks into licks of flame that die away"""
    grow = 1 - (1 - t) ** 2
    scale = 0.95 + 0.2 * grow
    q = 3.0
    lift = 0.9 * t  # hot gas rising through it
    turb = noise_a.fbm(VX * q + 31, VY * q + 31 - lift, VZ * q + 31, 4)
    turb2 = noise_b.fbm(VX * q * 2.2 + 3, VY * q * 2.2 + 3 - lift * 2, VZ * q * 2.2 + 3, 3)
    shape = fire_lobes.field(scale, 1.0 + 0.3 * grow) + 0.18 * (turb - 0.5) + 0.08 * (turb2 - 0.5)
    body = smoothstep(-0.02, 0.1, shape) * EDGE
    # temperature: hottest deep inside, cooling with time and toward the edge, torn by the turbulence
    depth = np.clip(shape / 0.3, 0, 1)
    temp = (0.7 * depth + 0.55 * turb2 + 0.2 * turb - 0.25) * (1.3 - 1.1 * t ** 1.15)
    temp = np.clip(temp, 0, 1) * body
    emit = blackbody(temp) * (temp[..., None] ** 0.8) * 3.0
    # soot made as it cools dims what is behind it a little (fire is not glass)
    soot = body * np.clip(0.5 - temp, 0, 1) * (0.3 + 0.9 * t)
    a = 1.0 - np.exp(-18.0 * soot * DZ)
    trans = np.cumprod(np.concatenate([np.ones_like(a[:, :, :1]), 1 - a[:, :, :-1]], axis=2), axis=2)
    light = (emit * trans[..., None]).sum(axis=2) * DZ
    peak = np.max(light, axis=-1)
    alpha = np.clip(peak, 0, 1)
    col = light / np.maximum(peak, 1e-4)[..., None]
    # brighter than the texture holds: toward white, as an overexposed core reads
    col = col + (1 - col) * np.clip((peak - 1) * 0.5, 0, 0.6)[..., None]
    return np.concatenate([np.clip(col, 0, 1), alpha[..., None]], -1).astype(np.float32)


def spark():
    h, w = 128, 32
    y = (np.arange(h, dtype=np.float32) + 0.5) / h
    x = (np.arange(w, dtype=np.float32) + 0.5) / w * 2 - 1
    Y, X = np.meshgrid(y, x, indexing="ij")
    along = np.exp(-((Y - 0.5) / 0.3) ** 4)  # a streak with soft ends
    across = np.exp(-(X / 0.22) ** 2)
    core = np.exp(-(X / 0.07) ** 2) * along
    a = np.clip(across * along * 0.85 + core * 0.4, 0, 1)
    white = np.clip(core * 1.3, 0, 1)
    rgb = np.stack([np.ones_like(a), 0.72 + 0.28 * white, 0.38 + 0.62 * white], -1)
    return np.concatenate([rgb, a[..., None]], -1)


def glow():
    n = 128
    a = (np.arange(n, dtype=np.float32) + 0.5) / n * 2 - 1
    Y, X = np.meshgrid(a, a, indexing="ij")
    r2 = X * X + Y * Y
    al = np.exp(-r2 * 9.0) * 0.75 + np.exp(-r2 * 3.0) * 0.25
    al *= smoothstep(1.0, 0.85, np.sqrt(r2))
    rgb = np.ones((n, n, 3), np.float32)
    return np.concatenate([rgb, (al / al.max())[..., None]], -1)


def ring():
    n = 256
    a = (np.arange(n, dtype=np.float32) + 0.5) / n * 2 - 1
    Y, X = np.meshgrid(a, a, indexing="ij")
    r = np.sqrt(X * X + Y * Y)
    front = np.exp(-((r - 0.82) / 0.035) ** 2)
    wake = np.exp(-((r - 0.7) / 0.12) ** 2) * 0.25 * (r < 0.82)
    al = np.clip(front + wake, 0, 1) * smoothstep(1.0, 0.95, r)
    vis = np.concatenate([np.ones((n, n, 3), np.float32), al[..., None]], -1)
    # refraction: the air pushed outward at the front, drawn in behind it (the slope of the front's profile)
    slope = -2 * (r - 0.82) / 0.035 ** 2 * np.exp(-((r - 0.82) / 0.035) ** 2) * 0.035 * 0.6
    slope += -2 * (r - 0.7) / 0.12 ** 2 * np.exp(-((r - 0.7) / 0.12) ** 2) * 0.12 * 0.3 * (r < 0.82)
    dx, dy = X / np.maximum(r, 1e-4), -Y / np.maximum(r, 1e-4)
    off_x, off_y = np.clip(dx * slope, -1, 1), np.clip(dy * slope, -1, 1)
    dist = np.stack([0.5 + 0.5 * off_x, 0.5 + 0.5 * off_y, np.ones_like(r), np.clip(al * 1.6, 0, 1)], -1)
    return vis, dist


def arcs():
    w, h, frames = 512, 64, 8
    out = []
    for f in range(frames):
        field = np.zeros((h, w), np.float32)
        Y, X = np.mgrid[0:h, 0:w].astype(np.float32)

        def bolt(p0, p1, rough, depth, width, strength):
            pts = [np.array(p0, np.float32), np.array(p1, np.float32)]
            for _ in range(7):  # midpoint displacement
                nxt = [pts[0]]
                for a_, b_ in zip(pts[:-1], pts[1:]):
                    m = (a_ + b_) / 2
                    d = b_ - a_
                    n_ = np.array([-d[1], d[0]]) / (np.linalg.norm(d) + 1e-6)
                    m = m + n_ * np.clip(rng.normal(), -2, 2) * np.linalg.norm(d) * rough
                    m[1] = np.clip(m[1], 10, h - 10)
                    nxt += [m, b_]
                pts = nxt
            for a_, b_ in zip(pts[:-1], pts[1:]):
                seg = b_ - a_
                L2 = float(seg @ seg) + 1e-6
                tt = np.clip(((X - a_[0]) * seg[0] + (Y - a_[1]) * seg[1]) / L2, 0, 1)
                d2 = (X - a_[0] - tt * seg[0]) ** 2 + (Y - a_[1] - tt * seg[1]) ** 2
                np.maximum(field, strength * np.exp(-d2 / (width * width)), out=field)
                np.maximum(field, strength * 0.35 * np.exp(-d2 / (width * width * 16)), out=field)
            if depth > 0:  # forks off the main bolt
                for _ in range(rng.integers(1, 3)):
                    i = rng.integers(len(pts) // 5, len(pts) * 4 // 5)
                    s = pts[i]
                    e = s + np.array([rng.uniform(50, 150), rng.uniform(-18, 18)], np.float32)
                    e[1] = np.clip(e[1], 10, h - 10)
                    bolt(s, e, rough, depth - 1, width * 0.7, strength * 0.7)

        bolt((4, h / 2 + rng.uniform(-6, 6)), (w - 4, h / 2 + rng.uniform(-6, 6)), 0.11, 2, 1.8, 1.0)
        fade = smoothstep(0, 24, X) * smoothstep(w, w - 24, X)
        al = np.clip(field * fade, 0, 1)
        core = np.clip(field * 1.6 - 0.6, 0, 1)
        rgb = np.stack([0.55 + 0.45 * core, 0.7 + 0.3 * core, np.ones_like(core)], -1)
        out.append(np.concatenate([rgb, al[..., None]], -1))
    return sheet(out, 1, frames)


if __name__ == "__main__":
    print("Crimson Skies effect textures ->", OUT)
    save("smoke_flip.png", sheet([smoke_frame(i / 63) for i in range(64)], 8, 8))
    save("fire_flip.png", sheet([fire_frame(i / 63) for i in range(64)], 8, 8))
    save("spark.png", spark())
    save("glow.png", glow())
    vis, dist = ring()
    save("ring.png", vis)
    save("ring_distort.png", dist)
    save("arc_flip.png", arcs())
