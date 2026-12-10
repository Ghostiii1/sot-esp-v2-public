@echo off
setlocal enableextensions
title KILL_ESP

:: Self-elevate
net session >nul 2>&1
if %errorlevel% neq 0 (
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"","""",""runas"",1)(window.close)" & exit /b
)

cls
echo ============================================================
echo  KILL_ESP - overlay + ping leftovers killen, OHNE reboot
echo ============================================================
echo.
echo HINWEIS: der sotdrv.sys kernel driver ist manual-mapped via KDU.
echo Er hat keinen Service-Entry und kein Device-Object; Windows kann
echo ihn nicht "unloaden". Er bleibt bis Reboot als inerter kernel-code
echo im Arbeitsspeicher - verbraucht ein paar KB, sonst nichts.
echo.
echo Was wir hier machen:
echo   - SeaOverlay.exe killen  (user-mode process)
echo   - Alte ping/leftover procs killen
echo   - IPC cookie reset (erlaubt re-pair beim naechsten overlay start)
echo.
pause

echo.
echo === Killing SeaOverlay.exe ===
taskkill /F /IM SeaOverlay.exe 2>nul
if %errorlevel% equ 0 (echo   OK) else (echo   nicht gefunden - lief evtl. nicht)

echo.
echo === Killing sea_esp.exe (older binary name) ===
taskkill /F /IM sea_esp.exe 2>nul

echo.
echo === Killing ping-leftovers (falls welche) ===
taskkill /F /IM ping2.exe 2>nul
taskkill /F /IM ping3.exe 2>nul
taskkill /F /IM ping4.exe 2>nul

echo.
echo === Driver state ===
echo sotdrv.sys ist manual-mapped - kein unload moeglich ohne reboot.
echo Der driver hat aber Re-Pair-On-Death logik (seit v6.5):
echo sobald overlay neu startet, pair er sich frisch auf den neuen PID.
echo.

echo === FERTIG ===
echo Neuer Start:  RESTART_ESP.bat (killt + startet overlay + wartet)
echo Nur overlay:  SeaOverlay.exe in sot_esp\build\Release\ doppelklick
echo.
pause
