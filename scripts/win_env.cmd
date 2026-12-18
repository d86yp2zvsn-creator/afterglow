@echo off
rem With AFTERGLOW_MINGW set, the llvm-mingw environment (win_env_mingw.cmd), no Visual Studio needed.
if defined AFTERGLOW_MINGW (
  call "%~dp0win_env_mingw.cmd" || exit /b 1
  exit /b 0
)
rem Windows build environment (lift_win.cmd, build_win.cmd): MSVC libraries, clang and the library folders of this PC.
rem Every value below is a default: set it before calling to use another folder.
if not defined AG_VCVARS set "AG_VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
if not defined AG_MSVC_OLD set "AG_MSVC_OLD=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207"
if not defined AG_MSVC_NEW set "AG_MSVC_NEW=C:\dusk\msvc\14.51.36231"
if not defined AG_LLVM set "AG_LLVM=C:\dusk\toolchain\clang+llvm-22.1.8-x86_64-pc-windows-msvc"
if not defined WORK_DIR set "WORK_DIR=C:\dusk\afterglow-work"
if not defined GAME_DIR set "GAME_DIR=%USERPROFILE%\Documents\Duskbloods Launcher\THE DUSKBLOODS NETWORK TEST VER\base"
if not defined AG_SDL3_DIR set "AG_SDL3_DIR=C:\dusk\cpm\sdl3\3.4.14-1788231389-147a8ee32d-windows-amd64"
if not defined AG_FFMPEG_DIR set "AG_FFMPEG_DIR=C:\dusk\cpm\ffmpeg\9.0.2-av1-1-windows-amd64"
if not defined AG_OPENSSL_DIR set "AG_OPENSSL_DIR=C:\dusk\cpm\openssl\4.0.1-1788234794-b64f68a94e-windows-amd64"
if not defined AG_OPUS_SRC set "AG_OPUS_SRC=C:\dusk\cpm\opus\a3f0ec02b3"
if not defined AG_LZ4_SRC set "AG_LZ4_SRC=C:\dusk\cpm\lz4\ebb370ca83"
if not defined AG_ZSTD_SRC set "AG_ZSTD_SRC=C:\dusk\cpm\zstd\33618c8"
if not defined AG_ZLIB_SRC set "AG_ZLIB_SRC=C:\dusk\cpm\zlib\v1.3.2"
if not defined AG_OOZ_SRC set "AG_OOZ_SRC=C:\dusk\ooz-src-for-package\ooz"
if defined AG_ENV_DONE exit /b 0
call "%AG_VCVARS%" >nul || exit /b 1
rem the MSVC 14.51 headers and libraries in place of VS 2022's 14.44, as the other builds on this PC do
call set "INCLUDE=%%INCLUDE:%AG_MSVC_OLD%=%AG_MSVC_NEW%%%"
call set "LIB=%%LIB:%AG_MSVC_OLD%=%AG_MSVC_NEW%%%"
call set "LIBPATH=%%LIBPATH:%AG_MSVC_OLD%=%AG_MSVC_NEW%%%"
set "VCToolsInstallDir=%AG_MSVC_NEW%\"
set "PATH=%AG_LLVM%\bin;%PATH%"
set "PYTHONUTF8=1"
set "AG_ENV_DONE=1"
exit /b 0
