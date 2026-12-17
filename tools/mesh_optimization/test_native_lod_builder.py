"""Synthetic LOD family tests; no original game data required."""
from pathlib import Path
import sys, tempfile, struct
import numpy as np
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
from build_native_lod_aliases import candidates, anchor_map, write_table, family

def entry(p,tri,n,record,mat='stone'):
    v=np.zeros((len(p),8),dtype='<u4');v[:,:3]=np.asarray(p,dtype='<f4').view('<u4')
    return {'v':v,'tri':tri,'names':{n},'records':{record},'mats':{mat}}
a='3_0000000000000001';b='6_0000000000000002';c='9_0000000000000003';d='3_0000000000000004'
lo=entry([[0,0,0],[2,0,0],[0,2,0]],1,'rock_lod1.x',1)
hi=entry([[0,0,0],[2,0,0],[0,2,0],[1,0,0]],2,'rock.x',2)
wrong=entry([[0,0,0],[1,0,0],[0,1,0]],8,'rock.x',3)
other=entry([[0,0,0],[2,0,0],[0,2,0]],1,'rock_lod2.x',2)
e={a:lo,b:hi,c:wrong,d:other};g={('rock.x','stone'):set(e)}
result,_=candidates(e,g,{b:4,c:3}); assert result=={a:b},result
assert family('rock_lod1.x')==('rock.x',1)
anchors=anchor_map(lo,hi); assert anchors.shape==(4,6) and (anchors[:,3:].astype(int).sum(1)==65535).all()
assert np.array_equal(anchors[:3,0],np.arange(3));assert anchors[3,3]>0 and anchors[3,4]>0
with tempfile.TemporaryDirectory() as t:
 p=Path(t)/'NativeLodAliases.rla';write_table(p,result,e);data=p.read_bytes();assert struct.unpack_from('<4sI',data)==(b'RLA2',1)
 assert struct.unpack_from('<QQIII',data,8)==(1,2,3,3,4);assert len(data)==8+28+16*(3+4)+12*4
# Same name/material but co-drawn sections cannot alias, even with matching bounds.
lo['records']={2};result,_=candidates({a:lo,b:hi},{('rock.x','stone'):{a,b}},{b:4});assert not result
print('PASS: explicit LOD tier, separate geometry and co-drawn part rejection, anchor weights, alias file format')
