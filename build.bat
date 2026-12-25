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

rem dependencies: NVIDIA Flow and its shader compilers, downloaded when missing; optional, the build goes on without them
echo [2/4] Dependencies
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

rem NVIDIA Flow, PhysX 5 and Blast (the PhysX repository's flow, physx and blast folders) into vendor\nvflow: the
rem volumetric fire and smoke (cmake\NvFlow.cmake), the debris' rigid bodies and their breaking up (cmake\PhysXBlast.cmake),
rem then the shader compilers Flow pins (its dependencies.xml): slang v2025.6.1 and dxc 1.7.2308, each only when missing
:nvflow
set "FLOW=%CD%\vendor\nvflow"
if exist "%FLOW%\flow" (
    echo       NVIDIA Flow already fetched
    if not exist "%FLOW%\blast\source" (
        echo       fetching NVIDIA PhysX and Blast ...
        git -C "%FLOW%" sparse-checkout set flow physx blast >nul 2>&1 && echo       NVIDIA PhysX and Blast fetched ^(vendor\nvflow\physx, blast^) || echo       NVIDIA PhysX and Blast could not be fetched ^(optional^)
    )
    goto :flowtools
)
if exist "%FLOW%" rmdir /s /q "%FLOW%"
echo       fetching NVIDIA Flow, PhysX and Blast ...
git clone --depth 1 --filter=blob:none --sparse https://github.com/NVIDIA-Omniverse/PhysX.git "%FLOW%" >nul 2>&1 || goto :flownet
git -C "%FLOW%" sparse-checkout set flow physx blast >nul 2>&1 || goto :flownet
echo       NVIDIA Flow, PhysX and Blast fetched (vendor\nvflow\flow, physx, blast)
:flowtools
call :flowzip slang "%FLOW%\slang\lib\slang.lib" https://github.com/shader-slang/slang/releases/download/v2025.6.1/slang-2025.6.1-windows-x86_64.zip
call :flowzip dxc "%FLOW%\dxc\bin\x64\dxcompiler.dll" https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.7.2308/dxc_2023_08_14.zip
exit /b 0
:flownet
echo       NVIDIA Flow could not be fetched (optional)
exit /b 0

rem one of Flow's compilers into vendor\nvflow\<name>: %1 name, %2 a file it holds, %3 the release zip
:flowzip
if exist "%~2" (
    echo       %1 already downloaded
    exit /b 0
)
echo       downloading %1 ...
if exist "%FLOW%\%1" rmdir /s /q "%FLOW%\%1"
mkdir "%FLOW%\%1"
curl -sfL -o "%FLOW%\%1.zip" "%~3" || goto :flowzipnet
"%SystemRoot%\System32\tar.exe" -xf "%FLOW%\%1.zip" -C "%FLOW%\%1" || goto :flowzipnet
del "%FLOW%\%1.zip"
if not exist "%~2" goto :flowzipnet
echo       %1 downloaded (vendor\nvflow\%1)
exit /b 0
:flowzipnet
if exist "%FLOW%\%1.zip" del "%FLOW%\%1.zip"
if exist "%FLOW%\%1" rmdir /s /q "%FLOW%\%1"
echo       %1 could not be downloaded (optional: NVIDIA Flow then needs the Vulkan SDK's, or stays off)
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
