import struct,subprocess,pathlib,numpy as np,csv,shutil,sys
from optimize_rsm import parse,compact,edges
src=pathlib.Path(sys.argv[1]);dst=pathlib.Path(sys.argv[2]);shutil.copytree(src,dst,dirs_exist_ok=True)
p=subprocess.Popen([sys.argv[3]],stdin=subprocess.PIPE,stdout=subprocess.PIPE)
rejected=0

def reduce(b,ratio):
 global rejected
 base,raw,xyz,par,f=parse(b)
 if len(f)<32 or len(raw)==base:return b
 p.stdin.write(struct.pack('<If',len(b),ratio)+b);p.stdin.flush();n=struct.unpack('<I',p.stdout.read(4))[0];ff=np.frombuffer(p.stdout.read(n*12),dtype='<u4').reshape(-1,3)
 if len(ff)>=len(f):return b
 e,c=edges(f);ee,cc=edges(ff)
 if not np.array_equal(e[c!=2],ee[cc!=2]) or not np.array_equal(c[c!=2],cc[cc!=2]) or len(np.unique(np.sort(ff,axis=1),axis=0))<len(ff):
  rejected+=1;return b
 out=compact(base,raw,par,ff);base2,raw2,_,par2,f2=parse(out);assert base2==base and np.array_equal(raw2[:base],raw[:base]);return out

def write_csv(path,rows):
 with path.open('w',newline='',encoding='utf-8-sig') as fp:
  w=csv.DictWriter(fp,fieldnames=list(rows[0]));w.writeheader();w.writerows(rows)
summary=[];table=[]
for path in sorted(src.rglob('*.rsm')):
 b=path.read_bytes();out=reduce(b,.35);(dst/path.relative_to(src)).write_bytes(out)
 _,base,nv,ni=struct.unpack_from('<4sIII',b);_,_,nv2,ni2=struct.unpack_from('<4sIII',out);table.append((path.stem,nv,nv2,ni//3,ni2//3,len(b),len(out)))
print('rocks',np.sum([x[1:] for x in table],axis=0),'changed',sum(x[3]!=x[4] for x in table),'rejects',rejected,flush=True);summary.extend(('RockFormations',*r) for r in table)
path=dst/'RockFormations/models.csv';rows=list(csv.DictReader(path.open(encoding='utf-8-sig')));bykey={r[0]:r[4] for r in table}
for r in rows:r['New triangles']=str(bykey[r['Draw key']])
write_csv(path,rows)
b=(src/'ModelDetails/ModelDetails.rsp').read_bytes();n=struct.unpack_from('<I',b,4)[0];entries=list(struct.iter_unpack('<5I',b[8:8+n*20]));idx=[];body=[];offset=8+20*n;table=[]
path=dst/'ModelDetails/models.csv';rows=list(csv.DictReader(path.open(encoding='utf-8-sig')));rowmap={r['Draw key']:r for r in rows}
for i,(lo,hi,count,o,l) in enumerate(entries):
 old=b[o:o+l];key=f'{count}_{hi:08x}{lo:08x}';row=rowmap[key];cat=row['Category'];orig=int(row['Original triangles']);_,base,nv,ni=struct.unpack_from('<4sIII',old);ratio=.70 if cat in ('Aircraft','Characters') else .48
 out=reduce(old,max(ratio,min(1,orig*1.15/(ni//3)))) if ni//3>max(32,orig*1.35) else old
 _,_,nv2,ni2=struct.unpack_from('<4sIII',out);idx.append(struct.pack('<5I',lo,hi,count,offset,len(out)));body.append(out);offset+=len(out);table.append((key,nv,nv2,ni//3,ni2//3,len(old),len(out)));row['New triangles']=str(ni2//3)
 if i%2000==0:print('detail',i,flush=True)
(dst/'ModelDetails/ModelDetails.rsp').write_bytes(b[:8]+b''.join(idx)+b''.join(body));write_csv(path,rows)
print('details',np.sum([x[1:] for x in table],axis=0),'changed',sum(x[3]!=x[4] for x in table),'rejects',rejected,flush=True);summary.extend(('ModelDetails',*r) for r in table)
p.stdin.close();p.wait();assert p.returncode==0
with (dst/'optimization.csv').open('w',newline='') as f:
 w=csv.writer(f);w.writerow(['Pack','Draw key','Before vertices','After vertices','Before triangles','After triangles','Before bytes','After bytes']);w.writerows(summary)
