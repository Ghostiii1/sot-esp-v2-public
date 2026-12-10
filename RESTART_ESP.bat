@echo off
setlocal enableextensions
title RESTART_ESP

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "OVERLAY=%ROOT%\sot_esp\build\Release\SeaOverlay.exe"

:: Self-elevate
net session >nul 2>&1
if %errorlevel% neq 0 (
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"",""%~dp0"",""runas"",1)(window.close)" & exit /b
)

cls
echo ============================================================
echo  RESTART_ESP - overlay neu starten ohne reboot
echo ============================================================
echo.
echo Flow:
echo   [1] SeaOverlay.exe killen (falls laeuft)
echo   [2] 2 sek warten (driver re-pair timer)
echo   [3] SeaOverlay.exe neu starten
echo   [4] Driver re-pair-on-death pickt neuen PID automatisch
echo.
echo Hinweis: sotdrv.sys bleibt resident (manual-mapped, kein unload).
echo Beim naechsten overlay start pair er sich einfach mit dem neuen PID.
echo.

echo.
echo [1/3] SeaOverlay.exe killen...
taskkill /F /IM SeaOverlay.exe 2>nul
if %errorlevel% equ 0 (echo   OK) else (echo   lief nicht - skipping)

echo.
echo [2/3] 2 sek warten (driver re-pair window)...
timeout /t 2 /nobreak >nul

echo.
echo [3/3] Overlay starten...
if not exist "%OVERLAY%" (
    echo   FEHLER: Overlay-binary fehlt unter:
    echo   %OVERLAY%
    echo   Bitte BUILD_ALL.bat laufen lassen.
    pause
    exit /b 1
)
start "" "%OVERLAY%"
echo   OK - Overlay sollte in 1-2 sek aufgehen.

echo.
echo === FERTIG ===
echo Overlay-fenster taucht auf. Oben rechts: diag HUD.
echo Chain wird im background aufgebaut (auto-scanner).
echo F5 ESP on/off, F6 kernel dumper, F9 rescan.
echo.
pause
