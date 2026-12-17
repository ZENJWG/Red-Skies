"""Surface and mesh builder for local Red Skies world assets."""
from build_model_details import *
import sys, pickle, collections, math
from PIL import Image
from scipy import ndimage as nd
release=ROOT/'out/build/release'
tex=release/'textures'
work=ROOT/'out/StrataCache'
out=ROOT/'out/Strata'
maps=out/'textures/replacement/_rs'
mesh=out/'meshes/replacement/ModelDetails'
for d in (maps,mesh,work): d.mkdir(exist_ok=True,parents=True)
names=collections.defaultdict(set)
for line in (tex/'dumps/names.txt').read_text(encoding='utf-8-sig').splitlines():
    k,_,s=line.partition('\t')
    if s:names[Path(k).stem].add(Path(s).stem.lower())
world=sorted((tex/'dumps/world').glob('*.png'))
byname=collections.defaultdict(set)
for path in world:
    for name in names[path.stem]:byname[name].add(path.stem)
def collect():
    entries={}
    cache={}
    seen=set()
    rx=re.compile(rb'(?:.\0\0\0[\w\-!~. ]+\.(?:tga|dds)\0)+$',re.I|re.S)
    for path,data in bundles(ROOT/'assets'):
        for name,raw in models(data,False):
            if re.search(r'camera\d+\.x|^default|emptymodel|^ui_|_sky(?:morning|storm|_twilight)|_redsky|_surf_|_lava\.|lightcone|fireball|emitter|cloud|_blurred',name):continue
            import hashlib
            h=(name,hashlib.sha1(raw).digest())
            if h in seen:continue
            seen.add(h)
            for mat,v,q in sections(raw,False,name in ('landingstrip.x','debris_glass.x')):
                pos=v.ctypes.data-np.frombuffer(raw,'u1').ctypes.data
                match=rx.search(raw[max(0,pos-512):pos-2])
                diffuse=match[0][4:].split(b'\0')[0][:-4].lower().decode() if match else mat
                scale=float(np.frombuffer(raw,'<f4',1,pos+len(v)*32)[0])
                lo,hi=q.min(),q.max()
                v=v[lo:hi+1]
                q=q-lo
                sig=(v[:,:4].tobytes(),q.tobytes())
                if sig not in cache:cache[sig]=draw_key(v,q)
                key=cache[sig]
                uv=v[:,4].copy().view('<i2').reshape(-1,2)
                if key not in entries: entries[key]=[v.copy(),q,set(),set(),scale,True,mat]
                a=entries[key]
                a[2].add(name)
                a[3].add(diffuse)
                a[5]&=np.array_equal(v[:,4],a[0][:,4]) and scale==a[4] and 0<scale<20
    with (work/'source.pkl').open('wb') as fp:pickle.dump(entries,fp)
    print(len(entries),sum(a[5] and len(a[3])==1 for a in entries.values()))
    print(Counter(m for a in entries.values() for m in a[3] if m not in byname).most_common(24))
    print([(k,len(v)) for k,v in byname.items() if len(v)>1][:30])
    print([(list(a[2])[0],a[3],a[6]) for a in entries.values() if a[6] in MATERIALS][:12])
def sources():
    with (work/'source.pkl').open('rb') as fp:return pickle.load(fp)
