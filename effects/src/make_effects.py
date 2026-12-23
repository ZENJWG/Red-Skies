r"""The Crimson Skies Effekseer effects, written as Effekseer 1.8 editor projects (python make_effects.py).

Writes explosion.efkproj, fire.efkproj, shockwave.efkproj (and its shockwave_ground and shockwave_water) and
electric.efkproj beside this script; their textures are
Texture\\ (make_textures.py). build.bat turns each into effects\\<family>\\<family>.efkefc with the editor
(Effekseer.exe -cui). Authored by hand, from nothing: no sample effect or texture is used.

Units: an effect is authored about 4 units across; the game scales it by the size of the effect it stands for
(effekseer_layer.cpp: size / 4). Times are frames at 60 a second. The game stops an effect's emitters a second after
it starts (effekseer_layer.cpp kGenerateFrames), so everything here is born within its first second.

How they are built (layered real-time explosions as Battlefront II, Star Citizen and the realtimevfx breakdowns
build them; WWII and 1930s footage for what a burst in the air looks like):
  explosion  a flash a few frames long; a fireball of glowing gas (emissive, added) whose expansion slows hard as it
             meets the air and that cools white-yellow to deep red; dark smoke behind it, born as the fire dies,
             rolling out and slowing, greying and thinning as it hangs (its sparks the GPU particles'); burning
             fragments arcing out under gravity, each trailing smoke; a few embers drifting down
  fire       upright licks of flame rising and tapering, a flickering glow at their foot, dark smoke rising off them
             and drifting, a few embers carried up
  shockwave  in the air: a refraction ring racing out and slowing (the denser air of the front bends the light
             behind it), a faint bright front. On the ground (shockwave_ground): the ring along the ground, and the
             blast lifting a low skirt of dust that rolls out and settles. On the sea (shockwave_water): the "slick",
             a dark ring racing out where the shock roughens the surface, a ring of white water after it, and a low
             spray dome thrown up over the burst (US Navy and Wikipedia accounts of surface and shallow bursts)
  electric   forked arcs flickering a few frames each, a blue-white glow, sparks thrown off
"""
import os
from xml.sax.saxutils import escape

HERE = os.path.dirname(os.path.abspath(__file__))

# Effekseer enums (EffekseerCore\Data)
BLEND_OPAQUE, BLEND_ALPHA, BLEND_ADD = 0, 1, 2
BB_BILLBOARD, BB_YAXIS, BB_FIXED, BB_ROTATED, BB_DIRECTIONAL = 0, 1, 2, 3, 4
EASE_LINEAR, EASE_IN_QUAD, EASE_OUT_QUAD, EASE_OUT_CUBIC, EASE_OUT_QUART, EASE_IN_CUBIC = 1, 10, 11, 21, 31, 20
BIND_NOT, BIND_CREATING, BIND_ALWAYS = 0, 1, 2
FF_TURBULENCE, FF_GRAVITY = 1, 8


def rnd(lo, hi=None):
    """a random value lo..hi (all three of the editor's fields written, so no default of its own is kept)"""
    hi = lo if hi is None else hi
    return {"Center": (lo + hi) / 2, "Max": hi, "Min": lo}


def v3(x=0.0, y=0.0, z=0.0):
    as_r = lambda v: rnd(*v) if isinstance(v, tuple) else rnd(v)
    return {"X": as_r(x), "Y": as_r(y), "Z": as_r(z)}


def rgba(r, g, b, a=255):
    as_r = lambda v: rnd(*v) if isinstance(v, tuple) else rnd(v)
    return {"R": as_r(r), "G": as_r(g), "B": as_r(b), "A": as_r(a)}


def xml(tag, v, ind):
    pad = "  " * ind
    if isinstance(v, dict):
        inner = "".join(xml(k, x, ind + 1) for k, x in v.items())
        return f"{pad}<{tag}>\n{inner}{pad}</{tag}>\n"
    if isinstance(v, list):  # children nodes
        if not v:
            return f"{pad}<{tag} />\n"
        return f"{pad}<{tag}>\n" + "".join(xml("Node", n, ind + 1) for n in v) + f"{pad}</{tag}>\n"
    if isinstance(v, bool):
        v = "True" if v else "False"
    elif isinstance(v, float):
        v = f"{v:.6g}"
    return f"{pad}<{tag}>{escape(str(v))}</{tag}>\n"


