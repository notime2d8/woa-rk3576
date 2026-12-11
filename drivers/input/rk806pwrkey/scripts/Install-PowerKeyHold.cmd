@echo off
rem rk806pwrkey 1.0.0.15 with the VitaPowerKeyHold service. Run from an
rem administrator command prompt in this folder.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0Install-PowerKeyHold.ps1"
