@echo off
setlocal
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%~dp0package_release.ps1"
set "RESULT=%ERRORLEVEL%"
if /I not "%~1"=="--nopause" pause
exit /b %RESULT%