if __name__=='__main__' and 'collect' in sys.argv:collect()
sys.path.insert(0,str(ROOT/'out/encoder'))
import ispc_texcomp as bc
def encode(im):
    w,h=im.size
    enc=bc.BC7EncSettings([False,False,True,True],[2]*8,True,0,0,0,0,2,4)
    sz=lambda w,h:((w+3)//4)*((h+3)//4)*16
    head=[124,0xa1007,h,w,sz(w,h),0,max(w,h).bit_length()]+[0]*11+[32,4,0x30315844]+[0]*5+[0x401008,0,0,0,0,98,3,0,1,0]
    buf=bytearray(b'DDS '+struct.pack('<36I',*head))
    while True:
        data=np.asarray(im)
        if w%4 or h%4:data=np.pad(data,((0,-h%4),(0,-w%4),(0,0)),mode='edge')
        b=bytearray(bc.compress_blocks_bc7(bc.RGBASurface(data.tobytes(),data.shape[1],data.shape[0]),enc))
        # BC7 mode 6 shares its two endpoint parity bits across RGBA.
        # Force exact black in the unused channel, also for rotated blocks.
        a=np.frombuffer(b,'<u8').reshape(-1,2)
        x=a[:,0]
        mask=(x&127)==64
        x[mask]&=(1<<49)-1
        a[mask,1]&=0xfffffffffffffffe
        valid=mask.copy()
        for mode,bits,abits in ((4,5,6),(5,7,8)):
            which=(x&((2<<mode)-1))==(1<<mode)
            valid|=which
            rot=(x>>(mode+1))&3
            for k in range(4):
                shift=8+2*bits*((k-1)%4)
                clear=((1<<(2*(bits if k else abits)))-1)<<shift
                x[which&(rot==k)]&=0xffffffffffffffff&~clear
                if clear>>64:a[which&(rot==k),1]&=0xffffffffffffffff&~(clear>>64)
        assert valid.all() and len(b)==sz(w,h)
        buf.extend(b)
        if max(w,h)==1:return buf
        w,h=max(1,w//2),max(1,h//2)
        im=im.resize((w,h),Image.Resampling.BOX)
rules=[
('neutral',r'default|sky(?:night|morning|storm|sunny|_twilight)|redsky|_lm$|stormyday|_moon|_cloud|neon|_glow|_mask|grime|smoke|lightbulb|^red_color|^lava|_lava|_pool'),
('rock',r'mesa|cliff|valcano|rubble|volcano|landform|rock|^512x512_18b'),
('ground',r'terrain|_shore|_dirt|grass|^512x512_64e|berm'),
('masonry',r'stone|_stn|brk|brick|_head|temple|pillar|statue|stairs|adobe|concrete|_con\d|_con_|_asp|street|shingles|roof|_tile'),
('glass',r'_win|glass|_bottle|canopy|pool|water!'),
('print',r'logo|sgn_|sign|decal|_map$|paper|magazine|pin_up|_text$|stripe'),
('wood',r'crate|_wood|wood\d|shack|basket|bridge|_ties|table|_floor'),
('soft',r'cloth|flag|fabric|canvas|parachute|gasbag|rope|tire|leaves|vines|character|^char_|pilot|paratroop|seagull|chicken'),
('facade',r'_fac|_fc\d|_bld|ghostown|_door|_wall|aberdeen'),
('mixed',r'detail_o|detail_obj|sheet|^256x256_e0d'),
('paint',r'.')]
# roughness, target normal XY RMS, fine-scale roughness variation
props=dict(neutral=(1,0,0),rock=(.837,.31,.095),ground=(.87,.226,.085),
 masonry=(.786,.236,.091),glass=(.32,.043,.035),print=(.61,.047,.036),
 wood=(.716,.184,.084),soft=(.826,.121,.060),facade=(.674,.143,.083),
 mixed=(.73,.166,.08),paint=(.502,.105,.078))
def shape_profile():
    profiles=collections.defaultdict(list)
    for v,q,aliases,materials,scale,ok,last in sources().values():
        f=triangles(q)
        if not len(f):continue
        a,b=f[:,0],f[:,1]
        n=unpack(v[:,3])
        bend=np.linalg.norm(n[a]-n[b],axis=1).mean()
        uv=v[:,4].copy().view('<i2').reshape(-1,2)*scale
        for m in materials:
            profiles[m].append((len(f),bend,np.ptp(uv,axis=0).max()))
    return {m:(len(rows),*np.average(np.array(rows)[:,1:],axis=0,weights=np.sqrt(np.array(rows)[:,0]))) for m,rows in profiles.items()}
def layer(a,r):
    # low-pass using a reduced resolution for broad kernels
    if r<1.5:return nd.gaussian_filter(a,r,mode=edge,truncate=2.7)
    h,w=a.shape
    small=(max(1,round(w/r)),max(1,round(h/r)))
    v=np.asarray(Image.fromarray(a).resize(small,Image.Resampling.BILINEAR))
    return np.asarray(Image.fromarray(nd.gaussian_filter(v,.85,mode=edge)).resize((w,h),Image.Resampling.BILINEAR))
def build_map(task):
    global edge
    path,profile,prior=task
    key=path.stem
    label=min(names[key],default=key)
    if key.endswith('_P8') and not names[key]:return (key,label,'excluded P8')
    kind=next(k for k,rx in rules if re.search(rx,label))
    rough,gain,variation=props[kind]
    count,bend,repeat=profile
    natural=kind in ('rock','ground','masonry','wood')
    tile=natural or (count and repeat>2.3)
    edge='wrap' if tile else 'reflect'
    # Preserve existing material calibration only within class-appropriate bounds.
    if prior and kind in ('paint','mixed','facade','soft'):
        rough+=np.clip(float(prior['applied_rough_mean'])-rough,-.12,.12)*.45
    if count:
        gain*=1.-min(.18,bend*.28)
        if kind=='rock':gain*=.89
    src=Image.open(path).convert('RGBA')
    w,h=src.size
    rgba=np.zeros((h,w,4),'u1')
    if not gain:
        rgba[:,:,:3]=[128,128,255]
    else:
        scale=np.clip(max(w,h)/768,.72,3.5)
        y=np.asarray(src.convert('L'),np.float32)/255
        alpha=np.asarray(src.getchannel('A'))
        mask=np.ones_like(y)
        if np.min(alpha)<12 and np.max(alpha)>230 and not natural:
            mask=nd.minimum_filter((alpha>25).astype('f'),size=5)
        lum=np.log(.19+y)
        low=layer(lum,14*scale)
        mid=layer(lum,3.5*scale)
        fine=layer(lum,.86*scale)
        resid=fine-mid
        wide=mid-low
        # Dampen highlights, colored paint edges and broad baked shadows.
        color=np.asarray(src.convert('HSV').getchannel('S'),np.float32)/255
        sat=np.abs(color-layer(color,2.2*scale))
        gate=mask/(1+(1.8 if natural else 6)*sat+(1 if natural else 4)*np.abs(resid))
        grain=lum-fine
        lowrel=np.tanh(wide/(.18 if natural else .24))
        detail=(.34*grain+resid+(.28 if natural else .125)*lowrel)*gate
        def slope(axis):
            return (nd.sobel(detail,axis,mode=edge)/8+(.23 if natural else .08)*nd.sobel(grain,axis,mode=edge)/8*gate)
        x,z=-slope(1),slope(0)
        power=x*x+z*z
        factor=min(15 if natural else 6,gain/max(.005,float(np.sqrt(power.mean()))))
        strength=mask*factor/np.sqrt(1+power*(factor/(.74 if natural else .5))**2)
        rgba[:,:,0]=np.rint(127.5+127.5*x*strength)
        rgba[:,:,1]=np.rint(127.5+127.5*z*strength)
        texture=layer(np.abs(grain)+.48*np.abs(resid),2*scale)
        local=np.tanh(9*texture)-.26-.52*lowrel-.4*np.tanh(resid*6)
        r=rough+variation*local*gate
        if kind=='facade':r-=.14*np.clip((.3-y)*5,0,1)*np.clip(1-10*texture,0,1)
        rgba[:,:,2]=np.rint(np.clip(r,.18,.987)*255)
        # Coarser part of the same frequency decomposition drives vertices.
        field=layer((.77*lowrel+.23*np.tanh(5*resid))*gate,2*scale)
        size=min(1,384/max(w,h))
        guide=Image.fromarray(field).resize((max(2,round(w*size)),max(2,round(h*size))),Image.Resampling.BILINEAR)
        np.save(work/(key+'.npy'),np.asarray(guide,'f'))
    dest=maps/(key+'_rs.dds')
    dest.write_bytes(encode(Image.fromarray(rgba)))
    decoded=np.asarray(Image.open(dest))
    assert not decoded[:,:,3].any()
    delta=decoded[:,:,:3].astype('f')-rgba[:,:,:3]
    return key,label,kind,w,h,count,round(bend,4),round(repeat,3),round(float(decoded[:,:,2].mean()/255),4),round(float(np.sqrt(np.mean(np.sum((decoded[:,:,:2].astype('f')/127.5-1)**2,axis=2)))),4),round(float(np.sqrt((delta*delta).mean())),3),int(decoded[:,:,3].max()),prior.get('class','')
def materials():
    from multiprocessing import Pool
    profile=shape_profile()
    with open(tex/'replacement/_rs/materials_report.csv',encoding='utf-8-sig') as fp:priors={r['texture']:r for r in csv.DictReader(fp)}
    jobs=[(p,profile.get(min(names[p.stem],default=''),(0,0,0)),priors.get(p.stem,{})) for p in sorted(world,key=lambda p:-p.stat().st_size)]
    with Pool(5) as pool,open(out/'surfaces.csv','w',newline='') as fp:
        wr=csv.writer(fp)
        wr.writerow('key,name,profile,width,height,sections,normal_turn,uv_span,roughness_mean,normal_xy_rms,bc7_rgb_rmse_255,alpha_max,prior_class'.split(','))
        for i,row in enumerate(pool.imap_unordered(build_map,jobs)):
            wr.writerow(row)
            if i%20==0:print(i,row[:3],flush=True);fp.flush()
if __name__=='__main__' and 'materials' in sys.argv:materials()

from functools import lru_cache
from build_rock_pack import relief
def baseline():
    folder=release/'meshes/replacement'
    b=(folder/'ModelDetails/ModelDetails.rsp').read_bytes()
    ret={}
    for i in range(struct.unpack_from('<I',b,4)[0]):
        key,count,pos,size=struct.unpack_from('<QIII',b,8+20*i)
        ret[f'{count}_{key:016x}']=b[pos:pos+size]
    rocks=set()
    for path in (folder/'RockFormations').rglob('*.rsm'):
        rocks.add(path.stem)
        ret[path.stem]=path.read_bytes()
    return ret,rocks
@lru_cache(maxsize=48)
def guide(key):
    g=np.load(work/(key+'.npy'))
    return np.stack([g,nd.gaussian_filter(g,2,mode='wrap'),nd.gaussian_filter(g,6,mode='wrap')])
def height(key,uv,foot):
    g=guide(key)
    h,w=g.shape[1:]
    lod=np.clip(np.log2(np.maximum(1,foot*.15)),0,2)
    return nd.map_coordinates(g,[lod,(uv[:,1]*h-.5)%h,(uv[:,0]*w-.5)%w],mode='grid-wrap',order=1)
def bend_mesh(key,entry,blob,terrain):
    v,q,aliases,mats,scale,ok,last=entry
    name=min(aliases)
    mat=min(mats)
    kind=next(k for k,rx in rules if re.search(rx,mat))
    texkey=min(byname[mat]) if ok and len(mats)==1 and len(byname[mat])==1 and kind not in ('neutral','glass','print') else None
    if blob:
        _,base,nv,nidx=struct.unpack_from('<4sIII',blob)
        assert base==len(v)
        vert=np.frombuffer(blob,'<u4',nv*4,16).reshape(-1,4)
        parents=np.frombuffer(blob,'<u2',2*(nv-base),16+16*nv).reshape(-1,2).astype(int)
        f=np.frombuffer(blob,'<u2',nidx,len(blob)-2*nidx).reshape(-1,3).astype(int)
    else:
        vert=v
        base=nv=len(v)
        parents=np.empty((0,2),int)
        f=triangles(q)
    p=vert[:,:3].view('<f4').astype(float)
    n=unpack(vert[:,3])
    prev=len(f)
    effect=re.search('prop_disc|glass|glow|_blur|lightcone|smoke|_flare|_dmg|_logo|damage_small|decal',mat)
    if not prev or effect or kind in ('neutral','glass','print') or not np.isfinite(p).all():
        return blob,prev,prev,'preserved',0
    rock=terrain or kind=='rock' and re.search('rock|cliff|island|mesa|landform|arch|volcano|valcano|mound|stalag|rubble',name)
    span=np.ptp(p,axis=0).max()
    if span<1.e-6:return blob,prev,prev,'preserved',0
    uv=np.empty((nv,2),int)
    uv[:base]=v[:,4].copy().view('<i2').reshape(-1,2)
    if texkey:
        for i,(a,b) in enumerate(parents,base):uv[i]=(uv[a]+uv[b])*.5
    total=0
    used=False
    for step in range(2 if rock and prev<12000 else 1):
        e,ids,cnt=np.unique(np.sort(f[:,[[0,1],[1,2],[2,0]]].reshape(-1,2),axis=1),axis=0,return_inverse=True,return_counts=True)
        ids=ids.ravel()
        a,b=e.T
        d=p[b]-p[a]
        length=np.linalg.norm(d,axis=1)
        normal=unit(n[a]+n[b])
        turn=np.linalg.norm(n[a]-n[b],axis=1)
        eligible=(cnt==2)&(length>span*.0004)&(turn<1.38)
        if not eligible.any():break
        # Do not pull split vertices apart or move a material boundary.
        # Subdivide only interior edges. Ignore painted relief on repeated UVs
        # whose frequency would alias across the edge.
        mid=(p[a]+p[b])*.5
        tangent=((d*n[b]).sum(1)[:,None]*n[b]-(d*n[a]).sum(1)[:,None]*n[a])*.125
        tangent*=np.minimum(.78,(.068 if rock else .049)*length/np.maximum(np.linalg.norm(tangent,axis=1),1.e-12))[:,None]
        field=np.zeros(len(e))
        if texkey:
            g=guide(texkey)
            uvm=np.trunc((uv[a]+uv[b])*.5)
            foot=np.linalg.norm((uv[b]-uv[a])*scale*g.shape[:0:-1],axis=1)
            h=height(texkey,uvm*scale,foot)
            side=(height(texkey,uv[a]*scale,foot)+height(texkey,uv[b]*scale,foot))*.5
            field=np.tanh(3.4*(h-side))*np.clip(foot*.32,0,1)*np.clip(1.6-foot/110,0,1)
        if rock:
            median=np.median(length[eligible])
            steep=np.sqrt(np.maximum(0,1-normal[:,1]**2))
            signal=relief(mid,name,median*2.7,steep)
            level=(.48+.52*steep) if not re.search('rock|stalag',name) else 1
            disp=np.clip(.31*field+.245*signal,-.33,.33)*np.minimum(.82*length,span*.046)*level
            if name.startswith('sh_') and 'rock' not in name:disp*=np.clip((mid[:,1]-1.)/8,0,1)
            delta=.79*tangent+disp[:,None]*normal
            budget=.59 if not step else .27
        else:
            amount={'masonry':.061,'wood':.045,'ground':.065,'rock':.072,'facade':.044,'mixed':.032,'soft':.023}.get(kind,.021)
            if category(name)=='Characters':amount*=.5
            amp=np.minimum(length*.8,span*(.14 if amount>.035 else .064))
            delta=tangent+normal*(amount*amp*field)[:,None]
            budget=.29 if amount>.035 else .19
        score=np.linalg.norm(delta,axis=1)
        score[~eligible]=0
        limit=min(int(np.ceil(len(e)*budget)),65535-len(p),(1048576-f.size)//6)
        if limit<=0:break
        choose=score>np.maximum(span*(.00013 if rock else .00021),length*(.004 if rock else .006))
        if choose.sum()>limit:choose[np.argsort(score)[:-limit]]=False
        if not choose.any():break
        old=len(p)
        p,n,f,added=split_selected(p,n,f,e,ids,choose)
        parents=np.vstack([parents,added])
        if texkey:
            uv=np.vstack([uv,uvm[choose].astype(int)])
            used|=bool((np.abs(field[choose])>.01).any())
        off=np.zeros_like(p)
        off[old:]=delta[choose]
        fn=face_normals(p,f)
        area=(fn*fn).sum(1)
        for i in range(12):
            now=face_normals(p+off,f)
            dot=(now*fn).sum(1)
            fail=(area>1.e-21)&((dot<.55*area)|(dot<(.71 if rock else .89)*np.sqrt((now*now).sum(1)*area)))
            if not fail.any():break
            off[np.unique(f[fail])]*=.48 if i<9 else 0
        else:return blob,prev,prev,'preserved',0
        # Update shading by the angle change, respecting original split normals.
        diff=unit(now)-unit(fn)
        sign=np.sign(np.sum(fn*n[f].mean(1),axis=1))
        weight=np.sqrt(np.sqrt(area))
        change=np.zeros_like(n)
        for j in f.T:np.add.at(change,j,diff*(weight*sign)[:,None])
        denom=np.bincount(f.ravel(),weights=np.repeat(weight,3),minlength=len(p))
        factor=np.full(len(p),.88)
        if not rock:factor[:old]=.46
        factor[np.unique(e[cnt!=2])]=0
        n=unit(n+change*(factor/np.maximum(denom,1.e-14))[:,None])
        p+=off
        total+=np.count_nonzero(np.linalg.norm(off,axis=1)>span*.00001)
    if not total:return blob,prev,prev,'preserved',0
    assert np.isfinite(p).all() and np.isfinite(n).all() and (parents.max(axis=1)<np.arange(base,len(p))).all()
    xyz=np.column_stack((p.astype('<f4').view('<u4'),pack(n)))
    data=struct.pack('<4sIII',b'RSM1',base,len(p),f.size)+xyz.tobytes()+parents.astype('<u2').tobytes()+f.astype('<u2').tobytes()
    return data,prev,len(f),'texture + shape' if used else 'shape',total
def geometry():
    original,rocks=baseline()
    src=sources()
    assert not original.keys()-src.keys()
    buf=bytearray()
    idx=[]
    with open(out/'geometry.csv','w',newline='') as fp:
        wr=csv.writer(fp)
        wr.writerow('key,models,category,base_material,original,previous,final,pass,displaced'.split(','))
        for i,(k,entry) in enumerate(sorted(src.items())):
            if i%500==0:print(i,flush=True)
            blob,prev,after,mode,total=bend_mesh(k,entry,original.get(k),k in rocks)
            if blob:
                idx.append((int(k.split('_')[1],16),int(k.split('_')[0]),len(buf),len(blob)))
                buf.extend(blob)
            else:mode='original'
            wr.writerow([k,' | '.join(sorted(entry[2])),'Terrain' if k in rocks else category(min(entry[2])),' | '.join(sorted(entry[3])),len(triangles(entry[1])),prev,after,mode,total])
    with open(mesh/'ModelDetails.rsp','wb') as fp:
        fp.write(struct.pack('<4sI',b'RSP1',len(idx)))
        for key,count,pos,size in idx:fp.write(struct.pack('<QIII',key,count,pos+8+20*len(idx),size))
        fp.write(buf)
    print(len(idx),len(buf))
if __name__=='__main__' and 'geometry' in sys.argv:geometry()
