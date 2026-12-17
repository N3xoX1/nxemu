@echo off
rem C2.0 spike build (Windows, MSVC + Ninja). Usage: build.cmd <build dir>
rem C20_EXTERNAL may point to another checkout's populated external directory.
setlocal
if "%~1"=="" (
    echo Usage: build.cmd ^<build directory^>
    exit /b 1
)
if /i "%VSCMD_ARG_TGT_ARCH%"=="x64" goto configure
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo Run this script from an x64 Visual Studio developer prompt.
    exit /b 1
)
set "VSROOT="
for /f "usebackq tokens=*" %%V in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%V"
if not defined VSROOT exit /b 1
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
:configure
set "VSLANG=1033"
if "%C20_EXTERNAL%"=="" set "C20_EXTERNAL=%~dp0..\..\external"
cmake -S "%~dp0." -B "%~1" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DC20_EXTERNAL=%C20_EXTERNAL%" || exit /b 1
cmake --build "%~1" || exit /b 1
