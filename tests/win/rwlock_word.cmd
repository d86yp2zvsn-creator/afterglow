@echo off
rem HOS_RWLOCK_WORD without the game (tests\win\rwlock_word.py): host\nn_os_sync.c's reader/writer lock HLEs in the guest's own word (1, verify) and the host fast path (fast), plus the hook sites in a lift.
rem Usage: tests\win\rwlock_word.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers and a64_hooks.c).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0rwlock_word.py" %*
