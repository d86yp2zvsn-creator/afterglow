@echo off
rem Windows: ag_bridge.exe and plugin_probe.exe into %WORK_DIR%\bridge, with scripts\win_env.cmd's clang and MSVC or
rem llvm-mingw libraries. Linux: cc -O2 -pthread -o ag_bridge tools/bridge/ag_bridge.c ; cc -O2 -o plugin_probe tools/bridge/plugin_probe.c -ldl
setlocal
call "%~dp0..\..\scripts\win_env.cmd" || exit /b 1
set "OUT=%WORK_DIR%\bridge"
if not exist "%OUT%" mkdir "%OUT%"
if defined AFTERGLOW_MINGW (
  set "CFLAGS=--target=x86_64-w64-mingw32 -O2 -Wall -Wno-deprecated-declarations"
) else (
  set "CFLAGS=--target=x86_64-pc-windows-msvc -O2 -fms-runtime-lib=static -Wall -Wno-deprecated-declarations"
)
clang %CFLAGS% -o "%OUT%\ag_bridge.exe" "%~dp0ag_bridge.c" -lws2_32 || exit /b 1
if exist "%~dp0plugin_probe.c" clang %CFLAGS% -I "%~dp0" -o "%OUT%\plugin_probe.exe" "%~dp0plugin_probe.c" -lws2_32 || exit /b 1
echo built into %OUT%
exit /b 0
