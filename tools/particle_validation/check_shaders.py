"""Compiles every entry point of the particle and volume shaders with DXC, as the game does at run time, without
starting the game. The files and their order come from cmake/ParticleShaders.cmake.  python check_shaders.py [entry]"""
import os, re, subprocess, sys, tempfile
R = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
G = os.path.join(R, 'sdk/runtime/gpu')
DXC = os.path.join(R, 'vendor/nvflow/dxc/bin/x64/dxc.exe')

def sources():
    t = open(os.path.join(R, 'cmake/ParticleShaders.cmake')).read()
    out = {}
    for name, files in re.findall(r'"(k\w+)=([\w,]+)"', t):
        out[name] = ''.join(open(os.path.join(G, 'shaders/particles', f + '.hlsl')).read() for f in files.split(','))
    return out

def raw(path, name):
    s = open(os.path.join(G, path), encoding='utf-8').read()
    return re.search(r'\b' + name + r'\s*=\s*R"\((.*?)\)"', s, re.S).group(1)

HEAD = ('#define WAKE_ROWS 73\n#define TRAIL_PTS 8\n#define SDF_NX 128\n#define SDF_NY 48\n#define SDF_NZ 128\n'
        '#define AIR_NX 96\n#define AIR_NY 32\n#define AIR_NZ 96\n#define AIR_CELL 6.0\n')

def modern(defs, part):
    s = sources()
    return HEAD + defs + s['kHead'] + raw('airflow.h', 'kKernelHlsl') + raw('airflow.h', 'kWakeAtHlsl') + s['kBody'] + s[part]

def compile(src, entry, model):
    d = tempfile.mkdtemp()
    p = os.path.join(d, 's.hlsl')
    open(p, 'w', newline='\n').write(src)
    r = subprocess.run([DXC, '-nologo', '-HV', '2018', '-T', model, '-E', entry, '-Fo', os.path.join(d, 'o'), p], capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr

def jobs():
    s = sources()
    J = [('noise', '#define NOISE_N 128\n' + s['kNoise'], 'csnoise', 'cs_6_0')]
    for d in ('', '#define OIT 1\n', '#define MOMENTS 1\n'):
        for e in ('psgpu', 'psquad'): J.append((d.strip()[8:], modern(d, 'kDraw'), e, 'ps_6_0'))
        J.append((d.strip()[8:], modern(d, 'kDraw'), 'vsgpu', 'vs_6_0')); J.append((d.strip()[8:], modern(d, 'kDraw'), 'vsquad', 'vs_6_0'))
    for d in ('#define OIT 1\n#define BINDLESS 1\n', '#define MOMENTS 1\n#define BINDLESS 1\n'):
        J.append(('bindless', modern(d, 'kDraw'), 'psquad', 'ps_6_6'))
    draw = sources()['kDraw']
    for e in re.findall(r'^\w+ (ps\w+)\(', draw, re.M):
        if e not in ('psgpu', 'psquad'): J.append(('', modern('', 'kDraw'), e, 'ps_6_0'))
    for e in re.findall(r'^\w+ (vs\w+)\(', draw, re.M):
        if e not in ('vsgpu', 'vsquad'): J.append(('', modern('', 'kDraw'), e, 'vs_6_0'))
    for e in re.findall(r'^void (cs\w+)\(', s['kSim'], re.M): J.append(('', modern('', 'kSim'), e, 'cs_6_0'))
    J.append(('world', modern('#define WORLD 1\n', 'kSim'), 'cssim', 'cs_6_5'))
    for k in ('kVolume', 'kVolumeDraw', 'kFluid'):
        if k in s:
            # (the fluid is a program of its own: no particle constants)
            for e in re.findall(r'^void (cs\w+)\(', s[k], re.M): J.append((k, s[k] if k == 'kFluid' else modern('', k), e, 'cs_6_0'))
            for e in re.findall(r'^\w+ (ps\w+)\(', s[k], re.M): J.append((k, modern('', k), e, 'ps_6_0'))
            for e in re.findall(r'^\w+ (vs\w+)\(', s[k], re.M): J.append((k, modern('', k), e, 'vs_6_0'))
    return J

if __name__ == '__main__':
    bad = n = 0
    for tag, src, e, m in jobs():
        if len(sys.argv) > 1 and sys.argv[1] not in (e, tag): continue
        c, log = compile(src, e, m); n += 1
        if c: bad += 1; print('FAIL', tag, e, m); print('\n'.join(l for l in log.splitlines() if 'error' in l)[:900])
    print(f'{n - bad} of {n} shaders compiled')
    sys.exit(bad != 0)
