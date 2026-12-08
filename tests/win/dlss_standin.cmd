@echo off
rem HOS_DLSS_STANDIN without the game (tests\win\dlss_standin_test.c): the ratio table, the optimal sizes against the emulator's
rem measurements and the EvaluateDlss copy record. Usage: tests\win\dlss_standin.cmd [FOLDER] (FOLDER for the exe, default %%WORK_DIR%%\tests).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%~1"
if not defined OUT set "OUT=%WORK_DIR%\tests"
if not exist "%OUT%" mkdir "%OUT%" || exit /b 1
clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Wall -Wextra -I"%~dp0..\..\host" ^
  "%~dp0dlss_standin_test.c" -fuse-ld=lld -o "%OUT%\dlss_standin_test.exe" || exit /b 1
"%OUT%\dlss_standin_test.exe"
