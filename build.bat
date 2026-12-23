@echo off
setlocal
set "GAME_TITLE=Crimson Skies: High Road to Revenge"
set "GAME_XBE=default.xbe"
set "GAME_EXE=RedSkies"
title %GAME_TITLE% - Build
cd /d "%~dp0"
echo.
echo   %GAME_TITLE% - build
echo   ================================================
echo.

set "PF86=%ProgramFiles(x86)%"
set "VSINST=%PF86%\Microsoft Visual Studio\Installer"
set "VSWHERE=%VSINST%\vswhere.exe"
set "OUT=%CD%\out\build\release"

if not exist assets\%GAME_XBE% goto :nogame

rem toolchain
echo [1/4] Toolchain
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo       Visual Studio with the C++ workload was not found.
    echo       Install Visual Studio Community and tick "Desktop development with C++".
    goto :fail
)
call :setuptools
rem missing tools: winget installs them (Git, CMake, Ninja, LLVM), then the check again
if not defined TOOLS_OK call :winget
rem CI is set on GitHub Actions: no prompts there.
if not defined TOOLS_OK if defined CI goto :byhand
if not defined TOOLS_OK (
    choice /c YN /n /m "      Let Visual Studio install the missing components? [Y/N] "
    if errorlevel 2 goto :byhand
    echo       Close Visual Studio if it is open, it will be shut down anyway.
    echo       Installing. Accept the admin prompt, then wait for the installer.
    powershell -NoProfile -Command "Start-Process -Verb RunAs -Wait -FilePath '%VSINST%\setup.exe' -ArgumentList 'modify','--installPath','%VSDIR%','--add','Microsoft.VisualStudio.Component.VC.Llvm.Clang','--add','Microsoft.VisualStudio.Component.VC.Llvm.ClangToolset','--add','Microsoft.VisualStudio.Component.VC.CMake.Project','--passive','--norestart','--force'"
    echo       Press a key once the Visual Studio Installer window has closed.
    pause >nul
    call :setuptools
    if not defined TOOLS_OK goto :byhand
)
for /f "tokens=*" %%v in ('clang++ --version ^| findstr /i version') do echo       %%v

rem dependencies (docs\GUIDE.md, Particles): Effekseer 1.8 for the modern particles' effect files, NVIDIA Flow
rem fetched for later; both optional, the build goes on without them
echo [2/4] Dependencies
call :effekseer
call :effects
call :nvflow

rem symbols
echo [3/4] XDK symbols
cmake --preset release >nul || goto :fail
findstr /b /l /c:"[symbols]" config\game.toml >nul 2>nul && echo       config\game.toml already written && goto :game
cmake --build out\build\release --target xbe_symbols >nul || goto :fail
rem the configure step wrote where the SDK is
if not exist out\build\release\sdk_dir.txt echo       out\build\release\sdk_dir.txt was not written, update the SDK. && goto :fail
set /p SDK=<out\build\release\sdk_dir.txt
if not exist config mkdir config
"%OUT%\xbe_symbols.exe" assets\%GAME_XBE% "%SDK%\xdk" --library %GAME_EXE%.dll --out config\game.toml || goto :fail

rem game
:game
echo [4/4] Game code
echo       first build recompiles %GAME_XBE%, expect 30 to 90 minutes ...
cmake --build out\build\release || goto :fail

echo.
echo   %GAME_TITLE% built.
echo   out\build\release\%GAME_EXE%.exe
echo.
if defined CI exit /b 0
choice /c YN /n /m "  Play now? [Y/N] "
if not errorlevel 2 (start "" /d "%OUT%" "%OUT%\%GAME_EXE%.exe") else (pause)
exit /b 0

rem helpers
:setuptools
set TOOLS_OK=
set MISSING=
call "%VSDIR%\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul
set "VSCMAKE=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake"
set "PATH=%VSCMAKE%\CMake\bin;%VSCMAKE%\Ninja;%VSDIR%\VC\Tools\Llvm\x64\bin;%PATH%"
if exist "%ProgramFiles%\LLVM\bin\clang++.exe" set "PATH=%ProgramFiles%\LLVM\bin;%PATH%"
rem where winget's installs land (this window does not see their PATH changes)
if exist "%ProgramFiles%\Git\cmd\git.exe" set "PATH=%PATH%;%ProgramFiles%\Git\cmd"
if exist "%ProgramFiles%\CMake\bin\cmake.exe" set "PATH=%PATH%;%ProgramFiles%\CMake\bin"
if exist "%LOCALAPPDATA%\Microsoft\WinGet\Links" set "PATH=%PATH%;%LOCALAPPDATA%\Microsoft\WinGet\Links"
where clang++ >nul 2>nul || set MISSING=%MISSING% clang++
where cmake   >nul 2>nul || set MISSING=%MISSING% cmake
where ninja   >nul 2>nul || set MISSING=%MISSING% ninja
where git     >nul 2>nul || set MISSING=%MISSING% git
if defined MISSING (
    echo       missing:%MISSING%
    exit /b 0
)
set TOOLS_OK=1
exit /b 0

