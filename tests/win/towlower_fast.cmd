@echo off
rem HOS_FAST_TOWLOWER without the game (tests\win\towlower_fast.py): the lifted sdk towlower against host\hos_speed.c, every character and the owner's romfs names.
rem Usage: tests\win\towlower_fast.cmd [--work FOLDER] [--full] (FOLDER: the work folder of a lift, default WORK_DIR; --full: every 32-bit input).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0towlower_fast.py" %*
