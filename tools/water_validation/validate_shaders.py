#!/usr/bin/env python3
"""Extract embedded HLSL and optionally compile all entry points with DXC.
From the project root: python tools/water_validation/validate_shaders.py --dxc path/to/dxc.exe
With --extract-only, checks entry-point presence and balanced delimiters (not a compiler).
"""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--dxc', default=shutil.which('dxc'))
parser.add_argument('--extract-only', action='store_true')
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
source = (root / 'sdk/runtime/gpu/modern_water.cpp').read_text()
entries = {'kSimHlsl': [(n, 'cs_6_0') for n in ('csinit','cstime','csffth','csfftv','csassemble','csflow','cscoast')],
           'kDrawHlsl': [(n,'vs_6_0') for n in ('vs','vsswash','vsspray')] + [(n,'ps_6_0') for n in ('ps','psswash','psspray')],
           'kReflectHlsl': [('vs','vs_6_5'),('ps','ps_6_5')]}
if not args.extract_only and not args.dxc:
    parser.error('DXC executable not found; provide --dxc or use --extract-only for structural checks only.')
with tempfile.TemporaryDirectory() as tmp:
    for key, functions in entries.items():
        raw = re.search(r'const char\* '+key+r'\s*=\s*R"\((.*?)\)";', source, re.S).group(1)
        raw = re.sub(r'\)"\s*"([^"\n]*)"\s*R"\(', r'\1', raw)
        code = re.sub(r'//[^\n]*|/\*.*?\*/', '', raw, flags=re.S)
        stack = []
        for ch in code:
            if ch in '({[':
                stack.append(ch)
            elif ch in ')}]':
                assert stack and stack.pop() == {')':'(', '}':'{', ']':'['}[ch], (key, ch)
        assert not stack, key
        hlsl = Path(tmp)/f'{key}.hlsl'
        hlsl.write_text(raw)
        for entry, target in functions:
            assert re.search(r'\b'+entry+r'\s*\(', code), (key,entry)
            if not args.extract_only:
                subprocess.run([args.dxc, '-T', target, '-E', entry, '-HV', '2021', '-O3', str(hlsl), '-Fo', str(Path(tmp)/f'{key}_{entry}.dxil')], check=True)
            print(f'{key}:{entry} ({target}) '+('structure OK' if args.extract_only else 'compiled'))
print('NOTE: extraction and structure checks are not shader compilation.' if args.extract_only else 'All listed shader entry points compiled. Runtime validation still required.')
