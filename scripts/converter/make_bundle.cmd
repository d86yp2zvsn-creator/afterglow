@echo off
rem Packs the tester converter: scripts\converter\make_bundle.py under win_env.cmd's environment (arguments pass through).
setlocal
call "%~dp0..\win_env.cmd" || exit /b 1
python -u "%~dp0make_bundle.py" %*
exit /b %errorlevel%
