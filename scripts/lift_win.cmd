@echo off
rem Windows: python scripts\lift.py with win_env.cmd's environment; arguments pass through to lift.py.
setlocal
set "AG_SCRIPTS=%~dp0"
call "%AG_SCRIPTS%win_env.cmd" || exit /b 1
python -c "import lz4.block" 2>nul || call :lz4shim || exit /b 1
python -u "%AG_SCRIPTS%lift.py" %*
exit /b %errorlevel%

:lz4shim
rem no lz4 package: scripts\win\lz4 stands in, over an lz4.dll built here from lz4's own source
set "A64_LZ4_DLL=%WORK_DIR%\deps\lz4\lz4.dll"
if exist "%A64_LZ4_DLL%" goto lz4path
if not exist "%WORK_DIR%\deps\lz4" mkdir "%WORK_DIR%\deps\lz4"
clang --target=x86_64-pc-windows-msvc -O2 -shared -fuse-ld=lld -DLZ4_DLL_EXPORT=1 "%AG_LZ4_SRC%\lib\lz4.c" -o "%A64_LZ4_DLL%" || exit /b 1
:lz4path
set "PYTHONPATH=%AG_SCRIPTS%win;%PYTHONPATH%"
python -c "import lz4.block" || exit /b 1
exit /b 0
