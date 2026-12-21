@echo off
rem Update Billy Hatcher: double-click. Gets the latest code from GitHub,
rem rebuilds what changed, and starts the game. The launcher that "Play Billy
rem Hatcher.bat" opens is built again too, if it was built before, so it isn't
rem left at the version before the update.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Pull
if errorlevel 1 goto failed
if exist "build-clang\launcher\Play Billy Hatcher.exe" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Launcher -NoStart -Compiler clang
    if errorlevel 1 goto failed
)
if exist "build-game\launcher\Play Billy Hatcher.exe" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Launcher -NoStart -Compiler msvc
    if errorlevel 1 goto failed
)
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Play
if errorlevel 1 goto failed
exit /b
:failed
echo.
echo The update stopped. The red line above says where.
pause