def node(name, *, count=1, life=(60, 60), rate=1.0, delay=(0, 0), bind=BIND_ALWAYS, die_with_parent=False,
         location=None, rotation=None, scale=None, forces=None, spawn=None, render=None, color=None,
         children=None):
    """one emitter: count particles (None: endless), each life frames, one each rate frames from delay"""
    n = {}
    common = {
        "MaxGeneration": {"Infinite": True} if count is None else {"Value": count},
        "LocationEffectType": bind,
        "Life": rnd(*life),
        "Generation": {"GenerationTime": rnd(*rate) if isinstance(rate, tuple) else rnd(rate),
                       "GenerationTimeOffset": rnd(*delay)},
    }
    if die_with_parent:
        common["Removal"] = {"WhenParentIsRemoved": True}
    n["CommonValues"] = common
    if location:
        n["LocationValues"] = location
    if rotation:
        n["RotationValues"] = rotation
    if scale:
        n["ScalingValues"] = scale
    if forces:
        n["LocationAbsValues"] = {f"LocalForceField{i + 1}": f for i, f in enumerate(forces)}
    if spawn:
        n["GenerationLocationValues"] = spawn
    if render:
        n["RendererCommonValues"] = render["common"]
        n["DrawingValues"] = {"Type": 2, "Sprite": render["sprite"], "ColorAll": color or {"Type": 0}}
        if render.get("soft"):
            n["AdvancedRendererCommonValuesValues"] = {"SoftParticleParams": {"Enabled": True, "Distance": render["soft"]}}
    else:
        n["DrawingValues"] = {"Type": 0}
    n["Name"] = name
    n["Children"] = children or []
    return n


# motion
def burst_out(dist, ease=EASE_OUT_CUBIC):
    """thrown out along the particle's own axis (sphere spawn turns it outward) dist units, slowing as eased"""
    return {"Type": 2, "Easing": {"Start": v3(), "End": v3(0, dist, 0), "Type": ease}}


def pva(vel=v3(), acc=v3(), loc=v3()):
    return {"Type": 1, "PVA": {"Location": loc, "Velocity": vel, "Acceleration": acc}}


def spin(deg=(-180, 180), vel=(-1, 1)):
    return {"Type": 1, "PVA": {"Rotation": v3(0, 0, deg), "Velocity": v3(0, 0, vel), "Acceleration": v3()}}


def grow(start, end, ease=EASE_OUT_QUAD):
    return {"Type": 4, "SingleEasing": {"Start": rnd(*start), "End": rnd(*end), "Type": ease}}


def stretch(start, end, ease=EASE_LINEAR):
    """(x, y) at birth to (x, y) at death: a streak's width and length"""
    return {"Type": 2, "Easing": {"Start": v3(start[0], start[1], 1), "End": v3(end[0], end[1], 1), "Type": ease}}


def fixed_scale(x, y=None):
    y = x if y is None else y
    return {"Type": 0, "Fixed": {"Scale": {"X": x, "Y": y, "Z": 1.0}}}


def gravity(y):
    return {"Type": FF_GRAVITY, "Gravity": {"Gravity": {"X": 0.0, "Y": y, "Z": 0.0}}}


def turbulence(power, scale=4.0, seed=1):
    return {"Type": FF_TURBULENCE, "Power": power, "Turbulence": {"Seed": seed, "FieldScale": scale, "Octave": 2}}


def ring_out(radius=(0.0, 0.0)):
    """spawned round the foot, each particle's axis turned out level along the ground (burst_out then rolls it out)"""
    return {"EffectsRotation": True, "Type": 1,
            "Sphere": {"Radius": rnd(*radius), "RotationX": rnd(88, 92), "RotationY": rnd(-180, 180)}}


def dome(radius=(0.0, 0.0), spread=35):
    """spawned round the foot, each particle's axis within spread degrees of straight up"""
    return {"EffectsRotation": True, "Type": 1,
            "Sphere": {"Radius": rnd(*radius), "RotationX": rnd(-spread, spread), "RotationY": rnd(-180, 180)}}


