@echo off
rem Windows build environment with llvm-mingw (no Visual Studio): RX_TARGET=windows, AFTERGLOW_MINGW and
rem RX_WIN_SYSROOT, as README.md's On Windows section needs (scripts\build.py, build_vk.py, converter\make_bundle.py
rem --mingw). Every value below is a default: set it before calling to use another folder.
if not defined AFTERGLOW_MINGW set "AFTERGLOW_MINGW=C:\dusk\llvm-mingw"
if not defined RX_WIN_SYSROOT set "RX_WIN_SYSROOT=C:\dusk\win-sysroot"
if not defined RX_TARGET set "RX_TARGET=windows"
if not defined AG_LZ4_SRC set "AG_LZ4_SRC=C:\dusk\cpm\lz4\ebb370ca83"
if not defined AG_ZSTD_SRC set "AG_ZSTD_SRC=C:\dusk\cpm\zstd\33618c8"
if not defined WORK_DIR set "WORK_DIR=C:\dusk\afterglow-work"
if not defined GAME_DIR set "GAME_DIR=%USERPROFILE%\Documents\Duskbloods Launcher\THE DUSKBLOODS NETWORK TEST VER\base"
if defined AG_ENV_DONE exit /b 0
if not exist "%AFTERGLOW_MINGW%\bin\clang.exe" (
  echo win_env_mingw.cmd: AFTERGLOW_MINGW=%AFTERGLOW_MINGW% has no bin\clang.exe: point it at an llvm-mingw release
  exit /b 1
)
if not exist "%RX_WIN_SYSROOT%\include" (
  echo win_env_mingw.cmd: RX_WIN_SYSROOT=%RX_WIN_SYSROOT% has no include\: point it at the Windows libraries sysroot
  exit /b 1
)
set "PATH=%AFTERGLOW_MINGW%\bin;%PATH%"
set "PYTHONUTF8=1"
set "AG_ENV_DONE=1"
exit /b 0
