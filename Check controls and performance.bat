@echo off
rem Check controls and performance: double-click, once the game is built (Play
rem Billy Hatcher). Starts it with the disc it remembers, logging every button
rem change, the controllers and the five-second performance reports into a new
rem folder under "Hardware checks", with a checklist to fill in. Nothing is
rem uploaded. The work is check-controls.ps1's: kit\ in a download,
rem tools\player-kit\ in the source.
setlocal
cd /d "%~dp0"
set "script=kit\check-controls.ps1"
if not exist "%script%" set "script=tools\player-kit\check-controls.ps1"
powershell -NoProfile -ExecutionPolicy Bypass -File "%script%" %*
if errorlevel 1 pause
