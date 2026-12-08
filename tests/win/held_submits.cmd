@echo off
rem RX_VK_BATCH / RX_VK_SUBMIT_WORKER's held submits without a GPU (gpu\vk\tests\held_submits_test.cpp): order, failed submits, slot waits, the worker's stop.
rem Usage: tests\win\held_submits.cmd (builds into WORK_DIR\tests; console only, no window).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not exist "%WORK_DIR%\tests" mkdir "%WORK_DIR%\tests"
clang++ --target=x86_64-pc-windows-msvc -fms-runtime-lib=static -std=c++20 -O1 -Wall -Wextra "%~dp0..\..\gpu\vk\tests\held_submits_test.cpp" -o "%WORK_DIR%\tests\held_submits_test.exe" || exit /b 1
"%WORK_DIR%\tests\held_submits_test.exe"
exit /b %ERRORLEVEL%
