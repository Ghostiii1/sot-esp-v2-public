@echo off
setlocal enableextensions
:: MASTER.bat sitzt im Subfolder mit Komma im Pfad — pushd + mshta brechen
:: daran. cd /d + for-loop resolve koennen Kommas in Quotes, und der
:: mshta-WD-Arg bleibt leer (Komma darin triggert VBScript arg-parse bug).
cd /d "%~dp0"
for %%I in ("%~dp0..") do set "ROOT=%%~fI"
set "RESULT=%ROOT%\MASTER_RESULT.txt"
set "KDU=%ROOT%\kernel_loaders\KDU\kdu.exe"
set "DRV=%ROOT%\sot_esp\driver\build\x64\Release\sotdrv.sys"
set "OVERLAY=%ROOT%\sot_esp\build\Release\SeaOverlay.exe"

:: Self-elevate
net session >nul 2>&1
if %errorlevel% neq 0 (
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"","""",""runas"",1)(window.close)" & exit /b
)

cls
echo ============================================================
echo  SoT ESP MASTER - external walker
echo ============================================================
echo.
echo Ablauf (automatisch, BSOD-safe v2):
echo   [1] Driver + Overlay neu bauen
echo   [2] Auf SoTGame.exe warten
echo   [3] Overlay starten (cookie-prozess muss vor driver live sein)
echo   [4] sotdrv.sys via KDU laden (prv6 zuerst - stabiler auf win11)
echo.
echo Im Overlay danach:
echo   - INSERT = Menue
echo   - F9     = Scan + Diagnose anzeigen (kein Inject mehr)
echo   - F10    = Driver-Log Panel
echo   - END    = Beenden
echo.
echo WICHTIG: alte sotdrv.sys MUSS vor dem Lauf raus (Reboot davor).
echo.
pause

echo.
echo === [1/4] BUILD_ALL ===
call "%~dp0BUILD_ALL.bat"
if errorlevel 1 (
    echo BUILD_ALL FAILED > "%RESULT%"
    start notepad "%RESULT%"
    pause & exit /b 1
)

if not exist "%DRV%" (
    echo FEHLER: sotdrv.sys fehlt unter %DRV%
    echo sotdrv.sys fehlt unter %DRV% > "%RESULT%"
    start notepad "%RESULT%"
    pause & exit /b 1
)

echo.
echo === [2/4] Warte auf SoTGame.exe ===
echo (jetzt SoT starten, ins Hauptmenue gehen)
:wait_sot
tasklist /FI "IMAGENAME eq SoTGame.exe" /FO CSV /NH 2>nul | find /I "SoTGame.exe" >nul
if errorlevel 1 ( timeout /t 3 /nobreak >nul & goto wait_sot )
echo SoTGame.exe laeuft.

echo.
echo === [3/4] Overlay starten ===
start "" "%OVERLAY%"
echo Overlay laeuft.
echo (3 sek warten damit es IPC-cookie-sektion registriert)
timeout /t 3 /nobreak >nul

echo.
echo === [4/4] Lade sotdrv.sys ===
echo Provider-order: 6 (EneIo64, stabil auf win11) -^> 2 (iQVM64) -^> 3 (ATSZIO)
"%KDU%" -prv 6 -map "%DRV%" > "%ROOT%\kdu_master.log" 2>&1
findstr /C:"Shellcode result: NTSTATUS (0x0)" "%ROOT%\kdu_master.log" >nul
if errorlevel 1 (
    echo KDU prv6 kein Success-Marker, Fallback prv2
    "%KDU%" -prv 2 -map "%DRV%" >> "%ROOT%\kdu_master.log" 2>&1
)
findstr /C:"Shellcode result: NTSTATUS (0x0)" "%ROOT%\kdu_master.log" >nul
if errorlevel 1 (
    echo KDU prv2 auch kein Success, Fallback prv3
    "%KDU%" -prv 3 -map "%DRV%" >> "%ROOT%\kdu_master.log" 2>&1
)
findstr /C:"Shellcode result: NTSTATUS (0x0)" "%ROOT%\kdu_master.log" >nul
if errorlevel 1 (
    echo KDU LOAD FAILED - alle Provider > "%RESULT%"
    echo. >> "%RESULT%"
    type "%ROOT%\kdu_master.log" >> "%RESULT%"
    start notepad "%RESULT%"
    pause & exit /b 1
)
echo Driver geladen.

echo.
echo ============================================================
echo  FERTIG. Im Overlay:
echo    - Chain sollte sich automatisch bauen (background thread)
echo    - F9 im SoT-Fenster: scan + diagnose text
echo    - F10: driver log panel
echo    - INSERT: menue mit chain-status
echo ============================================================
echo.
pause
