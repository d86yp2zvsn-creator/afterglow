@echo off
rem Duskbloods PC: "Collect my logs" without the window (the bundle ships this file as "Collect my logs.cmd").
rem It puts the game's logs and crash reports, the launcher's log and the conversion's logs into one zip beside this file,
rem "Duskbloods PC logs.zip", with this PC's folders, names, addresses and passes hidden in them. Nothing is uploaded.
rem --no-pause: no "press a key" at the end (tests).
setlocal
"%~dp0Duskbloods PC.exe" --collect-logs
set "CODE=%ERRORLEVEL%"
if /i not "%~1"=="--no-pause" pause
exit /b %CODE%
