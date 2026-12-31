@echo off
rem Builds runner.exe against the Release libraries of nxemu.sln. Usage: build.cmd [output directory]
setlocal
set ROOT=%~dp0..\..
set OUT=%~1
if "%OUT%"=="" set OUT=%ROOT%\build\ampere_bench
if not exist "%OUT%" mkdir "%OUT%"
if not defined VSCMD_VER call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
set LIBS=%ROOT%\bin\x64\Release\lib
set INCLUDES=/I"%ROOT%\src" /I"%ROOT%\src\3rd_party" /I"%ROOT%\src\nxemu-video" /I"%ROOT%\external\boost" /I"%ROOT%\external\fmt\include" /I"%ROOT%\external\sirit\include" /I"%ROOT%\external\sirit\externals\SPIRV-Headers\include" /I"%ROOT%\external\vulkan-headers\include"
cl /nologo /std:c++20 /O2 /MT /EHsc /GR- /Zc:preprocessor /utf-8 /W3 /DNDEBUG /DWIN32 /D_WINDOWS /DWIN32_LEAN_AND_MEAN /DNOMINMAX /DUNICODE /D_UNICODE /D_CRT_SECURE_NO_WARNINGS %INCLUDES% /Fo"%OUT%\\" /Fe"%OUT%\runner.exe" "%~dp0runner.cpp" /link "%LIBS%\yuzu_shader_recompiler.lib" "%LIBS%\sirit.lib" "%LIBS%\yuzu_common.lib" "%LIBS%\common.lib" "%LIBS%\fmt.lib" user32.lib shell32.lib advapi32.lib ole32.lib
