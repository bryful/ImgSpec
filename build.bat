@echo off
rem Build ImgSpec.exe (bypasses PowerShell execution policy).
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0build.ps1"
echo.
pause
