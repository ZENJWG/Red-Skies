"""CPU mirror of the new range/fog equations; not a GPU shader execution test."""
from math import exp, isclose

def sat(x): return min(1, max(0, x))
def smooth(a,b,x):
    t=sat((x-a)/(b-a)); return t*t*(3-2*t)
def trans(d, fog, far, night=0, mean=.7):
    near=d*(3.2/fog*(1+.45*night)*mean+.5/fog*(1+.55*night))*.3
    x=d/fog*(1+1.15*night)
    t=exp(-near-4*x*x*x)*(1-smooth(.72,.98,d/fog))
    if far: t*=1-smooth(.78,.99,d/far)
    return t
def join(t,y): return (1-smooth(.02,.14,y))*smooth(.55,.98,1-t)
def mix(a,b,t): return a+(b-a)*t
for request in (500, 15000, 30000, 50000, 90000, 150000):
    fog=min(request,90000)
    radius=min(120000,max(30000,1.3*fog))
    assert radius>fog
    for night in (0,.5,1):
        for far in (None, fog*.35, fog*1.8):
            limit=min(fog*.98, far*.99 if far else float('inf'))
            prev=1
            for i in range(1001):
                t=trans(i/1000*limit, fog, far, night)
                assert 0<=t<=prev+1e-10
                prev=t
            assert trans(0,fog,far,night)==1
            assert trans(limit*(1+1e-9),fog,far,night)==0
            for y in (-.8,-.02,0,.02):
                assert join(0,y)==1
                for sky in (.04,.15,.45,.8,.99):
                    for water in (.05,.25,1):
                        for fog_light in (.02,.8):
                            t=0; j=join(t,y)
                            # display-space blend of fog target + world*transmittance
                            final=mix(fog_light*(1-t),sky*(1-t),j)+water*t
                            assert isclose(final,sky,abs_tol=1e-12)
            assert join(1,0)==0 and join(0,.14)==0
print('PASS: monotonic range fade, finite far-plane closure, day/night join, exact horizon colour at zero transmittance, mesh extent.')
