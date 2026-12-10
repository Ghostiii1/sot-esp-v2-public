@echo off
setlocal enableextensions enabledelayedexpansion
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "OUT=%ROOT%\eac_diagnose.log"

:: self-elevate
net session >nul 2>&1
if %errorlevel% neq 0 (
    mshta "vbscript:CreateObject(""Shell.Application"").ShellExecute(""%~s0"",""elevated"",""%~dp0"",""runas"",1)(window.close)" & exit /b
)

cls
echo ============================= > "%OUT%"
echo  EAC / DRIVER DIAGNOSE %date% %time% >> "%OUT%"
echo ============================= >> "%OUT%"

echo === laufende EAC processes === >> "%OUT%"
tasklist /V | findstr /I "EasyAntiCheat EAC EOS BattleEye" >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === EAC kernel driver status === >> "%OUT%"
sc query EasyAntiCheat >> "%OUT%" 2>&1
sc query EasyAntiCheat_EOS >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === alle laufenden kernel driver (kann unseren sotdrv zeigen) === >> "%OUT%"
driverquery /V | findstr /I "easy anti cheat eac eos sot" >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === Norton / Defender status === >> "%OUT%"
sc query SymEFA >> "%OUT%" 2>&1
sc query BHDrvx64 >> "%OUT%" 2>&1
sc query WinDefend >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === MS driver block list aktiv? === >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Control\CI\Config" /v VulnerableDriverBlocklistEnable >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === HVCI / VBS status (Hypervisor-enforced Code Integrity) === >> "%OUT%"
reg query "HKLM\SYSTEM\CurrentControlSet\Control\DeviceGuard\Scenarios\HypervisorEnforcedCodeIntegrity" /v Enabled >> "%OUT%" 2>&1
reg query "HKLM\SYSTEM\CurrentControlSet\Control\DeviceGuard" /v EnableVirtualizationBasedSecurity >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === SoTGame.exe prozess da? === >> "%OUT%"
tasklist /FI "IMAGENAME eq SoTGame.exe" /V /FO LIST >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === SeaOverlay.exe prozess da? === >> "%OUT%"
tasklist /FI "IMAGENAME eq SeaOverlay.exe" /V /FO LIST >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === reste von vulnerable driver services === >> "%OUT%"
for %%S in (ATSZIO64 EneIo64 iQVM64 dbutil_2_3 gdrv msio64 HW RTCore64) do (
    sc query %%S >> "%OUT%" 2>&1
)

echo. >> "%OUT%"
echo === kdu session.log (letzter lauf) === >> "%OUT%"
if exist "%ROOT%\kernel_loaders\KDU\session.log" type "%ROOT%\kernel_loaders\KDU\session.log" >> "%OUT%" 2>&1

echo. >> "%OUT%"
echo === loader.log (letzter lauf) === >> "%OUT%"
if exist "%ROOT%\loader.log" type "%ROOT%\loader.log" >> "%OUT%" 2>&1

echo =============================
echo  Diagnose fertig: %OUT%
echo =============================
echo.
echo Bitte Inhalt an ollie schicken.
echo.
notepad "%OUT%"
