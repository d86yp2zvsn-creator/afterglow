@echo off
rem AFTERGLOW_HOT_O3=1: only AFTERGLOW_LTO_TOP chunks get -O3; the rest stay -O2. No game/build.
setlocal
set "PYTHONUTF8=1"
python -u "%~dp0hot_o3_test.py"
exit /b %ERRORLEVEL%
