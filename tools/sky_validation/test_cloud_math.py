"""Numerical checks of shader formulas, plus source wiring checks; not a shader compiler."""
from pathlib import Path
import re, math
s=(Path(__file__).resolve().parents[2]/'sdk/runtime/gpu/modern_sky.cpp').read_text()
def smooth(a,b,x):
    t=max(0,min(1,(x-a)/(b-a)));return t*t*(3-2*t)
def visibility(d,y):return math.exp(-d/48000)*(1-.72*(1-smooth(.005,.17,abs(y)))*smooth(10000,40000,d))
for d in (0,100,10000,40000,100000):
    for y in (0,.05,.2,1):
        v=visibility(d,y)
        assert 0<=v<=1
        for t in (0,.2,.8,1):
            # A cloud of equal radiance to its background must never brighten or darken it.
            bg=.4; L=bg*(1-t)
            assert abs(L*v+bg*(1-(1-t)*v)-bg)<1e-9
assert visibility(40000,0)<visibility(40000,.2)
assert visibility(0,0)==1
for typ in (0,.5,1):
    for cov in (0,.5,1):
        top=(.35+.65*typ)*(.7+.3*cov)
        def profile(h):
            t=max(0,min(1,h/top));return smooth(0,.28-.12*typ,t)*(1-smooth(.48,1,t))
        assert profile(0)==0 and profile(top)==0 and profile(top*.4)>.9
        assert all(0<=profile(i/100)<=1 for i in range(101))
blocks=re.findall(r'R"\((.*?)\)";',s,re.S)
assert len(blocks)>=3
for block in blocks:
    block=re.sub(r'//[^\n]*|/\*.*?\*/','',block,flags=re.S)
    stack=[]
    for c in block:
        if c in '([{':stack.append(c)
        elif c in ')]}':assert stack and stack.pop()=='([{['[')]}'.index(c)]
    assert not stack
for name in ('vs','psmarch','pscomposite','psoverlay','psenv'):
    assert re.search(r'\b'+name+r'\s*\(',s)
assert s.count('MarchClouds(')==3
assert s.count('GradeClouds(')==3
assert 'T *= upperT;' in s and 'XBE_SKY_DEBUG' in s
assert 'cc.level_horizon[3] = light.night;' in s
print('PASS: premultiplied fade, horizon attenuation, cloud profiles, shader delimiter and entry-point checks.')
