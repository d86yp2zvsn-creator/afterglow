@echo off
rem HOS_FAST_MEMOPS without the game (tests\win\memops_fast.py): the lifted sdk __memcpy_aarch64 and memset against host\hos_speed.c, every size to 4096, all alignments, overlaps, arena edges.
rem Usage: tests\win\memops_fast.cmd [--work FOLDER] (FOLDER: the work folder of a lift, default WORK_DIR; read only).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0memops_fast.py" %*