:winget
where winget >nul 2>nul || exit /b 0
echo       installing the missing tools with winget:%MISSING%
for %%t in (%MISSING%) do (
    if "%%t"=="git" winget install --id Git.Git -e --silent --accept-package-agreements --accept-source-agreements
    if "%%t"=="cmake" winget install --id Kitware.CMake -e --silent --accept-package-agreements --accept-source-agreements
    if "%%t"=="ninja" winget install --id Ninja-build.Ninja -e --silent --accept-package-agreements --accept-source-agreements
    if "%%t"=="clang++" winget install --id LLVM.LLVM -e --silent --accept-package-agreements --accept-source-agreements
)
call :setuptools
exit /b 0

rem Effekseer 1.8 (tag 1808): its runtime and DX12 renderer, built with Visual Studio's compiler into
rem vendor\effekseer\install, which CMakeLists.txt links when it is there
:effekseer
set "EFK=%CD%\vendor\effekseer"
if exist "%EFK%\install\lib\Effekseer.lib" (
    echo       Effekseer 1.8 already built
    exit /b 0
)
if not exist "%EFK%\src\Dev\Cpp\CMakeLists.txt" (
    if exist "%EFK%\src" rmdir /s /q "%EFK%\src"
    echo       fetching Effekseer 1.8 ...
    git clone --depth 1 --branch 1808 https://github.com/effekseer/Effekseer.git "%EFK%\src" >nul 2>&1 || goto :efknet
)
git -C "%EFK%\src" submodule update --init --depth 1 Dev/Cpp/3rdParty/LLGI >nul 2>&1 || goto :efknet
echo       building Effekseer 1.8 (a few minutes, once) ...
cmake -S "%EFK%\src" -B "%EFK%\build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl ^
    "-DCMAKE_INSTALL_PREFIX=%EFK%\install" -DUSE_MSVC_RUNTIME_LIBRARY_DLL=ON -DBUILD_DX9=OFF -DBUILD_DX11=OFF ^
    -DBUILD_DX12=ON -DBUILD_GL=OFF -DBUILD_VULKAN=OFF -DBUILD_EXAMPLES=OFF -DBUILD_TOOLS=OFF -DBUILD_VIEWER=OFF ^
    -DBUILD_EDITOR=OFF -DBUILD_TEST=OFF -DNETWORK_ENABLED=OFF > "%EFK%\build.log" 2>&1 || goto :efkfail
cmake --build "%EFK%\build" >> "%EFK%\build.log" 2>&1 || goto :efkfail
cmake --install "%EFK%\build" >> "%EFK%\build.log" 2>&1 || goto :efkfail
echo       Effekseer 1.8 built
exit /b 0
:efknet
echo       Effekseer could not be fetched (no network or git): the game builds without it
exit /b 0
:efkfail
echo       Effekseer did not build (vendor\effekseer\build.log): the game builds without it
exit /b 0

