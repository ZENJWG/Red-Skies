#!/usr/bin/env python3
"""Numerical sanity check for the V3 analytical envelope (not GPU execution)."""
from pathlib import Path
from math import sin, pi, floor
import re
s=(Path(__file__).resolve().parents[2]/'sdk/runtime/gpu/modern_water.cpp').read_text()
for name in ('SurfZone','SurfPhase','SurfGroup','SurfBands'):
    defs=re.findall(r'float[2]? '+name+r'\([^\n]*\) \{.*?\n\}',s,re.S)
    assert len(defs)==2 and defs[0]==defs[1], name

def smooth(a,b,x):
    t=max(0,min(1,(x-a)/(b-a))); return t*t*(3-2*t)
def zone(d,depth):
    dep=min(depth,.25+.065*d)
    return smooth(2,9,d)*(1-smooth(95,165,d))*smooth(.015,.5,dep)*(1-smooth(7,16,dep))*(1-smooth(15,55,depth))
def bands(d,t):
    x=(d*.205+t*1.12)/(2*pi)+.065; age=x-floor(x)
    return smooth(.005,.065,age)*(1-smooth(.13,.25,age))
assert zone(0,0)==0 and zone(200,10)==0 and zone(40,60)==0
assert zone(40,25)>.7 and zone(40,3)>.99
for t in (0,1.4,2.8,4.2):
    active=[zone(d,.25+.065*d)*bands(d,t)>.45 for d in range(1,151)]
    assert sum(a and (i==0 or not active[i-1]) for i,a in enumerate(active))>=3
assert abs((2*pi/.205)-30.65)<.1
print('PASS: shared compute/draw profile, bounded coast envelope, authored-depth fallback, at least three separated analytical fronts at four phases')
print('NOTE: numerical model and source consistency only, not shader or game execution.')
