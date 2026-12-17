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
assert 'GeometryWeight' not in h and 'smoothstep(0.0, 0.25' not in h
assert 'float vis = Blocked(p, n, dist, sun.xyz, false, t) ? 0.0 : 1.0;' in h
assert 'return float4(lerp(1.0,vis / rays,facing),' in h
assert 'n = normal_ok ? candidate' in h and 'if (!normal_ok) return Shade(me.x, me.z, false);' in h
assert 'smoothstep(-0.025, 0.025, dot(n,sun.xyz))' in h
assert 'cliff_decl.regs == 63' in backend and 'rts_frame_.sun_valid = true;' in backend
assert 'rts_->ShadowDrawn()' in backend and 'RT shadow coverage:' in backend
assert 'if (!rts_ || !rts_->Triangles()) return;' not in backend
assert 'shadow_drawn_ = true;' in s and 'retained_tris + t > kRetainTriangles' in s
assert 'return Shade(vsum / wsum, me.z, false);' in h
assert 'float bias = ReceiverBias(eye.xyz+p);' in h
assert 'dist*0.0001' not in h and 'footprint*0.10' not in h
gi = (gpu/'rt_gi.cpp').read_text()
assert 'dist > 6000' not in gi and 'smoothstep(2500, 6000' not in gi
assert 'r.TMax = sun_col.w;' in gi and 'float radius = amb.w;' in gi
assert 'P + N * ReceiverBias(P)' in gi and 'dist * 0.0015' not in gi
assert 'saturate(misc.x) * fade' not in gi
assert 'g.rgb * misc.y * fade' not in gi
assert h.count('{') == h.count('}')
assert h.count('(') == h.count(')')
print('PASS: visible mesh selection, LOD source identity, relative reconstruction, fixed sun samples, closest soft blocker, guarded depth/filter, FP16 range, no distance attenuation, fixed AO/GI ranges and precision-only receiver bias contracts')
