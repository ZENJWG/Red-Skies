"""Compiles every entry point of the vegetation's shaders with DXC, as the game does at run time, without starting the
game. The files and their order come from cmake/VegetationShaders.cmake.  python check_shaders.py [entry]"""
import os, re, subprocess, sys, tempfile
R = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
G = os.path.join(R, 'sdk/runtime/gpu')
DXC = os.path.join(R, 'vendor/nvflow/dxc/bin/x64/dxc.exe')
# the work graph (Shader Model 6.8) needs a newer one, as the game ships: the Windows SDK's
DXC_NEW = 'C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/dxc.exe'

def sources():
    t = open(os.path.join(R, 'cmake/VegetationShaders.cmake')).read()
    return {n: ''.join(open(os.path.join(G, 'shaders/vegetation', f + '.hlsl')).read() for f in fs.split(','))
            for n, fs in re.findall(r'"(k\w+)=([\w,]+)"', t)}

def raw(path, name):
    s = open(os.path.join(G, path), encoding='utf-8').read()
    return re.search(r'\b' + name + r'\s*=\s*R"\((.*?)\)"', s, re.S).group(1)

MESH = ['kNear', 'kMedium', 'kFar', 'kMossLeaf', 'kFlower', 'kFern', 'kShrub', 'kIvy', 'kReed']

def jobs():
    s = sources()
    base = '#define WAKE_ROWS 73\n' + s['kHead'] + raw('airflow.h', 'kKernelHlsl') + raw('airflow.h', 'kWakeAtHlsl') + s['kBody']
    J = [('', base + s['kCompute'], e, 'cs_6_5') for e in re.findall(r'^void (cs\w+)\(', s['kCompute'], re.M)]
    J.append(('kGraph', base + s['kCompute'] + s['kGraph'], 'vgcull', 'lib_6_8'))
    for m in MESH:
        J.append((m, base + s['kMesh'] + s[m], 'msmain', 'ms_6_5'))
        J.append((m + ' motion', '#define MOTION 1\n' + base + s['kMesh'] + s[m], 'msmain', 'ms_6_5'))
    J.append(('kShell', base + s['kMesh'] + s['kShell'], 'msmain', 'ms_6_5'))
    J.append(('kShellPS', base + s['kShellPS'], 'psshell', 'ps_6_5'))
    J += [('', base + s['kMesh'] + s['kLighting'], e, 'ps_6_5') for e in ('psmain', 'psedge', 'psedgez')]
    J.append(('', '#define MOTION 1\n' + base + s['kMesh'] + s['kLighting'] + s['kMotion'], 'psmotion', 'ps_6_5'))
    g = base + s['kCompute'] + s['kGround']
    J += [('', g, 'vsfull', 'vs_6_5'), ('', g, 'psground', 'ps_6_5')]
    noise = raw('shaders.cpp', 'kGroundNoiseHlsl')
    c = s['kCaptureHead'] + noise + s['kClassify'] + s['kCapture']
    J += [('', c, 'vscapture', 'vs_6_0'), ('', c, 'pscapture', 'ps_6_0')]
    test = ('struct I { float4 p : SV_Position; float3 P : TEXCOORD0; float3 N : TEXCOORD1; };\n'
            'struct O { float4 c : SV_Target0; uint2 m : SV_Target1; };\n'
            'O psterrain(I i) { O o; float3 a = .4; float3 g = vegCover(a,i.P,1); o.c = float4(mossMaterial(a,a,i.P,normalize(i.N),'
            'float3(0,1,0),g.y,float3(0,1,0),0,1,.5,.01),1); o.m = vegMaskOut(a,i.P,o.c.rgb,i.p.z); return o; }\n')
    for k in range(10):
        J.append((f'class {k}', f'#define VEG_CLASS {k}\n' + noise + s['kClassify'] + s['kMossMaterial'] + test, 'psterrain', 'ps_6_0'))
    return J

if __name__ == '__main__':
    bad = n = 0
    for tag, src, e, m in jobs():
        if len(sys.argv) > 1 and sys.argv[1] not in (e, tag): continue
        with tempfile.TemporaryDirectory() as d:
            p = os.path.join(d, 's.hlsl')
            open(p, 'w', newline='\n').write(src)
            r = subprocess.run([DXC_NEW if m.startswith('lib') else DXC, '-nologo', '-HV', '2018', '-T', m, '-E', e, '-Fo', os.path.join(d, 'o'), p], capture_output=True, text=True)
        n += 1
        log = r.stdout + r.stderr
        if r.returncode:
            bad += 1
            print('FAIL', tag, e, m)
            L = log.splitlines()
            print('\n'.join('\n'.join(x[-160:] for x in L[i:i+2]) for i, l in enumerate(L) if 'error' in l)[:1200])
        elif len(sys.argv) > 1 and log: print(log[:3000])
    print(f'{n - bad} of {n} shaders compiled')
    sys.exit(bad != 0)
