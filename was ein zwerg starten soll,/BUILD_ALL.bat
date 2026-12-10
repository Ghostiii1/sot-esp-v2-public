@echo off
:: Wrapper — ps1 lebt im Parent (Projekt-Root), diese .bat im Subfolder.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0..\BUILD_ALL.ps1"
