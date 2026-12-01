@echo off
rem Play Billy Hatcher: double-click. Starts the game; the first time (or if it
rem isn't built yet) it builds it from your disc image first, which takes a while.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Play %*
if errorlevel 1 (
    echo.
    echo The build stopped. The red line above says where.
    pause
)
