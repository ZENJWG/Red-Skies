"""The effects volume without the game: compiles its shaders and volume_test.cpp, runs the made up scenes on the GPU
under the D3D12 debug layer and times them.  python volume_test.py <out folder> [scene ...] [--size WxH] [--debug 0|1|2]"""
import os, subprocess, sys
import check_shaders as c
R = c.R
a = sys.argv[1:]
size, debug = '1706x960', '1'
for o in ('--size', '--debug'):
    if o in a:
        i = a.index(o); v = a[i + 1]; del a[i:i + 2]
        if o == '--size': size = v
        else: debug = v
out = os.path.abspath(a[0]); scenes = a[1:] or ['sim', 'sheet', 'blast', 'trail', 'close', 'splash', 'many']
os.makedirs(out, exist_ok=True)
sh = os.path.join(out, 'dxil'); os.makedirs(sh, exist_ok=True)
for tag, src, e, m in c.jobs():
    mine = ('csbegin', 'csemit', 'csargs', 'cssim', 'csfinal', 'cstrailinit', 'cstiles', 'cshzb', 'vsheat', 'psheat', 'vsfull', 'psheatbend')
    if tag not in ('noise', 'kVolume', 'kVolumeDraw', 'kFluid') and not (tag == '' and e in mine): continue
    p = os.path.join(sh, e + '.hlsl'); o = os.path.join(sh, e + '.dxil')
    if os.path.exists(o) and open(p).read() == src: continue
    open(p, 'w', newline='\n').write(src)
    r = subprocess.run([c.DXC, '-nologo', '-HV', '2018', '-T', m, '-E', e, '-Fo', o, p], capture_output=True, text=True)
    if r.returncode: print(r.stdout + r.stderr); sys.exit(1)
vs = subprocess.run([os.path.join(os.environ['ProgramFiles(x86)'], 'Microsoft Visual Studio/Installer/vswhere.exe'), '-latest', '-property', 'installationPath'], capture_output=True, text=True).stdout.strip()
bat = os.path.join(out, 'mk.bat')
gpu = os.path.join(R, 'sdk/runtime/gpu')
srcs = [os.path.join(R, 'tools/particle_validation/volume_test.cpp')] + [os.path.join(gpu, f) for f in ('volume_fx.cpp', 'sparse_fluid.cpp') if os.path.exists(os.path.join(gpu, f))]
open(bat, 'w').write(f'@call "{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul\n@cd /d "{out}"\n@cl /nologo /std:c++20 /O2 /EHsc /MP /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ' + ' '.join(f'"{s}"' for s in srcs) + ' /Fe:volume_test.exe d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib\n')
r = subprocess.run(['cmd', '/c', bat], capture_output=True, text=True)
if r.returncode: print(r.stdout[-4000:]); sys.exit(1)
w, h = size.split('x')
for s in scenes:
    r = subprocess.run([os.path.join(out, 'volume_test.exe'), sh, os.path.join(out, s + '.raw'), w, h, s, debug], capture_output=True, text=True)
    print(r.stdout.strip(), '' if r.returncode == 0 else f'EXIT {r.returncode}')