def flat(vel=(-0.3, 0.3)):
    """laid flat on the ground (a fixed sprite turned 90 degrees about x), turning slowly"""
    return {"Type": 1, "PVA": {"Rotation": v3(90, 0, (-180, 180)), "Velocity": v3(0, 0, vel), "Acceleration": v3()}}


def sphere(radius=(0.0, 0.0)):
    return {"EffectsRotation": True, "Type": 1,
            "Sphere": {"Radius": rnd(*radius), "RotationX": rnd(-180, 180), "RotationY": rnd(-180, 180)}}


def disc(radius):
    """spread on the ground plane round the foot (a fire's)"""
    return {"EffectsRotation": False, "Type": 3,
            "Circle": {"AxisDirection": 1, "Division": 64, "Radius": rnd(*radius), "Type": 0}}


# looks
def sprite(texture, blend, billboard=BB_BILLBOARD, fade_in=0, fade_out=0, flip=None, soft=0.0, material=0,
           distortion=0.0):
    common = {"Material": material, "ColorTexture": f"Texture/{texture}", "AlphaBlend": blend, "Filter": 1,
              "Wrap": 1, "ZWrite": False, "ZTest": True}
    if distortion:
        common["DistortionIntensity"] = distortion
    if fade_in:
        common["FadeInType"] = 1
        common["FadeIn"] = {"Frame": float(fade_in)}
    if fade_out:
        common["FadeOutType"] = 1
        common["FadeOut"] = {"Frame": float(fade_out)}
    if flip:
        size, cx, cy, frame_len, start = flip
        common["UV"] = 2
        common["UVAnimation"] = {
            "AnimationParams": {
                "Size": {"X": size[0], "Y": size[1]},
                "FrameLength": {"Infinite": True} if frame_len is None else {"Value": frame_len},
                "FrameCountX": cx, "FrameCountY": cy, "LoopType": 0, "StartSheet": rnd(*start)},
            "FlipbookInterpolationType": 1,  # frames blended into each other
        }
    return {"common": common, "sprite": {"Billboard": billboard}, "soft": soft}


def fixed_color(r, g, b, a=255):
    return {"Type": 0, "Fixed": {"R": r, "G": g, "B": b, "A": a}}


def random_color(r, g, b, a=255):
    return {"Type": 1, "Random": rgba(r, g, b, a)}


def eased_color(start, end):
    return {"Type": 2, "Easing": {"Start": rgba(*start), "End": rgba(*end)}}


SMOKE = ((128, 128), 8, 8)  # smoke_flip.png
FIRE = ((128, 128), 8, 8)   # fire_flip.png


def flip(sheet, frame_len, start=(0, 0)):
    """a flipbook played once from start, frame_len frames a picture. Its last start plus its particle's longest life
    over frame_len must stay under the sheet's last picture: past it Effekseer holds the last picture's place but
    keeps blending toward the one after it, off the sheet (the particle flickers and pops as it ends)"""
    return (sheet[0], sheet[1], sheet[2], frame_len, start)


