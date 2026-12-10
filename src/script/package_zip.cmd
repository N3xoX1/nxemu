@ECHO OFF
SETLOCAL

for /f "delims=" %%a in ('WHERE 7z 2^>nul') do set "zip=%%a"

if "%zip%" == "" (
	if exist "C:\Program Files\7-Zip\7z.exe" (
		set "zip=C:\Program Files\7-Zip\7z.exe"
	) else (
		echo can not find 7z.exe
		goto :EndErr
	)
)

set ZipFileName=nxemu
set VSPlatform=x64
if not "%1" == "" set ZipFileName=%1
if not "%2" == "" set VSPlatform=%2

SET current_dir=%cd%
cd /d %~dp0..\..\
SET base_dir=%cd%
cd /d %current_dir%

IF EXIST "%base_dir%\package" rmdir /S /Q "%base_dir%\package"
IF %ERRORLEVEL% NEQ 0 GOTO EndErr
IF NOT EXIST "%base_dir%\package" mkdir "%base_dir%\package"
IF %ERRORLEVEL% NEQ 0 GOTO EndErr

rd "%base_dir%\bin\package" /Q /S > NUL 2>&1
md "%base_dir%\bin\package\"
md "%base_dir%\bin\package\user\"
md "%base_dir%\bin\package\modules\"
md "%base_dir%\bin\package\modules\cpu\"
md "%base_dir%\bin\package\modules\input\"
md "%base_dir%\bin\package\modules\loader\"
md "%base_dir%\bin\package\modules\operating_system\"
md "%base_dir%\bin\package\modules\video\"
)

copy "%base_dir%\bin\%VSPlatform%\Release\user\portable.txt" "%base_dir%\bin\package\user"
copy "%base_dir%\bin\%VSPlatform%\Release\nxemu.exe" "%base_dir%\bin\package"
copy "%base_dir%\bin\%VSPlatform%\Release\SDL3.dll" "%base_dir%\bin\package"
copy "%base_dir%\config\game_defaults.json" "%base_dir%\bin\package"
IF %ERRORLEVEL% NEQ 0 GOTO EndErr
copy "%base_dir%\modules\%VSPlatform%\cpu\nxemu-cpu.dll" "%base_dir%\bin\package\modules\cpu"
copy "%base_dir%\modules\%VSPlatform%\input\nxemu-input.dll" "%base_dir%\bin\package\modules\input"
copy "%base_dir%\modules\%VSPlatform%\loader\nxemu-loader.dll" "%base_dir%\bin\package\modules\loader"
copy "%base_dir%\modules\%VSPlatform%\operating_system\nxemu-os.dll" "%base_dir%\bin\package\modules\operating_system"
copy "%base_dir%\modules\%VSPlatform%\video\nxemu-video.dll" "%base_dir%\bin\package\modules\video"

echo packaging mods
rem The mods that ship with NXEmu: the game folders of external/nxemu-switch-mods ("<Game name> [<title id>]"), with their licenses
md "%base_dir%\bin\package\mods\"
for /d %%d in ("%base_dir%\external\nxemu-switch-mods\*") do (
	echo %%~nxd| findstr /R /C:"\]$" >nul && xcopy /E /I /Q /Y "%%d" "%base_dir%\bin\package\mods\%%~nxd" >nul
)

echo packaging interface
"%base_dir%\bin\%VSPlatform%\Release\ui_packer.exe" "%base_dir%\src\nxemu\ui\assets" "%base_dir%\lang" "%base_dir%\bin\package\nxemu.lang"
IF %ERRORLEVEL% NEQ 0 GOTO EndErr

cd %base_dir%\bin\package
"%zip%" a -tzip -r "%base_dir%\package\%ZipFileName%" *
cd /d %current_dir%

echo package %ZipFileName% created

goto :end


:EndErr
ENDLOCAL
echo Build failed
exit /B 1

:End
ENDLOCAL
exit /B 0
