@echo off
rem HOS_CONDVAR_FAST=1 zero-waiter index (host/cv_fast.h): unit, collision, 1P4C, broadcast, timeout.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
clang -std=c11 -O2 -Wall -I "%~dp0..\..\host" "%~dp0condvar_fast_test.c" -o "%TEMP%\condvar_fast_test.exe" || exit /b 1
"%TEMP%\condvar_fast_test.exe"
exit /b %ERRORLEVEL%
