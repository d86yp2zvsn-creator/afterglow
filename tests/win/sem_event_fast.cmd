@echo off
rem HOS_SEM_EVENT_FAST=1 without the game: host/nn_os_sync.c semaphores (uncontended atomic take/release, max cap,
rem sleeping-waiter gate, 1P4C stress) through the existing sema_timed harness.
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "HOS_SEM_EVENT_FAST=1"
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0sema_timed.py" %*
