@echo off
rem Windows: python scripts\build.py with win_env.cmd's environment; arguments pass through to build.py (e.g. --jobs 5).
setlocal
call "%~dp0win_env.cmd" || exit /b 1
python -u "%~dp0build.py" %*
exit /b %errorlevel%
