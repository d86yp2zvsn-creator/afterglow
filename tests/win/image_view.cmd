@echo off
rem HOS_IMAGE_FILEVIEW without the game (tests\win\image_view.py): host\win\image_view.c maps the image copy-on-write; the image both ways compared byte for byte (made-up images and the lift's image.bin), a data page written then read, a ReadFile into a page, the file unchanged, the switch off.
rem Usage: tests\win\image_view.cmd [--work FOLDER] [--keep] (FOLDER: a lift's work folder, default WORK_DIR: its sa\image\image.bin, only read).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0image_view.py" %*
