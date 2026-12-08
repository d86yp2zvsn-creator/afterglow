@echo off
rem The hand-off rule's cost in HOS_HANDOFF_STATS / HOS_MUTEX_TRACE without the game (tests\win\handoff_barred.py): host\nn_os_sync.c's barred-wait counters and trace lines under five switch sets.
rem Usage: tests\win\handoff_barred.cmd [--work FOLDER] [--repeat N] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0handoff_barred.py" %*