def explosion():
    smoke = node(
        "Smoke", count=12, life=(130, 180), rate=(0.4, 0.6), delay=(3, 8),
        spawn=sphere((0.15, 0.6)), location=burst_out((0.5, 1.4), EASE_OUT_QUART), rotation=spin(vel=(-0.35, 0.35)),
        scale=grow((0.9, 1.3), (2.6, 3.6), EASE_OUT_CUBIC),
        forces=[gravity(0.00006), turbulence(0.004, 3.0, 7)],
        render=sprite("smoke_flip.png", BLEND_ALPHA, BB_ROTATED, fade_in=6, fade_out=110, flip=flip(SMOKE, 4), soft=1.5),
        # Effekseer does not light its particles: the colour is the smoke as daylight shows it, a sooty grey brown
        # greying as it thins (near black, it had drawn as a flat black hole, like a shadow, for seconds)
        color=eased_color(((92, 108), (86, 100), (78, 92), 200), ((150, 165), (148, 162), (146, 160), 150)))
    fireball = node(
        "Fireball", count=6, life=(16, 24), rate=0.02, delay=(0, 1),
        spawn=sphere((0.05, 0.45)), location=burst_out((0.35, 1.0)), rotation=spin(vel=(-1.6, 1.6)),
        scale=grow((0.8, 1.2), (1.9, 2.6)),
        render=sprite("fire_flip.png", BLEND_ADD, BB_ROTATED, fade_in=2, fade_out=12, flip=flip(FIRE, 1), soft=1.0),
        # an orange glow for a third of a second, dimmed: nine bright sprites added over each other had summed to a
        # cream white blob sitting in the smoke (over water most of all) for over half a second
        color=fixed_color(255, 150, 70, 150))
    trail = node(
        "Trail", count=None, life=(26, 40), rate=1.6, bind=BIND_NOT,
        rotation=spin(vel=(-1, 1)), scale=grow((0.18, 0.26), (0.55, 0.8)),
        render=sprite("smoke_flip.png", BLEND_ALPHA, BB_ROTATED, fade_in=2, fade_out=24,
                      flip=flip(SMOKE, 1, (6, 12)), soft=0.5),
        color=eased_color(((88, 102), (82, 96), (76, 90), 190), ((145, 160), (144, 158), (146, 160), 140)))
    head = node(
        "Burning", count=1, life=(34, 40), scale=fixed_scale(0.16),
        render=sprite("glow.png", BLEND_ADD, fade_out=22), color=random_color(255, (150, 200), (50, 90), 230))
    debris = node(
        "Debris", count=7, life=(40, 70), rate=0.02, spawn=sphere((0.1, 0.3)),
        location=pva(vel=v3(0, (0.07, 0.15), 0)), forces=[gravity(-0.0028)], children=[trail, head])
    sparks = node(
        "Sparks", count=30, life=(22, 48), rate=0.02, spawn=sphere((0.02, 0.1)),
        location=burst_out((1.4, 3.4)), forces=[gravity(-0.0016)],
        scale=stretch((0.09, 0.95), (0.03, 0.22)),
        render=sprite("spark.png", BLEND_ADD, BB_DIRECTIONAL, fade_out=12),
        color=eased_color((255, (225, 245), (170, 210), 255), (255, (90, 130), (20, 40), 255)))
    embers = node(
        "Embers", count=14, life=(70, 130), rate=0.3, delay=(5, 10), spawn=sphere((0.2, 0.7)),
        location=burst_out((0.6, 1.6), EASE_OUT_QUART), forces=[gravity(-0.00018), turbulence(0.006, 2.0, 3)],
        scale=grow((0.05, 0.09), (0.03, 0.05), EASE_LINEAR),
        render=sprite("glow.png", BLEND_ADD, fade_out=40),
        color=eased_color((255, (160, 190), (60, 90), 255), ((200, 230), (40, 70), (5, 15), 255)))
    # a brief warm flash, small: a large white one (and 30 white streaks thrown straight out, the sparks above, which
    # the GPU particles throw in their place) summed over the explosions spawned together into white balls ringed in
    # radial spikes
    flash = node(
        "Flash", count=1, life=(7, 7), scale=grow((0.6, 0.6), (1.7, 1.7), EASE_OUT_QUAD),
        render=sprite("glow.png", BLEND_ADD, fade_out=6), color=fixed_color(255, 180, 110, 110))
    # smoke first: drawn under the fire, which adds its light over it; the flash last, over all
    return [smoke, debris, fireball, embers, flash]


