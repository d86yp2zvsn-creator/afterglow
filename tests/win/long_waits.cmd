@echo off
rem HOS_LONG_WAITS without the game (tests\win\long_waits.py): host\nn_os_sync.c with the switch unset, 0, 1 and 100 (an untimed condition-variable or event wait past the limit is logged with the thread, object and caller, and its end with the thread that signaled it).
rem Usage: tests\win\long_waits.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0long_waits.py" %*
