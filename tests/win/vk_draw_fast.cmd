@echo off
rem RX_VK_DRAW_FAST's push-constant cache without Vulkan (tests\win\vk_draw_fast_test.cpp): identical effective state,
rem redundant pushes skipped, cache key/size/reset checks.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
clang++ -std=c++17 -O2 -Wall -I "%~dp0..\..\gpu\vk" "%~dp0vk_draw_fast_test.cpp" -o "%TEMP%\vk_draw_fast_test.exe" || exit /b 1
"%TEMP%\vk_draw_fast_test.exe"
exit /b %ERRORLEVEL%
