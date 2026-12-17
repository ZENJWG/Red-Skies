"""Conservative RSM1 coarsening; keeps original vertices, split channels and open borders.
Requires numpy. Only contracts generated vertices into recorded ancestors, never arbitrary UV seams.
"""
import argparse, csv, struct, pathlib, shutil, collections
import numpy as np

def parse(b):
    magic,base,nv,ni=struct.unpack_from('<4sIII',b)
    assert magic==b'RSM1' and 3<=base<=nv<=65535 and ni%3==0 and len(b)==16+16*nv+4*(nv-base)+2*ni
    raw=np.frombuffer(b,dtype='<u4',count=4*nv,offset=16).reshape(-1,4).copy()
    p=raw[:,:3].copy().view('<f4').astype(np.float64)
    par=np.frombuffer(b,dtype='<u2',count=2*(nv-base),offset=16+16*nv).reshape(-1,2).astype(np.int32)
    f=np.frombuffer(b,dtype='<u2',count=ni,offset=16+16*nv+4*(nv-base)).reshape(-1,3).astype(np.int32)
    assert np.isfinite(p).all() and (par<np.arange(base,nv)[:,None]).all() and f.max()<nv
    return base,raw,p,par,f

def edges(f):
    e=np.sort(f[:,[[0,1],[1,2],[2,0]]].reshape(-1,2),axis=1)
    return np.unique(e,axis=0,return_counts=True)

def compact(base,raw,par,f):
    keep=np.zeros(len(raw),bool); keep[:base]=True; keep[f.ravel()]=True
    for i in range(len(raw)-1,base-1,-1):
        if keep[i]: keep[par[i-base]]=True
    remap=np.cumsum(keep)-1
    return (struct.pack('<4sIII',b'RSM1',base,int(keep.sum()),f.size)+raw[keep].tobytes()+
            remap[par[keep[base:]]].astype('<u2').tobytes()+remap[f].astype('<u2').tobytes())
