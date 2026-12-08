@echo off
rem HOS_WAITANY_TARGETED / HOS_WAITANY_NOCLEAR without the game (tests\win\waitany_targeted.py): host\nn_os_sync.c's multi-wait HLEs with the switches off and on (Horizon's object lists: a change wakes only the WaitAny calls waiting on that object; WaitAny leaves an auto-clear event's signal), plus the hook sites in a lift.
rem Usage: tests\win\waitany_targeted.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers and a64_hooks.c).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0waitany_targeted.py" %*
