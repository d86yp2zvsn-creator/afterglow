@echo off
rem nn_vi.c's pacing rate (HOS_VSYNC_HZ, Lichii's EDEN_NX2_VSYNC_HZ, the Insert menu) and Lichii's "Dusk fps10:" line without the game (tests\win\vi_pace.py).
rem Usage: tests\win\vi_pace.cmd [--gen FOLDER] [--keep] (FOLDER: a lift's sa\gen for the nn_vi.c compile check, default WORK_DIR\sa\gen).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0vi_pace.py" %*
