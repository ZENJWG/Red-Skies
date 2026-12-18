@echo off
setlocal
set "XBE_DRED=1"
cd /d "%~dp0"
if exist "out\build\release\RedSkies.exe" cd /d "out\build\release"
if not exist "RedSkies.exe" (
 echo Build RedSkies first or copy this script beside the patched RedSkies.exe.
 exit /b 1
)
".\RedSkies.exe" %*
exit /b %errorlevel%