rem the effect files the modern particles play (effects\<family>\<family>.efkefc, textures beside them): Crimson Skies'
rem own, made for it from nothing in effects\src (make_textures.py draws the textures, make_effects.py writes the editor
rem projects), turned into effect files by the Effekseer 1.8 editor: an explosion, a fire, a shock ring, electric arcs.
rem Smoke, dust, mist, water, debris, glow, sparks and tracers stay the GPU particles'. An effects\<family>.efkefc of
rem your own plays in place of these.
:effects
set "FX=%CD%\effects"
set "FXTOOL=%CD%\vendor\effekseer\tool"
set "FXPKG=%FXTOOL%\Effekseer1.80.8Win"
rem the Effekseer package's sample effects an earlier build installed are taken away (their folders, beside the exe too)
if exist "%FX%\EFFEKSEER_SAMPLES_LICENSE.txt" (
    for %%f in (explosion fire shockwave shockwave_ground shockwave_water electric) do (
        if exist "%FX%\%%f" rd /s /q "%FX%\%%f"
        if exist "%OUT%\effects\%%f" rd /s /q "%OUT%\effects\%%f"
    )
    del "%FX%\EFFEKSEER_SAMPLES_LICENSE.txt"
    if exist "%OUT%\effects\EFFEKSEER_SAMPLES_LICENSE.txt" del "%OUT%\effects\EFFEKSEER_SAMPLES_LICENSE.txt"
)
rem made again when a project or a texture in effects\src is not the one an installed effect was made from
set "FXNEED="
for %%f in (explosion fire shockwave shockwave_ground shockwave_water electric) do (
    if not exist "%FX%\%%f\%%f.efkefc" set "FXNEED=1"
    fc /b "%FX%\src\%%f.efkproj" "%FX%\%%f\%%f.efkproj" >nul 2>&1 || set "FXNEED=1"
    for %%t in ("%FX%\src\Texture\*.png") do fc /b "%%~t" "%FX%\%%f\Texture\%%~nxt" >nul 2>&1 || set "FXNEED=1"
)
if not defined FXNEED (
    echo       Effekseer effects already made
    goto :fxout
)
if exist "%FXPKG%\Tool\bin\Effekseer.exe" goto :fxconvert
echo       fetching the Effekseer 1.8 editor, to make the effect files ...
if not exist "%FXTOOL%" mkdir "%FXTOOL%"
curl -sfL -o "%FXTOOL%\Effekseer1.80.8Win.zip" https://github.com/effekseer/Effekseer/releases/download/1808/Effekseer1.80.8Win.zip || goto :fxnet
tar -xf "%FXTOOL%\Effekseer1.80.8Win.zip" -C "%FXTOOL%" || goto :fxnet
del "%FXTOOL%\Effekseer1.80.8Win.zip"
if not exist "%FXPKG%\Tool\bin\Effekseer.exe" goto :fxnet
:fxconvert
for %%f in (explosion fire shockwave shockwave_ground shockwave_water electric) do call :fxone %%f
:fxout
rem beside the exe now too: the build copies effects\ there only when it links the game
if exist "%OUT%\%GAME_EXE%.exe" xcopy /e /i /y /q "%FX%" "%OUT%\effects" >nul
exit /b 0
:fxone
rem %1 the family: its project made into an effect file in effects\src (beside the textures it names), then put in
rem effects\%1 with the textures and a copy of the project it was made from
if exist "%FX%\src\%1.efkefc" del "%FX%\src\%1.efkefc"
start "" /wait "%FXPKG%\Tool\bin\Effekseer.exe" -cui -in "%FX%\src\%1.efkproj" -o "%FX%\src\%1.efkefc"
if not exist "%FX%\src\%1.efkefc" (
    echo       %1: effects\src\%1.efkproj did not convert
    exit /b 0
)
if exist "%FX%\%1" rd /s /q "%FX%\%1"
if exist "%OUT%\effects\%1" rd /s /q "%OUT%\effects\%1"
mkdir "%FX%\%1"
xcopy /i /y /q "%FX%\src\Texture" "%FX%\%1\Texture" >nul
move /y "%FX%\src\%1.efkefc" "%FX%\%1\%1.efkefc" >nul
copy /y "%FX%\src\%1.efkproj" "%FX%\%1\%1.efkproj" >nul
echo       %1: made from effects\src\%1.efkproj
exit /b 0
:fxnet
echo       the Effekseer editor could not be fetched (no network): the GPU particles draw every effect
exit /b 0

rem NVIDIA Flow (the PhysX repository's flow folder) into vendor\nvflow: fetched for a later fluid simulation, not yet
rem built or used by the renderer
:nvflow
set "FLOW=%CD%\vendor\nvflow"
if exist "%FLOW%\flow" (
    echo       NVIDIA Flow already fetched
    exit /b 0
)
if exist "%FLOW%" rmdir /s /q "%FLOW%"
echo       fetching NVIDIA Flow ...
git clone --depth 1 --filter=blob:none --sparse https://github.com/NVIDIA-Omniverse/PhysX.git "%FLOW%" >nul 2>&1 || goto :flownet
git -C "%FLOW%" sparse-checkout set flow >nul 2>&1 || goto :flownet
echo       NVIDIA Flow fetched (vendor\nvflow\flow)
exit /b 0
:flownet
echo       NVIDIA Flow could not be fetched (optional)
exit /b 0

:byhand
echo.
echo       Install by hand, then run this again:
echo         clang++ / cmake / ninja  -  Visual Studio Installer, Modify, Individual
echo                                     components: "C++ Clang tools for Windows"
echo                                     and "C++ CMake tools for Windows"
echo         git                      -  https://git-scm.com/download/win
goto :fail

:nogame
echo   Put the full game files in the assets folder first:
echo     %CD%\assets
echo   It needs %GAME_XBE% with the game's folders beside it.
goto :fail

:fail
echo.
echo   BUILD FAILED. Read the last message above.
echo.
if not defined CI pause
exit /b 1
