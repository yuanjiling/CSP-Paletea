@echo off
setlocal
if not exist "%~dp0csp-paletea-drawpile-server.exe" (
    echo Place csp-paletea-drawpile-server.exe next to this launcher.
    pause
    exit /b 1
)
"%~dp0csp-paletea-drawpile-server.exe" --interactive
if errorlevel 1 (
    pause
    exit /b 1
)
