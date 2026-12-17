from strata import *
from numba import njit
from PIL import ImageDraw, ImageFont
@njit
def raster(img,depth,p,n,uv,faces,diff,mat):
    H,W=depth.shape
    for a,b,c in faces:
        u=p[b]-p[a];v=p[c]-p[a]
        det=u[0]*v[1]-u[1]*v[0]
        if abs(det)<1e-6:continue
        t=uv[b]-uv[a];s=uv[c]-uv[a]
        ts=t[0]*s[1]-s[0]*t[1]
        tg=u*s[1]-v*t[1]
        bt=v*t[0]-u*s[0]
        if ts<0:tg=-tg;bt=-bt
        tg/=max(1.e-9,np.linalg.norm(tg))
        bt/=max(1.e-9,np.linalg.norm(bt))
        for y in range(max(0,int(min(p[a,1],p[b,1],p[c,1]))),min(H,1+int(max(p[a,1],p[b,1],p[c,1])))):
            for x in range(max(0,int(min(p[a,0],p[b,0],p[c,0]))),min(W,1+int(max(p[a,0],p[b,0],p[c,0])))):
                j=((x-p[a,0])*v[1]-(y-p[a,1])*v[0])/det
                k=((y-p[a,1])*u[0]-(x-p[a,0])*u[1])/det
                if min(j,k,1-j-k)<-1e-6:continue
                z=p[a,2]+u[2]*j+v[2]*k
                if z<=depth[y,x]:continue
                depth[y,x]=z
                i=(1-j-k)
                tx=int(((uv[a,0]+t[0]*j+s[0]*k)%1)*diff.shape[1])
                ty=int(((uv[a,1]+t[1]*j+s[1]*k)%1)*diff.shape[0])
                amp=0.
                norm=n[a]*i+n[b]*j+n[c]*k
                if mat.size>4:
                    r,g,h=mat[ty,tx,:3]
                    norm+=.86*((r/127.5-1)*tg-(g/127.5-1)*bt)
                    amp=1-h/255
                norm/=max(1.e-8,np.linalg.norm(norm))
                intensity=max(0,-.54*norm[0]-.69*norm[1]+.48*norm[2])
                spec=amp**2*max(0,-.315*norm[0]-.4*norm[1]+.86*norm[2])**16
                for ch in range(3):
                    img[y,x,ch]=min(255,diff[ty,tx,ch]*(.60+.76*intensity)+spec*105)
def readpack():
    pack=(mesh/'ModelDetails.rsp').read_bytes()
    for i in range(struct.unpack_from('<I',pack,4)[0]):
        h,c,o,l=struct.unpack_from('<QIII',pack,8+i*20)
        yield f'{c}_{h:016x}',pack[o:o+l]
def extract(v,q,sc,blob):
    if blob:
        _,base,nv,ni=struct.unpack_from('<4sIII',blob)
        vert=np.frombuffer(blob,'<u4',nv*4,16).reshape(-1,4)
        parents=np.frombuffer(blob,'<u2',2*(nv-base),16+16*nv).reshape(-1,2).astype(int)
        f=np.frombuffer(blob,'<u2',ni,len(blob)-2*ni).reshape(-1,3).astype(int)
    else:vert=v;parents=[];f=triangles(q)
    uv=np.zeros((len(vert),2),int)
    uv[:len(v)]=v[:,4].copy().view('<i2').reshape(-1,2)
    for i,(a,b) in enumerate(parents,len(v)):uv[i]=(uv[a]+uv[b])*.5
    return vert[:,:3].view('<f4').astype(float),unpack(vert[:,3]),uv*sc,f.astype(int)
def render():
    src=sources()
    pack=dict(readpack())
    W,H=960,460
    sheet=Image.new('RGB',(2*W,3*(H+54)),(14,22,32))
    dr=ImageDraw.Draw(sheet)
    font=ImageFont.truetype('C:/Windows/Fonts/segoeuib.ttf',25)
    for row,(model,a,b) in enumerate([('az_block_mesa_a.x',.65,.30),('mp_stalagmite_a.x',.78,.28),('az_pillar_b.x',.4,.19)]):
        R=np.array([[math.cos(a),0,-math.sin(a)],[0,1,0],[math.sin(a),0,math.cos(a)]])@np.array([[1,0,0],[0,-math.cos(b),math.sin(b)],[0,math.sin(b),math.cos(b)]])
        sel=[k for k,x in src.items() if model in x[2] and min(x[3]) in byname]
        pp=np.vstack([src[k][0][:,:3].view('<f4') for k in sel])@R
        center=(pp.min(0)+pp.max(0))*.5
        mag=.92*min(W/np.ptp(pp[:,0]),H/np.ptp(pp[:,1]))
        for col in range(2):
            im=np.full((H*2,W*2,3),[36,48,61],np.uint8)
            depth=np.full(im.shape[:2],-np.inf)
            count=0
            for k in sel:
                v,q,aliases,mats,sc,ok,last=src[k]
                key=min(byname[min(mats)])
                p,n,uv,f=extract(v,q,sc,pack.get(k) if col else None)
                d=np.asarray(Image.open(tex/'dumps/world'/(key+'.png')).convert('RGB'))
                m=np.asarray(Image.open(maps/(key+'_rs.dds'))) if col else np.zeros((1,1,4),'u1')
                raster(im,depth,(p@R-center)*mag*2+[W,H,0],n@R,uv,f,d,m)
                count+=len(f)
            x,y=col*W,row*(H+54)
            dr.text((x+16,y+9),f"{model}    /    {['Original','Strata'][col]}    /    {count:,} triangles",font=font,fill=['#dde8ee','#82d9cb'][col])
            sheet.paste(Image.fromarray(im).resize((W-3,H),Image.Resampling.LANCZOS),(x,y+54))
    sheet.save(out/'Terrain preview.png')
if __name__=='__main__':render()
