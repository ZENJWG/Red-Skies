# Third-party notices

## BC7 texture compression

[bc7enc](https://github.com/richgel999/bc7enc_rdo/tree/b9438627eef73a1157e84201b6fa6eb2ffd6d9f0)
by Richard Geldreich, Jr. supplies the BC7 block encoder. The MIT license is
included in `vendor/bc7enc/LICENSE` and distributed as `licenses/bc7enc.txt`.

## Raster lighting

The renderer includes adapted shaders from Intel XeGTAO and AMD FidelityFX
Stochastic Screen Space Reflections (SSSR). Both use the MIT license.
The license texts are in `vendor/lighting/` in the source tree and in
`licenses/XeGTAO-LICENSE.txt` and `licenses/SSSR-LICENSE.txt` in the player download.

## Xbox XBE Recomp

https://github.com/TGP482/XboxXBERecomp — MIT License, Copyright (c) 2026 TGP482. The recompiler and the runtime
(kernel, Direct3D 8 on Direct3D 12, DirectSound on XAudio2, input) this port is built on. This project uses a fork,
[nacholuver1/XboxXBERecomp](https://github.com/nacholuver1/XboxXBERecomp) (branch `crimson-skies`), which stays
under the SDK's license and carries:

- **XDK 5659 signatures and layout** from upstream pull request
  [#27](https://github.com/TGP482/XboxXBERecomp/pull/27) by maxscipio, read from this game's retail executable.
- **Visibility test results when polled without a present** from upstream pull request
  [#25](https://github.com/TGP482/XboxXBERecomp/pull/25) by paulohenriquesn (Ratatouille port).
- **`Busy` submits the batch in progress** from upstream pull request
  [#5](https://github.com/TGP482/XboxXBERecomp/pull/5) by yacineolivier-maker (Conker: Live & Reloaded port).
- Fixes made for this game: setjmp continuations, empty directory masks, DirectSound position notifications and
  rolloff, texture refills between draws and texture-lock waits, the shadow sampler border in reversed depth,
  critical sections on host state, FXAA, supersampling, video upscaling, FSR 1 upscaling and sharpening, a 4:3
  original-aspect setting, a game_path setting, trigger rumble and logging switches.

## AMD FidelityFX Super Resolution 1

https://github.com/GPUOpen-Effects/FidelityFX-FSR — MIT License. The runtime's `fsr` upscaling (EASU) and
`sharpening` (RCAS) are a pixel-shader port of the FP32 path of `ffx_fsr1.h`.

> Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
>
> Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
> documentation files (the "Software"), to deal in the Software without restriction, including without limitation
> the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to
> permit persons to whom the Software is furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in all copies or substantial portions of
> the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
> THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
> TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
> SOFTWARE.

The SDK's executables include these libraries (their licenses are in the release's `licenses` folder):

| Library | License |
|---|---|
| [Zydis](https://github.com/zyantific/zydis) (and Zycore) | MIT |
| [toml++](https://github.com/marzer/tomlplusplus) | MIT |
| [Dear ImGui](https://github.com/ocornut/imgui) | MIT |
| [SDL3](https://github.com/libsdl-org/SDL) | zlib |
| [LLVM](https://llvm.org) Clang and LLD, shipped in `compiler\` to build the game's code on the player's PC | Apache-2.0 with LLVM exceptions |
| Microsoft Visual C++ runtime (`msvcp140.dll`, `vcruntime140.dll`, `vcruntime140_1.dll`) | Visual Studio redistributable |
| Microsoft shader compiler (`d3dcompiler_47.dll`, from the Windows SDK's `Redist\D3D` folder) | Windows SDK redistributable |
| DirectX Shader Compiler (`dxcompiler.dll`, from the Windows SDK's `Redist\D3D` folder) | University of Illinois/NCSA Open Source License (LLVM), Windows SDK redistributable |
| DXIL signer (`dxil.dll`, from the Windows SDK's `Redist\D3D` folder) | Windows SDK redistributable |

## AMD Anti-Lag 2 SDK

[AntiLag2-SDK](https://github.com/GPUOpen-LibrariesAndSDKs/AntiLag2-SDK) by Advanced Micro Devices, Inc. (MIT).
`vendor/antilag2/ffx_antilag2_dx12.h` is included unmodified and calls into AMD's driver for the Low latency
setting on Radeon cards. Its license is in `vendor/antilag2/LICENSE.txt` and in the player download as
`licenses/amd-antilag2.txt`.

## darkuni's recomp menus

The launcher (`src/common/launcher.cpp`) follows the layout and behaviour of the menus in
[darkuni/outrun-arcade-recomp](https://github.com/darkuni/outrun-arcade-recomp), by way of the Blitz recomps'
launcher.

```
MIT License

Copyright (c) 2026 darkuni

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

## Recomp Achievements

https://github.com/elripalda/RecompAchievements: Recomp Achievements License 1.0, Copyright (c) 2026 Ripalda.
RecompLauncher's achievements (`src/common/achievements.cpp`). Its license and README are in
`vendor/rl_achievements/`. It includes [rcheevos](https://github.com/RetroAchievements/rcheevos) (MIT License,
Copyright (c) 2018 RetroAchievements.org) and [cJSON](https://github.com/DaveGamble/cJSON) (MIT License,
Copyright (c) 2009-2017 Dave Gamble and cJSON contributors), each with its license in
`vendor/rl_achievements/sdk/third_party/`.

## NVIDIA Flow

The fluid simulation's NVIDIA Flow 2.2 (`nvflow.dll`, `nvflowext.dll`; `sdk/runtime/gpu/flow_fluid.cpp`), built from
the `flow` folder of https://github.com/NVIDIA-Omniverse/PhysX, which build.bat fetches into `vendor/nvflow/`. BSD
3-Clause License, Copyright (c) 2008-2025, NVIDIA Corporation; see `licenses/nvidia-flow.txt`. Flow compiles in the
Khronos Vulkan and SPIR-V headers (Apache-2.0 or MIT, The Khronos Group Inc.) and NanoVDB's portable header
(`PNanoVDB.h`, from the OpenVDB project). Its shaders are compiled at build time with slang (shader-slang, MIT
License) and Microsoft's DXC; neither is shipped.
## NVIDIA PhysX 5 and NVIDIA Blast

The large debris' rigid bodies and their breaking up (`sdk/runtime/gpu/debris_physx.cpp`) use NVIDIA PhysX 5.13 and
NVIDIA Blast 5.0, compiled into the game from the `physx` and `blast` folders of
https://github.com/NVIDIA-Omniverse/PhysX, which build.bat fetches into `vendor/nvflow/`.
- **PhysX:** Apache License 2.0, Copyright (c) 2008-2026 NVIDIA Corporation & Affiliates (portions Copyright (c)
  2001-2004 NovodeX AG, 2004-2008 AGEIA Technologies, Inc.); see `licenses/nvidia-physx.txt`.
- **Blast:** BSD 3-Clause License, Copyright (c) NVIDIA Corporation; see `licenses/nvidia-blast.txt`.

Only the CPU libraries are built, without their samples, tools or GPU parts.

## Microsoft MiniEngine (DirectX-Graphics-Samples)

The Red Skies particle system's GPU design (`sdk/runtime/gpu/gpu_particles.h`: persistent particle pools compacted
each frame through append counters, indirect dispatch and draw arguments made on the GPU, and the bitonic sort of
the blended particles) follows MiniEngine's particle system and bitonic sort shaders (`ParticleSpawnCS`,
`ParticleUpdateCS`, `ParticleDispatchIndirectArgsCS`, `Bitonic*SortCS`) from
https://github.com/microsoft/DirectX-Graphics-Samples, kept for reference in `vendor/miniengine/`. MIT License,
Copyright (c) 2015 Microsoft; see `licenses/microsoft-miniengine.txt`:

    Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated
    documentation files (the "Software"), to deal in the Software without restriction, including without limitation
    the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and
    to permit persons to whom the Software is furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all copies or substantial portions of
    the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
    THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
    AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF
    CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
    IN THE SOFTWARE.

## Dear ImGui example code

The launcher's window and Direct3D 11 device setup follow Dear ImGui's `example_win32_directx11` (MIT License,
Copyright (c) 2014-2024 Omar Cornut; see `licenses/dear-imgui.txt`).

## Red Skies, the fork (Zeneric)

Red Skies is a fork by Zeneric of nacholuver1's Crimson Skies High Road To Revenge Repo (MIT, see `LICENSE-MIT`),
renamed Red Skies. Zeneric's work in Red Skies is under the GNU General Public License v3 (`LICENSE`); the
code taken from nacholuver1's repository and from Xbox XBE Recomp stays under the MIT License, whose notices are kept
in `LICENSE-MIT` and `sdk/LICENSE`. It includes, unmodified, under each maker's own license:

- **NVIDIA Streamline** (DLSS, DLSS-G and Reflex), the **AMD FidelityFX SDK** (FSR, FSR frame generation) and the
  **Intel XeSS SDK** (XeSS, XeSS-FG, XeLL): their headers and DLLs in `vendor/`, with their licenses beside them
  (`vendor/streamline/sdk/license.txt`, `vendor/fidelityfx/src/Kits/FidelityFX/docs/license.md`,
  `vendor/xess/sdk/LICENSE.txt`). The build copies the DLLs beside the exe; they are loaded at run time.

It uses, without distributing:

- **FFmpeg**: downloaded once on demand (SHA-256 checked) into `tools\` only when the launcher's dump writes
  lossless MP4, and run as a separate program. Not in this repository or its releases.

Techniques studied from published work, no code or assets taken: Guerrilla Games' Nubis volumetric clouds
(SIGGRAPH 2015 to 2023), Rare's Sea of Thieves water (SIGGRAPH 2018), Jerry Tessendorf's "Simulating Ocean
Water" (2001) and Brian Karis's sphere lights (SIGGRAPH 2013). Notes in `docs/NUBIS_CLOUDS.md` and
`docs/SEA_OF_THIEVES_WATER.md`.

## Optional frame generation package

[dlssg_for_sm86](https://github.com/sdli1995/dlssg_for_sm86) by sdli1995 is a separate download. The optional installer checks the release archive and preserves the upstream notices. Its binaries are distributed by the upstream project.

The [0.4.3-bugfix2 package](https://github.com/sdli1995/dlssg_for_sm86/releases/tag/0.4.3-bugfix2) includes modified NVIDIA-derived kernel packs. The [upstream notices](https://github.com/sdli1995/dlssg_for_sm86/blob/main/THIRD_PARTY_NOTICES.txt) exclude them from the project's MIT grant. Red Skies keeps this optional package separate from the vendor SDKs.

## Projects studied (no code taken)

- [Gasgiant FFT Ocean](https://github.com/gasgiant/FFT-Ocean) and [Crest](https://github.com/wave-harmonic/crest) informed the ocean spectrum and shoreline interaction.
- [Special K](https://github.com/SpecialKO/SpecialK) (GPL-3.0; read only) informed the frame pacing in
  `sdk/runtime/app/main.cpp` and `sdk/runtime/gpu/low_latency.cpp`: a high resolution waitable timer with a spin
  for the last moment, absolute frame deadlines that skip missed slots, the finest timer resolution with power
  throttling off, and the order of the Reflex calls. The code here is written separately, against Microsoft's,
  NVIDIA's, AMD's and Intel's documentation and SDKs.

These informed the work; nothing was copied from them unless listed above.

- **crazyriddler/xbased**: its 60 and 120 fps patches for this game describe the frame gate (period at 0x2C8368,
  loads at 0x1308D9 / 0x130B23) and the dropped milliseconds at 0x12FBCD. The unlock here is written from that
  description as hooks.
- **xemu** issue [#2902](https://github.com/xemu-project/xemu/issues/2902) and abaire's fix
  [#2965](https://github.com/xemu-project/xemu/pull/2965): the menu text drawn through one CPU-written surface.
  Also issues [#2772](https://github.com/xemu-project/xemu/issues/2772) and
  [#147](https://github.com/xemu-project/xemu/issues/147).
- **Cxbx-Reloaded's [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase)** (MIT): used during
  research to check the XDK function addresses; not part of the build.
- **saironbusatto/CrimsonSkiesRecomp** and **sp00nznet/crimsonskies-recomp** (MIT): earlier recomps of this game on
  another toolkit, whose notes were checked against this build.
- **CrownParkComputing/xbox-recomp-suite**: its XDK 5659 layout (from Grabbed by the Ghoulies) confirmed the
  device offsets.
- **maxscipio/SlopAssault** (no license; read only): its notes on MechAssault pointed to the setjmp and lighting
  issues on this toolkit.

Crimson Skies and Crimson Skies: High Road to Revenge are trademarks of Microsoft. This project is not affiliated
with or endorsed by Microsoft, and contains none of the game's data or code.
