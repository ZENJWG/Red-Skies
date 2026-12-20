#!/usr/bin/env python3
"""Source-level contracts for the DXR patch, not shader compilation or a GPU test."""
from pathlib import Path
import re
root = Path(__file__).resolve().parents[2]
gpu = root / 'sdk/runtime/gpu'
s = (gpu/'rt_shadows.cpp').read_text()
h = re.search(r'kShadowHlsl = R"\((.*?)\)";', s, re.S)[1]
backend = (gpu/'d3d12.cpp').read_text()
mesh = (gpu/'meshpack.cpp').read_text()
assert 'const Assembled& rt_geom = a;' in backend
assert 'mesh_lod::Small' not in mesh and 'mesh_lod_pixels' not in backend
assert 'f->Bind(a,l);' in mesh and 'file.Bind(a, l);' in mesh
assert 'rts_->ForgetGeometry();' in backend and 'old_mesh_generation != meshpack::Generation()' in backend
assert 'source_geom.mesh_source_key = a.mesh_alias_source_key ? a.mesh_alias_source_key : a.mesh_source_key;' in backend
assert mesh.count('a.mesh_source_key = ') == 3
assert 'InvertRelativeReversedProjection(vp, jx, jy, rts_frame_.p.eye' in backend
assert 'rts_frame_.p.soft[2] = 0.0f;' in backend
assert 'std::memcpy(c.inv_vp, p.inv_shadow_vp' in s
assert 'Noise(' not in h and 'soft.z' not in h
assert 'rays == 1 ? 0' in h
assert 'nearest ? 0 : RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH' in h
assert 'min(q.CommittedRayT(), 60000.0)' in h
assert 'if (!InBounds(px)) return 0;' in h
assert 'length(delta)' in h and 'abs(dot(delta,n))' in h
assert 'CloudLight(eye.xyz+p)' in h
assert 'DirectShare(' not in h and 'return float4(vis,0,CloudLight(world),1);' in h
assert 'float vis = Blocked(p, n, dist, footprint, sun.xyz, false, t) ? 0.0 : 1.0;' in h
assert 'return float4(vis / rays,' in h and 'return Shade(int2(i.p.xy), vis, CloudLight(eye.xyz+p), false);' in h
assert 'n = normal_ok ? candidate' in h and 'if (!normal_ok) return Shade(int2(i.p.xy), me.x, me.z, false);' in h
assert 'if (incidence < 0) n = -n;' not in h and 'normalBias*side' in h
assert 'cliff_decl.regs == 63' in backend and 'rts_frame_.sun_valid = true;' in backend
assert 'rts_->ShadowDrawn()' in backend and '%s shadow coverage: %u submitted' in backend
assert 'if (!rts_ || !rts_->Triangles()) return;' not in backend
assert 'shadow_drawn_ = true;' in s and 'retained_tris + t > kRetainTriangles' in s
assert 'return Shade(int2(i.p.xy), vsum / wsum, me.z, false);' in h
assert 'if (radius < 1)' not in h and 'if (tw <= 0)' not in h
assert 'RasterBlob(shadow_psresolve)' in s and 'atlas : register(t6)' in h
assert 'normal_ok && dot(n,dir) <= 0' not in h and h.count('eye.w > 0 && normal_ok') == 2
assert 'ReadDepth(centre-stepPx)' in h
assert 'p + n*normalBias' in h
assert 'float bias = ReceiverBias(eye.xyz+p);' in h
assert 'min(0.35, footprint * (0.08 + 0.16 * grazing))' in h
assert h.count('TapDepth(receiver,slope,float2(tap)-tex)') == 2
assert 'float2(dot(n,x),-dot(n,y))' in h
gi = (gpu/'rt_gi.cpp').read_text()
assert 'dist > 6000' not in gi and 'smoothstep(2500, 6000' not in gi
assert 'r.TMax = sun_col.w;' in gi and 'float radius = amb.w;' in gi
assert 'Blocked(' not in gi.split('float4 composite(')[1].split(')";')[0]
assert 'P + N * ReceiverBias(P)' in gi and 'dist * 0.0015' not in gi
assert 'saturate(misc.x) * fade' not in gi
assert 'g.rgb * misc.y * fade' not in gi
assert h.count('{') == h.count('}')
assert h.count('(') == h.count(')')
print('PASS: visible mesh selection, LOD source identity, relative reconstruction, fixed sun samples, closest soft blocker, guarded depth/filter, FP16 range, no distance attenuation, fixed AO/GI ranges and bounded receiver bias contracts')

# Plane test for the outgoing offset, including the camera pull and TMin.
# Both sides of a smooth ridge should see the same remote occluder without
# the origin crossing the receiver plane on the way there.
import math
for x in (-0.8, -0.2, -0.004, -1e-6, 0.0, 1e-6, 0.004, 0.2, 0.8):
    for angle in (-0.00465, 0.0, 0.00465):
        # Sun along +X, view along +Y. Facets have normals (x, y).
        y = math.sqrt(1-x*x)
        incidence = x*math.cos(angle) + y*math.sin(angle)
        side = -1 if incidence < 0 else 1
        ramp = min(1, abs(incidence) / 0.15)
        bias = 0.025
        offset = side*bias*max(1, ramp*(1+2*(1-abs(incidence))**2))
        for t in (bias*0.5, 1.0, 100.0):
            plane = offset + 0.25*bias*y*ramp + incidence*(0.1*bias+t)
            assert side*plane >= 0.75*bias
print('PASS: outgoing ray offsets on both sides of a ridge across the sun disc')

# Flat planes in light space should remain lit across the entire PCF kernel.
# A separate blocker ten texel depths nearer the sun still casts a shadow.
for nx, ny, nz in [(0.8, 0, 0.6), (0, -0.96, 0.28), (-0.6, 0, -0.8)]:
    for dx in (-2.75, -0.75, 0.25, 2.25):
        for dy in (-2.5, -0.5, 0.5, 2.5):
            plane = (nx*dx - ny*dy) / nz
            receiver = -(0.32 + 1.45*(1-abs(nz))) + min(0, plane)
            assert receiver <= plane
            assert receiver > plane - 10
print('PASS: sloped receiver comparisons for hard and soft raster taps')
