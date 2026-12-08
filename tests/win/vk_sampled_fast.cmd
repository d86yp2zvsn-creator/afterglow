@echo off
rem RX_VK_SAMPLED_FAST: per-pass sampled-texture set (gpu/vk/vk_draw_fast.h). No Vulkan/game.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
clang++ -std=c++17 -O2 -Wall -I "%~dp0..\..\gpu\vk" "%~dp0vk_sampled_fast_test.cpp" -o "%TEMP%\vk_sampled_fast_test.exe" || exit /b 1
"%TEMP%\vk_sampled_fast_test.exe"
exit /b %ERRORLEVEL%
