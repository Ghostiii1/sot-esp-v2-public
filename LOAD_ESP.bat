@echo off
setlocal enableextensions enabledelayedexpansion
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "SOT_ESP=%ROOT%\sot_esp"
set "KDU=%ROOT%\kernel_loaders\KDU\kdu.exe"
set "DRV=%SOT_ESP%\driver\build\x64\Release\sotdrv.sys"
set "LOG=%ROOT%\loader.log"

:: self-elevate to admin via mshta trick (one UAC prompt)
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo [*] Elevating...
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"",""%~dp0"",""runas"",1)(window.close)" & exit /b
)

cls
echo =========================================== > "%LOG%"
echo  SoT ESP - Loader %date% %time%            >> "%LOG%"
echo =========================================== >> "%LOG%"
echo  Driver: %DRV%                              >> "%LOG%"
echo  KDU   : %KDU%                              >> "%LOG%"

echo ===========================================
echo  SoT ESP - Loader
echo ===========================================
echo  Driver: %DRV%
echo  KDU   : %KDU%
echo  Log   : %LOG%
echo.

:: 1. wait for SoTGame.exe
echo [1/4] Warte auf SoTGame.exe...
echo [1/4] Warte auf SoTGame.exe... >> "%LOG%"
:wait_sot
tasklist /FI "IMAGENAME eq SoTGame.exe" /FO CSV /NH 2>nul | find /I "SoTGame.exe" >nul
if errorlevel 1 (
    timeout /t 2 /nobreak >nul
    goto wait_sot
)
echo       OK - SoTGame laeuft
echo       OK - SoTGame laeuft >> "%LOG%"
echo.

:: 2. load driver via kdu
:: win11 build 26300 blockt viele vulnerable driver (DSE/VBS blocklist).
:: Loop through provider list — first one whose shellcode returns 0 wins.
:: Nested if-errorlevel in parens has quirky parsing; use a flat goto chain
:: so the fallback actually fires.
set "PROVIDERS=6 2 1 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 3"
set "PAIRED=0"
for %%P in (%PROVIDERS%) do (
    if "!PAIRED!"=="0" call :try_prv %%P
)
goto :after_load

:try_prv
setlocal enabledelayedexpansion
set "P=%~1"
echo [2/4] KDU provider %P% ...
echo. >> "%LOG%"
echo === KDU PROVIDER %P% === >> "%LOG%"
pushd "%SOT_ESP%"
"%KDU%" -prv %P% -map "%DRV%" >> "%LOG%" 2>&1
popd
findstr /C:"Shellcode result: NTSTATUS (0x0)" "%LOG%" >nul 2>&1
if errorlevel 1 (
    echo       prv %P% failed
    endlocal
    goto :eof
)
echo       prv %P% SUCCESS - driver geladen
echo prv %P% SUCCESS >> "%LOG%"
endlocal & set "PAIRED=1"
goto :eof

:after_load
if "%PAIRED%"=="0" (
    echo       KEIN provider hat funktioniert - driver NICHT geladen
    echo KEIN provider hat funktioniert >> "%LOG%"
    goto done
)
echo.

:: 3. start SeaOverlay
echo [3/4] Starte SeaOverlay.exe (Admin)...
echo [3/4] Starte SeaOverlay.exe >> "%LOG%"
set "OV1=%SOT_ESP%\build\Release\SeaOverlay.exe"
set "OV2=%SOT_ESP%\build\Release\sea_esp.exe"
set "OVERLAY="
if exist "%OV1%" set "OVERLAY=%OV1%"
if not defined OVERLAY if exist "%OV2%" set "OVERLAY=%OV2%"
if not defined OVERLAY (
    for /r "%SOT_ESP%\build" %%F in (SeaOverlay.exe sea_esp.exe) do (
        if exist "%%F" set "OVERLAY=%%F"
    )
)
if not defined OVERLAY (
    echo       KEIN Overlay-Binary gefunden
    echo       KEIN Overlay-Binary gefunden >> "%LOG%"
    goto done
)
echo       Starte: %OVERLAY%
echo       Starte: %OVERLAY% >> "%LOG%"
start "" "%OVERLAY%"
echo.

:: 4. instructions
echo [4/4] Alles geladen.
echo       - Overlay-HUD "Ready." abwarten
echo       - F9 im SoT-Fenster druecken
echo       - PING.txt in C:\Users\Public\Dumper-7\
echo       - Loader-Log: %LOG%
echo.

:done
echo.
pause
