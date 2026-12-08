@echo off
rem HOS_SEMA_TIMED without the game (tests\win\sema_timed.py): host\nn_os_sync.c's TimedAcquireSemaphore / GetCurrentSemaphoreCount hooks, knob on and off, and scripts\hooks\speed.txt against a lift.
rem Usage: tests\win\sema_timed.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers; with the game exefs also the hook file check).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0sema_timed.py" %*
