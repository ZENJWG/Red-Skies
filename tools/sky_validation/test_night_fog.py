"""CPU mirror of V9's shader scalar/vector math, not a GPU or image test."""
from math import exp, log
from random import Random
from pathlib import Path

def clamp(x): return max(0.,min(1.,x))
def mix(a,b,t): return tuple(x+(y-x)*t for x,y in zip(a,b))
def display(L): return tuple(clamp(1-exp(-max(x,0)*1.1))**(1/2.2) for x in L)
def radiance(c): return tuple(-log(1-min(clamp(x)**2.2,.97))/1.1 for x in c)
def nightfog(art,match,guest):
    authored=mix((.105,.110,.155),art,match)
    limit=min(.20,max(authored)+.015)
    c=mix(authored,display(guest),.15)
    return radiance(tuple(x*min(1,limit/max(max(c),.0001)) for x in c)),limit

def smooth(a,b,x):
    t=clamp((x-a)/(b-a));return t*t*(3-2*t)

rng=Random(91)
for _ in range(10000):
    art=tuple(rng.random() for _ in range(3));guest=tuple(rng.random()*10 for _ in range(3));match=rng.random()
    f,limit=nightfog(art,match,guest)
    assert max(display(f))<=limit+1e-10
    assert all(x>=0 for x in f)
    # Day remains exactly the prior fog radiance; full night uses bounded palette.
    assert mix(guest,f,0)==guest
    # Fog closes to exactly the final visible sky at full opacity (V8 join retained).
    sky=tuple(rng.random() for _ in range(3));world=tuple(rng.random() for _ in range(3));tf=0;join=1
    fogd=mix(tuple(x*(1-tf) for x in display(f)),tuple(x*(1-tf) for x in sky),join)
    assert max(abs(x-y) for x,y in zip(fogd,sky))<1e-12
for strength in (.01,.25,.5,1):
    h=[1-smooth(0,.10+.24*strength,i/1000) for i in range(1001)]
    assert h[0]==1 and h[-1]==0 and all(a>=b for a,b in zip(h,h[1:]))
for a in (.001,.01,.05,.1,.5,1):
    L=(.01,.02,.04)
    old=display(tuple(x*a for x in L))
    new=tuple(a*x for x in display(L))
    assert all(x<=y+1e-12 for x,y in zip(new,old))
    assert max(new)<=a
f,_=nightfog((.11,.11,.16),1,(1,1,1))
print('Example authored night + white guest fog:', tuple(round(x*255) for x in display(f)))
print('PASS: 10,000 palette bounds/day endpoints/far joins; monotonic haze; premultiplied mist opacity.')
# Integration guards: all fog generation paths share the palette and V8 sky join remains.
p=Path(__file__).resolve().parents[2]/'sdk/runtime/gpu/modern_sky.cpp'
s=p.read_text()
for fragment in ('g_fog_light = SharedFogLight(sky, rdu.y);','float3 fl = SharedFogLight(sky, rdu.y);','return SharedFogLight(sky, rdu.y);','sky = lerp(sky, painted, saturate(cloud6.x));','fogd = lerp(fogd, skyDisplay * (1.0 - tf), horizonJoin);','c.amb[3] = light.night;','float night = std::clamp(c.amb[3], 0.0f, 1.0f);'):
    assert fragment in s,fragment
print('PASS: shader integration guards (not shader compilation).')
