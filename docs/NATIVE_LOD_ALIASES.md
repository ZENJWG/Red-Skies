# Reuse existing refined meshes for native LODs

The previous full-detail fix removed Red Skies' own projected-pixel fallback. The original game can still submit another native draw key. Each key represents one material section, not necessarily a complete model: multiple sections with one model name may be separate co-drawn pieces. Do not replace them all with the largest mesh.

## Installation (one-time local build)

1. Build the current checkout with `build.bat`. Keep your installed `meshes/replacement/ModelDetails` and `RockFormations` unchanged. Close the game before creating the aliases.
2. Use Python 3.10+ with NumPy (`python -m pip install numpy` if needed). From the project root, run the following, replacing the ISO path and, if needed, the actual installed replacement folder:

```powershell
python tools/build_native_lod_aliases.py --iso "E:\path\Crimson Skies - High Road To Revenge.iso" --replacement "out\build\release\meshes\replacement"
```

Or use `--assets "path\to\extracted\game"` instead of `--iso`. No full disc extraction is necessary with the ISO option. The tool reads model bundles, not collision meshes, and does not modify the ISO or any RSM/RSP geometry. It writes `NativeLodAliases.rla`, `NativeLodAliases.csv` and `NativeLodInventory.csv` under the chosen replacement folder. If the installed pack is elsewhere, point `--replacement` at it. Keep Custom meshes enabled. The renderer checks the alias file on the existing mesh scan interval; no second rebuild is necessary after alias generation.

## What is mapped

- Explicitly named native LOD levels with the same model family and material, comparable local bounds, no co-occurrence in the same parsed model record and a unique highest-detail existing target.
- Very conservative same-name variants: same material, mutually exclusive model records, comparable bounds, lower original triangle count and a near-exact subset of the target's original positions. These are candidates rather than proof of the title's LOD selection.
- Optional manually reviewed pairs: pass `--pairs pairs.csv` with columns `Source,Target` (full `count_hash` keys). This bypasses automatic name/co-occurrence rules, but still requires source and target model streams, matching materials, bounds, greater target triangle count and an installed compatible RSM. Review such pairs carefully, especially co-drawn parts.

Ambiguous or unsupported draws are not mapped. A zero-mapping report is possible. Coverage depends on the original model bundles and the installed replacement pack. The inventory records original keys, model names and materials so further aliases can be investigated without guessing. Native LODs that are embedded in the same parsed record, use a different material/layout, or have no available high-detail RSM remain unresolved. Do not assume all native LODs have been disabled.

## Runtime

The alias table references one existing full-detail RSM/RSP entry. Aliased draws and the direct full-detail draw share target geometry, mesh revision and DXR identity. There is no distance test or reduced-detail mesh generation. Original high-detail channels are used as a baseline; live per-instance short2 channel differences transfer via exact shared vertex anchors or three weighted nearest anchors. Nonuniform changes are approximated, not a reconstruction of the game's higher-detail dynamic lighting. The mapped vertex channels are cached while unchanged and existing midpoint parents generate the added vertices. GPU upload identities change only when buffer contents change. Explicit OBJ source edits still win. Original source identity is retained for the independent coast and air-effect collectors; DXR always traces the refined draw.

Invalid, missing, unsupported or mismatched aliases fall back to ordinary mesh matching, without unsafe buffer reads. The file is published atomically and parsed with bounds checks. Removing the alias table restores ordinary matching. The alias table contains local original vertex-channel data and is excluded from Git; do not upload it or the inventory to GitHub. Existing pack bodies and collision geometry are unchanged.

## Validation

Portable C++ production-path tests exercise 100 full/low alternations, unchanged upload identity, cached and uncached paths, live channel differences and malformed/missing aliases. Synthetic Python tests cover selection and serialization. Windows compilation and in-game mapping coverage remain unverified. If the builder returns few or no pairs, send the generated CSV reports and a fresh mesh dump/log from the affected scene, so exact native keys can be identified.
