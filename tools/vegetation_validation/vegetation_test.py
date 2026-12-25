"""The vegetation without the game: builds vegetation_test.cpp with the game's own vegetation.cpp and shaders, runs made
up scenes on the GPU under the D3D12 debug layer, times them and makes pictures.
  python vegetation_test.py <out folder> [scene ...] [name=value ...] [--size WxH] [--debug 0|1|2]
Scenes: island, meadow, close, sunset, jungle, desert, rock, high, fly, blast, plane, shoal. The ground's textures are the
game's own, from the release's replacement folder (RS_TEXTURES another)."""
import glob, os, re, subprocess, sys
import check_shaders as c
R = c.R
a = sys.argv[1:]
size, debug, tag = '1706x960', '1', ''
for o in ('--size', '--debug', '--tag'):
    if o in a:
        i = a.index(o); v = a[i + 1]; del a[i:i + 2]
        if o == '--size': size = v
        elif o == '--debug': debug = v
        else: tag = v
out = os.path.abspath(a[0]); opts = [x for x in a[1:] if '=' in x]; scenes = [x for x in a[1:] if '=' not in x] or ['island', 'meadow', 'close', 'jungle', 'desert', 'rock']
os.makedirs(os.path.join(out, 'dxil'), exist_ok=True)
s = c.sources()
gen = '#pragma once\nnamespace gpu::vegetation::hlsl {\n' + ''.join(
    f'inline constexpr const char* {n} =\n' + '\n'.join(f'R"HLSL({t[i:i + 12000]})HLSL"' for i in range(0, len(t), 12000)) + ';\n' for n, t in s.items()) + '}\n'
g = os.path.join(out, 'vegetation_shaders.gen.h')
if not os.path.exists(g) or open(g).read() != gen: open(g, 'w', newline='\n').write(gen)
noise = c.raw('shaders.cpp', 'kGroundNoiseHlsl')
open(os.path.join(out, 'noise.hlsl'), 'w', newline='\n').write(noise)
from PIL import Image
tex = os.environ.get('RS_TEXTURES', os.path.join(R, 'out/build/release/textures/replacement/_local'))
for k in ('683ce366677e5931', 'c4f37ea23b56b95e', '90e2f2723a5a751c', '83cd7ae6daa951fc', 'a382d449fc42c7c6'):
    o = os.path.join(out, k + '.rgba')
    if os.path.exists(o): continue
    im = Image.open(glob.glob(os.path.join(tex, '*' + k + '*.dds'))[0]).convert('RGB')
    im.thumbnail((1024, 1024)); im = im.convert('RGBA')
    open(o, 'wb').write(im.width.to_bytes(4, 'little') + im.height.to_bytes(4, 'little') + im.tobytes())
exe = os.path.join(out, 'vegetation_test.exe')
gpu = os.path.join(R, 'sdk/runtime/gpu')
srcs = [os.path.join(R, 'tools/vegetation_validation/vegetation_test.cpp'), os.path.join(gpu, 'vegetation.cpp')]
deps = srcs + [os.path.join(gpu, 'vegetation.h'), g]
if not os.path.exists(exe) or any(os.path.getmtime(d) > os.path.getmtime(exe) for d in deps):
    vs = subprocess.run([os.path.join(os.environ['ProgramFiles(x86)'], 'Microsoft Visual Studio/Installer/vswhere.exe'), '-latest', '-property', 'installationPath'], capture_output=True, text=True).stdout.strip()
    bat = os.path.join(out, 'mk.bat')
    open(bat, 'w').write(f'@call "{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul\n@cd /d "{out}"\n@cl /nologo /std:c++20 /O2 /EHsc /MP /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /I"{out}" ' + ' '.join(f'"{x}"' for x in srcs) + ' /Fe:vegetation_test.exe d3d12.lib dxgi.lib d3dcompiler.lib dxguid.lib\n')
    r = subprocess.run(['cmd', '/c', bat], capture_output=True, text=True)
    if r.returncode: print('\n'.join(x[-220:] for x in r.stdout.splitlines() if 'error' in x)[:4000]); sys.exit(1)
env = dict(os.environ, RS_DXC=os.environ.get('RS_DXC', c.DXC), RS_DXC_NEW=c.DXC_NEW)
w, h = map(int, size.split('x'))
bad = 0
for n in scenes:
    for f in glob.glob(os.path.join(out, n + '*.raw')): os.remove(f)
    r = subprocess.run([exe, out, n, str(w), str(h), debug] + opts, capture_output=True, text=True, env=env)
    print(r.stdout.strip(), '' if r.returncode == 0 else f'EXIT {r.returncode}')
    bad += r.returncode != 0
    for f in glob.glob(os.path.join(out, n + '*.raw')):
        Image.frombytes('RGBA', (w, h), open(f, 'rb').read()).convert('RGB').save(f[:-4] + tag + '.png')
sys.exit(bad != 0)
