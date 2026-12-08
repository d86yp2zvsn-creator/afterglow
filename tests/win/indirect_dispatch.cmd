@echo off
rem AG_LIFT_BLR_IC=1 (rt/a64.h A64_ICALL_IC2): second BLR site target inline. No Vulkan/game.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
clang++ -std=c++17 -O2 -Wall -DA64_ICALL_IC2 -I "%~dp0include" -I "%~dp0..\..\third_party\a64-kit\rt" "%~dp0indirect_dispatch_test.cpp" -o "%TEMP%\indirect_dispatch_test.exe" || exit /b 1
"%TEMP%\indirect_dispatch_test.exe"
exit /b %ERRORLEVEL%
