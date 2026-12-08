@echo off
rem The launcher's "Convert my game" without the game (tests\win\launcher_convert.py): a stand-in converter and game, all on a hidden desktop.
rem Usage: tests\win\launcher_convert.cmd [--work FOLDER] [--bundle CONVERTER_BUNDLE] [--keep] (the launcher from FOLDER\launcher; with --bundle also the real converter on fake dumps).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0launcher_convert.py" %*
