@echo off
setlocal enableextensions
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "SOT_ESP=%ROOT%\sot_esp"
set "OVERLAY=%SOT_ESP%\build\Release\SeaOverlay.exe"

:: self-elevate
net session >nul 2>&1
if %errorlevel% neq 0 (
    echo [*] Elevating...
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"",""%~dp0"",""runas"",1)(window.close)" & exit /b
)

cls
echo ===========================================
echo  CLEAN RESTART - kein reboot noetig
echo ===========================================
echo.

:: 1. kill alle alten overlay instanzen
echo [1/3] Kille SeaOverlay.exe / sea_esp.exe...
taskkill /F /IM SeaOverlay.exe >nul 2>&1
taskkill /F /IM sea_esp.exe >nul 2>&1
timeout /t 1 /nobreak >nul
echo       OK
echo.

:: 2. kill kdu/leftover vulnerable driver services (falls kdu welche registriert hat)
echo [2/3] Cleanup vulnerable driver services (falls vorhanden)...
for %%S in (ATSZIO64 EneIo64 iQVM64 dbutil_2_3 gdrv msio64 HW RTCore64) do (
    sc query %%S >nul 2>&1
    if not errorlevel 1 (
        echo       Stoppe + loesche service: %%S
        sc stop %%S >nul 2>&1
        sc delete %%S >nul 2>&1
    )
)
echo       OK
echo.

:: 3. Overlay neu starten (sotdrv bleibt im kernel wenn schon geladen,
::    Overlay macht fresh pair mit section)
echo [3/3] Starte SeaOverlay neu...
if not exist "%OVERLAY%" (
    echo       KEIN Overlay-Binary gefunden: %OVERLAY%
    goto done
)
start "" "%OVERLAY%"
echo       OK - %OVERLAY%
echo.

echo ===========================================
echo  Overlay sollte jetzt neu pairen.
echo  Falls "Waiting for driver pair" bleibt:
echo    - sotdrv.sys ist NICHT im kernel
echo    - LOAD_ESP.bat ausfuehren
echo ===========================================
echo.

:done
pause
