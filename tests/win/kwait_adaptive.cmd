@echo off
rem HOS_KWAIT_ADAPTIVE=1: bounded 1-16 us per-thread kernel-wait spin (host/hos_kwait.h). No game.
setlocal
set "HOS_KERNEL_WAITADDR=1"
set "HOS_KERNEL_WAITADDR_SPIN_US=4"
set "HOS_KWAIT_ADAPTIVE=1"
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
clang -std=c11 -O2 -Wall -D_CRT_SECURE_NO_WARNINGS -I "%~dp0..\..\host" "%~dp0kwait_adaptive_test.c" -lSynchronization -o "%TEMP%\kwait_adaptive_test.exe" || exit /b 1
"%TEMP%\kwait_adaptive_test.exe"
exit /b %ERRORLEVEL%
