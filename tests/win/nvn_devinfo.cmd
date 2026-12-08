@echo off
rem host\nvn_devinfo.h without the game (tests\win\nvn_devinfo_test.c): nvnDeviceGetInteger's answers against the game's
rem own NVN driver, the ids past its tables and HOS_NVN_SM_COUNT. Usage: tests\win\nvn_devinfo.cmd [FOLDER] (FOLDER for
rem the exe, default %%WORK_DIR%%\tests).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%~1"
if not defined OUT set "OUT=%WORK_DIR%\tests"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Wall -Wextra -I"%~dp0..\..\host" ^
  "%~dp0nvn_devinfo_test.c" -fuse-ld=lld -o "%OUT%\nvn_devinfo_test.exe" || exit /b 1
"%OUT%\nvn_devinfo_test.exe"
