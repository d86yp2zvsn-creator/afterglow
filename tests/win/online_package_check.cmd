@echo off
rem The launcher's --online-package and ag_bridge --stdio without the game and without our servers (fake packages,
rem 127.x only): tests\win\online_package_check.py. Usage: tests\win\online_package_check.cmd unit | e2e ... (see the .py).
rem Build first: tools\launcher\build_launcher.cmd and tools\bridge\build_bridge.cmd (same WORK_DIR).
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "PYTHONIOENCODING=utf-8"
python -u "%~dp0online_package_check.py" %*
