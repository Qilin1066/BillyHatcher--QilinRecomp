@echo off
rem Update Billy Hatcher: double-click. Gets the latest code from GitHub,
rem rebuilds what changed, and starts the game.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Pull -Run
if errorlevel 1 (
    echo.
    echo The update stopped. The red line above says where.
    pause
)
