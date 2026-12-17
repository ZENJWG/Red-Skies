# Optional assets and third-party runtime files

The repository includes replacement loaders, an optional pack installer, authoring tools, subtitles and GPU libraries. Replacement packs are not bundled.

## Optional pack installer

Use **Graphics → Download asset packs** in the native pre-game launcher, or tick either optional pack in RecompLauncher setup. The native in-game settings offer enable/disable switches; installation is intentionally pre-game only. If the launcher is disabled, run `RedSkies.exe --launcher` from its installation folder.

- [Mesh replacements](https://drive.google.com/file/d/1X1_m_gFlclwi-FTThhgcoydqnrSYLuSp/view?usp=sharing) → `meshes/replacement/`.
- [Texture + PBR replacements](https://drive.google.com/file/d/1qUoh5kB0__B4w8zE8b-AdBAzVJjFKAp0/view?usp=sharing) → `textures/replacement/`.

Downloads use HTTPS and public Google Drive file IDs. If Drive requires sign-in or returns a quota/confirmation page, use **Open download page**, save the archive, and select **Install archive from file**. Windows 10/11 `tar.exe` must support the archive format. ZIP, 7z and RAR signatures are accepted; unsupported/corrupt archives fail without replacing the existing pack. The installer checks archive paths and entry types, then imports only recognized asset keys, including `_rs` PBR maps and mesh metadata. No publisher-provided SHA-256 values are available, so only use trusted archives. Make backups of any custom assets with matching keys before installing. Unrelated existing keys are retained. Close all other game instances before starting. Allow space for the compressed archive and extracted files. A failed install normally leaves the previous pack unchanged; if Windows interrupts a directory swap, a `meshes/.pack-install-*/previous` or `textures/.pack-install-*/previous` folder may contain the previous pack. Recover it with the game closed before retrying.

RecompLauncher setup supports `--prepare --install-mesh-pack` and `--prepare --install-texture-pack` (independent, combinable with `--dump-game`). Successful automatic installs record the Drive file ID and asset count in `.redskies-pack-id` in the replacement directory to avoid repeat downloads on setup. Native Download actions always allow reinstalling. Deleting the marker allows external setup to fetch again. To uninstall, disable the corresponding graphics option, or with the game closed remove only that replacement directory after backing up custom work. Do not redistribute original dumped assets without authorization.

## Mesh packs

With your own extracted US retail game in `assets/`, including the original bundles and `airplanes.zip`, run from the repository root:

```powershell
python -m pip install numpy
python tools/build_rock_pack.py
python tools/build_model_details.py
python tools/validate_mesh_packs.py
```

The default output is `out/build/release/meshes/replacement/`, with `RockFormations/` and `ModelDetails/` subfolders. Copy both folders into `meshes/replacement/` beside the executable if playing elsewhere. Enable **Graphics > Mesh pack** and keep Dump meshes off. See [Mesh packs](MESH_PACKS.md) for Blender export, optional OBJ archives and how to preserve earlier custom work. The generated meshes incorporate original game geometry and should be generated locally, not committed or bundled with a public release under this project's existing policy.

## GPU vendors

The 14 original vendor DLLs are included byte-for-byte with their SDK headers and accompanying notices: NVIDIA Streamline/DLSS (8), AMD FidelityFX (3) and Intel XeSS (3). See [vendor manifest](VENDOR_SHA256.txt) for integrity checks and [third-party notices](../THIRD_PARTY_NOTICES.md) for the applicable terms. The Windows build/release script handles the separate Microsoft redistributables and compiler toolchain; those are not prebuilt in this source archive. Review the original vendor license terms before public redistribution. No optional SM86 binary package is bundled.
