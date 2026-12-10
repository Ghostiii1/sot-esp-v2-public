@echo off
cd /d "%~dp0"
echo ============================================
echo  SoT ESP Launcher
echo ============================================
echo.
echo [1/2] Driver laden...
kdmapper\x64\Release\kdmapper_Release.exe "sot_esp\driver\build\x64\Release\sotdrv.sys"
if errorlevel 1 (
    echo.
    echo [X] kdmapper failed - siehe Fehler oben
    pause
    exit /b 1
)
echo.
echo [OK] Driver im Kernel
echo.
echo [2/2] Overlay starten...
start "" "sot_esp\build\Release\SeaOverlay.exe"
echo [OK] Overlay laeuft
echo.
timeout /t 2 >nul
exit
