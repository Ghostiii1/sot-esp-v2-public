@echo off
setlocal enableextensions
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
:: Adjust SRC and DUMPER to your own paths if you use this script.
set "SRC=%ROOT%\ping_dll\ping2.cpp"
set "DUMPER=%USERPROFILE%\Documents\Dumper-7\x64\Release\Dumper-7.dll"

echo ===========================================
echo  Build ping2.dll (no CRT) + install as Dumper-7.dll
echo ===========================================
echo.

:: Find vcvarsall anywhere under VS installations (loose: any VS install)
set "VCVARS="
for /f "usebackq delims=" %%I in (`powershell -NoProfile -Command "& '${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe' -latest -property installationPath"`) do set "VSROOT=%%I"
if defined VSROOT (
    if exist "%VSROOT%\VC\Auxiliary\Build\vcvarsall.bat" set "VCVARS=%VSROOT%\VC\Auxiliary\Build\vcvarsall.bat"
)
if not defined VCVARS for /f "usebackq delims=" %%I in (`powershell -NoProfile -Command "Get-ChildItem -Path 'C:\Program Files*\Microsoft Visual Studio' -Recurse -Filter vcvarsall.bat -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty FullName"`) do set "VCVARS=%%I"
if not defined VCVARS (
    echo FEHLER: vcvarsall.bat nirgendwo gefunden - kein VS C++ compiler?
    echo Fallback: BUILD_ALL.bat lief doch? dann ist cl unter %VSROOT% - check manuell.
    goto fail
)
echo VCVARS = %VCVARS%
echo.

:: Build in a dedicated temp folder so cl's .obj/.exp/.lib junk stays isolated
set "BLD=%TEMP%\ping2_build"
rmdir /S /Q "%BLD%" 2>nul
mkdir "%BLD%"
copy /Y "%SRC%" "%BLD%\ping2.cpp" >nul

pushd "%BLD%"
call "%VCVARS%" x64 >nul
if errorlevel 1 (
    echo FEHLER: vcvars init failed
    popd
    goto fail
)

cl /nologo /LD /O2 /GS- /EHs-c- /MT ping2.cpp ^
   /link /NODEFAULTLIB /ENTRY:PingThread /SUBSYSTEM:WINDOWS /DLL ^
         /OUT:ping2.dll kernel32.lib user32.lib
if errorlevel 1 (
    echo CL BUILD FAILED
    popd
    goto fail
)
popd

if not exist "%BLD%\ping2.dll" (
    echo ping2.dll nicht erzeugt
    goto fail
)

:: Backup current Dumper-7.dll (echter oder ping1) falls kein .realbackup existiert
if not exist "%DUMPER%.realbackup" (
    copy /Y "%DUMPER%" "%DUMPER%.realbackup" >nul
    echo Backup gemacht: %DUMPER%.realbackup
)

:: Install ping2 als Dumper-7.dll
copy /Y "%BLD%\ping2.dll" "%DUMPER%" >nul
powershell -Command "Get-FileHash '%DUMPER%' -Algorithm SHA256 | Format-List Hash; Get-Item '%DUMPER%' | Format-List Length, LastWriteTime"

echo.
echo ===========================================
echo  OK - ping2 ist installiert als Dumper-7.dll
echo ===========================================
echo.
echo Jetzt:
echo   1. CLEAN_RESTART.bat (killt + re-startet SeaOverlay)
echo      ODER wenn driver aus: LOAD_ESP.bat
echo   2. SoT ins Hauptmenue
echo   3. F9 im SoT
echo   4. Check C:\Users\Public\Dumper-7\PING.txt
echo      + Driver Log window (F10)
echo.
pause
goto :eof

:fail
echo.
pause
exit /b 1
