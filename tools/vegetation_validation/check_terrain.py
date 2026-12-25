"""Compile the game's own terrain and tree pixel shaders for every class of ground, without the game.

    python tools/vegetation_validation/check_terrain.py <folder>     what terrain_shaders.exe wrote
"""
import pathlib, subprocess, sys

root = pathlib.Path(__file__).resolve().parents[2]
dxc = root / "vendor/nvflow/dxc/bin/x64/dxc.exe"
bad = 0
files = sorted(pathlib.Path(sys.argv[1]).glob("*.hlsl"))
for f in files:
    r = subprocess.run([str(dxc), "-nologo", "-T", "ps_6_0", "-E", "main", "-HV", "2018", "-Fo", str(f.with_suffix(".dxil")), str(f)],
                       capture_output=True, text=True)
    if r.returncode:
        bad += 1
        print(f.name, r.stderr[:1500])
print(f"{len(files) - bad} of {len(files)} compiled")
sys.exit(bool(bad))
