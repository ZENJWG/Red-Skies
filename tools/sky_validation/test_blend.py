"""CPU checks of the V7 blending equations; not a shader or visual test."""
import math
from pathlib import Path
s=(Path(__file__).resolve().parents[2]/'sdk/runtime/gpu/modern_sky.cpp').read_text()
assert 'sky = lerp(sky, painted, saturate(cloud6.x));' in s
assert s.count('GradeClouds(r.rgb, r.a, rd)') == 2
assert 'T = 1.0 - (1.0 - T) * keep;' in s
assert 'paintedThrough * paintedThrough' in s
assert s.count('R"(')==s.count(')";')==4
gpu=Path(__file__).resolve().parents[2]/'sdk/runtime/gpu'
compiler=(gpu/'raster/compile.py').read_text()
sky=compiler.split("    sky=",1)[1].splitlines()[0]
parts=['kCloudHlsl','kKernelHlsl','kAirSkyHlsl','kSkyHlsl']
positions=[sky.index(part) for part in parts]
assert positions == sorted(positions)
assert "compile_set('sky_draw',sky," in compiler
assert 'RasterBlob(sky_draw_psmarch)' in s and 'RasterBlob(sky_draw_psoverlay)' in s
assert 'float4(ndc, world ? d : 0.5, 1)' in s
assert 'float4(ndc, d, 1)' in s and 'float4(ndc, 0.0, 1.0)' in s
# A fully selected backdrop preserves its artwork; intermediate values interpolate.
for art in [0., .25, .5, .75, 1.]:
    assert abs((.02*(1-art)+.08*art)-(.02+.06*art))<1e-9
    for cover in [0., .2, .5, 1.]:
        for distance in [0., .5, 1.]:
            for T in [0., .2, .8, 1.]:
                keep=1-.38*art*min(1,cover*1.5)*distance
                newT=1-(1-T)*keep
                assert .62-1e-9<=keep<=1 and T-1e-9<=newT<=1
                assert abs((1-newT)-(1-T)*keep)<1e-9
                if not art or not distance or not cover: assert abs(newT-T)<1e-9
# Match the horizon without flattening the whole sky.
for art in [0., .5, 1.]:
    spread=(.012+.2*.5)*(1-.45*art)
    def haze(y):
        h=math.exp(-max(y,0)/spread);return h*h*(3-2*h)
    assert haze(0)==1 and haze(.3)<haze(.1)<1
print('PASS: source hooks, backdrop weights, bounded distant opacity, horizon fade.')

# The dome and matched clouds share the inverse of the sky display transform.
assert 'float3 painted = PaintedRadiance(t.rgb);' in s
assert s.count('CloudColour(lit, rd,') == 2
assert 'return lerp(fallback, PaintedRadiance(matched), strength);' in s
for exposure in (.1, 1.1, 4.):
    for channel in range(256):
        v = channel / 255.
        radiance = -math.log(max(1 - v**2.2, .0001)) / exposure
        display = (1 - math.exp(-radiance * exposure))**(1/2.2)
        assert abs(display - v) < .5/255
print('PASS: painted sky display round trip and high cloud palette hooks.')

# The sun and shaft passes must sample the same spot in the panorama.
assert s.count('float4 source = PaintedSun();') == 2
assert 'DomeUV(sun.xyz)' in s and 'T *= 1.0 - opacity;' in s
# Test the display-space blend over a bright background. No clipping or
# reversal as the background grows brighter, including fully transparent sky.
for scatter in [(0., 0., 0.), (.15, .1, .08), (.02, .45, .3)]:
    for transmission in (0., .25, .85, 1.):
        for channel in scatter:
            for cloud in (0., .55, 1.):
                src = (1 - transmission) * cloud + transmission * channel
                dest_weight = transmission * (1 - max(scatter))
                assert 0 <= src <= src + dest_weight <= 1 + 1e-9
                if not max(scatter):
                    assert dest_weight == transmission
print('PASS: sun visibility and bounded shaft blending.')

# Full automatic dome uses the same guest RGB for the horizon and vertex fog.
assert 'if (cloud6.y < 0) return fog.rgb;' in s
assert 'tf = cloud6.y < 0 ? 1.0 : exp(-FogDepth(v, dist));' in s
assert 'if (cloud6.y < 0) return float4(DisplayRadiance(col), 1);' in s
for byte in range(256):
    radiance = -math.log(max(1 - (byte / 255)**2.2, .0001)) / 1.1
    assert round(255 * (1 - math.exp(-radiance * 1.1))**(1/2.2)) == byte
print('PASS: mission fog display round trip across all 256 channel values.')
