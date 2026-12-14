@echo off
rem C2.0 spike build (Windows, MSVC + Ninja). Usage: build.cmd <build dir>
rem C20_EXTERNAL must point to a checkout's external folder with the submodules. C20_WITH_CRANELIFT=OFF skips cargo.
setlocal
set VSLANG=1033
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if "%C20_EXTERNAL%"=="" set C20_EXTERNAL=%~dp0..\..\external
if "%C20_WITH_CRANELIFT%"=="" set C20_WITH_CRANELIFT=ON
cmake -S "%~dp0." -B "%~1" -G Ninja -DCMAKE_BUILD_TYPE=Release "-DC20_EXTERNAL=%C20_EXTERNAL%" "-DC20_WITH_CRANELIFT=%C20_WITH_CRANELIFT%" || exit /b 1
cmake --build "%~1" || exit /b 1
