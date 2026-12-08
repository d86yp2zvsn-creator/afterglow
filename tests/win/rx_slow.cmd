@echo off
rem HOS_RX_SLOW_CALL_MS without the game (tests\win\rx_slow.py): host\rx_slow.h with the switch unset, 0, junk and 100 (a game thread's call into the renderer at or over the limit is logged with the thread, the time and the call), plus the timed calls of host\rx_backend.c.
rem Usage: tests\win\rx_slow.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR: its sa\gen headers, for the rx_backend.c compile).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0rx_slow.py" %*
