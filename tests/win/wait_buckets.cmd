@echo off
rem HOS_WAIT_BUCKETS without the game (tests\win\wait_buckets.py): host\hos_svc.c's per-key waiter buckets off and on,
rem with priority/broadcast/timeout/multi-key checks.
rem Usage: tests\win\wait_buckets.cmd [--work FOLDER]
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0wait_buckets.py" %*
