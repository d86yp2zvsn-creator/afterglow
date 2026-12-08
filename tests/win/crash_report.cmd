@echo off
rem HOS_CRASH_REPORT without the game (tests\win\crash_report.py): a test exe crashes in each way host\win\crash.c handles; no game run, no error box.
rem Usage: tests\win\crash_report.cmd [--work FOLDER] (FOLDER: the work folder of a lift; default WORK_DIR; its launcher\ag_launcher.exe is checked too).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0crash_report.py" %*
