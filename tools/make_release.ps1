# Packs the player download: dist\RedSkies-<version>-Windows-x64.zip
# Contents: RedSkies.exe, the DLSS/FSR/XeSS DLLs (vendor\), the Visual C++ runtime, Microsoft's shader compilers (d3dcompiler_47.dll; DXC: dxcompiler.dll, dxil.dll), compiler\
# (the recompiler, Clang and LLD that build the game's
# code on the player's PC at first start, from their own default.xbe), an empty assets\ folder, README.txt and
# licenses\. Never any game data or generated code: compiler\work\ stays out, and a guard refuses game files.
#
# The version is CMakeLists.txt's project(VERSION): the exe shows it, so bump
# it there first. The zip's name and folder are RedSkies-<version>-Windows-x64, holding RedSkies.exe.
#
# changelog.txt's first heading and release\README.txt's "New in" must name the same version (not "unreleased").
#
# Usage: powershell -ExecutionPolicy Bypass -File tools\make_release.ps1 [-Version 1.27.0] [-NoBuild]
param(
    [string]$Version,
    [switch]$NoBuild
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$cmakeVersion = [regex]::Match((Get-Content (Join-Path $root "CMakeLists.txt") -Raw), 'project\(crimsonskies VERSION ([0-9.]+)').Groups[1].Value
if (-not $cmakeVersion) { throw "no project(crimsonskies VERSION x.y.z) in CMakeLists.txt" }
if (-not $Version) { $Version = $cmakeVersion }
if ($Version -ne $cmakeVersion) { throw "-Version $Version differs from CMakeLists.txt's ${cmakeVersion}: bump it there (the exe reports it)" }
# the notes shipped beside the exe must be this version's
$logHead = (Get-Content (Join-Path $root "changelog.txt") -TotalCount 1).Trim()
if ($logHead -ne "Red Skies $Version") { throw "changelog.txt starts with '$logHead', not 'Red Skies $Version': title its newest section" }
if (-not (Select-String -Path (Join-Path $root "release\README.txt") -SimpleMatch "New in $Version" -Quiet)) {
    throw "release\README.txt has no 'New in $Version' section"
}
$bin = Join-Path $root "out\build\release"
$name = "RedSkies-$Version-Windows-x64"
$dist = Join-Path $root "dist"
$stage = Join-Path $dist $name
$zip = Join-Path $dist "$name.zip"

if (-not $NoBuild) {
    $env:CI = "1"  # build.bat: no prompts
    cmd /c "`"$(Join-Path $root 'build.bat')`""
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
}

# the Visual C++ runtime the executables import, beside them, so a fresh Windows needs nothing more
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -property installationPath
$crt = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\Microsoft.VC*.CRT" -Directory | Sort-Object FullName | Select-Object -Last 1
if (-not $crt) { throw "Visual C++ runtime not found: install Visual Studio with the C++ workload" }

if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
if (Test-Path $zip) { Remove-Item -Force $zip }
New-Item -ItemType Directory -Force $stage, (Join-Path $stage "assets"), (Join-Path $stage "compiler") | Out-Null

Copy-Item (Join-Path $bin "RedSkies.exe") $stage
# Microsoft's shader compiler from the Windows SDK's redistributable folder, beside the exe: Proton/Wine (Steam Deck,
# Linux) loads it before its own d3dcompiler_47, which fails on the renderer's shaders and leaves the screen black
$d3dc = Get-ChildItem "${env:ProgramFiles(x86)}\Windows Kits\10\Redist\D3D\x64\d3dcompiler_47.dll" -ErrorAction SilentlyContinue |
    Select-Object -First 1
if (-not $d3dc) { throw "d3dcompiler_47.dll not found in the Windows SDK's Redist\D3D\x64: install the Windows SDK" }
Copy-Item $d3dc.FullName $stage
# DXC (dxcompiler.dll, signed by dxil.dll) from the same folder: the renderer's Shader Model 6 shaders
foreach ($dll in "dxcompiler.dll", "dxil.dll") {
    $f = Join-Path $d3dc.DirectoryName $dll
    if (-not (Test-Path $f)) { throw "$dll not found in the Windows SDK's Redist\D3D\x64: install a Windows SDK 10.0.20348 or newer" }
    Copy-Item $f $stage
}
foreach ($dll in "msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll") {
    Copy-Item (Join-Path $crt.FullName $dll) $stage
    Copy-Item (Join-Path $crt.FullName $dll) (Join-Path $stage "compiler")  # xbe_recomp.exe looks beside itself
}
# the upscalers and frame generation (DLSS, FSR, XeSS), from the build folder where the build copied them from vendor\
$vendor_dlls = "sl.interposer", "sl.common", "sl.dlss", "sl.dlss_g", "sl.reflex", "sl.pcl", "nvngx_dlss", "nvngx_dlssg",
    "amd_fidelityfx_loader_dx12", "amd_fidelityfx_upscaler_dx12", "amd_fidelityfx_framegeneration_dx12",
    "libxess", "libxess_fg", "libxell"
foreach ($dll in $vendor_dlls) {
    $f = Join-Path $bin "$dll.dll"
    if (Test-Path $f) { Copy-Item $f $stage } else { Write-Warning "$dll.dll not in the build folder: left out" }
}
$compiler = Join-Path $bin "compiler"
foreach ($item in "xbe_recomp.exe", "clang.exe", "lld-link.exe", "LLVM-LICENSE.txt", "RedSkies.lib", "config", "include", "xdk") {
    Copy-Item (Join-Path $compiler $item) (Join-Path $stage "compiler") -Recurse
}
New-Item -ItemType Directory -Force (Join-Path $stage "refine"), (Join-Path $stage "models") | Out-Null
Copy-Item (Join-Path $root "tools\setup.ps1") (Join-Path $stage "refine")
foreach ($script in "refine", "cuda_dlls", "skies_materials", "skies_ai", "material_models", "mesh_surfaces", "build_model_details", "build_rock_pack", "build_native_lod_aliases", "extract_xiso", "validate_mesh_packs") {
    Copy-Item (Join-Path $root "tools\$script.py") (Join-Path $stage "refine")
}
Copy-Item (Join-Path $root "release\README.txt") $stage
Copy-Item (Join-Path $root "release\Install-SM86.ps1") $stage
Copy-Item (Join-Path $root "changelog.txt") $stage
# the subtitles, read from subtitles\ beside RedSkies.exe (the .txt files; the .json are the editable source)
$subs = Join-Path $root "subtitles"
if (Test-Path $subs) {
    New-Item -ItemType Directory -Force (Join-Path $stage "subtitles") | Out-Null
    Copy-Item (Join-Path $subs "*.txt") (Join-Path $stage "subtitles")
}
# the modern particles' Effekseer effects (effects\<family>\<family>.efkefc and the textures it names), read from
# effects\ beside RedSkies.exe; effects\src, what build.bat makes them from, stays out
$effects = Join-Path $root "effects"
if (Test-Path $effects) {
    $fxStage = Join-Path $stage "effects"
    New-Item -ItemType Directory -Force $fxStage | Out-Null
    $readme = Join-Path $effects "README.txt"
    if (Test-Path $readme) { Copy-Item $readme $fxStage }
    foreach ($family in "explosion", "fire", "shockwave", "shockwave_ground", "shockwave_water", "electric") {
        $dir = Join-Path $effects $family
        if (Test-Path (Join-Path $dir "$family.efkefc")) { Copy-Item $dir (Join-Path $fxStage $family) -Recurse }
        else { Write-Warning "effects\$family\$family.efkefc not made (build.bat makes it): left out" }
    }
}
# RecompLauncher's setup and settings: read from the release, next to RedSkies.exe
Copy-Item (Join-Path $root "recomplauncher.json") $stage
Set-Content -Path (Join-Path $stage "assets\PUT YOUR GAME HERE.txt") -Encoding ascii -Value @(
    "Optional: put your own Crimson Skies: High Road to Revenge (Xbox, USA) disc image (.iso) or the extracted disc",
    "files (default.xbe beside its folders) here. Or pick your game in the launcher's Game row instead. See README.txt.")

# licenses: this project, the SDK, its libraries, LLVM (Clang, LLD) and the notices
$lic = Join-Path $stage "licenses"
New-Item -ItemType Directory -Force $lic | Out-Null
Copy-Item (Join-Path $root "LICENSE") (Join-Path $lic "red-skies.txt")
Copy-Item (Join-Path $root "LICENSE-MIT") (Join-Path $lic "crimson-skies-recomp.txt")
Copy-Item (Join-Path $root "THIRD_PARTY_NOTICES.md") $lic
Copy-Item (Join-Path $root "vendor\lighting\XeGTAO-LICENSE.txt") $lic
Copy-Item (Join-Path $root "vendor\lighting\SSSR-LICENSE.txt") $lic
Copy-Item (Join-Path $root "vendor\bc7enc\LICENSE") (Join-Path $lic "bc7enc.txt")
Copy-Item (Join-Path $root "sdk\LICENSE") (Join-Path $lic "xboxxberecomp.txt")
Copy-Item (Join-Path $root "sdk\THIRD_PARTY.txt") (Join-Path $lic "xboxxberecomp-third-party.txt")
Copy-Item (Join-Path $compiler "LLVM-LICENSE.txt") (Join-Path $lic "llvm.txt")
foreach ($v in @(@("vendor\streamline\sdk\license.txt", "nvidia-streamline-dlss.txt"),
                 @("vendor\streamline\sdk\3rd-party-licenses.md", "nvidia-streamline-third-party.md"),
                 @("vendor\fidelityfx\src\Kits\FidelityFX\docs\license.md", "amd-fidelityfx.md"),
                 @("vendor\fidelityfx\src\3rdpartynotice.md", "amd-fidelityfx-third-party.md"),
                 @("vendor\xess\sdk\LICENSE.txt", "intel-xess.txt"),
                 @("vendor\antilag2\LICENSE.txt", "amd-antilag2.txt"),
                 @("vendor\xess\sdk\third-party-programs.txt", "intel-xess-third-party.txt"),
                 @("vendor\effekseer\src\LICENSE", "effekseer.txt"),
                 @("vendor\effekseer\src\LICENSE_RUNTIME_DIRECTX", "effekseer-runtime-directx.txt"),
                 @("effects\EFFEKSEER_SAMPLES_LICENSE.txt", "effekseer-sample-effects-cc0.txt"),
            @("vendor\effekseer\src\Dev\Cpp\3rdParty\LLGI\LICENSE", "llgi.txt"),
            @("vendor\rl_achievements\LICENSE", "recomp-achievements.txt"),
                 @("vendor\rl_achievements\sdk\third_party\rcheevos\LICENSE", "rcheevos.txt"),
                 @("vendor\rl_achievements\sdk\third_party\cjson\LICENSE", "cjson.txt"))) {
    $f = Join-Path $root $v[0]
    if (Test-Path $f) { Copy-Item $f (Join-Path $lic $v[1]) }
}
$deps = Join-Path $bin "_deps"
foreach ($d in @(@("zydis-src", "zydis.txt"), @("tomlplusplus-src", "tomlplusplus.txt"), @("imgui-src", "dear-imgui.txt"),
                 @("sdl3-src", "sdl3.txt"))) {
    $f = Get-ChildItem (Join-Path $deps $d[0]) -File | Where-Object { $_.Name -match '^(LICEN[SC]E|COPYING)' } | Select-Object -First 1
    if ($f) { Copy-Item $f.FullName (Join-Path $lic $d[1]) }
}

# guard: nothing from the game, no generated code, no player files
$bad = Get-ChildItem $stage -Recurse -File | Where-Object {
    # .mp4/.png: dumped or replacement videos and textures, the game's own pictures, are never shipped (the PNGs of
    # our own effects, effects\<family>\Texture, drawn by effects\src\make_textures.py, excepted)
    ($_.Extension -in '.xbe', '.iso', '.xiso', '.bik', '.xmv', '.zip', '.bin', '.xbx', '.dll', '.mp4', '.png' -and
     $_.Name -notin (@('msvcp140.dll', 'vcruntime140.dll', 'vcruntime140_1.dll', 'd3dcompiler_47.dll', 'dxcompiler.dll', 'dxil.dll') +
        ($vendor_dlls | ForEach-Object { "$_.dll" })) -and
     -not ($_.Extension -eq '.png' -and $_.FullName -like "$stage\effects\*\Texture\*")) -or
    $_.Name -eq 'settings.toml' -or $_.FullName -like '*\work\*' -or $_.FullName -like '*\generated\*' -or
    $_.Name -like 'x86_recomp*'
}
if ($bad) { throw "game, generated or player files in the release: $($bad.FullName -join ', ')" }

Compress-Archive -Path $stage -DestinationPath $zip -CompressionLevel Optimal
$size = [math]::Round((Get-Item $zip).Length / 1MB, 1)
"Release: $zip ($size MB)"
