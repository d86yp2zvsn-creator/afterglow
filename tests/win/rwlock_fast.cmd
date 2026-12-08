@echo off
rem HOS_RWLOCK_FAST without the game (tests\win\rwlock_fast.py): host\nn_os_sync.c's reader/writer lock HLEs by Horizon's rule (on) and the old rule (off), plus the hook sites in a lift.
rem Usage: tests\win\rwlock_fast.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers and a64_hooks.c).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0rwlock_fast.py" %*
