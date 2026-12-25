Red Skies
=========

<img width="3399" height="1907" alt="RedSkies_KlfcJMXKaM" src="https://github.com/user-attachments/assets/d730fe08-6a28-4d21-9c4f-159da6fd6f0b" />

<img width="3411" height="1634" alt="image" src="https://github.com/user-attachments/assets/8f4a58fc-2623-4ee5-8fc5-8e6932a5b2c5" />

<h2 align="center">Red Skies Gameplay Showcase</h2>

<p align="center">
  <a href="https://www.youtube.com/watch?v=MyZTZGYProM">
    <img src="https://github.com/user-attachments/assets/df5a2b63-22fb-41ca-9dbc-9a06a9244279"
         width="100%"
         alt="Watch Red Skies Gameplay">
  </a>
</p>

<p align="center">
  <i>▶ Click the thumbnail to watch the gameplay showcase.</i>
</p>

<a href="https://recomplauncher.com/game/red-skies"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

[Changelog](changelog.txt) · [Guide and settings](docs/GUIDE.md) · [Ocean](docs/OCEAN.md) · [Mesh packs](docs/MESH_PACKS.md)

Red Skies is Zeneric's fork of nacholuver1's native PC recompilation of **Crimson Skies: High Road to Revenge**
(Xbox, 2003), with a modern renderer and many extras. You need your own copy of the game; no game data is included.

Original project: https://github.com/nacholuver1/Crimson-Skies-High-Road-To-Revenge-Repo

Support Red Skies on [Patreon](https://www.patreon.com/cw/zeneric09)

## Features

- Native Windows build up to 240 fps, any resolution and aspect ratio, HDR.
- Modern renderer: ray traced shadows, AO and bounce light, volumetric clouds, FFT ocean, debris physics.
- DLSS, FSR and XeSS upscaling and frame generation; NVIDIA Reflex, AMD Anti-Lag 2 and Intel XeLL.
- Red Skies particles (default): smoke, fire, dust and spray as 3D volumes on the GPU, moved by wind, propeller wash
  and explosions, with PhysX debris. Enhanced keeps the game's own with soft edges and lighting.
- Grass, flowers, ferns, reeds and moss on the terrain, by the kind of ground, bending to wind, planes and blasts.
- Texture, material and mesh packs, AI refinement of textures, meshes and cutscenes on your own PC.
- Subtitles and sound captions, keyboard and mouse or controller, split-screen, cheats and mission select.

## Playing

1. Download the latest `-Windows-x64.zip` from [Releases](https://github.com/ZENJWG/Red-Skies/releases) and unzip it.
2. Run `RedSkies.exe`, pick your game disc image (USA retail `.iso`) or extracted `default.xbe` on the **Game** row.
3. Choose your settings and press **START GAME**. The first start prepares the game's code once (a few minutes).

- **Insert** opens the settings in game. **Alt+F4** quits.
- Needs Windows 10 or 11 (64-bit) and a DirectX 12 GPU.
- **Steam Deck / Linux:** add `RedSkies.exe` as a non-Steam game and force Proton. It runs at 60 fps on the Deck.
- **Streaming:** share your whole screen; the game restarts itself between levels, so window capture can stop.

More in the [guide](docs/GUIDE.md) and the player readme, [release/README.txt](release/README.txt).

## Building

Needs Visual Studio 2022 (C++, Clang and CMake tools), Git, Python 3 and your own disc.

```bat
git clone https://github.com/ZENJWG/Red-Skies.git
cd Red-Skies
python tools\extract_xiso.py "path\to\your.iso" assets
build.bat
```

build.bat installs missing tools and downloads NVIDIA Flow, PhysX and Blast (optional: without them the game builds
with its own fluid and debris). The result is `out\build\release\RedSkies.exe`. `tools\make_release.ps1` packs a
release without game data.

## Credits

Original recompilation by nacholuver1, built on TGP482's Xbox XBE Recomp. Red Skies by Zeneric, with Claude
(Anthropic). Full credits and licenses: [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## License

Red Skies is copyright (c) 2026 Zeneric under the [GNU General Public License v3](LICENSE) (GPLv3): free to use,
share and change, as long as what you share stays under the GPLv3 with its source. Code it is built on keeps its own
license ([LICENSE-MIT](LICENSE-MIT), [sdk/LICENSE](sdk/LICENSE)). Earlier releases stay MIT.

Crimson Skies is a trademark of Microsoft. This project is not affiliated with or endorsed by Microsoft.
