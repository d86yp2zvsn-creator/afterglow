@echo off
rem HOS_NATIVE_DECOMP without the game (tests\win\native_decomp.py): the lifted OodleLZ_Decompress against host\hos_decomp.c (ooz) on the RomFS's DCX KRAK files, byte for byte and timed.
rem Usage: tests\win\native_decomp.cmd [--work FOLDER] [--romfs FOLDER] [--sample N] [--calls CAPTURE_FOLDER] [--keep] (FOLDER: the work folder of a lift, default WORK_DIR).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0native_decomp.py" %*
