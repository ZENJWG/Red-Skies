from strata import *
from PIL import ImageChops,ImageStat
def compare():
    rows=[]
    for path in world:
        p=tex/'replacement/world'/(path.stem+'.dds')
        if not p.exists():continue
        a,b=Image.open(path),Image.open(p)
        def thumb(im):return im.convert('RGB').resize((64,64),Image.Resampling.BOX)
        diff=ImageStat.Stat(ImageChops.difference(thumb(a),thumb(b))).mean
        rows.append([path.stem,','.join(names[path.stem]),a.size==b.size,round(sum(diff)/3,4)])
    with open(out/'matches.csv','w',newline='') as fp:
        wr=csv.writer(fp)
        wr.writerow(['key','name','same_resolution','RGB_MAE_64px'])
        wr.writerows(rows)
    print(len(rows),sum(r[2] for r in rows),sorted(rows,key=lambda r:-r[3])[:8])
def validate():
    from strata_preview import readpack
    n=0
    for k,b in readpack():
        tag,base,nv,ni=struct.unpack_from('<4sIII',b)
        assert tag==b'RSM1' and 3<=base<=nv<=65535 and 0<ni<=1048576 and ni%3==0
        assert len(b)==16+nv*16+4*(nv-base)+ni*2
        assert np.isfinite(np.frombuffer(b,'<f4',nv*4,16).reshape(-1,4)[:,:3]).all()
        assert (np.frombuffer(b,'<u2',2*(nv-base),16+16*nv).reshape(-1,2)<np.arange(base,nv)[:,None]).all()
        assert np.frombuffer(b,'<u2',ni,len(b)-ni*2).max()<nv
        n+=1
    files=levels=0
    for path in maps.glob('*.dds'):
        b=path.read_bytes()
        h,w=struct.unpack_from('<II',b,12)
        assert struct.unpack_from('<I',b,128)[0]==98
        m=struct.unpack_from('<I',b,28)[0]
        assert m==max(w,h).bit_length()
        offset=148
        head=bytearray(b[:148])
        for i in range(m):
            size=((w+3)//4)*((h+3)//4)*16
            struct.pack_into('<III',head,12,h,w,size)
            struct.pack_into('<I',head,28,1)
            import io
            img=Image.open(io.BytesIO(head+b[offset:offset+size]))
            assert img.getchannel('A').getextrema()==(0,0)
            offset+=size
            w,h=max(1,w//2),max(1,h//2)
            levels+=1
        assert offset==len(b)
        files+=1
    print(n,'mesh sections',files,'DDS',levels,'levels')
if __name__=='__main__':compare() if 'compare' in sys.argv else validate()
