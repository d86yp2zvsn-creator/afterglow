@echo off
rem RX_VK_EVENT_SIGNAL_NO_BARRIER's decision without a GPU (gpu\vk\tests\barrier_rules_test.cpp): which event signals keep
rem the end_pass + full_barrier before them. Builds into WORK_DIR\tests; console only, no window.
rem Usage: tests\win\barrier_rules.cmd
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not exist "%WORK_DIR%\tests" mkdir "%WORK_DIR%\tests"
clang++ --target=x86_64-pc-windows-msvc -fms-runtime-lib=static -std=c++20 -O1 -Wall -Wextra "%~dp0..\..\gpu\vk\tests\barrier_rules_test.cpp" -o "%WORK_DIR%\tests\barrier_rules_test.exe" || exit /b 1
"%WORK_DIR%\tests\barrier_rules_test.exe"
exit /b %ERRORLEVEL%
