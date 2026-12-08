@echo off
rem RX_VK_GAME_BARRIER_NARROW's mapping without a GPU (gpu\vk\tests\game_barrier_map_test.cpp): the game's NVN barrier bits and recording mode against the driver's words.
rem Usage: tests\win\game_barrier_map.cmd (builds into WORK_DIR\tests; console only, no window).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
if not exist "%WORK_DIR%\tests" mkdir "%WORK_DIR%\tests"
clang++ --target=x86_64-pc-windows-msvc -fms-runtime-lib=static -std=c++20 -O1 -Wall -Wextra "%~dp0..\..\gpu\vk\tests\game_barrier_map_test.cpp" -o "%WORK_DIR%\tests\game_barrier_map_test.exe" || exit /b 1
"%WORK_DIR%\tests\game_barrier_map_test.exe"
exit /b %ERRORLEVEL%
