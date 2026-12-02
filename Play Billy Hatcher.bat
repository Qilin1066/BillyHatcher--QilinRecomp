@echo off
rem Play Billy Hatcher: double-click. Opens the launcher, as the downloads have
rem it: choose your disc image there, and it builds the game (the first time:
rem 10 to 40 minutes) and starts it. The first time this builds the launcher
rem itself first. With arguments (-ChooseDisc, -Compiler msvc, ...) it runs
rem tools\build-billy.ps1 -Play with them instead, without the launcher.
setlocal
cd /d "%~dp0"
if not "%~1"=="" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Play %*
    if errorlevel 1 pause
    exit /b
)
for %%B in (build-clang build-game) do (
    if exist "%%B\launcher\Play Billy Hatcher.exe" (
        start "" "%%B\launcher\Play Billy Hatcher.exe"
        exit /b
    )
)
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-billy.ps1" -Launcher
if errorlevel 1 (
    echo.
    echo The build stopped. The red line above says where.
    pause
)