def fire():
    smoke = node(
        "Smoke", count=10, life=(140, 190), rate=6, delay=(4, 6),
        spawn=disc((0.0, 0.35)), location=pva(vel=v3((-0.003, 0.003), (0.012, 0.02), (-0.003, 0.003)), loc=v3(0, 0.6, 0)),
        rotation=spin(vel=(-0.4, 0.4)), scale=grow((0.6, 0.8), (2.2, 2.8)), forces=[turbulence(0.003, 3.0, 5)],
        render=sprite("smoke_flip.png", BLEND_ALPHA, BB_ROTATED, fade_in=10, fade_out=100, flip=flip(SMOKE, 4, (4, 8)),
                      soft=1.0),
        color=eased_color(((80, 94), (75, 88), (70, 82), 190), ((140, 155), (139, 153), (141, 156), 150)))
    glow = node(
        "Glow", count=7, life=(22, 30), rate=9, location=pva(loc=v3(0, 0.25, 0)), scale=fixed_scale(2.0, 1.6),
        render=sprite("glow.png", BLEND_ADD, fade_in=8, fade_out=12),
        color=random_color(255, (120, 150), (40, 60), (55, 100)))
    flames = node(
        "Flames", count=30, life=(26, 40), rate=2, spawn=disc((0.0, 0.45)),
        location=pva(vel=v3(0, (0.022, 0.04), 0), acc=v3(0, 0.0011, 0)),
        scale=grow((0.7, 1.0), (0.12, 0.2), EASE_IN_QUAD),
        render=sprite("fire_flip.png", BLEND_ADD, BB_YAXIS, fade_in=4, fade_out=10, flip=flip(FIRE, 1, (8, 20)),
                      soft=0.6),
        color=fixed_color(255, 255, 255))
    embers = node(
        "Embers", count=9, life=(50, 90), rate=7, spawn=disc((0.0, 0.4)),
        location=pva(vel=v3((-0.006, 0.006), (0.02, 0.04), (-0.006, 0.006)), loc=v3(0, 0.5, 0)),
        forces=[turbulence(0.006, 2.0, 9)], scale=grow((0.04, 0.07), (0.02, 0.03), EASE_LINEAR),
        render=sprite("glow.png", BLEND_ADD, fade_out=25),
        color=eased_color((255, (170, 200), (70, 100), 255), ((200, 230), (40, 70), 10, 255)))
    return [smoke, glow, flames, embers]


def shockwave():
    refraction = node(
        "Refraction", count=1, life=(32, 32), scale=grow((0.3, 0.3), (4.6, 4.6), EASE_OUT_CUBIC),
        render=sprite("ring_distort.png", BLEND_ALPHA, fade_out=22, material=6, distortion=1.2),
        color=fixed_color(255, 255, 255))
    front = node(
        "Front", count=1, life=(16, 16), scale=grow((0.3, 0.3), (3.4, 3.4), EASE_OUT_CUBIC),
        render=sprite("ring.png", BLEND_ADD, fade_out=14), color=fixed_color(255, 244, 226, 110))
    flash = node(
        "Flash", count=1, life=(6, 6), scale=grow((0.5, 0.5), (1.4, 1.4)),
        render=sprite("glow.png", BLEND_ADD, fade_out=5), color=fixed_color(255, 245, 225, 200))
    return [refraction, front, flash]


def shockwave_ground():
    refraction = node(
        "Refraction", count=1, life=(28, 28), rotation=flat(), scale=grow((0.3, 0.3), (5.0, 5.0), EASE_OUT_CUBIC),
        render=sprite("ring_distort.png", BLEND_ALPHA, BB_FIXED, fade_out=20, material=6, distortion=1.0),
        color=fixed_color(255, 255, 255))
    front = node(
        "Front", count=1, life=(14, 14), rotation=flat(), scale=grow((0.3, 0.3), (3.8, 3.8), EASE_OUT_CUBIC),
        render=sprite("ring.png", BLEND_ADD, BB_FIXED, fade_out=12), color=fixed_color(255, 240, 220, 60))
    # the dust a blast lifts off the ground: a low ring of it rolling out fast, slowing, and settling as it thins
    dust = node(
        "Dust", count=26, life=(55, 85), rate=0.02, delay=(0, 2), spawn=ring_out((0.15, 0.35)),
        location=burst_out((1.6, 2.6), EASE_OUT_QUART), rotation=spin(vel=(-0.4, 0.4)),
        scale=grow((0.25, 0.45), (0.9, 1.4), EASE_OUT_CUBIC), forces=[gravity(-0.00004), turbulence(0.003, 3.0, 5)],
        render=sprite("smoke_flip.png", BLEND_ALPHA, BB_ROTATED, fade_in=3, fade_out=45, flip=flip(SMOKE, 2), soft=1.0),
        color=eased_color(((140, 155), (125, 138), (105, 118), 150), ((160, 172), (150, 160), (135, 145), 90)))
    return [refraction, dust, front]


