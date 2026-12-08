@echo off
rem HOS_DLSS_OFF without the game (tests\win\dlss_off.py): the image instructions the patch rests on, scripts\hooks\dlss_off.txt, and host\hos_patches.c's hook with the knob set or not.
rem Usage: tests\win\dlss_off.cmd [--work FOLDER] [--out DIR] [--keep] (FOLDER: the work folder of a lift, default WORK_DIR; DIR: where the test builds, default FOLDER\dlss_off).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0dlss_off.py" %*
