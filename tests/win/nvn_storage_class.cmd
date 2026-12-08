@echo off
rem host\nvn_storage_class.h without the game (tests\win\nvn_storage_class_test.c): texture storage classes and raw
rem storage classes against the game's own NVN driver and its GA10F memory-kind chooser, and HOS_NVN_STORAGE_CLASS.
rem Usage: tests\win\nvn_storage_class.cmd [FOLDER] (FOLDER for the exe, default %%WORK_DIR%%\tests).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%~1"
if not defined OUT set "OUT=%WORK_DIR%\tests"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Wall -Wextra -I"%~dp0..\..\host" ^
  "%~dp0nvn_storage_class_test.c" -fuse-ld=lld -o "%OUT%\nvn_storage_class_test.exe" || exit /b 1
"%OUT%\nvn_storage_class_test.exe"