def shockwave_water():
    # the slick: a dark ring racing out ahead, where the shock roughens the surface
    slick = node(
        "Slick", count=1, life=(22, 22), rotation=flat(), scale=grow((0.3, 0.3), (6.0, 6.0), EASE_OUT_CUBIC),
        render=sprite("ring.png", BLEND_ALPHA, BB_FIXED, fade_out=16), color=fixed_color(22, 32, 40, 120))
    # then a ring of white, broken water
    white = node(
        "WhiteWater", count=1, life=(36, 36), delay=(3, 3), rotation=flat(), scale=grow((0.2, 0.2), (4.2, 4.2), EASE_OUT_CUBIC),
        render=sprite("ring.png", BLEND_ALPHA, BB_FIXED, fade_in=2, fade_out=26), color=fixed_color(232, 240, 242, 150))
    refraction = node(
        "Refraction", count=1, life=(24, 24), rotation=flat(), scale=grow((0.3, 0.3), (4.4, 4.4), EASE_OUT_CUBIC),
        render=sprite("ring_distort.png", BLEND_ALPHA, BB_FIXED, fade_out=18, material=6, distortion=0.8),
        color=fixed_color(255, 255, 255))
    # the spray dome over the burst: broken water thrown up, falling back
    spray = node(
        "SprayDome", count=18, life=(40, 60), rate=0.02, delay=(1, 3), spawn=dome((0.05, 0.25)),
        location=burst_out((0.6, 1.4), EASE_OUT_QUART), rotation=spin(vel=(-0.5, 0.5)),
        scale=grow((0.25, 0.4), (0.7, 1.1), EASE_OUT_CUBIC), forces=[gravity(-0.0012)],
        render=sprite("smoke_flip.png", BLEND_ALPHA, BB_ROTATED, fade_in=2, fade_out=30, flip=flip(SMOKE, 2), soft=0.8),
        color=eased_color(((220, 232), (228, 238), (232, 242), 170), ((215, 225), (222, 232), (228, 236), 60)))
    return [slick, refraction, white, spray]


def electric():
    arcs = node(
        "Arcs", count=30, life=(3, 6), rate=2, location=pva(loc=v3((-0.3, 0.3), (-0.3, 0.3), (-0.3, 0.3))),
        rotation=spin(vel=(0, 0)),
        scale={"Type": 1, "PVA": {"Scale": v3((1.3, 2.4), (0.2, 0.34), 1), "Velocity": v3(), "Acceleration": v3()}},
        render=sprite("arc_flip.png", BLEND_ADD, BB_ROTATED, flip=((512, 64), 1, 8, None, (0, 7))),
        color=random_color((170, 210), (200, 230), 255))
    glow = node(
        "Glow", count=20, life=(4, 8), rate=3, scale=grow((0.8, 1.6), (0.8, 1.6), EASE_LINEAR),
        render=sprite("glow.png", BLEND_ADD, fade_out=3), color=random_color(150, 190, 255, (60, 140)))
    sparks = node(
        "Sparks", count=15, life=(10, 22), rate=4, spawn=sphere((0.02, 0.1)),
        location=burst_out((0.3, 0.9), EASE_OUT_QUAD), forces=[gravity(-0.002)],
        scale=stretch((0.04, 0.35), (0.02, 0.1)),
        render=sprite("spark.png", BLEND_ADD, BB_DIRECTIONAL, fade_out=6),
        color=eased_color((220, 235, 255, 255), (120, 160, 255, 255)))
    return [glow, arcs, sparks]


def project(children, end_frame):
    root = {"Name": "Root", "Children": children}
    body = xml("Root", root, 1)
    return ('<?xml version="1.0" encoding="utf-8"?>\n<EffekseerProject>\n' + body +
            "  <ToolVersion>1.80.8</ToolVersion>\n  <Version>3</Version>\n  <StartFrame>0</StartFrame>\n"
            f"  <EndFrame>{end_frame}</EndFrame>\n  <IsLoop>False</IsLoop>\n</EffekseerProject>\n")


if __name__ == "__main__":
    for name, make, end in (("explosion", explosion, 260), ("fire", fire, 240), ("shockwave", shockwave, 40),
                            ("shockwave_ground", shockwave_ground, 150), ("shockwave_water", shockwave_water, 110),
                            ("electric", electric, 80)):
        path = os.path.join(HERE, name + ".efkproj")
        with open(path, "w", encoding="utf-8", newline="\r\n") as f:
            f.write(project(make(), end))
        print("  " + name + ".efkproj")
