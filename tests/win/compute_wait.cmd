@echo off
rem RX_VK_COMPUTE_WAIT's reading without a GPU (gpu\vk\tests\compute_wait_test.cpp): off unless the knob is a nonzero
rem number, so a compute dispatch is still left out by default. Builds into WORK_DIR\tests; console only, no window.
rem Usage: tests\win\compute_wait.cmd
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not exist "%WORK_DIR%\tests" mkdir "%WORK_DIR%\tests"
clang++ --target=x86_64-pc-windows-msvc -fms-runtime-lib=static -std=c++20 -O1 -Wall -Wextra "%~dp0..\..\gpu\vk\tests\compute_wait_test.cpp" -o "%WORK_DIR%\tests\compute_wait_test.exe" || exit /b 1
"%WORK_DIR%\tests\compute_wait_test.exe"
exit /b %ERRORLEVEL%
